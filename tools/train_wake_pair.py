#!/usr/bin/env python3
"""train_wake_pair.py — тренер двухуровневого детектора «эй гин» (T112 §6).

Один и тот же фронтенд, что в прошивке (`firmware/main/app_wake.cpp`), две
модели:

  * L1 — микро-CNN на входе 74x20 (кадры попарно, mel попарно), работает на
    прошивке всегда, задача — максимальный recall при малом FP;
  * L2 — temporal-pooling сеть из `tools/train_wake_word.py` на входе 148x40,
    запускается только по двум подряд идущим хитам L1 и решает, открывать
    запись или нет.

Что делает скрипт (по шагам):

  1. строит манифест: `raw/` + `augmented/` из `/srv/files/wake/storage` и
     нарезку станционного архива `/var/lib/kouki/audio/station/<день>/*.wav`
     с фильтром §6.1 (дубли по sha256, файлы < 1 с, клиппинг > 5 %);
  2. считает mel-спектрограммы 1:1 с прошивкой (FFT 512, кадр 480, шаг 160,
     края фильтров `kMelBinEdges`, мощность /480, log(e+1e-6), 148x40,
     нормализация (x-mean)/std по окну);
  3. делит данные по `base` (в `augmented/` лежат производные `raw/`) и по
     источнику: целые станционные дни уходят в holdout, пересечение
     train/val по `base` обязано быть пустым;
  4. обучает L1 и L2, подбирает пороги по кривой, считает recall L1,
     recall end-to-end и FP/час на выдержанном дне;
  5. квантует INT8 со слиянием BatchNorm и печатает ДВА C-заголовка
     `firmware/main/wake_model_ey_gin_l1.h` / `_l2.h`; по умолчанию (без
     `--export`) заголовки пишутся в `--out`, чтобы прогон не трогал дерево;
  6. сверяет сгенерированный C-код с torch: компилирует крошечный стенд
     `gcc`, гоняет его на окнах и сравнивает вероятности (расхождение из-за
     int8 и порядка суммирования, допуск в `--verify-tol`);
  7. пишет отчёт `--out/report.md` со всеми числами и расхождениями со
     спекой.

Данные только читаются: в `/srv/files/wake` писать нельзя (владелец
smurf123lol), станционный архив и база Kouki открываются на чтение.

Примеры:

    # полный прогон, заголовки в _scratch, отчёт рядом
    _scratch/venv-train/bin/python tools/train_wake_pair.py \\
        --out /srv/kouki-workspace/_scratch/wake-t112

    # короткий прогон (структура та же, числа не для отчёта)
    ... --quick

    # полный прогон с выгрузкой заголовков в прошивку
    ... --export --firmware-main firmware/main
"""

import argparse
import copy
import csv
import hashlib
import json
import math
import os
import random
import re
import sqlite3
import subprocess
import sys
import time
import wave
from dataclasses import dataclass, field
from typing import ClassVar, Dict, Any, List, Optional, Tuple

# Воспроизводимость: потоки BLAS/OpenMP и алгоритмы torch обязаны быть
# фиксированы ДО импорта torch, иначе один и тот же seed даёт разные модели
# (проверено: два прогона расходились в порогах и метриках).
os.environ.setdefault("OMP_NUM_THREADS", "1")
os.environ.setdefault("MKL_NUM_THREADS", "1")
os.environ.setdefault("OPENBLAS_NUM_THREADS", "1")

import numpy as np
from scipy import signal
import torch
import torch.nn as nn
import torch.nn.functional as F
import torch.optim as optim

# ---------------------------------------------------------------------------
# Фронтенд: константы обязаны совпадать с прошивкой (app_wake.hpp/app_wake.cpp)
# ---------------------------------------------------------------------------

SAMPLE_RATE = 16000
TOTAL_SAMPLES = 24000      # ровно 148 кадров по 160 сэмплов
FRAME_LEN = 480            # Wake::kFrameLen
FRAME_STEP = 160           # Wake::kFrameStep
N_FFT = 512                # Wake::kFftPoints
N_MELS = 40                # Wake::kMelBins
NUM_FRAMES = 148           # Wake::kModelFrames
L1_FRAMES = 74
L1_MELS = 20
MEL_EPS = 1e-6
POWER_DIV = 480.0

# Края 40 треугольных mel-фильтров — 1:1 с app_wake.cpp:23-27 (kMelBinEdges).
MEL_BIN_EDGES = [
    2, 4, 5, 7, 9, 10, 12, 15, 17, 19, 22, 24, 27, 30, 33, 36, 40, 44,
    48, 52, 56, 61, 66, 71, 77, 83, 89, 96, 103, 110, 118, 127, 135,
    145, 155, 165, 177, 188, 201, 214, 228, 243
]

# Окно Ханна как в прошивке: 0.5*(1-cos(2*pi*i/(kFrameLen-1))), i = 0..479.
HANN_WINDOW = np.array(
    [0.5 * (1.0 - math.cos(2.0 * math.pi * i / (FRAME_LEN - 1))) for i in range(FRAME_LEN)],
    dtype=np.float32)

# Порог энергии окна в прошивке: window_max < 500 (int16) — инференс не идёт.
ENERGY_GATE_PEAK = 500

# Сколько кадров после сброса прошивка не запускает инференс.
WARMUP_FRAMES = 30
# Инференс в прошивке — каждые 10 шагов по 10 мс.
INFER_EVERY_STEPS = 10
# Два подряд идущих хита L1 — кандидат на L2.
CONSECUTIVE_HITS = 2

# Длинный raw-файл (> 6 с) режется не «одним окном», а скользящими окнами с
# энергогейтом — как станционные негативы. Для 20-минутного фона одно окно даёт
# 4 окна на 5992 возможных (0.07 % использования файла), и модель просто не
# видит, что в этом фоне есть. Порог 6.0 с выбран так, чтобы КОРОТКИЕ записи
# (все позитивы/конфузеры вебаппа — 4 с) шли прежним путём `place_in_window`.
LONG_RAW_SEC = 6.0
LONG_RAW_STRIDE_SEC = 0.5
LONG_RAW_CAP = 2000

# Фон длиннее 10 мин из raw/negative — не в обучение, а в отдельный held-out
# стрим: иначе FP/час меряется на данных, которые модель видела (утечка).
HELDOUT_BG_SEC = 600.0

# Порог hard-negatives для L2 = рабочему порогу L1 (полоса спеки §6 0.35—0.45).
TH_HARD_DEFAULT = 0.35

# Порог «модель ошиблась», по которому окна повторяются в обучении.
ERR_TH_L2_DEFAULT = 0.50
ERR_REPEAT_DEFAULT = 3
ERR_PROBE_EPOCHS = 4

# Санитарный предел FPR на val-негативах (тишина/гул/хлопки): выше него
# детектор открывает запись сам по себе, и FP/час на станции — вопрос времени.
MAX_VAL_FPR = 0.05


def mel_filterbank():
    """Прямоугольная сумма треугольников по kMelBinEdges — как в прошивке.

    Прошивка считает не нормированный mel-банк, а просто сумму бинов с
    треугольными весами; нормировки площади фильтра нет. Матрица ниже —
    только чтобы повторить тот же расчёт вектором.
    """
    fb = np.zeros((N_MELS, N_FFT // 2 + 1), dtype=np.float32)
    for m in range(N_MELS):
        left, center, right = MEL_BIN_EDGES[m], MEL_BIN_EDGES[m + 1], MEL_BIN_EDGES[m + 2]
        for k in range(left, center):
            fb[m, k] = (k - left) / (center - left)
        for k in range(center, right):
            fb[m, k] = (right - k) / (right - center)
    return fb


MEL_FB = mel_filterbank()


def frame_windows(pcm):
    """Окна 480 сэмплов с шагом 160 из 24000 сэмплов — 148 штук."""
    if len(pcm) < TOTAL_SAMPLES:
        pcm = np.pad(pcm, (0, TOTAL_SAMPLES - len(pcm)))
    else:
        pcm = pcm[:TOTAL_SAMPLES]
    view = np.lib.stride_tricks.sliding_window_view(pcm, FRAME_LEN)[::FRAME_STEP]
    return view[:NUM_FRAMES]


def compute_logmel_batch(windows):
    """windows: (B, 24000) float32 -> (B, 148, 40) нормированные спектрограммы.

    Повторяет process_frame() + нормировку из feed() прошивки:
    мощность = |rfft|^2 / 480, mel = сумма по треугольникам, log(e + 1e-6),
    затем (x - mean) / std по всем 148x40 ячейкам, std = sqrt(max(var, 1e-6)).
    """
    windows = np.ascontiguousarray(windows, dtype=np.float32)
    b = windows.shape[0]
    frames = np.lib.stride_tricks.sliding_window_view(windows, FRAME_LEN, axis=1)[:, ::FRAME_STEP, :]
    frames = np.ascontiguousarray(frames[:, :NUM_FRAMES, :]) * HANN_WINDOW[None, None, :]
    spectrum = np.fft.rfft(frames, n=N_FFT, axis=2)
    power = (spectrum.real * spectrum.real + spectrum.imag * spectrum.imag) / POWER_DIV
    mel = power @ MEL_FB.T
    spec = np.log(mel + MEL_EPS)
    flat = spec.reshape(b, -1)
    mean = flat.mean(axis=1, keepdims=True)
    var = (flat * flat).mean(axis=1, keepdims=True) - mean * mean
    std = np.sqrt(np.maximum(var, 1e-6))
    return ((flat - mean) / std).reshape(b, NUM_FRAMES, N_MELS).astype(np.float32)


def compute_logmel(pcm):
    """mel-спектрограмма одного окна: (148, 40), нормированная (x-mean)/std.

    ВХОД ДОЛЖЕН БЫТЬ РОВНО 24000 СЭМПЛОВ (148 кадров по 160 при кадре 480):
    паддинга здесь нет, `compute_logmel_batch` падает на reshape, если сэмплов
    другое число. Обрезать/дополнить окно — дело `place_in_window`.
    """
    return compute_logmel_batch(np.asarray(pcm, dtype=np.float32)[None, :])[0]


def frontend_reference(pcm):
    """Независимая, медленная реализация того же фронтенда — для самопроверки.

    Написана циклами и без общей матрицы фильтров: если векторизация выше
    разошлась с прошивкой (края, деление, порядок), эта функция это покажет.
    """
    if len(pcm) < TOTAL_SAMPLES:
        pcm = np.pad(pcm, (0, TOTAL_SAMPLES - len(pcm)))
    spec = np.zeros((NUM_FRAMES, N_MELS), dtype=np.float64)
    for i in range(NUM_FRAMES):
        start = i * FRAME_STEP
        frame = np.zeros(N_FFT, dtype=np.float64)
        for j in range(FRAME_LEN):
            w = 0.5 * (1.0 - math.cos(2.0 * math.pi * j / (FRAME_LEN - 1)))
            frame[j] = float(pcm[start + j]) * w
        re = np.fft.rfft(frame, n=N_FFT)
        power = np.zeros(N_FFT // 2 + 1, dtype=np.float64)
        power[0] = frame[0] * frame[0] / POWER_DIV
        # Правило прошивки для Найквиста — квадрат действительной части
        # последнего бина (мнимая часть при вещественном входе нулевая).
        for k in range(1, N_FFT // 2 + 1):
            power[k] = (re[k].real ** 2 + re[k].imag ** 2) / POWER_DIV
        for m in range(N_MELS):
            left, center, right = MEL_BIN_EDGES[m], MEL_BIN_EDGES[m + 1], MEL_BIN_EDGES[m + 2]
            energy = 0.0
            for k in range(left, center):
                energy += power[k] * ((k - left) / (center - left))
            for k in range(center, right):
                energy += power[k] * ((right - k) / (right - center))
            spec[i, m] = math.log(energy + MEL_EPS)
    mean = spec.mean()
    std = spec.std()
    if std < 1e-6:
        std = 1e-6
    return ((spec - mean) / std).astype(np.float32)


def reduce_to_l1(spec148x40):
    """L1-вход 74x20: mel попарным средним (40->20), кадры попарным средним (148->74)."""
    mel = spec148x40.reshape(NUM_FRAMES, L1_MELS, 2).mean(axis=2)
    return mel.reshape(L1_FRAMES, 2, L1_MELS).mean(axis=1).astype(np.float32)


def l1_batch_from_l2(specs148):
    """(B,148,40) -> (B,74,20) без лишних копий."""
    mel = specs148.reshape(specs148.shape[0], NUM_FRAMES, L1_MELS, 2).mean(axis=3)
    return mel.reshape(specs148.shape[0], L1_FRAMES, 2, L1_MELS).mean(axis=2).astype(np.float32)


# ---------------------------------------------------------------------------
# Манифест
# ---------------------------------------------------------------------------

GIN_RE = re.compile(r"гин|гинн|гинч|гинс")
# Конфузеры — только как отдельные слова: «родина»/«поедин» не должны попадать
# в confuser из-за подстроки «дин».
CONFUSER_RE = re.compile(r"\b(дин|джин|блин|гим|гиря|пин|грин|гин-гин)\b")
DROP_SHORT_SEC = 1.0
CLIP_LEVEL = 32700
CLIP_MAX_FRACTION = 0.05


@dataclass
class Item:
    l1_confuser_target: ClassVar[float] = 0.10
    l1_confuser_weight: ClassVar[float] = 0.15
    l1_easy_neg_weight: ClassVar[float] = 0.30
    l2_easy_neg_weight: ClassVar[float] = 0.05
    path: str
    cls: str            # positive / negative / confuser
    base: str
    source: str         # raw / augmented / station
    day: str
    label: str
    duration: float
    sha256: str
    split: str = "train"
    used: bool = True
    reason: str = ""

    @property
    def is_positive(self):
        """Позитив для размещения в окне/аугментаций (класс positive)."""
        return self.cls == "positive"

    @property
    def want_l1(self):
        """Метка L1: «похоже на фонему слова» (T130 soft target для конфузеров).

        Конфузеры («гим», «дин», «джин») для L1 обучаются с target в [0.0, 0.15]
        (по умолчанию 0.0): разделение target и sample_weight устраняет искусственное
        смещение калибровки логитов.
        """
        if self.cls == "positive":
            return 1.0
        elif self.cls == "confuser":
            return float(self.l1_confuser_target)
        else:
            return 0.0

    @property
    def want_l2(self):
        """Метка L2: слово против конфузера/негатива."""
        return 1.0 if self.cls == "positive" else 0.0

    @property
    def weight_l1(self):
        """Вес выборки sample_weight для L1 (T130)."""
        if self.cls == "positive":
            return 1.0
        elif self.cls == "confuser":
            return float(self.l1_confuser_weight)
        else:
            return float(self.l1_easy_neg_weight)

    @property
    def weight_l2(self):
        """Вес выборки sample_weight для L2 (T130)."""
        if self.cls in ("positive", "confuser"):
            return 1.0
        else:
            return float(self.l2_easy_neg_weight)


def read_wav_int16(path):
    with wave.open(path, "rb") as w:
        if w.getnchannels() != 1 or w.getsampwidth() != 2:
            raise ValueError(f"{path}: не моно PCM16")
        if w.getframerate() != SAMPLE_RATE:
            raise ValueError(f"{path}: {w.getframerate()} Гц вместо {SAMPLE_RATE}")
        return np.frombuffer(w.readframes(w.getnframes()), dtype=np.int16)


def pcm_to_float(pcm):
    return pcm.astype(np.float32) / 32768.0


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def load_transcripts(db_path):
    """basename -> input_text из classifications (только чтение)."""
    out = {}
    if not os.path.exists(db_path):
        return out
    conn = sqlite3.connect(f"file:{db_path}?mode=ro", uri=True)
    try:
        cur = conn.cursor()
        cur.execute("SELECT audio_path, input_text FROM classifications WHERE audio_path IS NOT NULL")
        for audio_path, text in cur.fetchall():
            base = os.path.basename(audio_path)
            if base not in out:
                out[base] = text or ""
    finally:
        conn.close()
    return out


def raw_label(json_path):
    try:
        with open(json_path, "r", encoding="utf-8") as f:
            return json.load(f).get("label", "")
    except (OSError, ValueError):
        return ""


def build_manifest(data_dir, station_root, db_path, holdout_days, seed):
    """Собирает Item-ы из трёх источников и применяет фильтр §6.1."""
    items = []
    stats = {
        "station_total": 0, "station_dups": 0, "station_short": 0,
        "station_clipped": 0, "station_no_transcript": 0,
        "station_gin": 0, "station_confuser": 0, "station_confuser_substring": 0,
        "station_kept": 0,
        "raw": {c: 0 for c in ("positive", "negative", "confuser")},
        "augmented": {c: 0 for c in ("positive", "negative", "confuser")},
    }

    for cls in ("positive", "negative", "confuser"):
        d = os.path.join(data_dir, "raw", cls)
        for name in sorted(os.listdir(d)):
            if not name.endswith(".wav"):
                continue
            path = os.path.join(d, name)
            base = name[:-4]
            pcm = read_wav_int16(path)
            items.append(Item(
                path=path, cls=cls, base=base, source="raw", day="",
                label=raw_label(os.path.join(d, base + ".json")),
                duration=len(pcm) / SAMPLE_RATE, sha256=""))
            stats["raw"][cls] += 1

    for cls in ("positive", "negative", "confuser"):
        d = os.path.join(data_dir, "augmented", cls)
        for name in sorted(os.listdir(d)):
            if not name.endswith(".wav"):
                continue
            path = os.path.join(d, name)
            base = name[:-4].split("_sp")[0]
            pcm = read_wav_int16(path)
            items.append(Item(
                path=path, cls=cls, base=base, source="augmented", day="",
                label=raw_label(os.path.join(data_dir, "raw", cls, base + ".json")),
                duration=len(pcm) / SAMPLE_RATE, sha256=""))
            stats["augmented"][cls] += 1

    transcripts = load_transcripts(db_path)
    seen_sha = {}
    station_items = []
    for day in sorted(os.listdir(station_root)):
        day_dir = os.path.join(station_root, day)
        if not os.path.isdir(day_dir):
            continue
        for name in sorted(os.listdir(day_dir)):
            if not name.endswith(".wav"):
                continue
            path = os.path.join(day_dir, name)
            stats["station_total"] += 1
            sha = sha256_file(path)
            pcm = read_wav_int16(path)
            dur = len(pcm) / SAMPLE_RATE
            text = transcripts.get(name, "")
            label = text or ""
            cls = "negative"
            reason = ""
            used = True
            if sha in seen_sha:
                stats["station_dups"] += 1
                used, reason = False, f"дубль sha256 файла {os.path.basename(seen_sha[sha])}"
            else:
                seen_sha[sha] = path
            if used and dur < DROP_SHORT_SEC:
                stats["station_short"] += 1
                used, reason = False, f"короче {DROP_SHORT_SEC} с ({dur:.2f} с)"
            if used:
                frac = float(np.mean(np.abs(pcm.astype(np.int32)) >= CLIP_LEVEL)) if len(pcm) else 0.0
                if frac > CLIP_MAX_FRACTION:
                    stats["station_clipped"] += 1
                    used, reason = False, f"клиппинг {frac*100:.1f} % > {CLIP_MAX_FRACTION*100:.0f} %"
            if used and not text.strip():
                stats["station_no_transcript"] += 1
                reason = (reason + "; " if reason else "") + "транскрипта нет — речь без разметки"
            if used:
                low = text.lower()
                if GIN_RE.search(low):
                    cls = "positive"
                    stats["station_gin"] += 1
                    reason = (reason + "; " if reason else "") + "транскрипт похож на само слово — не негатив"
                elif CONFUSER_RE.search(low):
                    cls = "confuser"
                    stats["station_confuser"] += 1
                    reason = (reason + "; " if reason else "") + "hard-negative из потока (конфузер)"
                elif any(k in low for k in ("дин", "джин", "блин", "гим", "гир", "пин")):
                    stats["station_confuser_substring"] += 1
                    reason = (reason + "; " if reason else "") + "подстрока конфузера в обычном слове — оставлен обычным негативом"
            if used:
                stats["station_kept"] += 1
            station_items.append(Item(
                path=path, cls=cls, base=name[:-4], source="station", day=day,
                label=label, duration=dur, sha256=sha,
                used=used, reason=reason))
    items.extend(station_items)

    # split: сначала по base для raw/augmented, затем по дню для станции.
    rng = random.Random(seed)
    val_bases = set()
    for cls in ("positive", "negative", "confuser"):
        bases = sorted({it.base for it in items if it.source == "raw" and it.cls == cls})
        n_val = max(1, int(round(len(bases) * 0.2)))
        val_bases.update(rng.sample(bases, n_val))

    for it in items:
        if not it.used:
            it.split = "dropped"
        elif it.source == "station":
            it.split = "holdout" if it.day in holdout_days else "train"
        elif it.source == "raw" and it.cls == "negative" and it.duration > HELDOUT_BG_SEC:
            # Длинный фон — НЕ в обучение: он нужен как честный held-out стрим
            # для FP/час (на 20 мин одно ложное = 3/час, поэтому только так и
            # можно понять, что FP/час значит). Иначе модель его видела.
            it.split = "heldout_bg"
            it.reason = (it.reason + "; " if it.reason else "") + \
                f"held-out фон > {HELDOUT_BG_SEC / 60:.0f} мин — в обучение не идёт"
        else:
            it.split = "val" if it.base in val_bases else "train"

    # Станционные записи вне выдержанных дней делятся на train/val по файлам:
    # аугментаций у них нет (это живые записи, копий не существует), поэтому
    # утечки через base тут не бывает, а без такого деления живые попытки слова
    # вообще не попадают в val — и recall по ним нечем мерить.
    st_rng = random.Random(seed + 7)
    for cls in ("positive", "negative", "confuser"):
        files = sorted({it.path for it in items if it.source == "station"
                        and it.cls == cls and it.used and it.split == "train"})
        if len(files) < 5:
            continue
        n_val_st = max(1, int(round(len(files) * 0.2)))
        val_files = set(st_rng.sample(files, n_val_st))
        for it in items:
            if it.source == "station" and it.path in val_files:
                it.split = "val"

    stats["val_bases"] = sorted(val_bases)
    stats["train_bases"] = sorted({it.base for it in items
                                   if it.used and it.source in ("raw", "augmented")
                                   and it.split == "train"})
    return items, stats


def write_manifest(items, path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    cols = ["path", "class", "base", "source", "day", "label", "duration_sec",
            "sha256", "split", "used", "reason"]
    with open(path, "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(cols)
        for it in items:
            w.writerow([it.path, it.cls, it.base, it.source, it.day, it.label,
                        f"{it.duration:.3f}", it.sha256, it.split,
                        "1" if it.used else "0", it.reason])
    return cols


# ---------------------------------------------------------------------------
# Аугментации (только для raw и для станционных срезов — gain)
# ---------------------------------------------------------------------------

def _stft_mag_phase(x, n_fft=1024, hop=256):
    win = np.hanning(n_fft).astype(np.float32)
    n_frames = 1 + max(0, (len(x) - n_fft) // hop)
    idx = np.arange(n_fft)[None, :] + hop * np.arange(n_frames)[:, None]
    frames = x[idx] * win[None, :]
    spec = np.fft.rfft(frames, axis=1)
    return spec, win


def _istft(spec, win, hop=256):
    frames = np.fft.irfft(spec, n=len(win), axis=1) * win[None, :]
    n = hop * (spec.shape[0] - 1) + len(win)
    out = np.zeros(n, dtype=np.float32)
    wsum = np.zeros(n, dtype=np.float32)
    for i in range(spec.shape[0]):
        out[i * hop:i * hop + len(win)] += frames[i]
        wsum[i * hop:i * hop + len(win)] += win * win
    return out / np.maximum(wsum, 1e-3)


def time_stretch(x, rate):
    """Тянет/сжимает время, не меняя высоту тона (phase vocoder).

    rate > 1 — короче (быстрее), rate < 1 — длиннее. Реализация — учебная,
    не библиотечная: линейная интерполяция магнитуд между кадрами и
    накопление фазы по ожидаемому шагу. Для аугментации этого достаточно;
    на метрики тренер её не подаёт в единственном экземпляре, а смешивает
    с другими вариантами.
    """
    n_fft, hop = 1024, 256
    if len(x) < n_fft * 2:
        return x
    spec, win = _stft_mag_phase(x, n_fft, hop)
    mag = np.abs(spec)
    phase = np.angle(spec)
    n_in, n_bins = spec.shape
    n_out = max(1, int(round(n_in / rate)))
    phase_advance = np.linspace(0.0, np.pi * hop, n_bins, dtype=np.float32)
    phase_acc = phase[0].copy()
    out = np.zeros((n_out, n_bins), dtype=np.complex64)
    for i in range(n_out):
        pos = i * rate
        i0 = int(np.floor(pos))
        frac = pos - i0
        i0 = min(i0, n_in - 1)
        i1 = min(i0 + 1, n_in - 1)
        m = (1.0 - frac) * mag[i0] + frac * mag[i1]
        if i > 0:
            src0 = min(int(np.floor((i - 1) * rate)), n_in - 1)
            dphase = phase[i0] - phase[src0]
            dphase = dphase - 2 * np.pi * np.round(dphase / (2 * np.pi))
            phase_acc = phase_acc + dphase + phase_advance
        out[i] = m * np.exp(1j * phase_acc)
    y = _istft(out.astype(np.complex128), win, hop)
    return np.asarray(y, dtype=np.float32)


def resample_to(x, n):
    if n <= 1:
        return np.zeros(1, dtype=np.float32)
    return np.asarray(signal.resample(x, n), dtype=np.float32)


def pitch_shift(x, semitones):
    """Сдвиг высоты тона: разгон дорожки + растяжка обратно."""
    rate = 2.0 ** (-semitones / 12.0)
    y = resample_to(x, max(8, int(round(len(x) / rate))))
    return time_stretch(y, 1.0 / rate)


def rand_int(rng, lo, hi):
    """Целое в [lo, hi] для random.Random и numpy Generator единым вызовом."""
    if hi <= lo:
        return lo
    if hasattr(rng, "integers"):
        return int(rng.integers(lo, hi + 1))
    return int(rng.randint(lo, hi))


def place_in_window(x, rng, positive):
    """Кладёт фрагмент в окно 24000 сэмплов (позитив — целиком, не у края).

    Условие строго больше TOTAL_SAMPLES: клип РОВНО 1.5 с (24000 сэмплов — все
    новые записи с вебаппа) обязан идти в ветку дополнения. Иначе для позитива
    lo = hi = 2400 и срез x[2400:26400] даёт 21600 сэмплов вместо 24000.

    Для позитивов запас 0.15 с с каждой стороны сохраняется, пока он помещается:
    после аугментаций (pitch/speed/time-stretch) клип часто выходит чуть длиннее
    окна, и прежняя формула `hi = max(lo, len - TOTAL - 0.15*SR)` клампилась к
    `lo`, после чего срез был короче окна (21664 вместо 24000). Теперь при
    нехватке места запас отбрасывается, но окно всегда набирается целиком.
    """
    out = np.zeros(TOTAL_SAMPLES, dtype=np.float32)
    if len(x) > TOTAL_SAMPLES:
        if positive:
            slack = len(x) - TOTAL_SAMPLES
            margin = int(0.15 * SAMPLE_RATE)
            if slack >= margin:
                lo, hi = margin, slack - margin
            else:
                lo, hi = 0, slack
            off = rand_int(rng, lo, hi)
            out[:] = x[off:off + TOTAL_SAMPLES]
        else:
            off = rand_int(rng, 0, len(x) - TOTAL_SAMPLES)
            out[:] = x[off:off + TOTAL_SAMPLES]
    else:
        if positive:
            lo = max(0, TOTAL_SAMPLES - len(x) - int(0.30 * SAMPLE_RATE))
            hi = TOTAL_SAMPLES - len(x)
            off = rand_int(rng, lo, hi)
        else:
            off = rand_int(rng, 0, TOTAL_SAMPLES - len(x))
        out[off:off + len(x)] = x
    return out


class Augmenter:
    """Смесь аугментаций из спеки §6 п.2.

    pitch 0,8–1,25 (в полутонах ±4), speed 0,85–1,15, time-stretch 0,8–1,2,
    gain 0,5–1,4, подмешивание ТВ-шума/комнатного фона станции.
    """

    def __init__(self, noise_bed, tv_bed, seed):
        self.noise_bed = [n for n in noise_bed if len(n) >= TOTAL_SAMPLES]
        self.tv_bed = [n for n in tv_bed if len(n) >= TOTAL_SAMPLES]
        self.rng = np.random.default_rng(seed)

    def _bed(self, pool):
        if not pool:
            return None
        return pool[self.rng.integers(0, len(pool))]

    def mix_background(self, wav, tv_prob=0.35):
        rng = np.random.default_rng(self.rng.integers(0, 1 << 30))
        if len(self.tv_bed) and rng.random() < tv_prob:
            bed = self._bed(self.tv_bed)
            gain = rng.uniform(0.05, 0.30)
        elif len(self.noise_bed):
            bed = self._bed(self.noise_bed)
            gain = rng.uniform(0.15, 0.90)
        else:
            return wav
        start = rng.integers(0, max(1, len(bed) - TOTAL_SAMPLES + 1))
        chunk = bed[start:start + TOTAL_SAMPLES]
        if len(chunk) < TOTAL_SAMPLES:
            chunk = np.pad(chunk, (0, TOTAL_SAMPLES - len(chunk)))
        return np.clip(wav + chunk * gain, -1.0, 1.0).astype(np.float32)

    def variant(self, pcm, positive, mode):
        """mode: 'full' (все операции) или 'light' (громкость + фон, L2-позитивы)."""
        rng = np.random.default_rng(self.rng.integers(0, 1 << 30))
        x = np.asarray(pcm, dtype=np.float32)
        if mode == "full":
            if rng.random() < 0.5:
                x = pitch_shift(x, rng.uniform(-4.0, 4.0) / 3.0)
            speed = rng.uniform(0.85, 1.15)
            if rng.random() < 0.7:
                x = resample_to(x, max(240, int(round(len(x) / speed))))
            if rng.random() < 0.4:
                stretch = rng.uniform(0.8, 1.2)
                x = time_stretch(x, stretch)
        elif mode == "light":
            if rng.random() < 0.5:
                x = resample_to(x, max(240, int(round(len(x) / rng.uniform(0.95, 1.05)))))
        gain = rng.uniform(0.5, 1.4)
        x = x * gain
        wav = place_in_window(x, rng, positive)
        if mode == "full" or rng.random() < 0.7:
            wav = self.mix_background(wav)
        return np.clip(wav, -1.0, 1.0).astype(np.float32)


def collect_noise_beds(items, max_quiet=60, max_tv=60, seed=1):
    """Комнатный фон и ТВ-шум из негативов станции (для подмешивания)."""
    rng = random.Random(seed)
    quiet, tv = [], []
    for it in items:
        if it.source != "station" or it.split == "holdout" or it.cls != "negative":
            continue
        pcm = pcm_to_float(read_wav_int16(it.path))
        win = TOTAL_SAMPLES
        for start in range(0, max(1, len(pcm) - win + 1), win):
            chunk = pcm[start:start + win]
            peak = float(np.max(np.abs(chunk)))
            if peak <= 0.0:
                continue
            if 0.005 <= peak <= 0.05:
                quiet.append(chunk)
            elif 0.05 < peak <= 0.5:
                tv.append(chunk)
    rng.shuffle(quiet)
    rng.shuffle(tv)
    return quiet[:max_quiet], tv[:max_tv]


# ---------------------------------------------------------------------------
# Архитектуры: одно описание — torch-модуль и генератор C-кода
# ---------------------------------------------------------------------------

def adaptive_pool_np(t, out_len):
    """Среднее по сегментам как F.adaptive_avg_pool1d: [floor(i*L/out), ceil((i+1)*L/out))."""
    n = t.shape[-1]
    res = np.zeros(t.shape[:-1] + (out_len,), dtype=np.float32)
    for i in range(out_len):
        a = (i * n) // out_len
        b = ((i + 1) * n + out_len - 1) // out_len
        res[..., i] = t[..., a:b].mean(axis=-1)
    return res


ARCH_L1 = {
    "name": "l1",
    "frames": L1_FRAMES,
    "mels": L1_MELS,
    "blocks": [
        {"kind": "conv", "oc": 8, "k": 3, "s": 2, "p": 1},
        {"kind": "dwpw", "dw": 8, "k": 3, "s": 2, "p": 1, "pw": 16},
        {"kind": "dwpw", "dw": 16, "k": 3, "s": 2, "p": 1, "pw": 32},
    ],
    "pool_out": 4,
    "fc1": 24,
}

# Варианты ёмкости L1 (T112-П6а). Меняется ТОЛЬКО архитектура: пороги,
# pos_weight, th_hard и разметка те же. Смысл — проверить, лечится ли
# пропуск шумов ёмкостью, а не порогом: на шумовых файлах L1 уверенно
# выдаёт 1.00, и подъём порога до 90 % снижает FP/час всего в 2.4 раза.
ARCH_L1_VARIANTS = {
    "base": ARCH_L1,
    # Шире по каналам, та же глубина: 8/16/32 -> 16/32/64.
    "wide": {
        "name": "l1",
        "frames": L1_FRAMES,
        "mels": L1_MELS,
        "blocks": [
            {"kind": "conv", "oc": 16, "k": 3, "s": 2, "p": 1},
            {"kind": "dwpw", "dw": 16, "k": 3, "s": 2, "p": 1, "pw": 32},
            {"kind": "dwpw", "dw": 32, "k": 3, "s": 2, "p": 1, "pw": 64},
        ],
        "pool_out": 4,
        "fc1": 24,
    },
    # Глубже по блокам, каналы как у base: добавлен четвёртый dwpw (32->48).
    "deep": {
        "name": "l1",
        "frames": L1_FRAMES,
        "mels": L1_MELS,
        "blocks": [
            {"kind": "conv", "oc": 8, "k": 3, "s": 2, "p": 1},
            {"kind": "dwpw", "dw": 8, "k": 3, "s": 2, "p": 1, "pw": 16},
            {"kind": "dwpw", "dw": 16, "k": 3, "s": 2, "p": 1, "pw": 32},
            {"kind": "dwpw", "dw": 32, "k": 3, "s": 2, "p": 1, "pw": 48},
        ],
        "pool_out": 4,
        "fc1": 24,
    },
    # И шире, и глубже: wide + четвёртый dwpw (64->64).
    "wide-deep": {
        "name": "l1",
        "frames": L1_FRAMES,
        "mels": L1_MELS,
        "blocks": [
            {"kind": "conv", "oc": 16, "k": 3, "s": 2, "p": 1},
            {"kind": "dwpw", "dw": 16, "k": 3, "s": 2, "p": 1, "pw": 32},
            {"kind": "dwpw", "dw": 32, "k": 3, "s": 2, "p": 1, "pw": 64},
            {"kind": "dwpw", "dw": 64, "k": 3, "s": 2, "p": 1, "pw": 64},
        ],
        "pool_out": 4,
        "fc1": 24,
    },
    # Самый широкий из проверяемых: каналы 16/32/64/96.
    "wide2": {
        "name": "l1",
        "frames": L1_FRAMES,
        "mels": L1_MELS,
        "blocks": [
            {"kind": "conv", "oc": 16, "k": 3, "s": 2, "p": 1},
            {"kind": "dwpw", "dw": 16, "k": 3, "s": 2, "p": 1, "pw": 32},
            {"kind": "dwpw", "dw": 32, "k": 3, "s": 2, "p": 1, "pw": 64},
            {"kind": "dwpw", "dw": 64, "k": 3, "s": 2, "p": 1, "pw": 96},
        ],
        "pool_out": 4,
        "fc1": 24,
    },
}

# Шумовые файлы held-out фона: на них L1 уверенно выдаёт ~1.00, и именно они
# дают основную долю ложных подтверждений. Отдельный замер нужен, чтобы
# оценивать ёмкость по причине, а не по общему FP/час.
NOISE_PROBE_FILES = ("Sound_22230.wav", "Sound_00290.wav", "Sound_23281.wav")
# Порог L2 для замера шумового FP/час — фиксированный, чтобы варианты L1
# сравнивались между собой, а не каждый на своей выбранной точке.
NOISE_PROBE_TH_L2 = 0.80
# Бюджеты уровня 1. Число параметров — предел спеки §6 (микро-CNN <= 20 тыс.),
# он не ослабляется: все варианты --arch-l1 в него укладываются (base 4217,
# wide 9665, deep 7721, wide-deep 14529, wide2 19745). Арена — ограничение
# железа: обе арены <= 250 КБ PSRAM, из них L2 занимает 138.75 КБ, значит на
# L1 остаётся ~94 КБ.
L1_PARAMS_LIMIT = 20000
L1_ARENA_KB_LIMIT = 94.0

ARCH_L2 = {
    "name": "l2",
    "frames": NUM_FRAMES,
    "mels": N_MELS,
    "blocks": [
        {"kind": "conv", "oc": 16, "k": 5, "s": 2, "p": 2},
        {"kind": "dwpw", "dw": 16, "k": 3, "s": 2, "p": 1, "pw": 32},
        {"kind": "dwpw", "dw": 32, "k": 3, "s": 2, "p": 1, "pw": 64},
    ],
    "pool_out": 4,
    "fc1": 32,
}


def conv_out(size, k, s, p):
    return (size + 2 * p - k) // s + 1


def arch_shapes(arch):
    """Проверка формы по шагам: (h, w, c) после каждого блока."""
    h, w, c = arch["frames"], arch["mels"], 1
    shapes = [{"h": h, "w": w, "c": c}]
    for b in arch["blocks"]:
        if b["kind"] == "conv":
            h = conv_out(h, b["k"], b["s"], b["p"])
            w = conv_out(w, b["k"], b["s"], b["p"])
            c = b["oc"]
        else:
            h = conv_out(h, b["k"], b["s"], b["p"])
            w = conv_out(w, b["k"], b["s"], b["p"])
            c = b["pw"]
        shapes.append({"h": h, "w": w, "c": c})
    return shapes


class WakeNet(nn.Module):
    """Одна архитектура на оба уровня (отличаются только spec-ом)."""

    def __init__(self, arch):
        super().__init__()
        self.arch = arch

        # T130: Проверка SIMD-выравнивания архитектуры L2 (каналы кратны 16 под Xtensa PIE 128-bit)
        if arch.get("name") == "l2":
            for idx, b in enumerate(arch["blocks"]):
                if b["kind"] == "conv":
                    assert b["oc"] % 16 == 0, f"L2 SIMD assert: block {idx} conv oc={b['oc']} не кратно 16"
                else:
                    assert b["dw"] % 16 == 0, f"L2 SIMD assert: block {idx} dwpw dw={b['dw']} не кратно 16"
                    assert b["pw"] % 16 == 0, f"L2 SIMD assert: block {idx} dwpw pw={b['pw']} не кратно 16"
            assert arch["fc1"] % 16 == 0, f"L2 SIMD assert: fc1={arch['fc1']} не кратно 16"

        self.blocks = nn.ModuleList()
        c_in = 1
        for b in arch["blocks"]:
            if b["kind"] == "conv":
                self.blocks.append(nn.ModuleDict({
                    "conv": nn.Conv2d(c_in, b["oc"], b["k"], b["s"], b["p"]),
                    "bn": nn.BatchNorm2d(b["oc"]),
                }))
                c_in = b["oc"]
            else:
                self.blocks.append(nn.ModuleDict({
                    "dw": nn.Conv2d(c_in, b["dw"], b["k"], b["s"], b["p"], groups=b["dw"], bias=False),
                    "pw": nn.Conv2d(b["dw"], b["pw"], 1),
                    "bn": nn.BatchNorm2d(b["pw"]),
                }))
                c_in = b["pw"]
        shapes = arch_shapes(arch)
        self.feat_c = shapes[-1]["c"]
        self.t_steps = shapes[-1]["h"]
        self.fc1 = nn.Linear(self.feat_c * arch["pool_out"], arch["fc1"])
        self.fc2 = nn.Linear(arch["fc1"], 1)

    def forward(self, x):
        x = x.unsqueeze(1)
        for b, mod in zip(self.arch["blocks"], self.blocks):
            if b["kind"] == "conv":
                x = F.relu(mod["bn"](mod["conv"](x)))
            else:
                x = mod["dw"](x)
                x = F.relu(mod["bn"](mod["pw"](x)))
        t = x.mean(dim=3)                    # среднее по mel-бинам -> (B,C,T)
        t = F.adaptive_avg_pool1d(t, self.arch["pool_out"])
        return self.fc2(F.relu(self.fc1(t.flatten(1))))

    def n_params(self):
        return sum(p.numel() for p in self.parameters())


# ---------------------------------------------------------------------------
# Наборы данных
# ---------------------------------------------------------------------------

@dataclass
class WindowSet:
    X_l1: np.ndarray = None
    X_l2: np.ndarray = None
    y: np.ndarray = None          # метка L2: positive=1, confuser/negative=0
    y_l1: np.ndarray = None       # метка L1: positive+confuser=1, negative=0
    w_l1: np.ndarray = None       # вес выборки L1 (T130)
    w_l2: np.ndarray = None       # вес выборки L2 (T130)
    peaks: np.ndarray = None      # максимум |x| окна (энергогейт прошивки)
    groups: list = field(default_factory=list)
    meta: list = field(default_factory=list)

    def __len__(self):
        return len(self.y)

    def gate_mask(self):
        """Окна, которые прошивка вообще инференсит (window_max >= 500)."""
        if self.peaks is None:
            return np.ones(len(self), dtype=bool)
        return np.asarray(self.peaks) >= ENERGY_GATE_PEAK / 32768.0


def station_word_windows(pcm, offsets=(-0.45, -0.25, -0.05, 0.15, 0.35), win_sec=0.12):
    """Начала окон вокруг энергетического пика записи станции.

    Станционный позитив — это запись вокруг настоящей попытки слова, а не
    слово целиком: пик сглаженной энергии (окно 120 мс) попадает на гласную
    «и»/«г», поэтому окна берутся со сдвигами вперёд и назад от него. Так
    recall меряется на окнах, где слово действительно есть, а не на хвосте
    тишины после него (иначе recall получался 9 % при живом детекторе).
    """
    if len(pcm) < TOTAL_SAMPLES:
        return []
    win = max(1, int(win_sec * SAMPLE_RATE))
    env = np.convolve(np.abs(pcm), np.ones(win, dtype=np.float32) / win, mode="same")
    peak = int(np.argmax(env))
    starts = []
    for off in offsets:
        st = int(round(peak + off * SAMPLE_RATE - TOTAL_SAMPLES / 2.0))
        st = max(0, min(st, len(pcm) - TOTAL_SAMPLES))
        if st not in starts:
            starts.append(st)
    return sorted(starts)


def iter_items(items, split, classes, rng, variants_per_raw, augmenter,
               station_stride, station_cap, mode="full",
               long_raw_cap=LONG_RAW_CAP, heldout_bg=None):
    """Генератор окон (24000 сэмплов) из манифеста.

    raw/augmented — по одному окну на файл (raw дополнительно variants_per_raw
    аугментированных копий, т.к. повторная аугментация augmented/ запрещена);
    станционные — скользящие окна с шагом station_stride сэмплов.

    Исключение — ДЛИННЫЙ raw-файл (`duration > LONG_RAW_SEC`, это 20-минутный
    фон): он идёт скользящими окнами с энергогейтом и капом `long_raw_cap`,
    как станционный негатив. Иначе 1199.9 с давали 4 окна из 5992 возможных.

    `heldout_bg` — набор путей held-out фона: эти файлы в обучение не попадают
    ни одним окном (они меряются отдельным стримом для FP/час).
    """
    heldout_bg = heldout_bg or set()
    chosen = [it for it in items if it.used and it.split == split and it.cls in classes
              and it.path not in heldout_bg]
    rng.shuffle(chosen)
    stride_long = max(1, int(SAMPLE_RATE * LONG_RAW_STRIDE_SEC))
    for it in chosen:
        pcm = pcm_to_float(read_wav_int16(it.path))
        if it.source == "station" and it.cls == "positive":
            # Настоящая попытка слова — не весь файл: станция пишет 2–26 с вокруг
            # нажатия/слова. Разметки по сэмплам нет, поэтому берём окна вокруг
            # энергетического пика (там слово) и НЕ выдаём остальные окна файла
            # ни в позитивы, ни в негативы — разметить их честно нельзя.
            for start in station_word_windows(pcm):
                chunk = pcm[start:start + TOTAL_SAMPLES]
                if len(chunk) < TOTAL_SAMPLES:
                    continue
                if float(np.max(np.abs(chunk))) < ENERGY_GATE_PEAK / 32768.0:
                    continue
                yield np.asarray(chunk, dtype=np.float32), it, start
        elif it.source == "station":
            n = 0
            for start in range(0, max(1, len(pcm) - TOTAL_SAMPLES + 1), station_stride):
                chunk = pcm[start:start + TOTAL_SAMPLES]
                if len(chunk) < TOTAL_SAMPLES:
                    continue
                if float(np.max(np.abs(chunk))) < ENERGY_GATE_PEAK / 32768.0:
                    continue
                yield np.asarray(chunk, dtype=np.float32), it, start
                n += 1
                if station_cap and n >= station_cap:
                    break
        elif it.source == "raw" and it.duration > LONG_RAW_SEC:
            # Длинный raw: скользящие окна вместо нарезки «по одному окну на
            # файл». Энергогейт тот же, что у прошивки: тихие окна она не
            # инференсит, значит и учить на них нечему. Кап — чтобы один
            # 20-минутный фон не задавил всю выборку (позитивов в разы меньше).
            n = 0
            for start in range(0, max(1, len(pcm) - TOTAL_SAMPLES + 1), stride_long):
                chunk = pcm[start:start + TOTAL_SAMPLES]
                if len(chunk) < TOTAL_SAMPLES:
                    continue
                if float(np.max(np.abs(chunk))) < ENERGY_GATE_PEAK / 32768.0:
                    continue
                yield np.asarray(chunk, dtype=np.float32), it, start
                n += 1
                if long_raw_cap and n >= long_raw_cap:
                    break
        elif it.source == "raw":
            reps = variants_per_raw if it.cls == "positive" else max(1, variants_per_raw // 3)
            yield np.asarray(place_in_window(pcm, rng, it.is_positive)), it, 0
            for _ in range(max(0, reps - 1)):
                yield augmenter.variant(pcm, it.is_positive, mode), it, 0
        else:
            yield np.asarray(place_in_window(pcm, rng, it.is_positive)), it, 0


def build_windows(iterator, want_l1, want_l2, batch=128):
    """Считает признаки пачками; хранит только матрицы, не волны.

    Метки ДВЕ, по одной на уровень (§2 постановки): `y` — для L2 (слово против
    конфузера/негатива), `y_l1` — для L1 (слово И конфузер против негатива).
    Раньше обе модели учились на одном `y`, и L1 выучивался отсекать «гим»,
    хотя его задача — не пропустить похожее.
    """
    X1, X2, y, y_l1, w_l1, w_l2, peaks, groups, meta = [], [], [], [], [], [], [], [], []
    buf, buf_meta = [], []

    def flush():
        if not buf:
            return
        arr = np.stack(buf, axis=0)
        if want_l2:
            X2.append(compute_logmel_batch(arr))
        if want_l1:
            if want_l2:
                X1.append(l1_batch_from_l2(X2[-1]))
            else:
                X1.append(l1_batch_from_l2(compute_logmel_batch(arr)))
        buf.clear()

    for wav, it, off in iterator:
        buf.append(wav)
        buf_meta.append((it, off))
        if len(buf) >= batch:
            for it2, off2 in buf_meta:
                groups.append((it2.cls, it2.source, it2.base, it2.day, it2.split))
                meta.append((it2.path, off2))
                y.append(it2.want_l2)
                y_l1.append(it2.want_l1)
                w_l1.append(it2.weight_l1)
                w_l2.append(it2.weight_l2)
            peaks.extend(float(np.max(np.abs(w))) for w in buf)
            flush()
            buf_meta.clear()
    for it2, off2 in buf_meta:
        groups.append((it2.cls, it2.source, it2.base, it2.day, it2.split))
        meta.append((it2.path, off2))
        y.append(it2.want_l2)
        y_l1.append(it2.want_l1)
        w_l1.append(it2.weight_l1)
        w_l2.append(it2.weight_l2)
    peaks.extend(float(np.max(np.abs(w))) for w in buf)
    flush()

    ws = WindowSet(y=np.array(y, dtype=np.float32),
                   y_l1=np.array(y_l1, dtype=np.float32),
                   w_l1=np.array(w_l1, dtype=np.float32),
                   w_l2=np.array(w_l2, dtype=np.float32),
                   peaks=np.array(peaks, dtype=np.float32),
                   groups=groups, meta=meta)
    ws.X_l1 = np.concatenate(X1, axis=0) if X1 else None
    ws.X_l2 = np.concatenate(X2, axis=0) if X2 else None
    return ws


def mine_hard_negatives(model_l1, ws, th_hard=TH_HARD_DEFAULT, neg_cap=None, rng=None, isolate_l2=True):
    """Отбирает окна для обучения L2: все позитивы + те негативы, что прошли L1.

    Спека §6 п.4: негативы L2 — hard-negatives и смесь. Смысл двух уровней в
    том, что второй судья смотрит только на кандидатов первого; если учить его
    на случайных негативах, он тратит ёмкость на то, что L1 и так отсекает, и
    на настоящих кандидатах (тишина с шумом, «дин», «блин») остаётся слепым.
    Поэтому берём: все позитивы, все негативы со скором L1 >= th_hard (это и
    есть поток кандидатов) плюс случайную часть остальных — чтобы L2 не забыл,
    как выглядит «лёгкий» негатив, и не срабатывал на нём после смены порога.

    T128: при isolate_l2=True L2 обучается строго на задаче различения
    positive vs confuser и только тех негативов, которые реально прошли порог L1
    (p1 >= th_hard). Фоновая музыка и нерелевантный шум для L2 — лишние данные,
    размывающие границу между фонемами «гин» и похожими словами.

    `th_hard` по умолчанию равен РАБОЧЕМУ порогу L1 (0.35, полоса спеки §6):
    судья обязан учиться ровно на том потоке кандидатов, который его ждёт на
    прошивке, а не на более широком (0.15), которого в бою не будет.

    Метки L2 — `ws.y` (positive=1, confuser/negative=0): для судьи конфузер и
    есть негатив, который надо отклонить. Метка L1 (`ws.y_l1`) тут не годится.
    """
    p1 = predict(model_l1, ws.X_l1)
    y = ws.y
    pos = np.where(y == 1.0)[0]
    neg = np.where(y == 0.0)[0]

    if isolate_l2:
        confusers = np.array([i for i in neg if ws.groups[i][0] == "confuser"], dtype=np.int64)
        bg_hard = np.array([i for i in neg if ws.groups[i][0] != "confuser" and p1[i] >= th_hard], dtype=np.int64)
        if getattr(ws, "w_l2", None) is not None:
            ws.w_l2 = ws.w_l2.copy()
            if len(bg_hard):
                ws.w_l2[bg_hard] = 1.0
        if neg_cap:
            cap_conf = int(neg_cap * 0.7)
            cap_hard = max(1, neg_cap - cap_conf)
            if len(confusers) > cap_conf:
                confusers = rng.choice(confusers, size=cap_conf, replace=False) if rng is not None else confusers[:cap_conf]
            if len(bg_hard) > cap_hard:
                bg_hard = rng.choice(bg_hard, size=cap_hard, replace=False) if rng is not None else bg_hard[:cap_hard]
        keep = np.concatenate([pos, confusers, bg_hard]).astype(np.int64)
        keep.sort()
        return keep, {"hard": int(len(bg_hard)), "confusers": int(len(confusers)), "easy": 0,
                      "pos": int(len(pos)),
                      "hard_share": float(np.mean(p1[neg] >= th_hard)) if len(neg) else 0.0,
                      "th_hard": float(th_hard), "isolate_l2": True}

    hard = neg[p1[neg] >= th_hard]
    easy = neg[p1[neg] < th_hard]
    if getattr(ws, "w_l2", None) is not None:
        ws.w_l2 = ws.w_l2.copy()
        if len(hard):
            ws.w_l2[hard] = 1.0
    if neg_cap and len(hard) > neg_cap:
        hard = rng.choice(hard, size=neg_cap, replace=False) if rng is not None else hard[:neg_cap]
    easy_keep = np.zeros(0, dtype=np.int64)
    if len(easy):
        # Лёгких негативов берём столько, сколько осталось от общего лимита
        # негативов. Пропорции 1:1 и 1:3 проверены (quick5, quick6/full4):
        # при урезании easy судья недоучивается именно на «лёгком» негативе и
        # его FPR на val растёт с 2.5 % до 13–45 %, а общий recall падает.
        # Поэтому hard добавлены ПОВЕРХ прежнего набора, а не вместо него.
        n_easy = min(len(easy), max(1, (neg_cap or len(easy)) - len(hard)))
        easy_keep = (rng.choice(easy, size=n_easy, replace=False)
                     if rng is not None else easy[:n_easy])
    keep = np.concatenate([pos, hard, easy_keep]).astype(np.int64)
    keep.sort()
    return keep, {"hard": int(len(hard)), "easy": int(len(easy_keep)),
                  "pos": int(len(pos)),
                  "hard_share": float(np.mean(p1[neg] >= th_hard)) if len(neg) else 0.0,
                  "th_hard": float(th_hard), "isolate_l2": False}


def error_repeat_idx(ws, p, labels, th, repeat, only_gate=True, include_pos=True):
    """Индексы окон, на которых модель ОШИБАЕТСЯ, повторённые `repeat` раз.

    Ошибка здесь — негатив (`labels == 0`), на котором модель дала скор выше
    порога: L1 принял тишину/речь за «похоже на слово», L2 пропустил кандидата.
    Такие окна повторяются в обучении, чтобы модель тратила на них больше
    ёмкости, а не тонула в 15 тыс. лёгких негативов.

    Почему не `WeightedRandomSampler`: он тянет индексы случайно на каждой эпохе
    и ломает воспроизводимость (см. `configure_determinism`). `np.repeat` даёт
    фиксированный набор индексов — два прогона с одним seed совпадают бит-в-бит.

    Только окна, проходящие энергогейт прошивки: тихие окна она не инференсит
    вообще (`app_wake.cpp:602`), учить на них — значит учить модель на входах,
    которых на плате не бывает.
    """
    labels = np.asarray(labels, dtype=np.float32)
    gate = ws.gate_mask() if only_gate else np.ones(len(ws), dtype=bool)
    wrong_neg = (labels == 0.0) & (p >= th) & gate
    wrong_pos = ((labels == 1.0) & (p < 0.50)) if include_pos else np.zeros(len(ws), dtype=bool)
    cand = np.where(wrong_neg | wrong_pos)[0].astype(np.int64)
    if repeat <= 1 or len(cand) == 0:
        info = {"pass": int(len(cand)), "repeated": 0, "copies": 0,
                "gate_neg": int(np.sum((labels == 0.0) & gate)),
                "th": float(th)}
        return np.zeros(0, dtype=np.int64), info
    extra = np.repeat(cand, repeat - 1)
    extra.sort()
    info = {"pass": int(len(cand)), "repeated": int(len(cand)),
            "copies": int(len(extra)),
            "gate_neg": int(np.sum((labels == 0.0) & gate)),
            "th": float(th)}
    return extra, info


def train_with_error_repeat(arch, ws, th_err, repeat, epochs, seed, verbose=True, **kw):
    """Двухшаговое обучение: пробный прогон → повтор окон-ошибок → финальный.

    Шаг 1: обычное обучение, чтобы увидеть, на чём модель ошибается (на реальных
    входах своей же выборки, а не на val — повторять val-окна нельзя, это
    утечка). Шаг 2: те же гиперпараметры, но окна-ошибки взяты `repeat` раз.

    Детерминизм сохраняется: и пробный, и финальный прогоны идут от одного
    seed, набор повторов — `np.repeat` от фиксированных индексов.
    """
    probe, _ = train_model(arch, ws, epochs, seed, verbose=False, **kw)
    labels = ws.y_l1 if arch["name"] == "l1" else ws.y
    p = predict(probe, ws.X_l1 if arch["name"] == "l1" else ws.X_l2)
    include_pos = (arch['name'] != 'l1')
    extra, info = error_repeat_idx(ws, p, labels, th_err, repeat, include_pos=include_pos)
    if len(extra) == 0:
        info["train_rows_before"] = len(ws)
        info["train_rows_after"] = len(ws)
        return probe, info
    idx = np.concatenate([np.arange(len(ws), dtype=np.int64), extra])
    idx.sort()
    ws_rep = subsample(ws, idx)
    info["train_rows_before"] = len(ws)
    info["train_rows_after"] = len(ws_rep)
    info["err_share_before"] = float(info["pass"] / max(1, len(ws)))
    wrong_after = (labels[extra] == 0.0) if len(extra) else np.zeros(0)
    info["err_share_after"] = float((info["pass"] + len(extra)) / max(1, len(ws_rep)))
    model, hist = train_model(arch, ws_rep, epochs, seed, verbose=verbose, **kw)
    return model, info


def cap_negatives(X, y, groups, cap, rng):
    """Оставляет все позитивы (и конфузеры) и случайную часть негативов (баланс классов)."""
    is_pos_or_conf = np.array([g[0] in ("positive", "confuser") for g in groups])
    pos = np.where(is_pos_or_conf)[0]
    neg = np.where(~is_pos_or_conf)[0]
    if cap and len(neg) > cap:
        neg = rng.choice(neg, size=cap, replace=False)
    keep = np.concatenate([pos, neg])
    keep.sort()
    return keep


def subsample(ws, idx):
    out = WindowSet(y=ws.y[idx],
                    y_l1=ws.y_l1[idx] if ws.y_l1 is not None else None,
                    w_l1=ws.w_l1[idx] if getattr(ws, "w_l1", None) is not None else None,
                    w_l2=ws.w_l2[idx] if getattr(ws, "w_l2", None) is not None else None,
                    peaks=ws.peaks[idx] if ws.peaks is not None else None,
                    groups=[ws.groups[i] for i in idx],
                    meta=[ws.meta[i] for i in idx])
    out.X_l1 = ws.X_l1[idx] if ws.X_l1 is not None else None
    out.X_l2 = ws.X_l2[idx] if ws.X_l2 is not None else None
    return out


# ---------------------------------------------------------------------------
# Обучение
# ---------------------------------------------------------------------------

def configure_determinism(seed):
    """Фиксирует всё, что влияет на повторяемость обучения на CPU.

    Одного `torch.manual_seed` мало: порядок суммирования в BLAS/OpenMP и
    недетерминированные ядра дают другой градиент, и при том же seed выходят
    разные веса. Тогда закоммиченные заголовки невоспроизводимы — это и нашёл
    ревьюер (его прогон дал пороги 0.50/0.30 вместо 0.20/0.30).
    """
    os.environ.setdefault("OMP_NUM_THREADS", "1")
    os.environ.setdefault("MKL_NUM_THREADS", "1")
    torch.set_num_threads(1)
    torch.manual_seed(seed)
    torch.use_deterministic_algorithms(True, warn_only=True)
    try:
        torch.backends.mkldnn.enabled = False
    except Exception:
        pass
    if torch.cuda.is_available():
        torch.cuda.manual_seed_all(seed)
        torch.backends.cudnn.deterministic = True
        torch.backends.cudnn.benchmark = False


def train_model(arch, ws, epochs, seed, lr=1e-3, batch=64, pos_weight=2.0, verbose=True):
    """Обучает одну модель. Метка берётся по уровню: L1 — `ws.y_l1`, L2 — `ws.y`.

    Разные метки и веса выборки (T130) — суть двух уровней (§2 постановки):
    L1 учится «похоже на фонему» (конфузеры обучаются с target в [0.0, 0.15] и
    sample_weight=0.4, фон 0.2), L2 — «это именно слово» (hard negatives 1.0, фон 0.05).
    """
    configure_determinism(seed)
    model = WakeNet(arch)
    X = torch.from_numpy(ws.X_l1 if arch["name"] == "l1" else ws.X_l2)
    if arch["name"] == "l1":
        labels = ws.y_l1 if ws.y_l1 is not None else ws.y
        weights = ws.w_l1 if getattr(ws, "w_l1", None) is not None else np.ones(len(labels), dtype=np.float32)
    else:
        labels = ws.y
        weights = ws.w_l2 if getattr(ws, "w_l2", None) is not None else np.ones(len(labels), dtype=np.float32)
    y = torch.from_numpy(np.asarray(labels, dtype=np.float32)).unsqueeze(1)
    w = torch.from_numpy(np.asarray(weights, dtype=np.float32)).unsqueeze(1)
    n = len(y)
    perm = torch.randperm(n, generator=torch.Generator().manual_seed(seed))
    X, y, w = X[perm], y[perm], w[perm]
    n_val = max(1, int(n * 0.15))
    X_tr, y_tr, w_tr = X[n_val:], y[n_val:], w[n_val:]
    X_va, y_va, w_va = X[:n_val], y[:n_val], w[:n_val]

    opt = optim.AdamW(model.parameters(), lr=lr, weight_decay=1e-4)
    sched = optim.lr_scheduler.CosineAnnealingLR(opt, T_max=max(1, epochs))
    crit = nn.BCEWithLogitsLoss(pos_weight=torch.tensor([pos_weight]), reduction="none")
    loader = torch.utils.data.DataLoader(
        torch.utils.data.TensorDataset(X_tr, y_tr, w_tr), batch_size=batch, shuffle=True)
    hist = []
    best = (1e9, None)
    for ep in range(1, epochs + 1):
        model.train()
        total = 0.0
        for bx, by, bw in loader:
            opt.zero_grad()
            loss = (crit(model(bx), by) * bw).mean()
            loss.backward()
            opt.step()
            total += loss.item() * len(bx)
        sched.step()
        model.eval()
        with torch.no_grad():
            va_logits = model(X_va)
            va_loss = (crit(va_logits, y_va) * w_va).mean().item()
            probs = torch.sigmoid(va_logits).squeeze(1).numpy()
        yv = y_va.squeeze(1).numpy()
        rec = float(np.mean(probs[yv >= 0.99] >= 0.5)) if np.any(yv >= 0.99) else 0.0
        fpr = float(np.mean(probs[yv == 0.0] >= 0.5)) if np.any(yv == 0.0) else 0.0
        hist.append({"epoch": ep, "train_loss": total / max(1, len(X_tr)),
                     "val_loss": va_loss, "val_recall": rec, "val_fpr": fpr})
        if va_loss < best[0]:
            best = (va_loss, {k: v.clone() for k, v in model.state_dict().items()})
        if verbose and (ep % 5 == 0 or ep == epochs):
            print(f"    {arch['name']} epoch {ep:2d}/{epochs} "
                  f"loss {total / max(1, len(X_tr)):.4f} val {va_loss:.4f} "
                  f"recall {rec * 100:.2f}% fpr {fpr * 100:.2f}%")
    if best[1] is not None:
        model.load_state_dict(best[1])
    model.eval()
    return model, hist


def predict(model, X, batch=256):
    model.eval()
    out = []
    with torch.no_grad():
        for i in range(0, len(X), batch):
            logits = model(torch.from_numpy(X[i:i + batch]))
            out.append(torch.sigmoid(logits).squeeze(1).numpy())
    return np.concatenate(out) if out else np.zeros(0, dtype=np.float32)

# ---------------------------------------------------------------------------
# Квантование INT8 и генерация C-заголовков
# ---------------------------------------------------------------------------

def quantize_int8(t):
    a = t.detach().cpu().numpy().astype(np.float32)
    max_val = float(np.max(np.abs(a))) + 1e-12
    scale = max_val / 127.0
    q = np.clip(np.round(a / scale), -127, 127).astype(np.int8)
    return q, scale


def fuse_bn_conv(conv, bn):
    w = conv.weight.detach().cpu().double()
    b = conv.bias.detach().cpu().double() if conv.bias is not None else torch.zeros(conv.out_channels).double()
    gamma = bn.weight.detach().cpu().double()
    beta = bn.bias.detach().cpu().double()
    mean = bn.running_mean.detach().cpu().double()
    var = bn.running_var.detach().cpu().double()
    scale = gamma / torch.sqrt(var + 1e-5)
    view = [-1] + [1] * (w.dim() - 1)
    return (w * scale.view(view)), ((b - mean) * scale + beta)


@dataclass
class LayerQ:
    kind: str                    # conv / dwpw / linear
    w: np.ndarray = None         # int8
    w_scale: float = 0.0
    b: np.ndarray = None         # float32 (fused bias)
    w_dw: np.ndarray = None      # int8 (depthwise)
    w_dw_scale: float = 0.0
    w_pw: np.ndarray = None      # int8 (pointwise)
    w_pw_scale: float = 0.0


def export_layers(arch, model):
    layers = []
    for b, mod in zip(arch["blocks"], model.blocks):
        if b["kind"] == "conv":
            w, bias = fuse_bn_conv(mod["conv"], mod["bn"])
            q, s = quantize_int8(w.float())
            layers.append(LayerQ(kind="conv", w=q, w_scale=s,
                                 b=bias.numpy().astype(np.float32)))
        else:
            dw = mod["dw"].weight.detach().cpu()
            q_dw, s_dw = quantize_int8(dw.float())
            pw, bias = fuse_bn_conv(mod["pw"], mod["bn"])
            q_pw, s_pw = quantize_int8(pw.float())
            layers.append(LayerQ(kind="dwpw", w_dw=q_dw, w_dw_scale=s_dw,
                                 w_pw=q_pw, w_pw_scale=s_pw,
                                 b=bias.numpy().astype(np.float32)))
    q_fc1, s_fc1 = quantize_int8(model.fc1.weight)
    layers.append(LayerQ(kind="linear", w=q_fc1, w_scale=s_fc1,
                         b=model.fc1.bias.detach().cpu().numpy().astype(np.float32)))
    q_fc2, s_fc2 = quantize_int8(model.fc2.weight)
    layers.append(LayerQ(kind="linear", w=q_fc2, w_scale=s_fc2,
                         b=model.fc2.bias.detach().cpu().numpy().astype(np.float32)))
    return layers


def model_len_bytes(layers):
    total = 0
    for l in layers:
        if l.kind == "conv":
            total += l.w.size
        elif l.kind == "dwpw":
            total += l.w_dw.size + l.w_pw.size
        else:
            total += l.w.size
    return total


def arena_layout(arch, layers):
    """Две чередующиеся буфера активаций + место под pooling."""
    shapes = arch_shapes(arch)
    sizes = [shapes[i + 1]["h"] * shapes[i + 1]["w"] * shapes[i + 1]["c"]
             for i in range(len(arch["blocks"]))]
    buf_a = max([s for i, s in enumerate(sizes) if i % 2 == 0] or [1])
    buf_b = max([s for i, s in enumerate(sizes) if i % 2 == 1] or [1])
    last = len(sizes) - 1
    t_steps = shapes[-1]["h"]
    c = shapes[-1]["c"]
    pool_need = t_steps * c + arch["pool_out"] * c
    if last % 2 == 0:
        buf_b = max(buf_b, pool_need)
    else:
        buf_a = max(buf_a, pool_need)
    return {"buf_a": buf_a, "buf_b": buf_b, "total": buf_a + buf_b,
            "sizes": sizes, "shapes": shapes}


def _c_array(name, arr, ctype, per_line=16):
    flat = np.asarray(arr).flatten()
    out = [f"static const {ctype} {name}[{len(flat)}] = {{\n    "]
    for i, v in enumerate(flat):
        if ctype == "int8_t":
            out.append(f"{int(v):4d}")
        else:
            out.append(f"{float(v): .8e}f")
        if i < len(flat) - 1:
            out.append(", ")
            if (i + 1) % per_line == 0:
                out.append("\n    ")
    out.append("\n};\n\n")
    return "".join(out)


def gen_c_header(arch, layers, layout, name, decision_cfg=None):
    """Печатает C-заголовок уровня: int8-веса, float-смещения, float-активации.

    ABI 1:1 с `firmware/main/wake_model_ey_gin.h`:
    `(const float *spec_normalized, float *arena)` -> вероятность 0..1,
    арена необязательна: без неё буфер берётся из malloc и освобождается.
    """
    p = name                                # g_l1 / g_l2
    up = "WAKE_" + name[2:].upper()         # WAKE_L1 / WAKE_L2
    frames = arch["frames"]
    mels = arch["mels"]
    total = model_len_bytes(layers)
    n_params = total + sum(l.b.size for l in layers)
    shapes = layout["shapes"]

    src = []
    src.append(f"""/*
 * wake_model_ey_gin_{name[2:]}.h — {name[2:].upper()}-уровень детектора «эй гин» (T112)
 *
 * Сгенерирован `tools/train_wake_pair.py`, руками не правится: переобучение
 * перезаписывает файл целиком. Веса — INT8 (по тензору на слой), смещения и
 * активации — float32, BatchNorm слит в свёртки. Это тот же формат, что у
 * одноуровневой модели `wake_model_ey_gin.h`, поэтому прошивка может держать
 * оба уровня рядом.
 *
 * Вход: нормированная спектрограмма ({frames} кадров x {mels} mel-бинов,
 * (x-mean)/std по окну), упакованная построчно. Выход: вероятность 0..1.
 */

#pragma once

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
""")

    if name == "g_l2":
        mode_enum_map = {
            0: "WAKE_DECISION_HARD_CASCADE",
            1: "WAKE_DECISION_ADDITIVE",
            2: "WAKE_DECISION_MULTIPLICATIVE",
            3: "WAKE_DECISION_MARGIN_RATIO",
            4: "WAKE_DECISION_DYNAMIC",
            5: "WAKE_DECISION_LOGIT_BONUS"
        }
        cfg = decision_cfg or {}
        cfg_mode = cfg.get("mode", 0)
        cfg_mode_str = mode_enum_map.get(cfg_mode, "WAKE_DECISION_HARD_CASCADE")
        cfg_th_l1_invoke = cfg.get("th_l1_invoke", 0.35)
        cfg_th_l1_nom = cfg.get("th_l1_nom", 0.45)
        cfg_th_floor = cfg.get("th_floor", 0.65)
        cfg_th_l2_nom = cfg.get("th_l2_nom", 0.80)
        cfg_combo_th = cfg.get("combo_th", 0.55)
        cfg_dynamic_k = cfg.get("dynamic_k", 2.0)
        cfg_dynamic_min = cfg.get("dynamic_min", 0.70)
        cfg_dynamic_max = cfg.get("dynamic_max", 0.92)
        cfg_tau1 = cfg.get("tau1", 0.0)
        cfg_tau2 = cfg.get("tau2", 1.386)
        cfg_alpha = cfg.get("alpha", 0.40)

        src.append(f"""
#ifndef WAKE_DECISION_MODE_T_DEFINED
#define WAKE_DECISION_MODE_T_DEFINED
typedef enum {{
    WAKE_DECISION_HARD_CASCADE   = 0,
    WAKE_DECISION_ADDITIVE       = 1,
    WAKE_DECISION_MULTIPLICATIVE = 2,
    WAKE_DECISION_MARGIN_RATIO   = 3,
    WAKE_DECISION_DYNAMIC        = 4,
    WAKE_DECISION_LOGIT_BONUS    = 5
}} wake_decision_mode_t;
#endif

#ifndef WAKE_CONFIG_DECISION_MODE
#define WAKE_CONFIG_DECISION_MODE  {cfg_mode_str}
#endif
#ifndef WAKE_CONFIG_TH_L1_INVOKE
#define WAKE_CONFIG_TH_L1_INVOKE   {cfg_th_l1_invoke:.2f}f  /* порог вызова L2 */
#endif
#ifndef WAKE_CONFIG_TH_L1_NOM
#define WAKE_CONFIG_TH_L1_NOM      {cfg_th_l1_nom:.2f}f  /* номинал L1 */
#endif
#ifndef WAKE_CONFIG_TH_L2_FLOOR
#define WAKE_CONFIG_TH_L2_FLOOR    {cfg_th_floor:.2f}f  /* санитарный минимум L2 */
#endif
#ifndef WAKE_CONFIG_TH_L2_NOM
#define WAKE_CONFIG_TH_L2_NOM      {cfg_th_l2_nom:.2f}f  /* номинал L2 */
#endif
#ifndef WAKE_CONFIG_COMBO_THRESHOLD
#define WAKE_CONFIG_COMBO_THRESHOLD {cfg_combo_th:.2f}f /* для additive/mult/margin */
#endif
#ifndef WAKE_CONFIG_DYNAMIC_K
#define WAKE_CONFIG_DYNAMIC_K      {cfg_dynamic_k:.1f}f
#endif
#ifndef WAKE_CONFIG_DYNAMIC_MIN
#define WAKE_CONFIG_DYNAMIC_MIN    {cfg_dynamic_min:.2f}f
#endif
#ifndef WAKE_CONFIG_DYNAMIC_MAX
#define WAKE_CONFIG_DYNAMIC_MAX    {cfg_dynamic_max:.2f}f
#endif
#ifndef WAKE_CONFIG_TAU1
#define WAKE_CONFIG_TAU1           {cfg_tau1:.2f}f
#endif
#ifndef WAKE_CONFIG_TAU2
#define WAKE_CONFIG_TAU2           {cfg_tau2:.2f}f
#endif
#ifndef WAKE_CONFIG_ALPHA
#define WAKE_CONFIG_ALPHA          {cfg_alpha:.2f}f
#endif
""")

    src.append(f"""#define {up}_MODEL_LEN        {total}
#define {up}_MODEL_PARAMS     {n_params}
#define {up}_MODEL_FRAMES     {frames}
#define {up}_MEL_BINS         {mels}
#define {up}_ARENA_FLOATS     {layout["total"]}
#define {up}_BUF_A_FLOATS     {layout["buf_a"]}
#define {up}_BUF_B_FLOATS     {layout["buf_b"]}

""")

    # Массивы
    for i, l in enumerate(layers):
        if l.kind == "conv":
            src.append(_c_array(f"{p}_w{i}", l.w, "int8_t"))
            src.append(f"static const float {p}_s{i} = {l.w_scale:.9e}f;\n")
            src.append(_c_array(f"{p}_b{i}", l.b, "float"))
        elif l.kind == "dwpw":
            src.append(_c_array(f"{p}_w{i}_dw", l.w_dw, "int8_t"))
            src.append(f"static const float {p}_s{i}_dw = {l.w_dw_scale:.9e}f;\n")
            src.append(_c_array(f"{p}_w{i}_pw", l.w_pw, "int8_t"))
            src.append(f"static const float {p}_s{i}_pw = {l.w_pw_scale:.9e}f;\n")
            src.append(_c_array(f"{p}_b{i}", l.b, "float"))
        else:
            src.append(_c_array(f"{p}_w{i}", l.w, "int8_t"))
            src.append(f"static const float {p}_s{i} = {l.w_scale:.9e}f;\n")
            src.append(_c_array(f"{p}_b{i}", l.b, "float"))

    # Тело инференса
    body = []
    body.append(f"""static inline float wake_{name[2:]}_infer(const float *spec_normalized, float *arena)
{{
    float *dyn_arena = NULL;
    if (!arena) {{
        dyn_arena = (float *)malloc({up}_ARENA_FLOATS * sizeof(float));
        if (!dyn_arena) return 0.0f;
        arena = dyn_arena;
    }}

    float *buf_a = arena;
    float *buf_b = arena + {up}_BUF_A_FLOATS;
    const float *in = spec_normalized;
""")

    cur_in = "in"
    for i, l in enumerate(layers[:-2]):
        out_buf = "buf_a" if i % 2 == 0 else "buf_b"
        s_in = shapes[i]
        s_out = shapes[i + 1]
        if l.kind == "conv":
            body.append(f"    /* Блок {i}: Conv2D {l.w.shape[2]}x{l.w.shape[3]}, "
                        f"выход {s_out['h']}x{s_out['w']}x{s_out['c']} + ReLU */\n")
            body.append(f"""    for (int oc = 0; oc < {s_out['c']}; oc++) {{
        for (int oh = 0; oh < {s_out['h']}; oh++) {{
            for (int ow = 0; ow < {s_out['w']}; ow++) {{
                float sum = {p}_b{i}[oc];
                for (int kh = 0; kh < {l.w.shape[2]}; kh++) {{
                    int ih = oh * {arch['blocks'][i]['s']} - {arch['blocks'][i]['p']} + kh;
                    if (ih < 0 || ih >= {s_in['h']}) continue;
                    for (int kw = 0; kw < {l.w.shape[3]}; kw++) {{
                        int iw = ow * {arch['blocks'][i]['s']} - {arch['blocks'][i]['p']} + kw;
                        if (iw < 0 || iw >= {s_in['w']}) continue;
                        int wi = ((oc * {l.w.shape[1]} + 0) * {l.w.shape[2]} + kh) * {l.w.shape[3]} + kw;
                        sum += {cur_in}[ih * {s_in['w']} + iw] *
                               ({p}_w{i}[wi] * {p}_s{i});
                    }}
                }}
                {out_buf}[(oh * {s_out['w']} + ow) * {s_out['c']} + oc] = (sum > 0.0f) ? sum : 0.0f;
            }}
        }}
    }}
""")
        else:
            body.append(f"    /* Блок {i}: depthwise {l.w_dw.shape[2]}x{l.w_dw.shape[3]} + "
                        f"pointwise -> {s_out['c']}, выход {s_out['h']}x{s_out['w']}x{s_out['c']} + ReLU */\n")
            body.append(f"""    for (int oh = 0; oh < {s_out['h']}; oh++) {{
        for (int ow = 0; ow < {s_out['w']}; ow++) {{
            float dw_out[{s_in['c']}];
            for (int c = 0; c < {s_in['c']}; c++) {{
                float sum = 0.0f;
                for (int kh = 0; kh < {l.w_dw.shape[2]}; kh++) {{
                    int ih = oh * {arch['blocks'][i]['s']} - {arch['blocks'][i]['p']} + kh;
                    if (ih < 0 || ih >= {s_in['h']}) continue;
                    for (int kw = 0; kw < {l.w_dw.shape[3]}; kw++) {{
                        int iw = ow * {arch['blocks'][i]['s']} - {arch['blocks'][i]['p']} + kw;
                        if (iw < 0 || iw >= {s_in['w']}) continue;
                        int wi = (c * {l.w_dw.shape[2]} + kh) * {l.w_dw.shape[3]} + kw;
                        sum += {cur_in}[(ih * {s_in['w']} + iw) * {s_in['c']} + c] *
                               ({p}_w{i}_dw[wi] * {p}_s{i}_dw);
                    }}
                }}
                dw_out[c] = sum;
            }}
            for (int oc = 0; oc < {s_out['c']}; oc++) {{
                float sum = {p}_b{i}[oc];
                for (int ic = 0; ic < {s_in['c']}; ic++) {{
                    sum += dw_out[ic] * ({p}_w{i}_pw[oc * {s_in['c']} + ic] * {p}_s{i}_pw);
                }}
                {out_buf}[(oh * {s_out['w']} + ow) * {s_out['c']} + oc] = (sum > 0.0f) ? sum : 0.0f;
            }}
        }}
    }}
""")
        cur_in = out_buf

    last_conv = shapes[-1]
    t_steps = last_conv["h"]
    feat_c = last_conv["c"]
    pool_out = arch["pool_out"]
    feat_buf = "buf_b" if cur_in == "buf_a" else "buf_a"
    fc_idx = len(layers) - 2
    fc2_idx = len(layers) - 1

    segments = []
    for i in range(pool_out):
        a = (i * t_steps) // pool_out
        b = ((i + 1) * t_steps + pool_out - 1) // pool_out
        segments.append((i, a, b))

    body.append(f"""    /* Temporal pooling: среднее по mel-бинам -> {t_steps}x{feat_c}, затем
       adaptive avg pool {t_steps} -> {pool_out} (границы как у torch). */
    float *t_feats = {feat_buf};
    float *c_in = {feat_buf} + ({t_steps} * {feat_c});
    for (int t = 0; t < {t_steps}; t++) {{
        for (int c = 0; c < {feat_c}; c++) {{
            float msum = 0.0f;
            for (int w = 0; w < {last_conv['w']}; w++) {{
                msum += {cur_in}[(t * {last_conv['w']} + w) * {feat_c} + c];
            }}
            t_feats[t * {feat_c} + c] = msum / (float){last_conv['w']};
        }}
    }}

    for (int c = 0; c < {feat_c}; c++) {{
""")
    for i, a, b in segments:
        terms = " + ".join(f"t_feats[{t} * {feat_c} + c]" for t in range(a, b))
        body.append(f"        c_in[c * {pool_out} + {i}] = ({terms}) / (float){b - a};\n")
    body.append(f"""    }}

    /* FC1: {feat_c * pool_out} -> {arch['fc1']} + ReLU */
    float fc1[{arch['fc1']}];
    for (int i = 0; i < {arch['fc1']}; i++) {{
        float sum = {p}_b{fc_idx}[i];
        for (int j = 0; j < {feat_c * pool_out}; j++) {{
            sum += c_in[j] * ({p}_w{fc_idx}[i * {feat_c * pool_out} + j] * {p}_s{fc_idx});
        }}
        fc1[i] = (sum > 0.0f) ? sum : 0.0f;
    }}

    /* FC2: {arch['fc1']} -> 1 + Sigmoid */
    float logit = {p}_b{fc2_idx}[0];
    for (int i = 0; i < {arch['fc1']}; i++) {{
        logit += fc1[i] * ({p}_w{fc2_idx}[i] * {p}_s{fc2_idx});
    }}

    if (dyn_arena) free(dyn_arena);
    return 1.0f / (1.0f + expf(-logit));
}}
""")
    src.extend(body)
    return "".join(src), n_params


def write_headers(arch_l1, m1, arch_l2, m2, out_dir, decision_cfg=None):
    """Пишет оба заголовка и возвращает метаданные (размеры, параметры)."""
    os.makedirs(out_dir, exist_ok=True)
    info = {}
    for arch, model, name in ((arch_l1, m1, "g_l1"), (arch_l2, m2, "g_l2")):
        layers = export_layers(arch, model)
        layout = arena_layout(arch, layers)
        text, n_params = gen_c_header(arch, layers, layout, name, decision_cfg=decision_cfg)
        path = os.path.join(out_dir, f"wake_model_ey_gin_{arch['name']}.h")
        with open(path, "w", encoding="utf-8") as f:
            f.write(text)
        info[arch["name"]] = {
            "path": path,
            "layers": layers,
            "model_len": model_len_bytes(layers),
            "params": n_params,
            "arena_floats": layout["total"],
            "arena_kb": layout["total"] * 4 / 1024.0,
            "header_bytes": os.path.getsize(path),
            "n_params_torch": model.n_params(),
        }
    return info


C_HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include "wake_model_ey_gin_LEVEL.h"

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "usage: %s <inputs.f32> <n_windows> <out.f32>\n", argv[0]);
        return 2;
    }
    const int n = atoi(argv[2]);
    const int cells = WAKE_LEVELUP_MODEL_FRAMES * WAKE_LEVELUP_MEL_BINS;
    float *in = (float *)malloc(sizeof(float) * cells * n);
    float *out = (float *)malloc(sizeof(float) * n);
    float *arena = (float *)malloc(sizeof(float) * WAKE_LEVELUP_ARENA_FLOATS);
    if (!in || !out || !arena) return 3;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 4;
    if (fread(in, sizeof(float), (size_t)cells * n, f) != (size_t)cells * n) return 5;
    fclose(f);

    double t0 = now_ms();
    for (int i = 0; i < n; i++) {
        out[i] = wake_LEVEL_infer(in + (size_t)i * cells, arena);
    }
    double t1 = now_ms();

    f = fopen(argv[3], "wb");
    if (!f) return 6;
    fwrite(out, sizeof(float), (size_t)n, f);
    fclose(f);
    fprintf(stderr, "infer: %d окон, %.3f мс/окно, арена %d float (%.1f КБ)\n",
            n, (t1 - t0) / (n > 0 ? n : 1), WAKE_LEVELUP_ARENA_FLOATS,
            WAKE_LEVELUP_ARENA_FLOATS * 4.0 / 1024.0);
    free(in);
    free(out);
    free(arena);
    return 0;
}
"""


def dequantized_model(arch, model, layers):
    """Копия модели, у которой веса заменены на int8*scale из заголовка.

    Нужна, чтобы сверять C-код с torch «яблоко к яблоку»: иначе разница
    между C и torch — это цена квантования (0.03–0.04 по вероятности), а не
    ошибка в C, и допуск приходится раздувать до бесполезного.
    """
    m = copy.deepcopy(model)
    for b, mod, l in zip(arch["blocks"], m.blocks, layers):
        if l.kind == "conv":
            w = torch.from_numpy(l.w.astype(np.float32)) * l.w_scale
            mod["conv"].weight.data = w
            mod["conv"].bias.data = torch.from_numpy(l.b)
            # BN уже слит в веса: обнуляем BN (gamma=1, beta=0, mean=0, var=1-eps)
            mod["bn"].weight.data = torch.ones_like(mod["bn"].weight)
            mod["bn"].bias.data = torch.zeros_like(mod["bn"].bias)
            mod["bn"].running_mean.data = torch.zeros_like(mod["bn"].running_mean)
            mod["bn"].running_var.data = torch.full_like(mod["bn"].running_var, 1.0 - 1e-5)
        else:
            mod["dw"].weight.data = torch.from_numpy(l.w_dw.astype(np.float32)) * l.w_dw_scale
            mod["pw"].weight.data = torch.from_numpy(l.w_pw.astype(np.float32)) * l.w_pw_scale
            mod["pw"].bias.data = torch.from_numpy(l.b)
            mod["bn"].weight.data = torch.ones_like(mod["bn"].weight)
            mod["bn"].bias.data = torch.zeros_like(mod["bn"].bias)
            mod["bn"].running_mean.data = torch.zeros_like(mod["bn"].running_mean)
            mod["bn"].running_var.data = torch.full_like(mod["bn"].running_var, 1.0 - 1e-5)
    m.fc1.weight.data = torch.from_numpy(layers[-2].w.astype(np.float32)) * layers[-2].w_scale
    m.fc1.bias.data = torch.from_numpy(layers[-2].b)
    m.fc2.weight.data = torch.from_numpy(layers[-1].w.astype(np.float32)) * layers[-1].w_scale
    m.fc2.bias.data = torch.from_numpy(layers[-1].b)
    m.eval()
    return m


def quant_gap(p_float, p_int8):
    """Цена квантования: расхождение float-модели и той же модели с int8-весами."""
    d = np.abs(np.asarray(p_float, np.float64) - np.asarray(p_int8, np.float64))
    return {"max": float(d.max()) if d.size else 0.0,
            "mean": float(d.mean()) if d.size else 0.0}


def verify_c_against_torch(arch, header_path, X, probs_torch, workspace, tol):
    """Компилирует заголовок и сверяет C-инференс с torch на реальных окнах.

    Доказательство, а не обещание: если C-код и torch разошлись больше tol
    (int8-веса + float32 против float64), прогон падает с ненулевым кодом.
    """
    level = arch["name"]
    os.makedirs(workspace, exist_ok=True)
    harness = os.path.join(workspace, f"harness_{level}.c")
    exe = os.path.join(workspace, f"harness_{level}")
    with open(harness, "w", encoding="utf-8") as f:
        f.write(C_HARNESS.replace("LEVELUP", level.upper()).replace("LEVEL", level))
    inc = os.path.dirname(header_path)
    for cc in ("gcc", "g++"):
        r = subprocess.run([cc, "-std=" + ("gnu11" if cc == "gcc" else "c++17"),
                            "-x", "c" if cc == "gcc" else "c++",
                            "-fsyntax-only", header_path],
                           capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"{cc} не принял {header_path}:\n{r.stderr}")
    r = subprocess.run(["gcc", "-O2", "-std=gnu11", "-I", inc, harness, "-o", exe, "-lm"],
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"сборка стенда {level} не удалась:\n{r.stderr}")
    inp = os.path.join(workspace, f"in_{level}.f32")
    outp = os.path.join(workspace, f"out_{level}.f32")
    X.astype(np.float32).tofile(inp)
    r = subprocess.run([exe, inp, str(len(X)), outp], capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"стенд {level} вернул {r.returncode}:\n{r.stderr}")
    probs_c = np.fromfile(outp, dtype=np.float32)
    diff = np.abs(probs_c - probs_torch)
    ladder = {
        "level": level,
        "n_windows": int(len(X)),
        "max_abs_diff": float(diff.max()) if len(diff) else 0.0,
        "mean_abs_diff": float(diff.mean()) if len(diff) else 0.0,
        "infer_line": r.stderr.strip(),
        "tol": tol,
        "ok": bool(len(diff) == len(probs_torch) and diff.max() <= tol) if len(diff) else False,
    }
    if not ladder["ok"]:
        raise RuntimeError(f"C и torch разошлись больше допуска {tol}: "
                           f"max {ladder['max_abs_diff']:.4f} ({level})")
    return ladder

# ---------------------------------------------------------------------------
# Метрики: кривые порогов, recall, FP/час
# ---------------------------------------------------------------------------

def threshold_curve(scores, y, thresholds):
    pos = y == 1.0
    neg = ~pos
    rows = []
    for th in thresholds:
        rows.append({
            "threshold": float(th),
            "recall": float(np.mean(scores[pos] >= th)) if pos.any() else 0.0,
            "fpr": float(np.mean(scores[neg] >= th)) if neg.any() else 0.0,
        })
    return rows


@dataclass
class Stream:
    """Непрерывный станционный стрим, разложенный на окна по 100 мс.

    Для каждого окна храним L1- и L2-вход и вероятности обеих моделей. Тогда
    любая точка сетки порогов считается без повторного инференса — иначе
    перебор 8x6 точек на дне с 15 мин записи занимал бы минуты.
    """
    path: str
    starts: list
    p1: np.ndarray
    p2: np.ndarray
    seconds: float
    energy_dropped: int


def build_streams(model_l1, model_l2, items, splits, stride_ms=100, batch=64,
                  exclude_positives=True):
    """Готовит Stream-ы для станционных записей указанных split-ов.

    По умолчанию позитивы исключены: FP/час считается на непрерывной речи,
    где слова «эй гин» нет. Настоящие попытки слова в выдержанном дне — это
    recall (его меряет `recall_at` на окнах), а не ложные срабатывания.

    Если в `splits` есть `heldout_bg`, туда попадают длинные raw-фоны
    (`raw/negative`, > HELDOUT_BG_SEC): это отдельный источник, который в
    обучение не входил, — FP/час на нём честен.
    """
    streams = []
    # heldout_bg — отдельный источник: в него попадает ЛЮБОЙ файл с таким
    # split (и длинный raw-негатив из датасета, и всё, что дали через
    # --heldout-bg-dir, независимо от длительности). Иначе из набора
    # выпадали бы короткие записи (заставки по 20–90 с), и разрешение замера
    # FP/час оказывалось бы меньше, чем позволяет собранный фон.
    targets = [it for it in items
               if it.split in splits and it.used
               and (it.split == "heldout_bg"
                    or it.source == "station"
                    or (it.source == "raw" and it.cls == "negative"
                        and it.duration > HELDOUT_BG_SEC))
               and not (exclude_positives and it.cls == "positive")]
    for it in targets:
        pcm = pcm_to_float(read_wav_int16(it.path))
        if len(pcm) < TOTAL_SAMPLES:
            continue
        stride = max(1, int(SAMPLE_RATE * stride_ms / 1000))
        starts = list(range(0, len(pcm) - TOTAL_SAMPLES + 1, stride))
        if not starts:
            continue
        windows = np.stack([pcm[s:s + TOTAL_SAMPLES] for s in starts])
        peaks = np.array([float(np.max(np.abs(w))) for w in windows])
        keep = peaks >= ENERGY_GATE_PEAK / 32768.0
        kept_starts = [s for s, k in zip(starts, keep) if k]
        dropped = int(len(starts) - len(kept_starts))
        if not kept_starts:
            streams.append(Stream(path=it.path, starts=[], p1=np.zeros(0, np.float32),
                                  p2=np.zeros(0, np.float32), seconds=it.duration,
                                  energy_dropped=dropped))
            continue
        p1s, p2s = [], []
        for i in range(0, len(kept_starts), batch):
            chunk = np.stack([pcm[s:s + TOTAL_SAMPLES] for s in kept_starts[i:i + batch]])
            specs = compute_logmel_batch(chunk)
            p1s.append(predict(model_l1, l1_batch_from_l2(specs)))
            p2s.append(predict(model_l2, specs))
        streams.append(Stream(path=it.path, starts=kept_starts,
                              p1=np.concatenate(p1s), p2=np.concatenate(p2s),
                              seconds=it.duration, energy_dropped=dropped))
    return streams


def describe_candidates(streams, th_l1, th_l2, limit=40):
    """Кандидаты L1 на выдержанном стриме: где именно сработал детектор.

    Без этого «FP/час 7.63» — просто число: непонятно, сработал ли детектор на
    речи ведущего, на «дине» из рекламы или на настоящем «эй гин», который в
    транскрипте не размечен. Список идёт в отчёт, чтобы это было видно.
    """
    rows = []
    for s_ in streams:
        streak = 0
        for i in range(len(s_.p1)):
            if s_.p1[i] >= th_l1:
                streak += 1
                if streak >= CONSECUTIVE_HITS:
                    streak = 0
                    p2 = float(s_.p2[i]) if i < len(s_.p2) else 0.0
                    rows.append({
                        "file": os.path.basename(s_.path),
                        "day": os.path.basename(os.path.dirname(s_.path)),
                        "t": s_.starts[i] / float(SAMPLE_RATE),
                        "l1": float(s_.p1[i]), "l2": p2,
                        "confirmed": p2 >= th_l2,
                    })
            else:
                streak = 0
    rows.sort(key=lambda r: -r["l2"])
    return rows[:limit]


def stream_events(streams, th_l1, th_l2, need_l2):
    """FSM прошивки на непрерывном стриме: два хита L1 -> кандидат -> L2.

    Счёт идёт по файлам отдельно: запись станции прерывается между файлами,
    и пара хитов не может «переехать» через разрыв — как и на железе, где
    между записями детектор сбрасывается.
    """
    candidates = 0
    confirmed = 0
    rejected = 0
    steps = 0
    seconds = 0.0
    for s in streams:
        seconds += s.seconds
        steps += len(s.p1)
        streak = 0
        for i in range(len(s.p1)):
            if s.p1[i] >= th_l1:
                streak += 1
                if streak >= CONSECUTIVE_HITS:
                    streak = 0
                    candidates += 1
                    if not need_l2 or s.p2[i] >= th_l2:
                        confirmed += 1
                    else:
                        rejected += 1
            else:
                streak = 0
    hours = max(seconds / 3600.0, 1e-9)
    return {"candidates": candidates, "confirmed": confirmed, "rejected": rejected,
            "steps": steps, "seconds": seconds, "fp_per_hour": confirmed / hours}


def auc_score(scores, y):
    """ROC-AUC без sklearn: ранги (Mann–Whitney U), ties учитываются средним рангом."""
    y = np.asarray(y)
    pos = y == 1.0
    n_pos = int(pos.sum())
    n_neg = int((~pos).sum())
    if n_pos == 0 or n_neg == 0:
        return None
    order = np.argsort(scores, kind="mergesort")
    ranks = np.empty(len(scores), dtype=np.float64)
    s_sorted = np.asarray(scores)[order]
    i = 0
    while i < len(s_sorted):
        j = i
        while j + 1 < len(s_sorted) and s_sorted[j + 1] == s_sorted[i]:
            j += 1
        avg = (i + j) / 2.0 + 1.0
        ranks[order[i:j + 1]] = avg
        i = j + 1
    return float((ranks[pos].sum() - n_pos * (n_pos + 1) / 2.0) / (n_pos * n_neg))


def recall_at(model_l1, model_l2, ws, th_l1, th_l2, need_l2, p1=None, p2=None):
    """recall/FP на готовом наборе окон; вероятности можно передать заранее."""
    if len(ws) == 0:
        return {}
    if p1 is None:
        p1 = predict(model_l1, ws.X_l1)
    hit1 = p1 >= th_l1
    if need_l2:
        if p2 is None:
            p2 = predict(model_l2, ws.X_l2)
        ok = hit1 & (p2 >= th_l2)
    else:
        ok = hit1
    y = ws.y
    pos = y == 1.0
    neg = ~pos
    out = {
        "pos": int(pos.sum()), "neg": int(neg.sum()),
        "l1_recall": float(np.mean(hit1[pos])) if pos.any() else None,
        "e2e_recall": float(np.mean(ok[pos])) if pos.any() else None,
        "l1_fpr": float(np.mean(hit1[neg])) if neg.any() else None,
        "e2e_fpr": float(np.mean(ok[neg])) if neg.any() else None,
        # AUC не зависит от порога: если она высокая, а FPR плохой — виноват
        # выбор точки; если низкая — ёмкость модели/данные. Без этого числа
        # «FPR 33 %» не отличить от «порог стоит не там».
        "l1_auc": auc_score(p1, y),
        "e2e_auc": auc_score(p2 if need_l2 else p1, y),
    }
    srcs = np.array([g[1] for g in ws.groups])
    classes = np.array([g[0] for g in ws.groups])
    per_src = {}
    for src in sorted(set(srcs)):
        m = srcs == src
        p = m & pos
        n = m & neg
        per_src[src] = {
            "pos": int(p.sum()), "neg": int(n.sum()),
            "l1_recall": float(np.mean(hit1[p])) if p.any() else None,
            "e2e_recall": float(np.mean(ok[p])) if p.any() else None,
            "l1_fpr": float(np.mean(hit1[n])) if n.any() else None,
        }
    # Отдельно негативы и конфузеры: у них разная цена ошибки, и смешивать их
    # в одно среднее нельзя — по этой разбивке видно, что именно срабатывает.
    per_cls = {}
    for cls in ("negative", "confuser"):
        m = classes == cls
        n = m & neg
        p = m & pos
        per_cls[cls] = {
            "neg": int(n.sum()), "pos": int(p.sum()),
            "l1_fpr": float(np.mean(hit1[n])) if n.any() else None,
            "e2e_fpr": float(np.mean(ok[n])) if n.any() else None,
            # AUC «этот класс негатива против ВСЕХ позитивов»: видно, что именно
            # модель путает — тишину/гул или слова-конфузеры. Позитивы берутся
            # все, а не только из этого класса: в классе confuser позитивов нет.
            "e2e_auc": auc_score(
                np.concatenate([(p2 if need_l2 else p1)[n], (p2 if need_l2 else p1)[pos]]),
                np.concatenate([np.zeros(int(n.sum())), np.ones(int(pos.sum()))])
            ) if n.any() and pos.any() else None,
        }
    return {"all": out, "per_source": per_src, "per_class": per_cls}


def pick_threshold_for_recall(scores, y, target):
    """Минимальный порог, дающий recall >= target (максимум precision)."""
    pos = np.sort(scores[y == 1.0])[::-1]
    if len(pos) == 0:
        return 0.5
    k = max(0, min(len(pos) - 1, int(math.ceil(target * len(pos))) - 1))
    return float(np.clip(pos[k], 0.02, 0.98))


def arch_budget(arch, model):
    """Параметры, INT8-веса и арена модели — для сравнения вариантов ёмкости.

    Считается без записи заголовка: `export_layers`/`arena_layout` те же, что
    использует генератор, поэтому размеры совпадают с прошивкой байт в байт.
    """
    layers = export_layers(arch, model)
    layout = arena_layout(arch, layers)
    return {
        "params": int(model.n_params()),
        "model_len_bytes": int(model_len_bytes(layers)),
        "arena_floats": int(layout["total"]),
        "arena_kb": layout["total"] * 4 / 1024.0,
    }


def per_file_events(streams, th_l1, th_l2, need_l2=True):
    """Подтверждения по каждому файлу фона: где именно врёт детектор.

    Общее FP/час не говорит, держится ли эффект на всех файлах или на одном.
    Для проверки переноса (выучил ли L1 класс шума, а не два файла) нужна
    именно эта разбивка: файл, который в обучение не входил, должен тоже
    замолчать.
    """
    rows = []
    for s_ in streams:
        ev = stream_events([s_], th_l1, th_l2, need_l2)
        rows.append({
            "file": os.path.basename(s_.path),
            "minutes": s_.seconds / 60.0,
            "candidates": ev["candidates"],
            "confirmed": ev["confirmed"],
            "fp_per_hour": ev["fp_per_hour"],
            "max_l1": float(np.max(s_.p1)) if len(s_.p1) else 0.0,
            "max_l2": float(np.max(s_.p2)) if len(s_.p2) else 0.0,
        })
    rows.sort(key=lambda r: (-r["confirmed"], -r["max_l1"]))
    return rows


def noise_probe(streams_noise, th1_grid, th_l2):
    """FP/час на шумовых файлах фона при фиксированном L2.

    Зачем отдельно от общего FP/час: основную долю ложных дают три шумовых
    файла, где L1 выдаёт ~1.00. Общее число смешивает их с речью и музыкой,
    поэтому рост ёмкости виден именно здесь. Порог L2 фиксирован, чтобы
    варианты L1 сравнивались на одной и той же точке судьи.
    """
    if not streams_noise:
        return None
    rows = []
    for th1 in th1_grid:
        ev = stream_events(streams_noise, th1, th_l2, True)
        rows.append({"th_l1": float(th1), "th_l2": float(th_l2),
                     "fp_per_hour": ev["fp_per_hour"],
                     "candidates": ev["candidates"],
                     "confirmed": ev["confirmed"],
                     "seconds": ev["seconds"]})
    return {
        "files": sorted(os.path.basename(s.path) for s in streams_noise),
        "minutes": sum(s.seconds for s in streams_noise) / 60.0,
        "th_l2": float(th_l2),
        "rows": rows,
        "fp_per_hour_at_min_th1": rows[0]["fp_per_hour"] if rows else None,
    }


def stream_events_by_duration(streams, th_l1, th_l2, need_l2,
                              long_sec=HELDOUT_BG_SEC):
    """FP/час отдельно на длинных непрерывных записях и на коротких клипах.

    Одно среднее число по held-out фону смешивает два разных режима: длинные
    непрерывные записи (ТВ, среда — там детектор срабатывает редко) и короткие
    клипы (заставки, музыка — каждый файл начинается с тишины и резкой атаки,
    энергетический фильтр их не отсекает, и детектор триггерит в разы чаще).
    Без этой разбивки «79/час» выглядит как один сплошной поток ложных и не
    говорит, где именно болит.
    """
    if not streams:
        return None
    short = [s for s in streams if s.seconds <= long_sec]
    long_ = [s for s in streams if s.seconds > long_sec]
    return {
        "short": stream_events(short, th_l1, th_l2, need_l2) if short else None,
        "long": stream_events(long_, th_l1, th_l2, need_l2) if long_ else None,
        "long_sec": float(long_sec),
        "short_files": len(short),
        "long_files": len(long_),
    }


def sweep_thresholds(model_l1, model_l2, ws_dev, streams_fp, need_l2,
                     th1_grid, th2_grid, target_fp_per_hour, streams_fp_alt=None,
                     fp_stream_name="heldout_bg", fp_stream_alt_name="station_day"):
    """Кривые L1 x L2: recall на val + FP/час на выбранном стриме.

    `fp_per_hour` в строках считается по `streams_fp` — источнику,
    которым правило выбирает точку L2 (`--fp-stream`, по умолчанию held-out
    фон). `streams_fp_alt` — второй стрим (станционный выдержанный день): его
    числа сохраняются рядом (`fp_per_hour_alt`), но НА ВЫБОР ТОЧКИ НЕ ВЛИЯЮТ.
    Так отчёт не может одновременно утверждать «цель по FP/час достигнута» по
    короткому дню и показывать 42/час на честном фоне.
    """
    y = ws_dev.y
    p1 = predict(model_l1, ws_dev.X_l1)
    p2 = predict(model_l2, ws_dev.X_l2) if need_l2 and len(ws_dev) else None

    def _ev(streams, th1, th2, need):
        if streams is None:
            return None
        return stream_events(streams, th1, th2, need)

    def _evd(streams, th1, th2, need):
        """То же по длительности: короткие клипы и длинные записи отдельно."""
        if streams is None:
            return None
        return stream_events_by_duration(streams, th1, th2, need)

    rows = []
    for th1 in th1_grid:
        hit1 = p1 >= th1
        rec1 = float(np.mean(hit1[y == 1])) if np.any(y == 1) else 0.0
        if not need_l2:
            ev = _ev(streams_fp, th1, 0.0, False)
            eva = _ev(streams_fp_alt, th1, 0.0, False)
            rows.append({"th_l1": float(th1), "th_l2": None, "recall_l1": rec1,
                         "recall_e2e": rec1,
                         "val_fpr": float(np.mean(hit1[y == 0])) if np.any(y == 0) else 0.0,
                         "fp_per_hour": ev["fp_per_hour"] if ev else None,
                         "candidates": ev["candidates"] if ev else None,
                         "confirmed": ev["confirmed"] if ev else None,
                         "fp_per_hour_alt": eva["fp_per_hour"] if eva else None,
                         "candidates_alt": eva["candidates"] if eva else None,
                         "confirmed_alt": eva["confirmed"] if eva else None,
                         "fp_stream": fp_stream_name,
                         "fp_stream_alt": fp_stream_alt_name})
            continue
        for th2 in th2_grid:
            ok = hit1 & (p2 >= th2)
            rec = float(np.mean(ok[y == 1])) if np.any(y == 1) else 0.0
            fpr = float(np.mean(ok[y == 0])) if np.any(y == 0) else 0.0
            ev = _ev(streams_fp, th1, th2, True)
            eva = _ev(streams_fp_alt, th1, th2, True)
            evd = _evd(streams_fp, th1, th2, True)
            row = {"th_l1": float(th1), "th_l2": float(th2),
                   "recall_l1": rec1, "recall_e2e": rec, "val_fpr": fpr,
                   "fp_per_hour": ev["fp_per_hour"] if ev else None,
                   "candidates": ev["candidates"] if ev else None,
                   "confirmed": ev["confirmed"] if ev else None,
                   "fp_per_hour_alt": eva["fp_per_hour"] if eva else None,
                   "candidates_alt": eva["candidates"] if eva else None,
                   "confirmed_alt": eva["confirmed"] if eva else None,
                   "fp_stream": fp_stream_name,
                   "fp_stream_alt": fp_stream_alt_name}
            if evd:
                for k in ("long", "short"):
                    part = evd.get(k)
                    row[f"fp_{k}"] = part["fp_per_hour"] if part else None
                    row[f"confirmed_{k}"] = part["confirmed"] if part else None
                    row[f"minutes_{k}"] = (part["seconds"] / 60.0) if part else None
            rows.append(row)
    return rows


def pick_operating_point(rows, target_recall_l1, target_recall_e2e, target_fp_per_hour):
    """Пороги по спеке §6: сначала L1 под recall >= 0.98, потом L2 под FP/час <= 1.

    Если точка с обоими целями есть — берём максимальный recall end-to-end
    (при равенстве — меньший FP/час). Если нет, честно возвращаем лучшую по
    компромиссу и флаг `met=False`: подгонять числа под цель нельзя.
    """
    by_l1 = {}
    for r in rows:
        by_l1.setdefault(r["th_l1"], []).append(r)
    ok_l1 = {th: rs for th, rs in by_l1.items()
             if rs[0]["recall_l1"] >= target_recall_l1}
    pool_l1 = ok_l1 if ok_l1 else by_l1
    candidates = [r for rs in pool_l1.values() for r in rs]

    # Порядок ровно как в спеке §6: L1 выбирается под recall >= 0.98, затем L2
    # под FP/час <= 1 «при максимальном recall». То есть FP/час — ограничение,
    # а не то, что максимизируется: точку с FP 19/час нельзя предпочесть точке
    # с FP 0.5/час только потому, что у первой recall на 1 % выше.
    #
    # Санитарный FPR по val (доля негативных окон, где сработал детектор) —
    # НЕ жёсткий гейт, а второй ключ: сделать его жёстким (< 5 %) нельзя, потому
    # что тогда выбор уползает в порог L2=0.9, где recall падает до 8 % (проверено
    # прогоном quick5). На коротком выдержанном дне FP/час и так грубый (одно
    # подтверждение = 4.3/час), поэтому FP/час — ограничение, а FPR — то, что
    # показывает цену выбранной точки на тишине и конфузерах.
    fp_ok = [r for r in candidates
             if r["fp_per_hour"] is not None
             and r["fp_per_hour"] <= target_fp_per_hour]
    rec_ok = [r for r in fp_ok if r["recall_e2e"] >= target_recall_e2e]
    if rec_ok:
        # Обе цели §6 выполнены — максимальный recall, при равенстве ниже FPR.
        best = max(rec_ok, key=lambda r: (round(r["recall_e2e"], 3),
                                          -(r.get("val_fpr") or 0.0),
                                          -r["fp_per_hour"]))
    elif fp_ok:
        # FP/час в цели, recall не дотягивает — берём максимум recall среди них.
        best = max(fp_ok, key=lambda r: (r["recall_e2e"], -r["fp_per_hour"]))
    else:
        # FP/час не достигается нигде: честно берём минимальный FP/час, а при
        # равенстве — больший recall. Подгонять recall под цель нельзя.
        def _fp(r):
            return float("inf") if r["fp_per_hour"] is None else r["fp_per_hour"]
        best = min(candidates, key=lambda r: (_fp(r), -(r["recall_e2e"] or 0.0)))
    return _op_dict(best, target_recall_l1, target_recall_e2e,
                    target_fp_per_hour, strict_found=bool(rec_ok and
                                                          (best.get("val_fpr") or 0.0) <= MAX_VAL_FPR))


def _op_dict(best, target_recall_l1, target_recall_e2e, target_fp_per_hour,
             strict_found, note=""):
    """Одна запись рабочей точки + флаги достижения целей §6.

    `fp_per_hour` — по тому стриму, которым правило выбирало точку
    (`--fp-stream`); `fp_per_hour_station_day` — по станционному выдержанному
    дню, справочно. Цель §6 проверяется только по первому: станционный день —
    записи по кнопке, порог L2 он не различает.
    """
    fp = best.get("fp_per_hour")
    return {
        "th_l1": float(best["th_l1"]),
        "th_l2": float(best["th_l2"]) if best["th_l2"] is not None else None,
        "recall_l1": best["recall_l1"],
        "recall_e2e": best["recall_e2e"],
        "fp_per_hour": fp,
        "fp_stream": best.get("fp_stream", "heldout_bg"),
        "fp_per_hour_station_day": best.get("fp_per_hour_alt"),
        "candidates_station_day": best.get("candidates_alt"),
        "confirmed_station_day": best.get("confirmed_alt"),
        "candidates": best["candidates"],
        "confirmed": best["confirmed"],
        "met_recall_l1": best["recall_l1"] >= target_recall_l1,
        "met_recall_e2e": best["recall_e2e"] >= target_recall_e2e,
        "met_fp": (fp is not None) and fp <= target_fp_per_hour,
        "val_fpr": best.get("val_fpr"),
        "met_val_fpr": (best.get("val_fpr") or 0.0) <= MAX_VAL_FPR,
        "strict_point_found": strict_found,
        "note": note,
    }

# ---------------------------------------------------------------------------
# T129: Мульти-модовая политика принятия решений и бенчмарк L1
# ---------------------------------------------------------------------------

MODE_NAMES = {
    0: "cascade",
    1: "additive",
    2: "mult",
    3: "margin",
    4: "dynamic",
    5: "logit_bonus"
}

MODE_ENUM_MAP = {
    0: "WAKE_DECISION_HARD_CASCADE",
    1: "WAKE_DECISION_ADDITIVE",
    2: "WAKE_DECISION_MULTIPLICATIVE",
    3: "WAKE_DECISION_MARGIN_RATIO",
    4: "WAKE_DECISION_DYNAMIC",
    5: "WAKE_DECISION_LOGIT_BONUS"
}


def eval_decision_vector(p1, p2, mode, cfg):
    """Векторизованная проверка правила решения (1:1 с EvaluateDecision в app_wake.cpp)."""
    p1 = np.asarray(p1, dtype=np.float32)
    p2 = np.asarray(p2, dtype=np.float32)
    if mode == 0:  # HARD_CASCADE
        th_l1_nom = cfg.get("th_l1_nom", 0.45)
        th_l2_nom = cfg.get("th_l2_nom", 0.80)
        return (p1 >= th_l1_nom) & (p2 >= th_l2_nom)
    elif mode == 1:  # ADDITIVE
        th_l1_invoke = cfg.get("th_l1_invoke", 0.35)
        th_floor = cfg.get("th_floor", 0.65)
        combo_th = cfg.get("combo_th", 1.35)
        return (p1 >= th_l1_invoke) & (p2 >= th_floor) & ((p1 + p2) >= combo_th)
    elif mode == 2:  # MULTIPLICATIVE
        th_l1_invoke = cfg.get("th_l1_invoke", 0.35)
        th_floor = cfg.get("th_floor", 0.65)
        combo_th = cfg.get("combo_th", 0.55)
        return (p1 >= th_l1_invoke) & (p2 >= th_floor) & ((p1 * p2) >= combo_th)
    elif mode == 3:  # MARGIN_RATIO
        th_l1_invoke = cfg.get("th_l1_invoke", 0.35)
        th_l1_nom = cfg.get("th_l1_nom", 0.45)
        th_l2_nom = cfg.get("th_l2_nom", 0.80)
        th_floor = cfg.get("th_floor", 0.65)
        combo_th = cfg.get("combo_th", 1.15)
        r1 = p1 / max(th_l1_nom, 1e-4)
        r2 = p2 / max(th_l2_nom, 1e-4)
        return (p1 >= th_l1_invoke) & (p2 >= th_floor) & ((r1 * r2) >= combo_th)
    elif mode == 4:  # DYNAMIC
        th_l1_invoke = cfg.get("th_l1_invoke", 0.35)
        th_l2_nom = cfg.get("th_l2_nom", 0.80)
        th_floor = cfg.get("th_floor", 0.65)
        k = cfg.get("dynamic_k", 2.0)
        d_min = cfg.get("dynamic_min", 0.70)
        d_max = cfg.get("dynamic_max", 0.92)
        dyn_th = np.clip(th_l2_nom - k * (p1 - th_l1_invoke), d_min, d_max)
        return (p1 >= th_l1_invoke) & (p2 >= th_floor) & (p2 >= dyn_th)
    elif mode == 5:  # LOGIT_BONUS (T130)
        th_floor = cfg.get("th_floor", 0.65)
        tau1 = cfg.get("tau1", 0.0)
        tau2 = cfg.get("tau2", 1.386)
        alpha = cfg.get("alpha", 0.40)
        p1_c = np.clip(p1, 1e-6, 1.0 - 1e-6)
        p2_c = np.clip(p2, 1e-6, 1.0 - 1e-6)
        z1 = np.log(p1_c / (1.0 - p1_c))
        z2 = np.log(p2_c / (1.0 - p2_c))
        excess = np.maximum(0.0, z1 - tau1)
        s_logit = z2 + alpha * excess
        return (p2 >= th_floor) & (z1 >= tau1) & (s_logit >= tau2)
    return np.zeros(len(p1), dtype=bool)


def extract_stream_candidates(streams, th_invoke):
    """Возвращает (cands_p1, cands_p2, total_hours)."""
    cands_p1 = []
    cands_p2 = []
    total_seconds = 0.0
    if streams:
        for s in streams:
            total_seconds += s.seconds
            streak = 0
            for i in range(len(s.p1)):
                if s.p1[i] >= th_invoke:
                    streak += 1
                    if streak >= CONSECUTIVE_HITS:
                        streak = 0
                        cands_p1.append(float(s.p1[i]))
                        cands_p2.append(float(s.p2[i]))
                else:
                    streak = 0
    hours = max(total_seconds / 3600.0, 1e-9)
    return np.array(cands_p1, dtype=np.float32), np.array(cands_p2, dtype=np.float32), hours


def benchmark_l1_variants(arch_dict, ws_train_bal, ws_val, epochs, seed, confuser_target=0.50):
    """Обучает и сравнивает 4 архитектурных варианта L1 (base, deep, wide, wide-deep) (T129)."""
    print("\n" + "=" * 70)
    print("=== БЕНЧМАРК ВАРИАНТОВ L1 (на мягких целевых метках конфузеров) ===")
    print("=" * 70)
    variants = ["base", "deep", "wide", "wide-deep"]
    results = []

    y_val = (ws_val.y == 1.0)
    conf_val = np.array([g[0] == "confuser" for g in ws_val.groups])
    neg_val = np.array([g[0] == "negative" for g in ws_val.groups])

    for vname in variants:
        if vname not in arch_dict:
            continue
        arch = arch_dict[vname]
        print(f"\n--> Обучение L1 вариант '{vname}' ({epochs} эпох, seed={seed})...")
        m, _ = train_model(arch, ws_train_bal, epochs, seed, lr=1.5e-3, pos_weight=2.5, verbose=False)
        p1 = predict(m, ws_val.X_l1)

        # Метрики
        rec35 = float(np.mean(p1[y_val] >= 0.35)) if np.any(y_val) else 0.0
        rec45 = float(np.mean(p1[y_val] >= 0.45)) if np.any(y_val) else 0.0
        conf_mean = float(np.mean(p1[conf_val])) if np.any(conf_val) else 0.0
        conf35 = float(np.mean(p1[conf_val] >= 0.35)) if np.any(conf_val) else 0.0
        neg_fpr35 = float(np.mean(p1[neg_val] >= 0.35)) if np.any(neg_val) else 0.0

        pos_neg_mask = y_val | neg_val
        auc = auc_score(p1[pos_neg_mask], ws_val.y[pos_neg_mask]) if np.any(pos_neg_mask) else 0.0

        budget = arch_budget(arch, m)
        res = {
            "variant": vname,
            "params": budget["params"],
            "arena_kb": budget["arena_kb"],
            "rec35": rec35,
            "rec45": rec45,
            "conf_mean": conf_mean,
            "conf35": conf35,
            "neg_fpr35": neg_fpr35,
            "auc": auc
        }
        results.append(res)
        print(f"    {vname:10s} | params: {budget['params']:5d} | arena: {budget['arena_kb']:5.1f} KB | "
              f"rec@0.35: {rec35*100:5.1f}% | conf_mean: {conf_mean:.3f} | neg_fpr@0.35: {neg_fpr35*100:4.1f}% | AUC: {auc:.4f}")

    print("\nСводная таблица вариантов L1:")
    print("| вариант | параметры | арена (КБ) | recall@0.35 | recall@0.45 | confuser mean | conf>=0.35 | neg FPR@0.35 | AUC |")
    print("| --- | --- | --- | --- | --- | --- | --- | --- | --- |")
    for r in results:
        print(f"| {r['variant']} | {r['params']} | {r['arena_kb']:.1f} | {r['rec35']*100:.1f}% | {r['rec45']*100:.1f}% | {r['conf_mean']:.3f} | {r['conf35']*100:.1f}% | {r['neg_fpr35']*100:.1f}% | {r['auc']:.4f} |")
    print("=" * 70 + "\n")
    return results


def sweep_decision_modes(model_l1, model_l2, ws_val, streams_fp,
                         target_fp_per_hour=1.0, target_recall_e2e=0.95):
    """Свип по всем 5 модам принятия решений детектора wake word (T129 §5.2)."""
    p1_val = predict(model_l1, ws_val.X_l1)
    p2_val = predict(model_l2, ws_val.X_l2)
    y_val = (ws_val.y == 1.0)

    # Кандидаты на continuous фоне
    bg_p1_035, bg_p2_035, bg_hours = extract_stream_candidates(streams_fp, 0.35)
    bg_cascade_cands = {}
    for th1 in (0.35, 0.40, 0.45):
        bg_cascade_cands[th1] = extract_stream_candidates(streams_fp, th1)

    # 0. HARD_CASCADE
    cascade_rows = []
    for th1 in (0.35, 0.40, 0.45):
        cands_p1, cands_p2, chours = bg_cascade_cands[th1]
        for th2 in (0.50, 0.65, 0.70, 0.75, 0.80, 0.85, 0.90, 0.95, 0.98):
            cfg = {"th_l1_nom": th1, "th_l2_nom": th2, "th_l1_invoke": th1, "th_floor": 0.65}
            ok_val = eval_decision_vector(p1_val, p2_val, 0, cfg)
            rec = float(np.mean(ok_val[y_val])) if np.any(y_val) else 0.0
            fpr = float(np.mean(ok_val[~y_val])) if np.any(~y_val) else 0.0
            conf = int(np.sum(eval_decision_vector(cands_p1, cands_p2, 0, cfg)))
            fp_h = conf / chours if chours > 0 else 0.0
            cascade_rows.append({
                "mode": 0, "mode_name": "cascade", "cond": f"L1>={th1:.2f} & L2>={th2:.2f}",
                "cfg": cfg, "recall_e2e": rec, "val_fpr": fpr,
                "confirmed": conf, "fp_per_hour": fp_h,
                "th_l1_nom": th1, "th_l2_nom": th2, "th_l1_invoke": th1, "th_floor": 0.65,
                "combo_th": 0.0, "dynamic_k": 2.0, "dynamic_min": 0.70, "dynamic_max": 0.92
            })

    # 1. ADDITIVE
    additive_rows = []
    for floor in (0.50, 0.60, 0.65, 0.70):
        for combo in (0.90, 1.00, 1.10, 1.20, 1.25, 1.30, 1.35, 1.40, 1.45, 1.50, 1.60):
            cfg = {"th_l1_invoke": 0.35, "th_floor": floor, "combo_th": combo, "th_l1_nom": 0.45, "th_l2_nom": 0.80}
            ok_val = eval_decision_vector(p1_val, p2_val, 1, cfg)
            rec = float(np.mean(ok_val[y_val])) if np.any(y_val) else 0.0
            fpr = float(np.mean(ok_val[~y_val])) if np.any(~y_val) else 0.0
            conf = int(np.sum(eval_decision_vector(bg_p1_035, bg_p2_035, 1, cfg)))
            fp_h = conf / bg_hours if bg_hours > 0 else 0.0
            additive_rows.append({
                "mode": 1, "mode_name": "additive", "cond": f"L2>={floor:.2f} & L1+L2>={combo:.2f}",
                "cfg": cfg, "recall_e2e": rec, "val_fpr": fpr,
                "confirmed": conf, "fp_per_hour": fp_h,
                "th_l1_nom": 0.45, "th_l2_nom": 0.80, "th_l1_invoke": 0.35, "th_floor": floor,
                "combo_th": combo, "dynamic_k": 2.0, "dynamic_min": 0.70, "dynamic_max": 0.92
            })

    # 2. MULTIPLICATIVE
    mult_rows = []
    for floor in (0.50, 0.60, 0.65, 0.70):
        for combo in (0.25, 0.30, 0.35, 0.40, 0.45, 0.50, 0.55, 0.60, 0.65, 0.70, 0.75, 0.80):
            cfg = {"th_l1_invoke": 0.35, "th_floor": floor, "combo_th": combo, "th_l1_nom": 0.45, "th_l2_nom": 0.80}
            ok_val = eval_decision_vector(p1_val, p2_val, 2, cfg)
            rec = float(np.mean(ok_val[y_val])) if np.any(y_val) else 0.0
            fpr = float(np.mean(ok_val[~y_val])) if np.any(~y_val) else 0.0
            conf = int(np.sum(eval_decision_vector(bg_p1_035, bg_p2_035, 2, cfg)))
            fp_h = conf / bg_hours if bg_hours > 0 else 0.0
            mult_rows.append({
                "mode": 2, "mode_name": "mult", "cond": f"L2>={floor:.2f} & L1*L2>={combo:.2f}",
                "cfg": cfg, "recall_e2e": rec, "val_fpr": fpr,
                "confirmed": conf, "fp_per_hour": fp_h,
                "th_l1_nom": 0.45, "th_l2_nom": 0.80, "th_l1_invoke": 0.35, "th_floor": floor,
                "combo_th": combo, "dynamic_k": 2.0, "dynamic_min": 0.70, "dynamic_max": 0.92
            })

    # 3. MARGIN_RATIO
    margin_rows = []
    for floor in (0.50, 0.60, 0.65, 0.70):
        for combo in (0.70, 0.80, 0.90, 1.00, 1.10, 1.15, 1.20, 1.25, 1.30, 1.40):
            cfg = {"th_l1_invoke": 0.35, "th_l1_nom": 0.45, "th_l2_nom": 0.80, "th_floor": floor, "combo_th": combo}
            ok_val = eval_decision_vector(p1_val, p2_val, 3, cfg)
            rec = float(np.mean(ok_val[y_val])) if np.any(y_val) else 0.0
            fpr = float(np.mean(ok_val[~y_val])) if np.any(~y_val) else 0.0
            conf = int(np.sum(eval_decision_vector(bg_p1_035, bg_p2_035, 3, cfg)))
            fp_h = conf / bg_hours if bg_hours > 0 else 0.0
            margin_rows.append({
                "mode": 3, "mode_name": "margin", "cond": f"L2>={floor:.2f} & (L1/0.45)*(L2/0.80)>={combo:.2f}",
                "cfg": cfg, "recall_e2e": rec, "val_fpr": fpr,
                "confirmed": conf, "fp_per_hour": fp_h,
                "th_l1_nom": 0.45, "th_l2_nom": 0.80, "th_l1_invoke": 0.35, "th_floor": floor,
                "combo_th": combo, "dynamic_k": 2.0, "dynamic_min": 0.70, "dynamic_max": 0.92
            })

    # 4. DYNAMIC_THRESHOLD
    dynamic_rows = []
    for floor in (0.60, 0.65, 0.70):
        for th2_nom in (0.75, 0.80, 0.85, 0.90):
            for k in (1.0, 1.5, 2.0, 2.5, 3.0):
                cfg = {"th_l1_invoke": 0.35, "th_floor": floor, "th_l2_nom": th2_nom,
                       "dynamic_k": k, "dynamic_min": 0.70, "dynamic_max": 0.92, "th_l1_nom": 0.45}
                ok_val = eval_decision_vector(p1_val, p2_val, 4, cfg)
                rec = float(np.mean(ok_val[y_val])) if np.any(y_val) else 0.0
                fpr = float(np.mean(ok_val[~y_val])) if np.any(~y_val) else 0.0
                conf = int(np.sum(eval_decision_vector(bg_p1_035, bg_p2_035, 4, cfg)))
                fp_h = conf / bg_hours if bg_hours > 0 else 0.0
                dynamic_rows.append({
                    "mode": 4, "mode_name": "dynamic", "cond": f"L2>={floor:.2f} & dyn(k={k:.1f},th2={th2_nom:.2f})",
                    "cfg": cfg, "recall_e2e": rec, "val_fpr": fpr,
                    "confirmed": conf, "fp_per_hour": fp_h,
                    "th_l1_nom": 0.45, "th_l2_nom": th2_nom, "th_l1_invoke": 0.35, "th_floor": floor,
                    "combo_th": 0.0, "dynamic_k": k, "dynamic_min": 0.70, "dynamic_max": 0.92,
                    "tau1": 0.0, "tau2": 1.386, "alpha": 0.40
                })

    # 5. LOGIT_BONUS (T130)
    logit_bonus_rows = []
    for floor in (0.60, 0.65, 0.70):
        for tau1 in (-0.5, 0.0, 0.5):
            for tau2 in (1.0, 1.2, 1.386, 1.6, 1.8, 2.0):
                for alpha in (0.2, 0.3, 0.4, 0.5, 0.6):
                    cfg = {"th_l1_invoke": 0.35, "th_floor": floor, "tau1": tau1, "tau2": tau2, "alpha": alpha,
                           "th_l1_nom": 0.45, "th_l2_nom": 0.80}
                    ok_val = eval_decision_vector(p1_val, p2_val, 5, cfg)
                    rec = float(np.mean(ok_val[y_val])) if np.any(y_val) else 0.0
                    fpr = float(np.mean(ok_val[~y_val])) if np.any(~y_val) else 0.0
                    conf = int(np.sum(eval_decision_vector(bg_p1_035, bg_p2_035, 5, cfg)))
                    fp_h = conf / bg_hours if bg_hours > 0 else 0.0
                    logit_bonus_rows.append({
                        "mode": 5, "mode_name": "logit_bonus",
                        "cond": f"L2>={floor:.2f} & z1>={tau1:.1f} & z2+{alpha:.1f}*(z1-{tau1:.1f})>={tau2:.2f}",
                        "cfg": cfg, "recall_e2e": rec, "val_fpr": fpr,
                        "confirmed": conf, "fp_per_hour": fp_h,
                        "th_l1_nom": 0.45, "th_l2_nom": 0.80, "th_l1_invoke": 0.35, "th_floor": floor,
                        "combo_th": 0.0, "dynamic_k": 2.0, "dynamic_min": 0.70, "dynamic_max": 0.92,
                        "tau1": tau1, "tau2": tau2, "alpha": alpha
                    })

    all_mode_rows = [cascade_rows, additive_rows, mult_rows, margin_rows, dynamic_rows, logit_bonus_rows]

    # Для каждого режима отбираем лучшую точку
    best_by_mode = []
    alternatives = []
    for m_idx, rows in enumerate(all_mode_rows):
        ok_fp = [r for r in rows if r["fp_per_hour"] <= target_fp_per_hour]
        if ok_fp:
            best_r = max(ok_fp, key=lambda r: (round(r["recall_e2e"], 4), -r["fp_per_hour"], -r["val_fpr"]))
        else:
            best_r = min(rows, key=lambda r: (r["fp_per_hour"], -r["recall_e2e"]))
        best_by_mode.append(best_r)
        alternatives.append(best_r)

    # Выбор среди всех режимов (§5.2 п.3-4)
    # Проверяем, есть ли комбо-моды (индексы 1..len), удержавшие FP/час <= target_fp_per_hour
    combo_ok = [best_by_mode[i] for i in range(1, len(best_by_mode)) if best_by_mode[i]["fp_per_hour"] <= target_fp_per_hour]
    cascade_best = best_by_mode[0]

    if not combo_ok:
        # Автоматический откат на HARD_CASCADE
        chosen = dict(cascade_best)
        chosen["fallback"] = True
        chosen["fallback_reason"] = "Ни одна комбо-мода не удержала FP/час <= 1.0 на continuous фоне"
    else:
        # Среди подходящих режимов выбираем максимальный recall
        all_ok = [r for r in best_by_mode if r["fp_per_hour"] <= target_fp_per_hour]
        # При равенстве recall — преимущество более простой моде
        chosen = max(all_ok, key=lambda r: (round(r["recall_e2e"], 4), -r["fp_per_hour"], -r["mode"]))
        chosen = dict(chosen)
        chosen["fallback"] = (chosen["mode"] == 0)
        chosen["fallback_reason"] = ""

    return {
        "chosen": chosen,
        "alternatives": alternatives,
        "best_by_mode": best_by_mode
    }


def compute_combo_metrics(ws_val, streams_bg, op, model_l1, model_l2):
    """Вычисляет сводные комбо-метрики (обратная совместимость с T128)."""
    return sweep_decision_modes(model_l1, model_l2, ws_val, streams_bg)


def pct(v):
    return "—" if v is None else f"{v * 100:.2f} %"


def fmt_fp(v):
    return "—" if v is None else f"{v:.2f}"


def fmt_auc(v):
    return "—" if v is None else f"{v:.4f}"


def band_table(curve, band, target_fp_per_hour):
    """По каждой точке полосы L1 — лучшая по recall e2e строка при FP/час в цели.

    Нужна, чтобы в отчёте были видны ВСЕ точки полосы спеки §6, а не только
    выбранная: иначе нельзя понять, дорого ли сужение полосы стоило.
    """
    by_th = {}
    for r in curve:
        by_th.setdefault(r["th_l1"], []).append(r)
    out = []
    for th1 in sorted(by_th):
        rows = by_th[th1]
        ok = [r for r in rows
              if r["fp_per_hour"] is not None
              and r["fp_per_hour"] <= target_fp_per_hour]
        if ok:
            best = max(ok, key=lambda r: (r["recall_e2e"], -r["fp_per_hour"]))
            out.append({"th_l1": th1, "th_l2": best["th_l2"],
                        "recall_l1": best["recall_l1"],
                        "recall_e2e": best["recall_e2e"],
                        "fp_per_hour": best["fp_per_hour"],
                        "fp_per_hour_station_day": best.get("fp_per_hour_alt"),
                        "in_target": True})
        else:
            def _fp(r):
                return float("inf") if r["fp_per_hour"] is None else r["fp_per_hour"]
            best = min(rows, key=lambda r: (_fp(r), -(r["recall_e2e"] or 0.0)))
            out.append({"th_l1": th1, "th_l2": best["th_l2"],
                        "recall_l1": best["recall_l1"],
                        "recall_e2e": best["recall_e2e"],
                        "fp_per_hour": best["fp_per_hour"],
                        "fp_per_hour_station_day": best.get("fp_per_hour_alt"),
                        "in_target": False})
    return out


def build_report(ctx):
    """Собирает report.md из уже посчитанных чисел. Ничего не пересчитывает."""
    st = ctx["stats"]
    info = ctx["info"]
    op = ctx["op"]
    rep = []
    add = rep.append

    add("# T112 П1 — отчёт тренера двухуровневого wake word\n")
    add(f"Сгенерирован `tools/train_wake_pair.py` "
        f"({time.strftime('%Y-%m-%d %H:%M:%S')}), "
        f"режим: {'короткий (--quick)' if ctx['quick'] else 'полный'}, "
        f"seed {ctx['seed']}, torch {torch.__version__}, numpy {np.__version__}.\n")
    add(f"Данные: `{ctx.get('dataset_dir', '—')}`.\n")
    add("Все артефакты — в `_scratch/wake-t112/`; исходники данных "
        "(`/srv/files/wake`, станционный архив, база Kouki) только читались.\n")

    add("## 1. Что обучено\n")
    add("| уровень | вход | параметров | веса INT8, байт | заголовок | арена, float / КБ |\n"
        "| --- | --- | --- | --- | --- | --- |")
    for lvl in ("l1", "l2"):
        i = info[lvl]
        frames = L1_FRAMES if lvl == "l1" else NUM_FRAMES
        mels = L1_MELS if lvl == "l1" else N_MELS
        add(f"| {lvl.upper()} | {frames}x{mels} | {i['n_params_torch']} | "
            f"{i['model_len']} | `{os.path.basename(i['path'])}` | "
            f"{i['arena_floats']} / {i['arena_kb']:.1f} КБ |")
    add("")
    add("Ограничение спеки: L1 <= 20 000 параметров — "
        f"{'выполнено' if info['l1']['n_params_torch'] <= 20000 else 'НАРУШЕНО'} "
        f"({info['l1']['n_params_torch']}). "
        "Суммарный бюджет образа (+220 КБ) проверяет П2 на сборке.\n")

    add("## 2. Метрики при выбранных порогах\n")
    fp_name = ctx.get("fp_stream", "heldout_bg")
    fp_min = ctx.get("fp_minutes") or 0.0
    fp_res = ctx.get("fp_resolution")
    fp_label = ("FP/час на непрерывном held-out фоне"
                if fp_name == "heldout_bg" else
                "FP/час на станционном выдержанном дне")
    add("| метрика | значение | цель §6 | статус |\n| --- | --- | --- | --- |")
    add(f"| recall L1 | {pct(op['recall_l1'])} | >= 98 % | "
        f"{'да' if op['met_recall_l1'] else 'НЕТ'} |")
    add(f"| recall end-to-end (предварительно) | {pct(op['recall_e2e'])} | >= 95 % | "
        f"{'да' if op['met_recall_e2e'] else 'НЕТ'} |")
    add(f"| {fp_label} | {fmt_fp(op['fp_per_hour'])} | <= "
        f"{ctx.get('target_fp_per_hour', 1.0):.1f} | "
        f"{'да' if op['met_fp'] else 'НЕТ'} |")
    if op.get("fp_per_hour_station_day") is not None:
        sd_note = ("точку не различает, НЕ метрика цели"
                   if fp_name == "heldout_bg" else "источник выбора точки")
        add(f"| FP/час на станционном выдержанном дне (справочно) | "
            f"{fmt_fp(op['fp_per_hour_station_day'])} | — | {sd_note} |")
    add(f"| FPR end-to-end на val-негативах (санитарный) | {pct(op.get('val_fpr'))} | "
        f"<= {MAX_VAL_FPR * 100:.0f} % | {'да' if op.get('met_val_fpr') else 'НЕТ'} |")
    if fp_res is not None:
        add("")
        add(f"**Разрешение замера FP/час:** фон {fp_min:.1f} мин ⇒ одно ложное "
            f"подтверждение = **{fp_res:.2f}/час**. Цель "
            f"{ctx.get('target_fp_per_hour', 1.0):.1f}/час "
            + ("проверяема на этих данных (одно ложное уже выводит за цель).\n"
               if fp_res <= ctx.get("target_fp_per_hour", 1.0) else
               "на этих данных СТРОГО не проверяема: ноль ложных ещё не "
               "доказывает соответствие цели.\n"))
    band = ctx["l1_band"]
    th1_pct = op["th_l1"] * 100.0
    th2_pct = None if op["th_l2"] is None else op["th_l2"] * 100.0
    add(f"\nВыбранная точка: **L1 >= {op['th_l1']:.2f} ({th1_pct:.0f} %)**, "
        + (f"**L2 >= {op['th_l2']:.2f} ({th2_pct:.0f} %)** " if th2_pct is not None
           else "")
        + "(доля вероятности; прошивка сравнивает проценты, §7).\n")
    add(f"Полоса поиска порога L1: {band[0] * 100:.0f}—{band[1] * 100:.0f} % "
        f"(спека §6, стр. 130) — точка вне полосы не ищется.\n")
    if not (op["met_recall_l1"] and op["met_recall_e2e"] and op["met_fp"]):
        add("**Цели достигнуты не все.** Пороги не подгонялись под цифры: ниже "
            "показаны честные кривые, по которым видно, где предел датасета.\n")

    add("### 2.1. Разбивка по источникам и split (val)\n")
    add("| источник | позитивов | негативов | recall L1 | recall e2e | FPR L1 | FPR e2e | AUC L1 | AUC e2e |\n"
        "| --- | --- | --- | --- | --- | --- | --- | --- | --- |")
    r = ctx["val_metrics"]
    srcs = r.get("per_source", {})
    r_all = r.get("all", {})
    add(f"| все | {r_all.get('pos')} | {r_all.get('neg')} | "
        f"{pct(r_all.get('l1_recall'))} | {pct(r_all.get('e2e_recall'))} | "
        f"{pct(r_all.get('l1_fpr'))} | {pct(r_all.get('e2e_fpr'))} | "
        f"{fmt_auc(r_all.get('l1_auc'))} | {fmt_auc(r_all.get('e2e_auc'))} |")
    for src in ("raw", "augmented", "station"):
        if src in srcs:
            s = srcs[src]
            add(f"| {src} | {s['pos']} | {s['neg']} | {pct(s['l1_recall'])} | "
                f"{pct(s['e2e_recall'])} | {pct(s['l1_fpr'])} | — | — | — |")
    pc = r.get("per_class", {})
    if pc:
        add("\nРазбивка негативов по классам — видно, что именно срабатывает "
            "(цена ошибки на конфузере другая, чем на тишине):\n")
        add("| класс | негативов | FPR L1 | FPR e2e | AUC e2e (класс против позитивов) |\n"
            "| --- | --- | --- | --- | --- |")
        for cls, v in pc.items():
            add(f"| {cls} | {v['neg']} | {pct(v['l1_fpr'])} | {pct(v['e2e_fpr'])} | "
                f"{fmt_auc(v.get('e2e_auc'))} |")
        add("\nAUC не зависит от порога: высокая AUC при плохом FPR значит «порог "
            "стоит не там», низкая AUC — «модель не различает эти классы».\n")
    add("")
    if ctx.get("holdout_metrics"):
        hm = ctx["holdout_metrics"]
        h = hm.get("all", {})
        add(f"### 2.2. Выдержанный станционный день ({', '.join(ctx['holdout_days'])})\n")
        add(f"Окон: {h.get('pos')} позитивов, {h.get('neg')} негативов. "
            f"recall e2e {pct(h.get('e2e_recall'))}, FPR {pct(h.get('e2e_fpr'))}.\n")
        ev = ctx["holdout_stream"]
        add(f"Непрерывный прогон: {ev['seconds'] / 60:.1f} мин, "
            f"{ev['steps']} окон, кандидатов L1 {ev['candidates']}, "
            f"подтверждено L2 {ev['confirmed']}, отменено {ev['rejected']}, "
            f"FP/час {ev['fp_per_hour']:.2f}.\n")

    cands = ctx.get("candidates_holdout") or []
    if cands:
        add("### 2.3. Где срабатывал детектор на выдержанном дне\n")
        add("| день | файл | t, с | L1 | L2 | подтверждён |\n| --- | --- | --- | --- | --- | --- |")
        for c in cands[:25]:
            add(f"| {c['day']} | `{c['file']}` | {c['t']:.2f} | {c['l1']:.3f} | "
                f"{c['l2']:.3f} | {'да' if c['confirmed'] else 'нет'} |")
        add(f"\nВсего кандидатов L1: {len(cands)} (в таблице до 25, отсортированы по L2).\n")

    add("## 3. Кривые порогов\n")
    src_main = ("по непрерывному held-out фону"
                if ctx.get("fp_stream") == "heldout_bg" else "по станционному дню")
    src_alt = ("по станционному дню"
               if ctx.get("fp_stream") == "heldout_bg" else "по held-out фону")
    add(f"Сетка: L1 x L2. recall — на val. FP/час — двумя колонками: "
        f"**{src_main}** (по нему выбирается точка, это метрика цели §6) и "
        f"справочно {src_alt}. Колонки расходятся сильно — именно поэтому "
        f"выбор точки по короткому дню был ошибкой.\n")
    add("| L1 порог | L2 порог | recall L1 | recall e2e | FPR val | "
        "FP/час фон | FP/час длинные | FP/час короткие | подтверждено (фон) | "
        "FP/час станц. день | подтверждено (день) |\n"
        "| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |")
    for row in ctx["curve"]:
        th2 = "—" if row["th_l2"] is None else f"{row['th_l2']:.2f}"
        add(f"| {row['th_l1']:.2f} | {th2} | {pct(row['recall_l1'])} | "
            f"{pct(row['recall_e2e'])} | {pct(row.get('val_fpr'))} | "
            f"{fmt_fp(row['fp_per_hour'])} | {fmt_fp(row.get('fp_long'))} | "
            f"{fmt_fp(row.get('fp_short'))} | "
            f"{row.get('confirmed')} | "
            f"{fmt_fp(row.get('fp_per_hour_alt'))} | {row.get('confirmed_alt')} |")
    add("")
    reach = ctx.get("fp_reach")
    if reach:
        add(f"Достижимость цели {reach['target']:.1f}/час на "
            f"{'фоне' if reach['fp_stream'] == 'heldout_bg' else 'дне'} "
            f"({reach['minutes']:.1f} мин, разрешение {reach['resolution']:.2f}/час): ")
        if reach["reachable"]:
            add(f"**достижима**, точек в цели {reach['reachable_points']}, "
                f"минимальный порог L2 в цели {reach['reachable_min_th_l2']:.2f}.\n")
        else:
            add(f"**недостижима ни в одной точке сетки.** Минимум — "
                f"{fmt_fp(reach['min_fp'])}/час при L1 {reach['min_fp_th_l1']:.2f} "
                f"/ L2 {reach['min_fp_th_l2']:.2f}, подтверждений "
                f"{reach['min_fp_confirmed']}, recall e2e там "
                f"{pct(reach['min_fp_recall_e2e'])}. Поднимать L2 дальше — значит "
                f"резать recall, не решая задачу: порог не устраняет причину, "
                f"а маскирует её ценой живых срабатываний.\n")

    add("### 3.1. Точки полосы L1 по отдельности\n")
    add("Для каждой точки полосы — лучшая строка при FP/час в цели (иначе — "
        "минимальный FP/час). Видно цену сужения полосы. FP/час — по тому же "
        "стриму, что и в §3 (метрика цели).\n")
    add("| L1, % | L1, доля | L2, доля | recall L1 | recall e2e | FP/час | "
        "FP/час станц. день | FP/час в цели |\n"
        "| --- | --- | --- | --- | --- | --- | --- | --- |")
    for row in ctx["band_rows"]:
        add(f"| {row['th_l1'] * 100:.0f} | {row['th_l1']:.2f} | {row['th_l2']:.2f} | "
            f"{pct(row['recall_l1'])} | {pct(row['recall_e2e'])} | "
            f"{fmt_fp(row['fp_per_hour'])} | "
            f"{fmt_fp(row.get('fp_per_hour_station_day'))} | "
            f"{'да' if row['in_target'] else 'нет'} |")
    add("")

    
    dec = ctx.get("decision")
    if dec:
        add("### 3.2. Мульти-модовая политика принятия решений (T129)\n")
        add("Сравнение всех 5 режимов принятия решений на val и continuous held-out фоне:\n")
        add("| режим | условие / параметры | recall e2e (val) | FPR val | подтверждено (фон) | FP/час (фон) | статус |\n"
            "| --- | --- | --- | --- | --- | --- | --- |")
        ch = dec.get("chosen", {})
        for alt in dec.get("alternatives", []):
            is_chosen = (alt["mode"] == ch.get("mode") and not ch.get("fallback")) or \
                        (alt["mode"] == 0 and ch.get("fallback"))
            status = "**ВЫБРАН**" if is_chosen else ("откат" if alt["mode"] == 0 and ch.get("fallback") else "альтернатива")
            add(f"| `{alt['mode_name']}` | `{alt['cond']}` | {pct(alt['recall_e2e'])} | {pct(alt['val_fpr'])} | {alt.get('confirmed', 0)} | {fmt_fp(alt['fp_per_hour'])} | {status} |")
        add("")
        if ch.get("fallback"):
            add(f"> **Внимание (Fallback):** Ни одна комбо-мода не удержала FP/час <= {ctx.get('target_fp_per_hour', 1.0):.1f}. "
                f"Выполнен автоматический откат на режим `HARD_CASCADE` с порогами L1={ch.get('th_l1_nom', 0.45):.2f}, L2={ch.get('th_l2_nom', 0.80):.2f}.\n")
        else:
            add(f"**Выбор тренера:** `{ch.get('mode_name')}` (порог {ch.get('combo_th', 0.55):.2f}, санитарный floor {ch.get('th_floor', 0.65):.2f}, "
                f"recall e2e {pct(ch.get('recall_e2e'))}, FP/час {fmt_fp(ch.get('fp_per_hour'))}).\n")

    add("## 4. Состав датасета\n")
    add("| класс | raw | augmented | station |\n| --- | --- | --- | --- |")
    for cls in ("positive", "negative", "confuser"):
        n_st = sum(1 for it in ctx["items"]
                   if it.source == "station" and it.cls == cls and it.used)
        add(f"| {cls} | {st['raw'][cls]} | {st['augmented'][cls]} | {n_st} |")
    add(f"\nОкон в обучении L2: {ctx['counts']['train_l2']} "
        f"(позитивов {ctx['counts']['train_pos']}), "
        f"в валидации: {ctx['counts']['val_l2']} "
        f"(позитивов {ctx['counts']['val_pos']}).\n")
    add(f"Split по `base`: train bases {len(st['train_bases'])}, "
        f"val bases {len(st['val_bases'])}, "
        f"`intersection(train_bases, val_bases) = "
        f"{len(set(st['train_bases']) & set(st['val_bases']))}` (обязан быть 0).\n")
    add(f"Выдержанные дни (не участвуют в обучении): "
        f"{', '.join(ctx['holdout_days'])} "
        f"({ctx['holdout_minutes']:.1f} мин).\n")

    # ---- §4.1—4.5 постановки П5а ---------------------------------------
    lc = ctx.get("l1_label_counts") or {}
    lr = ctx.get("long_raw") or {}
    e1 = ctx.get("err_l1") or {}
    e2 = ctx.get("err_l2") or {}
    li = ctx.get("l2_info") or {}
    bgs = ctx.get("heldout_bg_stream")
    add("### 4.1. Разметка по уровням — разные выборки, а не одна на двоих\n")
    add("Смысл двух уровней (формулировка человека): «для l1 confusers это скорее "
        "позитивы, а для l2 шум и дальняя речь — по большей части лишние данные». "
        "Поэтому метки РАЗНЫЕ, и модели учатся не на одном `y`, как раньше.\n")
    add("| уровень | позитив | негатив | правило |\n| --- | --- | --- | --- |")
    add(f"| L1 (`ws.y_l1`) | {lc.get('pos')} | {lc.get('neg')} | "
        f"`y=1` для positive И confuser, `y=0` для negative |")
    add(f"| L2 (`ws.y`) | {lc.get('l2_pos')} | {lc.get('l2_neg')} | "
        f"`y=1` только positive, `y=0` для confuser и negative |")
    add("")
    add(f"Окон, проходящих энергогейт прошивки: позитивов L1 {lc.get('gate_pos')}, "
        f"негативов L1 {lc.get('gate_neg')} (остальные тихие — их прошивка не "
        f"инференсит вообще, `app_wake.cpp:602`).\n")
    add("Метрики классов при этом остались «positive vs rest»: `recall_at` считает "
        "recall по `ws.y` (L2-метка), а FPR разбит по `class` (negative/confuser) — "
        "иначе рост recall L1 за счёт конфузеров выглядел бы как улучшение, "
        "которым он не является.\n")

    add("### 4.2. Скользящие окна для длинных raw-файлов\n")
    add(f"Файлы длиннее `LONG_RAW_SEC = {lr.get('threshold_sec', LONG_RAW_SEC):.0f} с` "
        f"идут скользящими окнами с шагом {lr.get('stride_sec', LONG_RAW_STRIDE_SEC):.1f} с "
        f"и энергогейтом {ENERGY_GATE_PEAK}/32768, с капом "
        f"`--long-raw-cap {lr.get('cap', '—')}`. Короткие файлы (все позитивы и "
        f"конфузеры — 4 с) идут ПРЕЖНИМ путём (`place_in_window` + `reps` "
        f"аугментаций).\n")
    add("| что | значение |\n| --- | --- |")
    add(f"| длинных raw-файлов в датасете | {lr.get('files_total')} |")
    add(f"| из них в train | {lr.get('files_train')} "
        f"({(lr.get('seconds_train') or 0) / 60:.1f} мин) |")
    add(f"| окон из них в train | {lr.get('windows_train')} |")
    add(f"| отсеяно энергогейтом | {lr.get('gated_out_train')} |")
    add("")
    add("До правки длинный raw-файл давал 4 окна (`variants_per_raw // 3` для "
        "негатива) со случайным смещением: 20-минутный фон — 4 окна из 5992 "
        "возможных при шаге 0.5 с, то есть 0.07 % его содержимого. Теперь длинные "
        f"файлы идут скользящими окнами ({lr.get('files_train')} файлов в train → "
        f"{lr.get('windows_train')} окон), а 20-минутный фон целиком вынесен в "
        f"held-out (см. §4.5) и в обучение не попадает ни одним окном.\n")
    lrm = ctx.get("long_raw_meta") or []
    if lrm:
        add(f"Файлы: {', '.join('`' + n + '`' for n in lrm)}.\n")

    add("### 4.3. Порог hard-negatives = рабочему порогу L1\n")
    add(f"`mine_hard_negatives` вызывается с `--th-hard {ctx.get('th_hard'):.2f}` "
        f"(было 0.15). Рабочий порог L1 — 0.35 (полоса спеки §6 0,35—0,45, "
        f"дефолт прошивки §7 — 45 %): судья обязан учиться ровно на том потоке "
        f"кандидатов, который его ждёт на плате, а не на более широком (0.15), "
        f"которого в бою не бывает.\n")
    add("| что | значение |\n| --- | --- |")
    add(f"| порог `th_hard` | {li.get('th_hard', ctx.get('th_hard')):.2f} |")
    add(f"| позитивов L2 в наборе | {li.get('pos')} |")
    add(f"| hard-негативов (L1 >= порога) | {li.get('hard')} |")
    add(f"| easy-негативов (L1 < порога) | {li.get('easy')} |")
    add(f"| доля негативов, прошедших L1 | "
        f"{(li.get('hard_share') or 0) * 100:.1f} % |")
    add("")

    add("### 4.4. Вес по ошибкам (детерминированный `np.repeat`)\n")
    add(f"`--err-repeat {ctx.get('err_repeat')}` (1 или 0 — выключено), "
        f"`--err-th-l2 {ctx.get('err_th_l2'):.2f}`. Окна, на которых модель "
        f"ошибается (негатив с скором выше порога), повторяются в обучении; "
        f"порог пробного прогона L1 совпадает с `--th-hard`. Реализация — "
        f"`np.repeat` от фиксированных индексов, НЕ `WeightedRandomSampler`: "
        f"сэмплер тянет индексы случайно каждую эпоху и ломает воспроизводимость.\n")
    add("| уровень | ошибок выше порога | негативов выше гейта | добавлено копий | "
        "окон до → после | доля ошибок до → после |\n| --- | --- | --- | --- | --- | --- |")
    for name, e, th_label in (("L1", e1, ctx.get("th_hard")),
                              ("L2", e2, ctx.get("err_th_l2"))):
        before = e.get("train_rows_before", ctx["counts"]["train_l2"])
        after = e.get("train_rows_after", ctx["counts"]["train_l2"])
        share_b = e.get("err_share_before")
        share_a = e.get("err_share_after")
        add(f"| {name} | {e.get('pass', 0)} | {e.get('gate_neg', '—')} | "
            f"{e.get('copies', 0)} | {before} → {after} | "
            f"{'—' if share_b is None else f'{share_b * 100:.2f} %'} → "
            f"{'—' if share_a is None else f'{share_a * 100:.2f} %'} |")
    add("")
    add("Повторяются ТОЛЬКО окна, проходящие энергогейт: тихие окна прошивка не "
        "инференсит, учить на них — значит учить модель на входах, которых на "
        "плате не бывает. Поэтому же доля ошибок считается от негативов выше "
        "гейта, а не от всех.\n")

    add("### 4.5. Held-out фон для честного FP/час\n")
    add(f"Фон длиннее `HELDOUT_BG_SEC = {HELDOUT_BG_SEC / 60:.0f} мин` из "
        f"`raw/negative` получает `split=heldout_bg` и в обучение не попадает ни "
        f"одним окном. Плюс `--heldout-bg-dir` — для отдельного каталога фона.\n")
    add("| что | значение |\n| --- | --- |")
    add(f"| файлов held-out фона | {ctx.get('heldout_bg_files')} |")
    add(f"| длительность | {(ctx.get('heldout_bg_minutes') or 0):.1f} мин |")
    if bgs is not None:
        add(f"| подтверждений на нём | {bgs['confirmed']} |")
        add(f"| кандидатов L1 | {bgs['candidates']} |")
        add(f"| FP/час | {bgs['fp_per_hour']:.2f} |")
        bg_hours = max(bgs["seconds"] / 3600.0, 1e-9)
        add(f"| разрешение (одно ложное =) | {1.0 / bg_hours:.2f}/час |")
    else:
        add("| подтверждений на нём | — (фон не найден) |")
    add("")
    if bgs is not None:
        bg_hours = max(bgs["seconds"] / 3600.0, 1e-9)
        need_h = 1.0 / max(ctx.get("target_fp_per_hour") or 1.0, 1e-9)
        if bg_hours < need_h:
            add(f"**Оговорка о разрешении.** {bgs['seconds'] / 60:.1f} мин фона — "
                f"это ОДНО ложное подтверждение = {1.0 / bg_hours:.1f}/час. Цель "
                f"§6 «<= 1/час» требует минимум {need_h * 60:.0f} мин (лучше 5–10 ч) "
                f"непрерывного фона; сейчас {bg_hours:.2f} ч. Число выше — факт, "
                f"но не доказательство соответствия цели: на таком разрешении "
                f"«0 ложных» неотличимо от «1 ложное за полтора часа».\n")
    add("Станционный выдержанный день остаётся отдельной метрикой (см. §2.2): "
        "это записи по кнопке/слову, а не непрерывный фон, и FP/час по ним "
        "нельзя выдавать за измерение на ТВ-потоке.\n")
    bgd = ctx.get("heldout_bg_by_duration")
    if bgd:
        add("#### 4.5.1. FP/час по длительности записи — это два разных режима\n")
        add(f"Фон неоднороден: длинные непрерывные записи (ТВ, среда, "
            f">{bgd['long_sec'] / 60:.0f} мин, {bgd['long_files']} файлов) и "
            f"короткие клипы (заставки, музыка, джинглы, {bgd['short_files']} "
            f"файлов). Среднее по всем смешивает их, а ведут себя они по-разному: "
            f"короткий клип начинается с тишины и резкой атаки, энергетический "
            f"фильтр прошивки такую атаку пропускает, и детектор триггерит чаще.\n")
        add("| класс записи | минут | кандидатов L1 | подтверждено | FP/час | "
            "доля подтверждений |\n| --- | --- | --- | --- | --- | --- |")
        total_conf = max(bgs["confirmed"], 1) if bgs else 1
        for key, name in (("long", f"длинные (>{bgd['long_sec'] / 60:.0f} мин)"),
                          ("short", "короткие клипы")):
            ev = bgd.get(key)
            if not ev:
                continue
            add(f"| {name} | {ev['seconds'] / 60:.1f} | {ev['candidates']} | "
                f"{ev['confirmed']} | {ev['fp_per_hour']:.2f} | "
                f"{ev['confirmed'] / total_conf * 100:.1f} % |")
        add("")
        add("Поэтому «FP/час на фоне» в §2/§3 — это среднее по этим двум режимам; "
            "для честного сравнения с непрерывным ТВ-потоком смотреть строку "
            "«длинные», а короткие клипы — худший случай (смена контента, "
            "джинглы), и их тоже надо уметь не путать со словом.\n")

    # ---- §4.6 архитектура уровня 1 и шумовой замер (T112-П6а) -----------
    nz = ctx.get("noise_probe")
    b1 = ctx.get("budget_l1") or {}
    b2 = ctx.get("budget_l2") or {}
    add("### 4.6. Ёмкость уровня 1 и шумовой замер\n")
    add(f"Архитектура L1 в этом прогоне: **`{ctx.get('arch_l1', 'base')}`** — "
        f"{b1.get('params')} параметров, INT8 {b1.get('model_len_bytes')} байт, "
        f"арена {b1.get('arena_kb', 0):.1f} КБ (L2: {b2.get('params')} параметров, "
        f"арена {b2.get('arena_kb', 0):.1f} КБ; бюджет обеих арен — 250 КБ §6).\n")
    if nz:
        add(f"Отдельный замер на шумовых файлах фона "
            f"({', '.join(nz['files'])}, {nz['minutes']:.2f} мин) при фиксированном "
            f"L2 = {nz['th_l2']:.2f}: на шуме L1 уверенно выдаёт ~1.00, поэтому "
            f"именно эти файлы дают основную долю ложных, а общий FP/час "
            f"разбавляет их речью и музыкой.\n")
        add("| L1 порог | FP/час на шуме | кандидатов | подтверждено |\n"
            "| --- | --- | --- | --- |")
        for r in nz["rows"]:
            add(f"| {r['th_l1'] * 100:.0f} % | {r['fp_per_hour']:.2f} | "
                f"{r['candidates']} | {r['confirmed']} |")
        add("")
        add("**Оговорка.** Замер стоит на "
            f"{nz['minutes']:.2f} мин трёх файлов: одно подтверждение здесь — "
            f"{3600.0 / max(nz['minutes'] * 60.0, 1e-9):.0f}/час. То есть таблица "
            "показывает направление (растёт ёмкость — падает ли FP на шуме), "
            "а не финальные цифры; для финальных нужен полноценный срез шумов "
            "хотя бы на десятки минут.\n")
    else:
        add("Шумовой замер не посчитан: шумовых файлов нет в held-out фоне.\n")

    rows = ctx.get("bg_file_rows")
    if rows:
        hot = [r for r in rows if r["confirmed"] > 0]
        add(f"### 4.7. Где именно срабатывает детектор на фоне "
            f"(порог L1 {op['th_l1']:.2f} / L2 {op['th_l2']:.2f})\n")
        add(f"Файлов с подтверждениями: {len(hot)} из {len(rows)}. Это и есть "
            f"проверка переноса: если эффект держится на одном-двух файлах, "
            f"модель их запомнила; если молчат и невиданные — выучен класс.\n")
        add("| файл | мин | кандидатов | подтверждено | FP/час | max L1 | max L2 |\n"
            "| --- | --- | --- | --- | --- | --- | --- |")
        for r in rows:
            if r["confirmed"] == 0 and r["candidates"] == 0:
                continue
            add(f"| `{r['file']}` | {r['minutes']:.2f} | {r['candidates']} | "
                f"{r['confirmed']} | {r['fp_per_hour']:.1f} | "
                f"{r['max_l1']:.2f} | {r['max_l2']:.2f} |")
        add("")
        add("Файлы без единого кандидата L1 в таблицу не попали — их молчание "
            "видно по счётчику выше.\n")

    add("## 5. Расхождения со спекой (§5, §6.1) — фактическими числами\n")
    add("| что | спека | факт | как решено |\n| --- | --- | --- | --- |")
    add(f"| файлов в станционном архиве | 429 | {st['station_total']} | считаем по факту |")
    add(f"| дублей по sha256 | 79 | {st['station_dups']} | "
        f"оставлен первый по сортировке |")
    add(f"| уникальных записей | 350 | {st['station_total'] - st['station_dups']} | — |")
    add(f"| записей с транскриптом «похоже на слово» | 4 | {st['station_gin']} | "
        f"все ушли в ПОЗИТИВЫ (`source=station`), не в негативы |")
    add(f"| hard-negatives из потока (дин/джин/блин/гим/гиря/пин) | не считались | "
        f"{st['station_confuser']} | оставлены негативами, `class=confuser` |")
    add(f"| подстрока конфузера в обычном слове | — | {st['station_confuser_substring']} | "
        f"оставлены обычными негативами («родина», «поедин» — не конфузеры) |")
    add(f"| файлов короче 1 с | 3 | {st['station_short']} | выброшены |")
    add(f"| файлов с клиппингом > 5 % | 3 | {st['station_clipped']} | выброшены |")
    add(f"| файлов без транскрипта | — | {st['station_no_transcript']} | "
        f"негативы «речь без разметки» |")
    add(f"| осталось станционных записей | ≈ 350 | {st['station_kept']} | — |")
    add(f"| порог L1 | полоса 0,35—0,45 (§6) | выбран "
        f"{op['th_l1']:.2f} ({th1_pct:.0f} %) | поиск ограничен полосой "
        f"`--l1-band {band[0] * 100:.0f},{band[1] * 100:.0f}` |")
    add(f"| дефолты порогов §7 | 45 / 90 (%) | "
        f"{th1_pct:.0f} / {th2_pct:.0f} (%) | прошивка сравнивает проценты: "
        f"`prob*100 >= threshold`, поэтому доля 0,45 == дефолт 45 |")
    if op["th_l2"] is not None:
        at90 = [r for r in ctx["curve"] if abs(r["th_l1"] - op["th_l1"]) < 1e-9
                and r["th_l2"] is not None and abs(r["th_l2"] - 0.90) < 1e-9]
        if at90:
            r90 = at90[0]
            add(f"| порог L2 на дефолте §7 (90 %) | — | "
                f"выбран {th2_pct:.0f} %, на 90 % recall e2e "
                f"{pct(r90['recall_e2e'])}, FP/час {fmt_fp(r90['fp_per_hour'])} | "
                f"ниже порог — выше recall, но растёт FPR на val: на 90 % "
                f"`FPR val {pct(r90['val_fpr'])}`, на {th2_pct:.0f} % "
                f"`FPR val {pct(op['val_fpr'])}`. Решает кривая §3, а не дефолт |")
    add("")
    add("Все расхождения объясняются ростом архива после сборки спеки (13.11.2026 "
        "добавились записи). Фильтр §6.1 применён полностью, но классификация "
        "«похоже на слово» расширена: транскрипты «Эй, Гинн.»/«Рейгин»/«Шейгин»/"
        "«Бей гинч» — настоящие попытки слова, а «Эй, Дин»/«джин»/«блин» — "
        "конфузеры, и они остались негативами (спека §11 п.2 их и просит).\n")

    add("## 6. Проверки, которые прошли в этом прогоне\n")
    for line in ctx["checks"]:
        add(f"- {line}")
    add("")

    add("## 7. Воспроизводимость\n")
    add("Один seed (`--seed`) обязан давать одну и ту же модель. Для этого перед "
        "импортом torch выставляются `OMP_NUM_THREADS=1`, `MKL_NUM_THREADS=1`, "
        "`OPENBLAS_NUM_THREADS=1`, затем `torch.set_num_threads(1)`, "
        "`torch.use_deterministic_algorithms(True, warn_only=True)` и выключен "
        "`mkldnn`. Одного `torch.manual_seed` мало: порядок суммирования в "
        "BLAS/OpenMP давал другие веса при том же seed — из-за этого ревьюер "
        "получил другую рабочую точку.\n")
    add("Проверка: два полных прогона подряд с одним `--seed`, сравнение md5 "
        "`wake_model_ey_gin_l1.h`/`_l2.h` и порогов. Доказательство прогонов — "
        "`_scratch/wake-t112/determinism.md`.\n")

    add("## 8. Что осталось открытым\n")
    # Прямой вывод по главному вопросу пакета: достижима ли цель FP/час и
    # какой ценой выбрана точка. Без этого §2 и §8 противоречили друг другу.
    reach = ctx.get("fp_reach")
    if reach:
        where = ("непрерывному held-out фону" if reach["fp_stream"] == "heldout_bg"
                 else "станционному выдержанному дню")
        head = (f"**Вывод по FP/час (главное).** Точка L2 выбиралась по {where} "
                f"({reach['minutes']:.1f} мин, разрешение замера "
                f"{reach['resolution']:.2f}/час — столько даёт одно ложное "
                f"подтверждение). Цель §6 «<= {reach['target']:.1f}/час» на этих "
                f"данных ")
        if reach["reachable"]:
            add(head + f"**достижима**: минимальный порог в цели L2="
                f"{reach['reachable_min_th_l2']:.2f}.\n")
        else:
            add(head + f"**НЕ достижима ни в одной точке сетки**: минимум "
                f"{fmt_fp(reach['min_fp'])}/час при L1 "
                f"{reach['min_fp_th_l1']:.2f} / L2 {reach['min_fp_th_l2']:.2f}.\n")
            add("Порог L2 при этом остаётся грубым регулятором: он снижает FP/час "
                "лишь вместе с recall, то есть причина ложных срабатываний — не "
                "порог, а модель/данные. Поднимать L2 до 0,98 и объявлять цель "
                "взятой было бы подгонкой.\n")
            add(f"**Проблема не в разрешении.** Разрешение {reach['resolution']:.2f}/час "
                f"уже позволяет увидеть {fmt_fp(reach['min_fp'])}/час — это в "
                f"{reach['min_fp'] / max(reach['target'], 1e-9):.0f} раз выше цели. "
                f"Длины фона достаточно, чтобы утверждать: на этом наборе и этой "
                f"модели цель ≤ {reach['target']:.1f}/час недостижима ни при каком "
                f"пороге L2 из проверенной сетки. Чтобы выбирать порог по цели, "
                f"нужен не более длинный фон, а модель другого качества — "
                f"это отдельный вывод для человека, а не подгонка порога.\n")
        add(f"Выбранная точка: recall e2e {pct(op['recall_e2e'])} — "
            f"**предварительный** результат (живых «эй гин» {st['station_gin']} "
            f"записей, нужно >= 60). Станционный выдержанный день "
            f"({ctx['holdout_minutes']:.1f} мин) порог L2 не различает "
            f"(FP/час 0 при L2 от 0,80 до 0,98) и метрикой цели служить не может — "
            f"его числа оставлены в §2/§3 справочно.\n")
        if reach["min_fp_recall_e2e"] is not None:
            add(f"Цена альтернативы: если всё же жать FP/час до минимума "
                f"({fmt_fp(reach['min_fp'])}/час), recall e2e падает до "
                f"{pct(reach['min_fp_recall_e2e'])} — то есть цель по FP/час "
                f"покупается живыми срабатываниями, а не решается.\n")
    bgd = ctx.get("heldout_bg_by_duration")
    if bgd and bgd.get("long") and bgd.get("short"):
        lg, sh = bgd["long"], bgd["short"]
        add(f"**Фон неоднороден.** На длинных непрерывных записях "
            f"({lg['seconds'] / 60:.1f} мин) — {fmt_fp(lg['fp_per_hour'])}/час "
            f"({lg['confirmed']} подтверждений), на коротких клипах "
            f"({sh['seconds'] / 60:.1f} мин: заставки, музыка, джинглы) — "
            f"{fmt_fp(sh['fp_per_hour'])}/час ({sh['confirmed']} подтверждений, "
            f"{sh['confirmed'] / max(lg['confirmed'] + sh['confirmed'], 1) * 100:.0f} % "
            f"всех ложных). Число «{fmt_fp(op['fp_per_hour'])}/час» "
            f"из §2 — среднее по этим двум режимам; для сравнения с непрерывным "
            f"ТВ-потоком смотреть строку «длинные», короткие клипы — худший "
            f"случай, где решает не порог, а модель (подробно §4.5.1).\n")
    for line in ctx["open_items"]:
        add(f"- {line}")
    add("")
    return "\n".join(rep)


# ---------------------------------------------------------------------------
# Самопроверки фронтенда
# ---------------------------------------------------------------------------

def check_frontend(seed=7):
    """Сверяет векторизованный фронтенд с медленной референсной реализацией."""
    rng = np.random.default_rng(seed)
    cases = []
    tone = 0.3 * np.sin(2 * np.pi * 440 * np.arange(TOTAL_SAMPLES) / SAMPLE_RATE)
    cases.append(pcm_to_float(np.clip(tone * 32767, -32768, 32767).astype(np.int16)))
    noise = rng.normal(0, 0.1, TOTAL_SAMPLES).astype(np.float32)
    cases.append(noise)
    cases.append(np.zeros(TOTAL_SAMPLES, dtype=np.float32))
    worst = 0.0
    for c in cases:
        a = compute_logmel(c)
        b = frontend_reference(c)
        worst = max(worst, float(np.max(np.abs(a - b))))
    return {"cases": len(cases), "max_abs_diff": worst,
            "ok": worst < 2e-3}


def check_l1_reduction(seed=3):
    """L1-вход из 148x40 обязан совпасть с независимым расчётом пар."""
    rng = np.random.default_rng(seed)
    spec = rng.normal(0, 1, (NUM_FRAMES, N_MELS)).astype(np.float32)
    fast = reduce_to_l1(spec)
    slow = np.zeros((L1_FRAMES, L1_MELS), dtype=np.float32)
    for f in range(L1_FRAMES):
        for m in range(L1_MELS):
            slow[f, m] = spec[f * 2:f * 2 + 2, m * 2:m * 2 + 2].mean()
    diff = float(np.max(np.abs(fast - slow)))
    return {"shape": list(fast.shape), "max_abs_diff": diff, "ok": diff < 1e-6}


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------

def threshold_note(band, op, curve, target_fp_per_hour):
    """Текст о согласовании выбранной точки с полосой §6 и дефолтами §7."""
    rows = band_table(curve, band, target_fp_per_hour)
    lines = []
    th1_pct = op["th_l1"] * 100.0
    inside = band[0] - 1e-9 <= op["th_l1"] <= band[1] + 1e-9
    lines.append(f"полоса §6: {band[0] * 100:.0f}—{band[1] * 100:.0f} %; "
                 f"выбрано L1 {op['th_l1']:.2f} ({th1_pct:.0f} %) — "
                 f"{'внутри полосы' if inside else 'ВНЕ ПОЛОСЫ'}")
    for r in rows:
        tail = "в цели FP/час" if r["in_target"] else "FP/час выше цели"
        lines.append(f"L1 {r['th_l1'] * 100:.0f} %: recall e2e "
                     f"{r['recall_e2e'] * 100:.2f} %, FP/час "
                     f"{r['fp_per_hour']:.2f} ({tail})")
    return lines


def parse_l1_band(text):
    """Полоса порога L1 из CLI: проценты «35,45» -> доли (0.35, 0.45)."""
    parts = [p.strip() for p in str(text).replace(";", ",").split(",") if p.strip()]
    if len(parts) != 2:
        raise SystemExit(f"--l1-band: нужно два числа в процентах, получено {text!r}")
    lo, hi = sorted(float(x) / 100.0 for x in parts)
    if not (0.0 < lo < hi < 1.0):
        raise SystemExit(f"--l1-band: полоса должна быть внутри (0, 100), "
                         f"получено {text!r}")
    return lo, hi


def l1_grid_in_band(band, step=0.05):
    """Точки сетки порога L1 внутри полосы, границы обязательно включены."""
    lo, hi = band
    pts = []
    t = lo
    while t <= hi + 1e-9:
        pts.append(round(t, 4))
        t += step
    if not pts or abs(pts[0] - lo) > 1e-9:
        pts.insert(0, round(lo, 4))
    if abs(pts[-1] - hi) > 1e-9:
        pts.append(round(hi, 4))
    return pts


def parse_args(argv=None):
    p = argparse.ArgumentParser(
        description="Тренер двухуровневого детектора «эй гин» (T112)")
    p.add_argument("--data", default="/srv/files/wake/storage",
                   help="корень storage/ с raw и augmented (только чтение)")
    p.add_argument("--station", default="/var/lib/kouki/audio/station",
                   help="архив записей станции (только чтение)")
    p.add_argument("--db", default="/var/lib/kouki/db/kouki.sqlite",
                   help="база Kouki с транскриптами (только чтение)")
    p.add_argument("--out", default="/srv/kouki-workspace/_scratch/wake-t112",
                   help="куда писать манифест, отчёт и заголовки по умолчанию")
    p.add_argument("--export", action="store_true",
                   help="выгрузить заголовки в --firmware-main (по умолчанию — в --out)")
    p.add_argument("--firmware-main", default="firmware/main",
                   help="каталог прошивки для --export")
    p.add_argument("--epochs", type=int, default=30, help="эпох на модель")
    p.add_argument("--l1-confuser-target", type=float, default=0.10,
                   help="мягкая целевая метка L1 для конфузеров (по умолчанию 0.10, "
                        "в диапазоне [0.0, 0.15]). Позитив — 1.0, шум — 0.0")
    p.add_argument("--l1-confuser-weight", type=float, default=0.15,
                   help="вес выборки (sample_weight) L1 для конфузеров (по умолчанию 0.15)")
    p.add_argument("--l1-easy-neg-weight", type=float, default=0.30,
                   help="вес выборки (sample_weight) L1 для легких негативов/фона (по умолчанию 0.30)")
    p.add_argument("--l2-easy-neg-weight", type=float, default=0.05,
                   help="вес выборки (sample_weight) L2 для легких негативов/фона (по умолчанию 0.05)")
    p.add_argument("--benchmark-l1", action="store_true",
                   help="прогнать и сравнить все 4 варианта L1 (base, deep, wide, wide-deep) "
                        "на мягких метках перед основным обучением")
    p.add_argument("--noise-probe", default=",".join(NOISE_PROBE_FILES),
                   help="через запятую: имена файлов held-out фона для отдельного "
                        "замера шумового FP/час (по умолчанию "
                        + ", ".join(NOISE_PROBE_FILES) + ")")
    p.add_argument("--arch-l1", choices=tuple(ARCH_L1_VARIANTS.keys()),
                   default="base",
                   help="архитектура уровня 1. base — текущая (4217 параметров, "
                        "17.5 КБ арены); wide/deep/wide-deep/wide2 — варианты "
                        "ёмкости для проверки, лечится ли пропуск шумов объёмом "
                        "модели (T112-П6а). Меняется ТОЛЬКО архитектура: "
                        "пороги, pos_weight, th_hard и разметка те же")
    p.add_argument("--quick", action="store_true",
                   help="короткий прогон (меньше окон и эпох; числа не для отчёта)")
    p.add_argument("--seed", type=int, default=1234)
    p.add_argument("--holdout-days", default="",
                   help="дни для FP/час через запятую; пусто — выбрать автоматически")
    p.add_argument("--l1-band", default="35,45",
                   help="полоса порога L1 в процентах, как в спеке §6 (35—45); "
                        "вне полосы точка не ищется")
    p.add_argument("--target-recall-l1", type=float, default=0.98)
    p.add_argument("--target-recall-e2e", type=float, default=0.95)
    p.add_argument("--target-fp-per-hour", type=float, default=1.0)
    p.add_argument("--fp-stream", choices=("heldout_bg", "station_day"),
                   default="heldout_bg",
                   help="по какому стриму выбирать точку L2 под цель FP/час. "
                        "heldout_bg (по умолчанию) — непрерывный held-out фон, "
                        "ровно та метрика, которую требует §6; station_day — "
                        "выдержанный станционный день (записи по кнопке, порог "
                        "L2 почти не различает — только для сравнения)")
    p.add_argument("--verify-tol", type=float, default=2e-3,
                   help="допуск C vs torch по вероятности (одинаковые int8-веса)")
    p.add_argument("--skip-c-verify", action="store_true")
    p.add_argument("--long-raw-cap", type=int, default=LONG_RAW_CAP,
                   help="сколько скользящих окон брать с одного длинного raw-файла "
                        f"(> {LONG_RAW_SEC:.0f} с); 0 — без капа")
    p.add_argument("--th-hard", type=float, default=TH_HARD_DEFAULT,
                   help="порог L1, выше которого негативы считаются hard для L2; "
                        "должен совпадать с рабочим порогом L1 (0.35)")
    p.add_argument("--err-repeat", type=int, default=ERR_REPEAT_DEFAULT,
                   help="во сколько раз повторить окна, на которых модель ошибается; "
                        "1 или 0 — выключено")
    p.add_argument("--err-th-l2", type=float, default=ERR_TH_L2_DEFAULT,
                   help="порог L2, выше которого негатив считается ошибкой и "
                        "повторяется в обучении судьи")
    p.add_argument("--heldout-bg-dir", default="",
                   help="каталог с отдельным held-out фоном (WAV 16 кГц моно) — "
                        "в обучение не идёт, только в стрим FP/час")
    p.add_argument("--no-isolate-l2", dest="isolate_l2", action="store_false", default=True,
                   help="отключить T128-изоляцию L2 (по умолчанию включена)")
    p.add_argument("--fingerprint-name", default="fingerprint.json",
                   help="имя файла отпечатка (по умолчанию fingerprint.json)")
    return p.parse_args(argv)


def choose_holdout_days(station_items, requested):
    """День целиком в holdout: предпочтителен тот, где есть позитивы и он длинный."""
    by_day = {}
    for it in station_items:
        if not it.used:
            continue
        d = by_day.setdefault(it.day, {"sec": 0.0, "pos": 0})
        d["sec"] += it.duration
        if it.cls == "positive":
            d["pos"] += 1
    if requested:
        days = [d.strip() for d in requested.split(",") if d.strip()]
        return [d for d in days if d in by_day]
    # Хотим >= 10 мин; тренировочных дней должно остаться достаточно.
    # Для FP/час нужен целый день >= 10 мин, и лучше такой, где меньше попыток
    # слова: 22 из 23 живых «эй гин» лежат в одном дне (20261108), и если
    # выдержать именно его, живые попытки вообще выпадают из обучения — модель
    # судит о них, никогда их не видев (recall 8.7 % в прогоне full2). Поэтому
    # берём самый длинный день, где позитивов минимум (обычно 0–1): FP/час
    # считается на его негативах, а живые попытки остаются в обучении и
    # меряются на отложенных ФАЙЛАХ (split по файлу в build_manifest).
    # Цена такого решения названа в отчёте: акустика выдержанного дня в
    # обучении не участвует, но день FP/час — не самый «удобный», а честный.
    long_days = [(v["pos"], -v["sec"], day) for day, v in by_day.items()
                 if v["sec"] >= 600]
    if long_days:
        long_days.sort()
        return [long_days[0][2]]
    scored = []
    for day, v in by_day.items():
        scored.append((v["pos"], -v["sec"], day))
    scored.sort()
    picked = []
    total = 0.0
    for pos_n, neg_sec, day in scored:
        if total >= 600 and picked:
            break
        picked.append(day)
        total += -neg_sec
    return sorted(picked)


def main(argv=None):
    args = parse_args(argv)
    Item.l1_confuser_target = args.l1_confuser_target
    Item.l1_confuser_weight = args.l1_confuser_weight
    Item.l1_easy_neg_weight = args.l1_easy_neg_weight
    Item.l2_easy_neg_weight = args.l2_easy_neg_weight
    t_start = time.time()
    out_dir = os.path.abspath(args.out)
    os.makedirs(out_dir, exist_ok=True)
    print(f"[0] выходной каталог {out_dir}")
    print(f"    L1 soft target для конфузеров: {args.l1_confuser_target:.2f} "
          f"(вес {args.l1_confuser_weight:.2f}, фон {args.l1_easy_neg_weight:.2f})")
    print(f"    L2 легкие негативы вес: {args.l2_easy_neg_weight:.2f}")

    if args.quick:
        args.epochs = min(args.epochs, 4)

    configure_determinism(args.seed)
    print(f"    детерминизм: torch threads {torch.get_num_threads()}, "
          f"deterministic_algorithms выключен у недетерминированных ядер "
          f"(warn_only), mkldnn off")

    # ---- 1. Манифест -----------------------------------------------------
    print("[1] манифест и фильтр станционного корпуса...")
    # Сначала проход без holdout, чтобы выбрать выдержанные дни по факту.
    items, stats = build_manifest(args.data, args.station, args.db, set(), args.seed)
    holdout_days = set(choose_holdout_days(
        [it for it in items if it.source == "station"], args.holdout_days))
    if holdout_days:
        # Пересобираем split уже с выбранными днями (без повторного чтения WAV:
        # манифест собирается быстро, sha256 кэшируется файловой системой).
        items, stats = build_manifest(args.data, args.station, args.db,
                                      holdout_days, args.seed)
    holdout_minutes = sum(it.duration for it in items
                          if it.source == "station" and it.split == "holdout"
                          and it.used) / 60.0
    manifest_path = os.path.join(out_dir, "manifest.csv")
    write_manifest(items, manifest_path)
    print(f"    строк в манифесте: {len(items)} -> {manifest_path}")
    print(f"    станция: всего {stats['station_total']}, дублей {stats['station_dups']}, "
          f"короче 1 с {stats['station_short']}, клиппинг {stats['station_clipped']}, "
          f"без транскрипта {stats['station_no_transcript']}")
    print(f"    позитивов из станции {stats['station_gin']}, "
          f"hard-negatives {stats['station_confuser']}, "
          f"оставлено {stats['station_kept']}")
    print(f"    выдержанные дни: {sorted(holdout_days)} ({holdout_minutes:.1f} мин)")

    # ---- 2. Фронтенд: самопроверка --------------------------------------
    print("[2] самопроверка фронтенда (векторный против медленного)...")
    fe = check_frontend()
    print(f"    максимум |diff| = {fe['max_abs_diff']:.2e} на {fe['cases']} сигналах")
    if not fe["ok"]:
        raise SystemExit("фронтенд разошёлся с референсной реализацией")
    l1_red = check_l1_reduction()
    if not l1_red["ok"]:
        raise SystemExit("сведение 148x40 -> 74x20 разошлось с независимым расчётом")

    # ---- 3. Датасет ------------------------------------------------------
    rng = random.Random(args.seed)
    np_rng = np.random.default_rng(args.seed)
    print("[3] окна и мел-спектрограммы...")
    noise_bed, tv_bed = collect_noise_beds(items, seed=args.seed)
    print(f"    фонов для подмешивания: комнатных {len(noise_bed)}, ТВ {len(tv_bed)}")
    aug = Augmenter(noise_bed, tv_bed, seed=args.seed)

    variants = 3 if args.quick else 12
    station_stride = int(SAMPLE_RATE * (0.25 if args.quick else 0.20))
    station_cap_train = 2000 if args.quick else None
    station_cap_val = 500 if args.quick else None

    # Held-out фон: длинные raw-негативы (> HELDOUT_BG_SEC) уже помечены в
    # манифесте как split=heldout_bg и поэтому в iter_items не попадают ни в
    # train, ни в val. Плюс необязательный каталог --heldout-bg-dir.
    heldout_bg_paths = {it.path for it in items if it.split == "heldout_bg"}
    extra_bg = []
    if args.heldout_bg_dir:
        bg_dir = os.path.abspath(args.heldout_bg_dir)
        for name in sorted(os.listdir(bg_dir)):
            if not name.endswith(".wav"):
                continue
            path = os.path.join(bg_dir, name)
            pcm = read_wav_int16(path)
            extra_bg.append(Item(
                path=path, cls="negative", base=name[:-4], source="raw",
                day=os.path.basename(bg_dir),
                label="held-out фон (--heldout-bg-dir)",
                duration=len(pcm) / SAMPLE_RATE, sha256="",
                split="heldout_bg",
                reason="held-out фон из --heldout-bg-dir — в обучение не идёт"))
        heldout_bg_paths |= {it.path for it in extra_bg}
        items.extend(extra_bg)
        print(f"    held-out фон из --heldout-bg-dir: {len(extra_bg)} файлов, "
              f"{sum(it.duration for it in extra_bg) / 60:.1f} мин")
    heldout_bg_minutes = sum(it.duration for it in items
                             if it.split == "heldout_bg") / 60.0
    print(f"    held-out фон в датасете: {len(heldout_bg_paths)} файлов, "
          f"{heldout_bg_minutes:.1f} мин (в обучение не идут)")

    train_iter = iter_items(items, "train", ("positive", "negative", "confuser"),
                            rng, variants, aug, station_stride, station_cap_train,
                            long_raw_cap=args.long_raw_cap,
                            heldout_bg=heldout_bg_paths)
    print("    train...")
    ws_train = build_windows(train_iter, want_l1=True, want_l2=True)
    val_iter = iter_items(items, "val", ("positive", "negative", "confuser"),
                          rng, 1, aug, station_stride, station_cap_val,
                          long_raw_cap=args.long_raw_cap,
                          heldout_bg=heldout_bg_paths)
    print("    val...")
    ws_val = build_windows(val_iter, want_l1=True, want_l2=True)
    hold_iter = iter_items(items, "holdout", ("positive", "negative", "confuser"),
                           rng, 1, aug, station_stride, station_cap_val,
                           long_raw_cap=args.long_raw_cap,
                           heldout_bg=heldout_bg_paths)
    print("    holdout...")
    ws_hold = build_windows(hold_iter, want_l1=True, want_l2=True)

    n_pos_tr = int(np.sum(ws_train.y == 1.0))
    n_neg_tr = int(np.sum(ws_train.y == 0.0))
    n_pos_tr_l1 = int(np.sum(ws_train.y_l1 > 0.0))
    print(f"    train окон {len(ws_train)} (L2 pos {n_pos_tr} / neg {n_neg_tr}; "
          f"L1 pos {n_pos_tr_l1} / neg {int(np.sum(ws_train.y_l1 == 0.0))})")
    print(f"    val   окон {len(ws_val)} (pos {int(np.sum(ws_val.y == 1.0))})")
    print(f"    holdout окон {len(ws_hold)} (pos {int(np.sum(ws_hold.y == 1.0))})")
    if len(ws_train) == 0 or n_pos_tr == 0:
        raise SystemExit("в train нет позитивов — данные не прочитались")

    # Баланс классов для L1 — по ЕГО метке (positive+confuser против negative):
    # конфузеры теперь позитивы L1, поэтому и кап считается от их числа.
    neg_cap_l1 = n_pos_tr_l1 * (2 if args.quick else 3)
    keep = cap_negatives(ws_train.X_l1, ws_train.y_l1, ws_train.groups,
                         neg_cap_l1, np_rng)
    ws_train_bal = subsample(ws_train, keep)
    neg_cap_l2 = n_pos_tr * (2 if args.quick else 3)
    print(f"    train L1 сбалансирован: {len(ws_train_bal)} окон "
          f"(pos {int(np.sum(ws_train_bal.y_l1 > 0.0))}, "
          f"neg {int(np.sum(ws_train_bal.y_l1 == 0.0))})")

    if args.benchmark_l1:
        benchmark_l1_variants(ARCH_L1_VARIANTS, ws_train_bal, ws_val,
                              args.epochs, args.seed, args.l1_confuser_target)

    # ---- 4. Обучение -----------------------------------------------------
    arch_l1 = ARCH_L1_VARIANTS[args.arch_l1]
    print(f"[4] обучение L1 (метка: слово И конфузер против негатива), "
          f"архитектура {args.arch_l1}...")
    if args.err_repeat > 1:
        model_l1, err_l1 = train_with_error_repeat(
            arch_l1, ws_train_bal, args.th_hard, args.err_repeat,
            args.epochs, args.seed, lr=1.5e-3, pos_weight=2.5)
        print(f"    L1 перевзвес: ошибок {err_l1['pass']} из "
              f"{err_l1['gate_neg']} негативов выше гейта, добавлено копий "
              f"{err_l1['copies']}, окон {err_l1['train_rows_before']}->"
              f"{err_l1['train_rows_after']}, доля ошибок "
              f"{err_l1['err_share_before'] * 100:.2f}%->{err_l1['err_share_after'] * 100:.2f}%")
    else:
        model_l1, hist_l1 = train_model(arch_l1, ws_train_bal, args.epochs, args.seed,
                                        lr=1.5e-3, pos_weight=2.5)
        err_l1 = {"pass": 0, "copies": 0, "th": args.th_hard, "repeated": 0}
        print("    L1 перевзвес выключен (--err-repeat <= 1)")
    budget_l1 = arch_budget(arch_l1, model_l1)
    print(f"    L1 параметров: {budget_l1['params']}, INT8 "
          f"{budget_l1['model_len_bytes']} байт, арена "
          f"{budget_l1['arena_kb']:.1f} КБ")
    # Бюджет арен: L1 + L2 <= 250 КБ PSRAM (спека §6). Раньше стоял жёсткий
    # предел 20000 параметров — он грубее настоящего ограничения и мешал
    # проверять варианты ёмкости (T112-П6а), поэтому проверяем то, что
    # действительно расходуется на железе: арену и размер образа.
    if budget_l1["params"] > L1_PARAMS_LIMIT:
        raise SystemExit(f"L1 больше бюджета: {budget_l1['params']} > {L1_PARAMS_LIMIT}")
    if budget_l1["arena_kb"] > L1_ARENA_KB_LIMIT:
        raise SystemExit(f"арена L1 больше бюджета: {budget_l1['arena_kb']:.1f} КБ "
                         f"> {L1_ARENA_KB_LIMIT:.1f} КБ")

    print(f"[5] обучение L2 (на hard-negatives, которые пропускает L1, isolate_l2={args.isolate_l2})...")
    l2_keep, l2_info = mine_hard_negatives(model_l1, ws_train,
                                           th_hard=args.th_hard, neg_cap=neg_cap_l2,
                                           rng=np_rng, isolate_l2=args.isolate_l2)
    ws_train_l2 = subsample(ws_train, l2_keep)
    print(f"    L2 train: {len(ws_train_l2)} окон (pos {l2_info['pos']}, "
          f"hard {l2_info['hard']}, confusers {l2_info.get('confusers', 0)}, easy {l2_info['easy']}; "
          f"доля негативов, прошедших L1 ({l2_info['th_hard']:.2f}): "
          f"{l2_info['hard_share'] * 100:.1f}%)")
    if args.err_repeat > 1:
        model_l2, err_l2 = train_with_error_repeat(
            ARCH_L2, ws_train_l2, args.err_th_l2, args.err_repeat,
            args.epochs, args.seed + 1, lr=1e-3, pos_weight=2.0)
        print(f"    L2 перевзвес: ошибок {err_l2['pass']} из "
              f"{err_l2['gate_neg']} негативов выше гейта, добавлено копий "
              f"{err_l2['copies']}, окон {err_l2['train_rows_before']}->"
              f"{err_l2['train_rows_after']}, доля ошибок "
              f"{err_l2['err_share_before'] * 100:.2f}%->{err_l2['err_share_after'] * 100:.2f}%")
    else:
        model_l2, hist_l2 = train_model(ARCH_L2, ws_train_l2, args.epochs, args.seed + 1,
                                        lr=1e-3, pos_weight=2.0)
        err_l2 = {"pass": 0, "copies": 0, "th": args.err_th_l2, "repeated": 0}
        print("    L2 перевзвес выключен (--err-repeat <= 1)")
    print(f"    L2 параметров: {model_l2.n_params()}")

    # ---- 6. Пороги -------------------------------------------------------
    print("[6] кривые порогов и выбор точки...")
    # Непрерывный стрим выдержанного дня — для FP/час, как в прошивке.
    # Ограничиваем время: при --quick берём не все файлы.
    hold_src = [it for it in items if it.source == "station"
                and it.split == "holdout" and it.used]
    if args.quick:
        hold_src = hold_src[:max(6, len(hold_src) // 3)]
    streams_hold = build_streams(model_l1, model_l2, hold_src, {"holdout"},
                                 stride_ms=100 if not args.quick else 200)
    print(f"    стрим: {sum(s.seconds for s in streams_hold) / 60:.1f} мин, "
          f"{sum(len(s.p1) for s in streams_hold)} окон")

    # Отдельный held-out фон (§5 постановки): длинные raw-негативы, которые в
    # обучение не входили. FP/час на нём честен именно потому, что модель этих
    # окон не видела; станционный holdout для этого не годится — он тот же
    # «поток по кнопке», а не непрерывный фон.
    bg_src = [it for it in items if it.split == "heldout_bg" and it.used]
    if args.quick:
        bg_src = bg_src[:1]
    streams_bg = []
    if bg_src:
        streams_bg = build_streams(model_l1, model_l2, bg_src, {"heldout_bg"},
                                   stride_ms=100 if not args.quick else 200)
        print(f"    held-out фон: {sum(s.seconds for s in streams_bg) / 60:.1f} мин, "
              f"{sum(len(s.p1) for s in streams_bg)} окон")

    # Отдельный замер по шумовым файлам: на них L1 уверенно выдаёт ~1.00, и
    # именно они дают основную долю ложных. Общий FP/час смешивает шум с
    # речью и музыкой, поэтому рост ёмкости L1 виден только здесь.
    probe_names = {x.strip() for x in args.noise_probe.split(",") if x.strip()}
    noise_src = [it for it in bg_src if os.path.basename(it.path) in probe_names]
    streams_noise = []
    if noise_src:
        streams_noise = build_streams(model_l1, model_l2, noise_src, {"heldout_bg"},
                                      stride_ms=100 if not args.quick else 200)
        print(f"    шумовой замер: {len(streams_noise)} файлов, "
              f"{sum(s.seconds for s in streams_noise) / 60:.2f} мин")

    # Полоса порога L1 задана спекой §6 (0,35—0,45, на стр. 130): вне её точку
    # не ищем, даже если там recall выше. Причина не в удобстве: прошивка
    # сравнивает вероятность в процентах с Kconfig-дефолтом 45 (§7), и точка
    # 0,20 сделала бы опубликованные метрики недействительными для дефолтной
    # сборки. Аргумент --l1-band позволяет полосу сузить/расширить осознанно.
    band = parse_l1_band(args.l1_band)
    th1_grid = l1_grid_in_band(band)
    th2_grid = [0.30, 0.50, 0.70, 0.80, 0.85, 0.90, 0.95, 0.98]
    if args.quick:
        th2_grid = [0.50, 0.80, 0.90]
    print(f"    полоса L1: {band[0] * 100:.0f}—{band[1] * 100:.0f} %, "
          f"сетка {[round(t * 100) for t in th1_grid]} %")

    # Каким стримом выбирается точка L2. По спеке §6 цель — FP/час на
    # НЕПРЕРЫВНОМ фоне, то есть held-out фон, а не станционный день (тот —
    # записи по кнопке, 14 мин, и порог L2 он не различает). Если фон не
    # собран, а правило просит его — не подменяем молча коротким днём.
    if args.fp_stream == "heldout_bg":
        if not streams_bg:
            raise SystemExit(
                "FP/час надо мерить по held-out фону (--fp-stream heldout_bg), "
                "но фона нет: задайте --heldout-bg-dir или положите длинный "
                "raw-негатив (> 10 мин) в датасет. Считать цель §6 по 14-мин "
                "станционному дню нельзя — он порог L2 не различает. "
                "Если это осознанное сравнение, укажите --fp-stream station_day.")
        fp_streams, fp_name = streams_bg, "heldout_bg"
        alt_streams, alt_name = streams_hold, "station_day"
    else:
        fp_streams, fp_name = streams_hold, "station_day"
        alt_streams, alt_name = (streams_bg or None), "heldout_bg"
    print(f"    FP/час для выбора точки: {fp_name} "
          f"({sum(s.seconds for s in fp_streams) / 60:.1f} мин)")
    curve = sweep_thresholds(model_l1, model_l2, ws_val, fp_streams, True,
                             th1_grid, th2_grid, args.target_fp_per_hour,
                             streams_fp_alt=alt_streams,
                             fp_stream_name=fp_name, fp_stream_alt_name=alt_name)
    op = pick_operating_point(curve, args.target_recall_l1,
                              args.target_recall_e2e, args.target_fp_per_hour)
    print("    [T129] оценка 5 режимов решения детектора (cascade/additive/mult/margin/dynamic)...")
    decision_res = sweep_decision_modes(model_l1, model_l2, ws_val, fp_streams,
                                        target_fp_per_hour=args.target_fp_per_hour,
                                        target_recall_e2e=args.target_recall_e2e)
    ch = decision_res["chosen"]
    print(f"    [T129] выбран режим: {ch['mode_name']} (порог={ch.get('combo_th', 0.0):.2f}, "
          f"floor={ch.get('th_floor', 0.65):.2f}, fallback={ch.get('fallback', False)}), "
          f"recall e2e {ch['recall_e2e']*100:.1f}%, FP/час {fmt_fp(ch['fp_per_hour'])}")
    # Разрешение замера: на таком фоне одно ложное подтверждение = resolution.
    fp_seconds = sum(s.seconds for s in fp_streams)
    fp_minutes = fp_seconds / 60.0
    fp_hours = max(fp_seconds / 3600.0, 1e-9)
    fp_resolution = 1.0 / fp_hours
    print(f"    точка: L1>={op['th_l1']:.2f} L2>={op['th_l2']:.2f} "
          f"recall e2e {op['recall_e2e'] * 100:.1f}% "
          f"FP/час {fmt_fp(op['fp_per_hour'])} ({fp_name}, "
          f"{fp_minutes:.1f} мин, разрешение {fp_resolution:.2f}/час)")
    if op.get("fp_per_hour_station_day") is not None:
        print(f"    станционный день (справочно): FP/час "
              f"{fmt_fp(op['fp_per_hour_station_day'])}")

    # ---- 7. Метрики в выбранной точке ------------------------------------
    print("[7] метрики...")
    val_metrics = recall_at(model_l1, model_l2, ws_val, op["th_l1"], op["th_l2"], True)
    hold_metrics = recall_at(model_l1, model_l2, ws_hold, op["th_l1"], op["th_l2"], True)
    hold_stream = stream_events(streams_hold, op["th_l1"], op["th_l2"], True)
    cand_hold = describe_candidates(streams_hold, op["th_l1"], op["th_l2"])
    bg_stream = (stream_events(streams_bg, op["th_l1"], op["th_l2"], True)
                 if streams_bg else None)
    bg_by_dur = (stream_events_by_duration(streams_bg, op["th_l1"], op["th_l2"], True)
                 if streams_bg else None)
    noise = noise_probe(streams_noise, th1_grid, NOISE_PROBE_TH_L2)
    bg_files_at_op = (per_file_events(streams_bg, op["th_l1"], op["th_l2"], True)
                      if streams_bg else None)
    if noise:
        print(f"    шумовой замер (L2={NOISE_PROBE_TH_L2:.2f}): " + ", ".join(
            f"L1 {r['th_l1'] * 100:.0f}% -> {r['fp_per_hour']:.1f}/час "
            f"({r['confirmed']} подтв)" for r in noise["rows"]))
    if bg_stream is not None:
        print(f"    held-out фон: {bg_stream['seconds'] / 60:.1f} мин, "
              f"кандидатов {bg_stream['candidates']}, подтверждено "
              f"{bg_stream['confirmed']}, FP/час {bg_stream['fp_per_hour']:.2f}")
    if bg_by_dur:
        for k, name in (("long", "длинные (>10 мин)"), ("short", "короткие клипы")):
            ev = bg_by_dur.get(k)
            if ev:
                print(f"      {name}: {ev['seconds'] / 60:.1f} мин, кандидатов "
                      f"{ev['candidates']}, подтверждено {ev['confirmed']}, "
                      f"FP/час {ev['fp_per_hour']:.2f}")
    print(f"    val e2e recall {val_metrics['all']['e2e_recall']}")
    print(f"    holdout stream FP/час {hold_stream['fp_per_hour']:.2f}")

    # ---- 8. Экспорт заголовков -------------------------------------------
    print("[8] INT8-квантование и заголовки...")
    if args.export:
        hdr_dir = os.path.abspath(args.firmware_main)
    else:
        hdr_dir = os.path.join(out_dir, "firmware_main")
    info = write_headers(arch_l1, model_l1, ARCH_L2, model_l2, hdr_dir, decision_cfg=ch)
    for lvl in ("l1", "l2"):
        print(f"    {lvl}: {info[lvl]['model_len']} байт весов, "
              f"{info[lvl]['params']} параметров, арена {info[lvl]['arena_kb']:.1f} КБ -> "
              f"{info[lvl]['path']}")

    # ---- 9. Сверка C с torch ---------------------------------------------
    checks = []
    verify = {}
    quant = {}
    # Латентность: torch на CPU здесь не показатель прошивки, поэтому меряем
    # C-стенд (ms/окно на этой машине) и отдельно фиксируем, что это не ESP32.
    latency = {}
    if not args.skip_c_verify:
        print("[9] сверка C-инференса с torch...")
        n_verify = 4 if args.quick else 48
        idx = np.arange(min(n_verify, len(ws_val)))
        x1 = ws_val.X_l1[idx]
        x2 = ws_val.X_l2[idx]
        # Сверяем C с моделью, у которой веса уже int8*scale: тогда расхождение —
        # это только арифметика C (float32), а не цена квантования.
        m_l1_q = dequantized_model(arch_l1, model_l1, info["l1"]["layers"])
        m_l2_q = dequantized_model(ARCH_L2, model_l2, info["l2"]["layers"])
        p1t = predict(m_l1_q, x1)
        p2t = predict(m_l2_q, x2)
        quant = {
            "l1": quant_gap(predict(model_l1, x1), p1t),
            "l2": quant_gap(predict(model_l2, x2), p2t),
        }
        verify["l1"] = verify_c_against_torch(arch_l1, info["l1"]["path"], x1, p1t,
                                              os.path.join(out_dir, "cverify"), args.verify_tol)
        verify["l2"] = verify_c_against_torch(ARCH_L2, info["l2"]["path"], x2, p2t,
                                              os.path.join(out_dir, "cverify"), args.verify_tol)
        for lvl in ("l1", "l2"):
            v = verify[lvl]
            latency[lvl] = v["infer_line"]
            print(f"    {lvl}: max |C-torch(int8)| = {v['max_abs_diff']:.6f}, "
                  f"цена квантования max {quant[lvl]['max']:.4f}, {v['infer_line']}")
            checks.append(f"{lvl.upper()}: цена квантования float->int8 — "
                          f"max |p_float - p_int8| {quant[lvl]['max']:.4f}, "
                          f"среднее {quant[lvl]['mean']:.4f} на {len(x1)} окнах.")
            checks.append(f"{lvl.upper()}: C-стенд против torch на {v['n_windows']} "
                          f"окнах — max |diff| {v['max_abs_diff']:.4f} <= {v['tol']}; "
                          f"{v['infer_line']} (машина x86, НЕ ESP32).")
    else:
        checks.append("сверка C с torch пропущена (--skip-c-verify): !!! это "
                      "означает, что заголовки не доказаны исполнением.")

    checks.append(f"Фронтенд: векторизованный расчёт против медленной референсной "
                  f"реализации — max |diff| {fe['max_abs_diff']:.2e} на {fe['cases']} "
                  f"сигналах (все три: тон, шум, тишина).")
    checks.append(f"Сведение 148x40 -> 74x20: пары считаются как в прошивке, "
                  f"max |diff| {l1_red['max_abs_diff']:.2e}, форма "
                  f"{l1_red['shape']}.")
    checks.append(f"Заголовки компилируются как C (`gcc -std=gnu11 -fsyntax-only`) и "
                  f"как C++ (`g++ -std=c++17 -fsyntax-only`).")
    checks.append(f"Split по base: пересечение train/val = "
                  f"{len(set(stats['train_bases']) & set(stats['val_bases']))} "
                  f"(должен быть 0).")

    leak = len(set(stats["train_bases"]) & set(stats["val_bases"]))
    if leak != 0:
        raise SystemExit(f"утечка: {leak} base одновременно в train и val")

    # ---- 10. Отчёт -------------------------------------------------------
    open_items = []
    # Достижима ли цель FP/час хоть где-то и при каком L2: без этого «минимальный
    # FP/час» читается как «цель почти взята», хотя до неё может быть 40×.
    fp_candidates = [r for r in curve if r["fp_per_hour"] is not None]
    fp_reach = None
    if fp_candidates:
        best_fp_row = min(fp_candidates,
                          key=lambda r: (r["fp_per_hour"], -(r["recall_e2e"] or 0.0)))
        ok_fp = [r for r in fp_candidates
                 if r["fp_per_hour"] <= args.target_fp_per_hour]
        fp_reach = {
            "fp_stream": fp_name,
            "minutes": fp_minutes,
            "resolution": fp_resolution,
            "min_fp": best_fp_row["fp_per_hour"],
            "min_fp_th_l1": best_fp_row["th_l1"],
            "min_fp_th_l2": best_fp_row["th_l2"],
            "min_fp_recall_e2e": best_fp_row["recall_e2e"],
            "min_fp_confirmed": best_fp_row["confirmed"],
            "target": args.target_fp_per_hour,
            "reachable": bool(ok_fp),
            "reachable_points": len(ok_fp),
            "reachable_min_th_l2": (min(r["th_l2"] for r in ok_fp
                                        if r["th_l2"] is not None)
                                    if ok_fp else None),
        }
    if not op["met_recall_e2e"]:
        open_items.append(
            f"recall end-to-end {pct(op['recall_e2e'])} < цели 95 % — на живых "
            f"позитивах станции всего {stats['station_gin']} записей, "
            f"метрика предварительная; после набора >= 60 живых нужен пересчёт.")
    if not op["met_fp"]:
        reach = ""
        if fp_reach and not fp_reach["reachable"]:
            reach = (f" Цель недостижима НИ В ОДНОЙ точке сетки: минимум "
                     f"{fmt_fp(fp_reach['min_fp'])}/час при L1 "
                     f"{fp_reach['min_fp_th_l1']:.2f} / L2 "
                     f"{fp_reach['min_fp_th_l2']:.2f} (recall e2e "
                     f"{pct(fp_reach['min_fp_recall_e2e'])}).")
        elif fp_reach:
            reach = (f" Цель достижима начиная с L2 "
                     f"{fp_reach['reachable_min_th_l2']:.2f}.")
        open_items.append(
            f"FP/час {fmt_fp(op['fp_per_hour'])} > цели "
            f"{args.target_fp_per_hour:.1f} — измерено на "
            f"{'непрерывном held-out фоне' if fp_name == 'heldout_bg' else 'станционном дне'}"
            f" ({fp_minutes:.1f} мин, разрешение {fp_resolution:.2f}/час).{reach} "
            f"Порог L2 причину не устраняет (он снижает FP/час только вместе с "
            f"recall, §3), разрешение замера достаточно — значит дело в "
            f"модели/данных, а не в длине фона и не в пороге.")
    if not op["met_recall_l1"]:
        open_items.append(
            f"recall L1 {pct(op['recall_l1'])} < цели 98 % — упёрлись в ёмкость "
            f"модели/данные, а не в порог; честно показано на кривой.")
    if not op.get("met_val_fpr", True):
        open_items.append(
            f"FPR end-to-end на val-негативах {pct(op.get('val_fpr'))} > санитарных "
            f"{MAX_VAL_FPR * 100:.0f} % — тишина/гул/хлопки иногда принимаются за "
            f"слово; на живой станции это поток ложных записей.")
    band_rows = band_table(curve, band, args.target_fp_per_hour)
    ok_rows = [r for r in band_rows if r["in_target"]]
    if ok_rows and max(r["recall_e2e"] for r in ok_rows) < (
            op["recall_e2e"] + 1e-9) and op["th_l1"] < band[0] - 1e-9:
        open_items.append(
            f"точка вне полосы §6 (L1 {op['th_l1']:.2f}) давала recall e2e "
            f"{pct(op['recall_e2e'])} — полоса сужает выбор сознательно, "
            f"это цена согласованности с дефолтом прошивки 45 %.")
    if fp_name == "heldout_bg" and fp_reach is not None:
        open_items.append(
            f"Точка L2 выбиралась по непрерывному held-out фону "
            f"({fp_minutes:.1f} мин), а не по станционному выдержанному дню: "
            f"день — записи по кнопке ({holdout_minutes:.1f} мин), он порог L2 "
            f"почти не различает (FP/час 0 при L2 от 0,80 до 0,98), и выбирать "
            f"по нему — значит мерить цель §6 шумом короткого дня. Станционные "
            f"числа остаются в таблице справочно. Обратная сторона: фон собран "
            f"из чужих записей (ТВ/музыка/заставки), а не с микрофона станции, "
            f"и разрешение замера {fp_resolution:.2f}/час — на одно ложное.")
    open_items.append(
        "Латентность на окно измерена на x86 (C-стенд), не на ESP32-S3: "
        "бюджет §6 (L1 <= 0,5 мс, L2 <= 5 мс) подтверждается только замером "
        "на железе — это делают П2/П3.")
    open_items.append(
        "Заголовки в `firmware/main/` появятся после прогона с `--export`; "
        "текущий прогон писал в `_scratch` (--export не задан):"
        if not args.export else
        "Заголовки выгружены в `firmware/main/`, прошивка их пока не использует — "
        "это П2.")
    if bg_stream is not None:
        bg_hours = max(bg_stream["seconds"] / 3600.0, 1e-9)
        min_hours = 1.0 / max(args.target_fp_per_hour, 1e-9)
        if bg_hours < min_hours:
            open_items.append(
                f"held-out фон {bg_stream['seconds'] / 60:.1f} мин — разрешение "
                f"FP/час грубое: одно ложное подтверждение = "
                f"{1.0 / bg_hours:.1f}/час, а цель <= {args.target_fp_per_hour:.1f}/час. "
                f"Чтобы число что-то значило, нужно >= {min_hours * 60:.0f} мин "
                f"непрерывного фона (лучше 5–10 ч), сейчас {bg_hours:.2f} ч. "
                f"Это ограничение данных, а не обучение.")
    else:
        open_items.append(
            "held-out фон не найден: FP/час меряется только по станционному "
            "выдержанному дню, а он короткий и не непрерывный.")

    # Сколько окон дали длинные raw-файлы (скользящие окна §1): без этого
    # нельзя показать, что правка вообще что-то изменила.
    # Только файлы датасета: held-out фон из --heldout-bg-dir тоже длинный и
    # тоже source=raw, но в обучении его нет по определению — в статистику
    # скользящих окон он попадать не должен.
    long_raw_paths = {it.path for it in items
                      if it.source == "raw" and it.duration > LONG_RAW_SEC
                      and it.split != "heldout_bg"}
    long_raw_train_paths = {it.path for it in items
                            if it.path in long_raw_paths and it.split == "train"}
    long_raw_idx = [i for i, m in enumerate(ws_train.meta) if m[0] in long_raw_train_paths]
    long_raw_stats = {
        "files_total": len(long_raw_paths),
        "files_train": len(long_raw_train_paths),
        "seconds_train": sum(it.duration for it in items
                             if it.path in long_raw_train_paths),
        "windows_train": len(long_raw_idx),
        "gated_out_train": int(sum(1 for i in long_raw_idx
                                   if not ws_train.gate_mask()[i])),
        "cap": args.long_raw_cap,
        "stride_sec": LONG_RAW_STRIDE_SEC,
        "threshold_sec": LONG_RAW_SEC,
    }
    print(f"    длинные raw (> {LONG_RAW_SEC:.0f} с): всего {len(long_raw_paths)} файлов, "
          f"в train {len(long_raw_train_paths)} "
          f"({long_raw_stats['seconds_train'] / 60:.1f} мин), окон в train "
          f"{long_raw_stats['windows_train']} (кап {args.long_raw_cap}, "
          f"отсеяно гейтом {long_raw_stats['gated_out_train']})")

    combo_metrics = compute_combo_metrics(ws_val, streams_bg, op, model_l1, model_l2)

    ctx = {
        "stats": stats, "info": info, "op": op, "curve": curve,
        "items": items, "val_metrics": val_metrics, "holdout_metrics": hold_metrics,
        "holdout_stream": hold_stream, "candidates_holdout": cand_hold,
        "holdout_days": sorted(holdout_days),
        "holdout_minutes": holdout_minutes, "checks": checks, "open_items": open_items,
        "counts": {
            "train_l2": len(ws_train_bal), "train_pos": int(np.sum(ws_train_bal.y == 1.0)),
            "val_l2": len(ws_val), "val_pos": int(np.sum(ws_val.y == 1.0)),
        },
        "quick": args.quick, "seed": args.seed, "verify": verify,
        "l1_band": band, "band_rows": band_table(curve, band, args.target_fp_per_hour),
        "threshold_note": threshold_note(band, op, curve,
                                         args.target_fp_per_hour),
        # §1—§5 постановки П5а: всё, что нужно отчёту, чтобы показать эффект.
        "long_raw": long_raw_stats,
        "err_l1": err_l1, "err_l2": err_l2, "l2_info": l2_info,
        "err_repeat": args.err_repeat,
        "combo_metrics": combo_metrics, "th_hard": args.th_hard,
        "err_th_l2": args.err_th_l2,
        "heldout_bg_stream": bg_stream, "heldout_bg_minutes": heldout_bg_minutes,
        "heldout_bg_files": len(heldout_bg_paths),
        "heldout_bg_by_duration": bg_by_dur,
        "noise_probe": noise,
        "bg_file_rows": bg_files_at_op,
        "arch_l1": args.arch_l1,
        "budget_l1": budget_l1,
        "budget_l2": arch_budget(ARCH_L2, model_l2),
        "target_fp_per_hour": args.target_fp_per_hour,
        # Каким стримом выбиралась точка L2 и каково разрешение замера.
        "fp_stream": fp_name,
        "fp_stream_alt": alt_name,
        "fp_minutes": fp_minutes,
        "fp_seconds": fp_seconds,
        "fp_resolution": fp_resolution,
        "fp_reach": fp_reach,
        "bg_seconds": (bg_stream["seconds"] if bg_stream else 0.0),
        "l1_label_counts": {
            "pos": int(np.sum(ws_train.y_l1 == 1.0)),
            "neg": int(np.sum(ws_train.y_l1 == 0.0)),
            "l2_pos": int(np.sum(ws_train.y == 1.0)),
            "l2_neg": int(np.sum(ws_train.y == 0.0)),
            "gate_pos": int(np.sum((ws_train.y_l1 == 1.0) & ws_train.gate_mask())),
            "gate_neg": int(np.sum((ws_train.y_l1 == 0.0) & (ws_train.gate_mask()))),
        },
        "long_raw_meta": sorted(os.path.basename(p) for p in long_raw_paths),
        "dataset_dir": os.path.abspath(args.data),
        "decision": decision_res,
    }

    report_path = os.path.join(out_dir, "report.md")
    with open(report_path, "w", encoding="utf-8") as f:
        f.write(build_report(ctx))
    print(f"[10] отчёт -> {report_path}")

    # Метрики в машинночитаемом виде — для сводки лиду и сравнения прогонов.
    metrics = {
        "seed": args.seed, "quick": args.quick, "epochs": args.epochs,
        "l1_band": list(band), "band_rows": ctx["band_rows"],
        "operating_point": op, "val": val_metrics, "holdout": hold_metrics,
        "holdout_stream": hold_stream, "candidates_holdout": cand_hold,
        "holdout_days": sorted(holdout_days),
        "models": {k: {kk: vv for kk, vv in v.items()
                       if kk not in ("path", "layers")}
                   for k, v in info.items()},
        "verify": verify, "quant": quant, "stats": {k: v for k, v in stats.items()
                                    if k not in ("train_bases", "val_bases")},
        "train_bases": len(stats["train_bases"]),
        "val_bases": len(stats["val_bases"]),
        "leak": leak,
        "elapsed_sec": time.time() - t_start,
        "split_by_base": True,
        # §1—§5 постановки П5а — в машинночитаемом виде для сравнения прогонов.
        "long_raw": long_raw_stats,
        "err_repeat": args.err_repeat,
        "err_l1": err_l1, "err_l2": err_l2,
        "th_hard": args.th_hard, "err_th_l2": args.err_th_l2,
        "l2_mix": l2_info,
        "heldout_bg_stream": bg_stream,
        "heldout_bg_minutes": heldout_bg_minutes,
        "heldout_bg_files": len(heldout_bg_paths),
        "heldout_bg_by_duration": bg_by_dur,
        "noise_probe": noise,
        "bg_file_rows": bg_files_at_op,
        "arch_l1": args.arch_l1,
        "budget_l1": budget_l1,
        "budget_l2": arch_budget(ARCH_L2, model_l2),
        "fp_target": args.target_fp_per_hour,
        "fp_stream": fp_name,
        "fp_stream_alt": alt_name,
        "fp_minutes": fp_minutes,
        "fp_seconds": fp_seconds,
        "fp_resolution": fp_resolution,
        "fp_reach": fp_reach,
        "l1_label_counts": ctx["l1_label_counts"],
        "data_dir": os.path.abspath(args.data),
        "combo_metrics": combo_metrics,
        "decision": {
            "mode": ch["mode"],
            "mode_name": ch["mode_name"],
            "fallback": ch.get("fallback", False),
            "fallback_reason": ch.get("fallback_reason", ""),
            "th_l1_invoke": ch.get("th_l1_invoke", 0.35),
            "th_l1_nom": ch.get("th_l1_nom", 0.45),
            "th_floor": ch.get("th_floor", 0.65),
            "th_l2_nom": ch.get("th_l2_nom", 0.80),
            "combo_th": ch.get("combo_th", 0.55),
            "dynamic_k": ch.get("dynamic_k", 2.0),
            "dynamic_min": ch.get("dynamic_min", 0.70),
            "dynamic_max": ch.get("dynamic_max", 0.92),
            "recall_e2e": ch["recall_e2e"],
            "fp_per_hour": ch["fp_per_hour"],
            "recall_e2e_matrix": {m["mode_name"]: m["recall_e2e"] for m in decision_res["alternatives"]},
            "alternatives": decision_res["alternatives"]
        },
    }
    metrics_path = os.path.join(out_dir, "metrics.json")
    with open(metrics_path, "w", encoding="utf-8") as f:
        json.dump(metrics, f, ensure_ascii=False, indent=2)

    # T128 §0, §2: Снимок отпечатков (PR-кривые, ROC-AUC, FP/час, хэши весов)
    fp_path = os.path.join(out_dir, args.fingerprint_name)
    fingerprint = {
        "timestamp": time.strftime("%Y-%m-%d %H:%M:%S"),
        "seed": args.seed,
        "epochs": args.epochs,
        "quick": args.quick,
        "arch_l1": args.arch_l1,
        "isolate_l2": args.isolate_l2,
        "weights": {
            "l1": {"path": info["l1"]["path"], "sha256": sha256_file(info["l1"]["path"]), "params": info["l1"]["n_params_torch"]},
            "l2": {"path": info["l2"]["path"], "sha256": sha256_file(info["l2"]["path"]), "params": info["l2"]["n_params_torch"]}
        },
        "operating_point": op,
        "band_grid": ctx["band_rows"],
        "heldout_bg": {
            "minutes": heldout_bg_minutes,
            "files": len(heldout_bg_paths),
            "candidates": op.get("candidates"),
            "confirmed": op.get("confirmed"),
            "fp_per_hour": op.get("fp_per_hour")
        },
        "c_verify": verify,
        "quant_gap": quant
    }
    with open(fp_path, "w", encoding="utf-8") as f:
        json.dump(fingerprint, f, ensure_ascii=False, indent=2)

    print(f"[OK] {time.time() - t_start:.0f} с, отчёт {report_path}, метрики {metrics_path}, отпечаток {fp_path}")


if __name__ == "__main__":
    main()
