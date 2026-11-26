#include "app_wake.hpp"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_config.hpp"
#include "app_http.hpp"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "sdkconfig.h"

/* Двухуровневый режим (T112 §7).
 *
 * JUDGE_ENABLED=n — ровно прежняя сборка: одна модель microWakeWord 148x40,
 * порог из NVS. Поведение и тексты логов не меняются.
 *
 * JUDGE_ENABLED=y — два уровня: L1 (74x20, мини-CNN «детектор движения») и
 * судья L2 (148x40, отдельно обученная модель того же формата). Старая
 * одноуровневая модель при этом не подключается: её роль играет L2, поэтому
 * образ не несёт два набора одинаковых по размеру весов. */
#if defined(CONFIG_KOUKI_WAKE_JUDGE_ENABLED)
#include "wake_model_ey_gin_l1.h"
#include "wake_model_ey_gin_l2.h"
#else
#include "wake_model_ey_gin.h"
#endif

namespace kouki {
namespace {

const char *const TAG = "kouki.wake";

/* Таблицы mel-фильтров модели microWakeWord INT8: края 40 треугольных
 * фильтров в бинах 512-точечного спектра. Константа на весь модуль. */
const int16_t kMelBinEdges[Wake::kMelBins + 2] = {
    2, 4, 5, 7, 9, 10, 12, 15, 17, 19, 22, 24, 27, 30, 33, 36, 40, 44,
    48, 52, 56, 61, 66, 71, 77, 83, 89, 96, 103, 110, 118, 127, 135,
    145, 155, 165, 177, 188, 201, 214, 228, 243
};

/* Сколько ячеек спектрограммы модели (кадры × mel-бины). */
constexpr int kTotalCells = Wake::kModelFrames * Wake::kMelBins;

#if defined(CONFIG_KOUKI_WAKE_JUDGE_ENABLED)
/* Сколько ячеек в огрублённом окне уровня 1 (74 × 20). */
constexpr int kJudgeCells = Wake::kJudgeFrames * Wake::kJudgeMelBins;

#ifndef WAKE_CONFIG_DECISION_MODE
#define WAKE_CONFIG_DECISION_MODE   0
#endif
#ifndef WAKE_CONFIG_TH_L1_INVOKE
#define WAKE_CONFIG_TH_L1_INVOKE    0.35f
#endif
#ifndef WAKE_CONFIG_TH_L1_NOM
#define WAKE_CONFIG_TH_L1_NOM       0.45f
#endif
#ifndef WAKE_CONFIG_TH_L2_FLOOR
#define WAKE_CONFIG_TH_L2_FLOOR     0.65f
#endif
#ifndef WAKE_CONFIG_TH_L2_NOM
#define WAKE_CONFIG_TH_L2_NOM       0.80f
#endif
#ifndef WAKE_CONFIG_COMBO_THRESHOLD
#define WAKE_CONFIG_COMBO_THRESHOLD 0.55f
#endif
#ifndef WAKE_CONFIG_DYNAMIC_K
#define WAKE_CONFIG_DYNAMIC_K       2.0f
#endif
#ifndef WAKE_CONFIG_DYNAMIC_MIN
#define WAKE_CONFIG_DYNAMIC_MIN     0.70f
#endif
#ifndef WAKE_CONFIG_DYNAMIC_MAX
#define WAKE_CONFIG_DYNAMIC_MAX     0.92f
#endif

/*
 * ШКАЛА ПОРОГОВ — ПРОЦЕНТЫ вероятности (0..100), одна на все три опции и на
 * слайдер NVS: `45` означает «prob ≥ 0.45», `90` — «prob ≥ 0.90». В сравнение
 * значения переводятся делением на 100 — так же, как это делал одноуровневый
 * `KOUKI_WAKE_THRESHOLD` (до T112). Доли 0.20/0.30 из отчёта тренера — это
 * 20 % и 30 %; прошивочные дефолты спеки §7 (45/90) в той же шкале строже,
 * поэтому детектор на них работает в другой рабочей точке (см. отчёт П2).
 */

/* Нейтраль слайдера: при этом значении NVS-порог судьи равен
 * KOUKI_WAKE_L2_THRESHOLD. 65 — заводское значение порога (app_config.h:28),
 * оно же дефолт миграции, поэтому «из коробки» действуют ровно пороги спеки. */
constexpr int kNvsNeutral = KOUKI_CONFIG_DEFAULT_WAKE_THRESHOLD;

constexpr int clamp_int(int v, int lo, int hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

/*
 * Порог судьи L2 в процентах. Спека §7: порог L1 — только Kconfig, а слайдер
 * «Порог уверенности» из NVS в двухуровневом режиме масштабирует L2. Реализация
 * масштабирования — сдвиг: на сколько процентов слайдер ушёл от нейтрали 65, на
 * столько же сдвигается порог судьи. Смысл UI сохраняется («меньше —
 * чувствительнее»), дефолт спеки работает при нетронутой NVS, диапазон
 * ограничен разрешённым для L2 (50..99), чтобы слайдер 10..95 не выводил
 * судью за границы Kconfig.
 */
constexpr int kL2MinPercent = 50;
constexpr int kL2MaxPercent = 99;

constexpr uint8_t l2_threshold_percent(uint8_t nvs)
{
    return (uint8_t)clamp_int(CONFIG_KOUKI_WAKE_L2_THRESHOLD + (int)nvs - kNvsNeutral,
                              kL2MinPercent, kL2MaxPercent);
}

#else  // CONFIG_KOUKI_WAKE_JUDGE_ENABLED

/* Одноуровневый режим (JUDGE_ENABLED=n): шкала прежняя — порог прямо из NVS,
 * дефолты KOUKI_WAKE_THRESHOLD. Второй модели и судьи нет вовсе. */
#endif  // CONFIG_KOUKI_WAKE_JUDGE_ENABLED

#if defined(CONFIG_KOUKI_WAKE_JUDGE_ENABLED)
/* Сколько float в арене активаций судьи (148x40 даёт 35520 float = 138.8 КБ). */
constexpr int kArenaFloats = WAKE_L2_ARENA_FLOATS;
#else
/* Одноуровневый режим: та же арена одноуровневой модели. */
constexpr int kArenaFloats = WAKE_MODEL_ARENA_FLOATS;
#endif

/* Значение «тишины» в логарифмическом mel-спектре: log(1e-6). */
constexpr float kSilenceMelLog = -13.81551f;

/* Модель и раскладка спектрограммы обязаны совпадать: иначе инференс молча
 * читает не те кадры. Проверяем на этапе компиляции. */
#if defined(CONFIG_KOUKI_WAKE_JUDGE_ENABLED)
static_assert(Wake::kModelFrames == WAKE_L2_MODEL_FRAMES, "кадров судьи L2 не совпало");
static_assert(Wake::kMelBins == WAKE_L2_MEL_BINS, "mel-бинов судьи L2 не совпало");
static_assert(Wake::kJudgeFrames == WAKE_L1_MODEL_FRAMES, "кадров детектора L1 не совпало");
static_assert(Wake::kJudgeMelBins == WAKE_L1_MEL_BINS, "mel-бинов детектора L1 не совпало");
/* Огрубление ровно вдвое: 148 -> 74 кадров и 40 -> 20 mel-бинов. Иначе
 * reduce-to-L1 в прошивке разойдётся с reduce_to_l1() тренера, и модель
 * получит не те признаки, на которых обучена. */
static_assert(Wake::kModelFrames == 2 * Wake::kJudgeFrames, "окно L1 не вдвое короче окна L2");
static_assert(Wake::kMelBins == 2 * Wake::kJudgeMelBins, "mel L1 не вдвое грубее L2");
/* Обе арены вместе обязаны влезать в бюджет спеки §6.1 (250 КБ PSRAM). */
static_assert((WAKE_L2_ARENA_FLOATS + WAKE_L1_ARENA_FLOATS) * sizeof(float) <= 250u * 1024u,
              "арены L1+L2 не влезают в бюджет 250 КБ PSRAM (спека §6.1)");
#else
static_assert(Wake::kModelFrames == WAKE_MODEL_FRAMES, "кадров модели не совпало");
static_assert(Wake::kMelBins == WAKE_MODEL_MELS, "mel-бинов модели не совпало");
#endif
static_assert(Wake::kFftPoints == 512, "FFT модели рассчитана на 512 точек");

}  // namespace

const char *wake_decision_mode_name(WakeDecisionMode mode)
{
    switch (mode) {
    case WAKE_DECISION_HARD_CASCADE:   return "cascade";
    case WAKE_DECISION_ADDITIVE:       return "additive";
    case WAKE_DECISION_MULTIPLICATIVE: return "mult";
    case WAKE_DECISION_MARGIN_RATIO:   return "margin";
    case WAKE_DECISION_DYNAMIC:        return "dynamic";
    case WAKE_DECISION_LOGIT_BONUS:    return "logit_bonus";
    default:                           return "unknown";
    }
}

bool EvaluateDecision(float p1, float p2, const WakeDecisionConfig &cfg, float *out_score)
{
    switch (cfg.mode) {
    case WAKE_DECISION_HARD_CASCADE: {
        if (out_score) {
            *out_score = p2;
        }
        return (p1 >= cfg.th_l1_nom && p2 >= cfg.th_l2_nom);
    }
    case WAKE_DECISION_ADDITIVE: {
        float score = p1 + p2;
        if (out_score) {
            *out_score = score;
        }
        if (p2 < cfg.th_l2_floor) {
            return false;
        }
        return (score >= cfg.combo_threshold);
    }
    case WAKE_DECISION_MULTIPLICATIVE: {
        float score = p1 * p2;
        if (out_score) {
            *out_score = score;
        }
        if (p2 < cfg.th_l2_floor) {
            return false;
        }
        return (score >= cfg.combo_threshold);
    }
    case WAKE_DECISION_MARGIN_RATIO: {
        float r1 = (cfg.th_l1_nom > 0.0f) ? (p1 / cfg.th_l1_nom) : 0.0f;
        float r2 = (cfg.th_l2_nom > 0.0f) ? (p2 / cfg.th_l2_nom) : 0.0f;
        float score = r1 * r2;
        if (out_score) {
            *out_score = score;
        }
        if (p2 < cfg.th_l2_floor) {
            return false;
        }
        return (score >= cfg.combo_threshold);
    }
    case WAKE_DECISION_DYNAMIC: {
        if (p1 < cfg.th_l1_invoke) {
            if (out_score) {
                *out_score = cfg.dynamic_max;
            }
            return false;
        }
        float dyn_th = cfg.th_l2_nom - cfg.dynamic_k * (p1 - cfg.th_l1_invoke);
        if (dyn_th < cfg.dynamic_min) {
            dyn_th = cfg.dynamic_min;
        }
        if (dyn_th > cfg.dynamic_max) {
            dyn_th = cfg.dynamic_max;
        }
        if (out_score) {
            *out_score = dyn_th;
        }
        if (p2 < cfg.th_l2_floor) {
            return false;
        }
        return (p2 >= dyn_th);
    }
    case WAKE_DECISION_LOGIT_BONUS: {
        if (p2 < cfg.th_l2_floor) {
            if (out_score) {
                *out_score = p2;
            }
            return false;
        }
        float z1 = (p1 <= 1e-6f) ? -13.8155f : ((p1 >= 1.0f - 1e-6f) ? 13.8155f : logf(p1 / (1.0f - p1)));
        if (z1 < cfg.tau1) {
            if (out_score) {
                *out_score = p2;
            }
            return false;
        }
        float z2 = (p2 <= 1e-6f) ? -13.8155f : ((p2 >= 1.0f - 1e-6f) ? 13.8155f : logf(p2 / (1.0f - p2)));
        float excess = z1 - cfg.tau1;
        if (excess < 0.0f) {
            excess = 0.0f;
        }
        float s_logit = z2 + cfg.alpha * excess;
        bool det = (s_logit >= cfg.tau2);
        float score = (s_logit >= 13.8155f) ? 1.0f : ((s_logit <= -13.8155f) ? 0.0f : (1.0f / (1.0f + expf(-s_logit))));
        if (out_score) {
            *out_score = score;
        }
        return det;
    }
    default:
        if (out_score) {
            *out_score = 0.0f;
        }
        return false;
    }
}

Wake::Wake(Config &config, Http &http) : m_config(config), m_http(http), m_telemetry(config, http) {}

void Wake::apply_profile(uint8_t profile)
{
    m_active_profile = profile;
    m_decision_cfg.mode = WAKE_DECISION_MULTIPLICATIVE;
    switch (profile) {
        case 1: // Recall (тихий голос, дистанция): Rec 74.85%, total_fpr 9.48%
            m_decision_cfg.th_l1_invoke = 0.30f;
            m_decision_cfg.th_l1_nom = 0.30f;
            m_decision_cfg.th_l2_floor = 0.45f;
            m_decision_cfg.th_l2_nom = 0.60f;
            m_decision_cfg.combo_threshold = 0.25f;
            break;
        case 3: // Lowest FPR (строгий, защита от ТВ): Rec 68.05%, total_fpr 5.83%
            m_decision_cfg.th_l1_invoke = 0.30f;
            m_decision_cfg.th_l1_nom = 0.30f;
            m_decision_cfg.th_l2_floor = 0.45f;
            m_decision_cfg.th_l2_nom = 0.50f;
            m_decision_cfg.combo_threshold = 0.55f;
            break;
        case 2: // Standard (сбалансированный): Rec 72.19%, total_fpr 7.73%
        default:
            m_decision_cfg.th_l1_invoke = 0.40f;
            m_decision_cfg.th_l1_nom = 0.40f;
            m_decision_cfg.th_l2_floor = 0.55f;
            m_decision_cfg.th_l2_nom = 0.65f;
            m_decision_cfg.combo_threshold = 0.30f;
            break;
    }
    m_telemetry.set_thresholds(m_decision_cfg.th_l1_invoke, m_decision_cfg.combo_threshold);
}

bool Wake::lock_state()
{
    if (m_mutex != nullptr) {
        xSemaphoreTake(m_mutex, portMAX_DELAY);
        return true;
    }
    SemaphoreHandle_t created = xSemaphoreCreateMutex();
    if (created == nullptr) {
        return false;
    }
    taskENTER_CRITICAL(&m_spinlock);
    if (m_mutex == nullptr) {
        m_mutex = created;
        created = nullptr;
    }
    taskEXIT_CRITICAL(&m_spinlock);
    if (created != nullptr) {
        vSemaphoreDelete(created);
    }
    if (m_mutex == nullptr) {
        return false;
    }
    xSemaphoreTake(m_mutex, portMAX_DELAY);
    return true;
}

void Wake::unlock_state()
{
    if (m_mutex != nullptr) {
        xSemaphoreGive(m_mutex);
    }
}

static void normalize_mel_slice(const float *src, float *dst)
{
    float sum = 0.0f;
    float sq_sum = 0.0f;
    for (int c = 0; c < Wake::kTotalCells; c++) {
        float v = src[c];
        sum += v;
        sq_sum += v * v;
    }
    float mean = sum / (float)Wake::kTotalCells;
    float var = (sq_sum / (float)Wake::kTotalCells) - (mean * mean);
    float std = sqrtf((var > 1e-6f) ? var : 1e-6f);

    for (int c = 0; c < Wake::kTotalCells; c++) {
        dst[c] = (src[c] - mean) / std;
    }
}

void Wake::reset_locked()
{
    m_step_buf_len = 0;
    m_step_counter = 0;
    m_consecutive_hits = 0;
    m_l1_hits_mask = 0;
    m_pending_l2 = false;
    m_pending_l2_frames_left = 0;
    m_trigger_l1_prob = 0.0f;
    m_step_peak = 0;
    m_frames_collected = 0;
    if (m_spectrogram) {
        for (int c = 0; c < kTotalHistoryCells; c++) {
            m_spectrogram[c] = kSilenceMelLog;
        }
    }
    memset(m_pcm_window, 0, sizeof(m_pcm_window));
    memset(m_frame_peak, 0, sizeof(m_frame_peak));
}

#if defined(CONFIG_KOUKI_WAKE_JUDGE_ENABLED)
/*
 * Огрублённое окно уровня 1 из уже нормированной спектрограммы: mel-бины
 * попарным средним 40→20, кадры попарным средним 148→74. Ровно та же
 * операция, что reduce_to_l1() тренера (tools/train_wake_pair.py:210-214):
 * L1 обучен на таком окне, и любое расхождение порядка свёртки/усреднения
 * дало бы ей не те признаки. Второй проход по PCM и второй FFT не нужны:
 * m_norm_spec уже посчитан для судьи на этом же шаге.
 */
void Wake::reduce_to_l1()
{
    const float *src = m_norm_spec;  // 148 кадров × 40 mel
    float *dst = m_l1_spec;          // 74 кадра × 20 mel

    for (int f = 0; f < kJudgeFrames; f++) {
        for (int m = 0; m < kJudgeMelBins; m++) {
            const float a = src[(2 * f) * kMelBins + 2 * m];
            const float b = src[(2 * f) * kMelBins + 2 * m + 1];
            const float c = src[(2 * f + 1) * kMelBins + 2 * m];
            const float d = src[(2 * f + 1) * kMelBins + 2 * m + 1];
            dst[f * kJudgeMelBins + m] = 0.25f * (a + b + c + d);
        }
    }
}
#endif  // CONFIG_KOUKI_WAKE_JUDGE_ENABLED

esp_err_t Wake::init()
{
    if (!lock_state()) {
        return ESP_ERR_NO_MEM;
    }

    if (m_initialized) {
        unlock_state();
        return ESP_OK;
    }

    if (!m_config.wake_enabled()) {
        unlock_state();
        ESP_LOGI(TAG, "детектор wake-word выключен в конфигурации NVS (wake_en=0)");
        return ESP_ERR_NOT_SUPPORTED;
    }

    m_fft = dl_rfft_f32_init(kFftPoints, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!m_fft) {
        unlock_state();
        ESP_LOGE(TAG, "не удалось инициализировать FFT-инстанс %d точек", kFftPoints);
        return ESP_ERR_NO_MEM;
    }

    for (int i = 0; i < kFrameLen; i++) {
        m_hann_window[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i / (float)(kFrameLen - 1)));
    }
    memset(m_pcm_window, 0, sizeof(m_pcm_window));
    m_step_buf_len = 0;

    /* Аллокация буфера спектрограммы (24.6 КБ) в PSRAM или куче */
    m_spectrogram = (float *)heap_caps_malloc(kTotalHistoryCells * sizeof(float), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!m_spectrogram) {
        m_spectrogram = (float *)heap_caps_malloc(kTotalHistoryCells * sizeof(float), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!m_spectrogram) {
        ESP_LOGE(TAG, "не удалось выделить память под буфер спектрограммы (%u байт)", (unsigned)(kTotalHistoryCells * sizeof(float)));
        dl_rfft_f32_deinit(m_fft);
        m_fft = nullptr;
        unlock_state();
        return ESP_ERR_NO_MEM;
    }
    for (int c = 0; c < kTotalHistoryCells; c++) {
        m_spectrogram[c] = kSilenceMelLog;
    }
    memset(m_frame_peak, 0, sizeof(m_frame_peak));
    m_step_peak = 0;

    /* Буфер нормализованной спектрограммы для инференса */
    m_norm_spec = (float *)heap_caps_malloc(kTotalCells * sizeof(float), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!m_norm_spec) {
        m_norm_spec = (float *)heap_caps_malloc(kTotalCells * sizeof(float), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!m_norm_spec) {
        free(m_spectrogram);
        m_spectrogram = nullptr;
        dl_rfft_f32_deinit(m_fft);
        m_fft = nullptr;
        unlock_state();
        return ESP_ERR_NO_MEM;
    }
    memset(m_norm_spec, 0, kTotalCells * sizeof(float));

    /* Арена промежуточных активаций инференса (142 КБ) в PSRAM. В двухуровневом
     * режиме она принадлежит судье L2: окно у него то же 148x40, что у
     * одноуровневой модели, поэтому и размер арены тот же. */
    m_infer_arena = (float *)heap_caps_malloc(kArenaFloats * sizeof(float), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!m_infer_arena) {
        m_infer_arena = (float *)heap_caps_malloc(kArenaFloats * sizeof(float), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!m_infer_arena) {
        ESP_LOGE(TAG, "не удалось выделить память под арену активаций (%u байт)", (unsigned)(kArenaFloats * sizeof(float)));
        free(m_norm_spec);
        m_norm_spec = nullptr;
        free(m_spectrogram);
        m_spectrogram = nullptr;
        dl_rfft_f32_deinit(m_fft);
        m_fft = nullptr;
        unlock_state();
        return ESP_ERR_NO_MEM;
    }
    memset(m_infer_arena, 0, kArenaFloats * sizeof(float));

#if defined(CONFIG_KOUKI_WAKE_JUDGE_ENABLED)
    /* Арена L1 и её огрублённое окно (17.5 КБ + 5.9 КБ): одна аллокация, окно
     * сразу за ареной. Смещение 4480 float = 17920 байт кратно 16, поэтому
     * окно выровнено так же, как арена. */
    m_judge_arena = (float *)heap_caps_malloc((WAKE_L1_ARENA_FLOATS + kJudgeCells) * sizeof(float),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!m_judge_arena) {
        m_judge_arena = (float *)heap_caps_malloc((WAKE_L1_ARENA_FLOATS + kJudgeCells) * sizeof(float),
                                                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (m_judge_arena) {
        memset(m_judge_arena, 0, (WAKE_L1_ARENA_FLOATS + kJudgeCells) * sizeof(float));
        m_l1_spec = m_judge_arena + WAKE_L1_ARENA_FLOATS;
        m_judge_ok = true;
    } else {
        /* Детектор не падает: без судьи он бесполезен, но станция должна
         * продолжать работать по кнопке. Кандидаты L1 будут отклоняться
         * (fail-closed), причина — в логе ниже. */
        m_l1_spec = nullptr;
        m_judge_ok = false;
        ESP_LOGE(TAG, "не удалось выделить память под арену уровня 1 (%u байт): судья недоступен, "
                      "кандидаты будут отклоняться (fail-closed)",
                 (unsigned)((WAKE_L1_ARENA_FLOATS + kJudgeCells) * sizeof(float)));
    }
#endif

    m_step_counter = 0;
    m_frames_collected = 0;
    m_consecutive_hits = 0;
    m_l1_hits_mask = 0;
    m_pending_l2 = false;
    m_pending_l2_frames_left = 0;
    m_trigger_l1_prob = 0.0f;
    m_judge_warned = false;
#ifndef ESP_PLATFORM
    /* Счётчики вызовов судьи — наблюдаемая величина стенда: сбрасываем вместе
     * с состоянием, чтобы «L1 ниже порога → L2 не звали» мерялось от init. */
    m_host_l1_calls = 0;
    m_host_l2_calls = 0;
    m_host_l2_runs = 0;
#endif
    m_initialized = true;
    m_ready.store(true, std::memory_order_release);

#if defined(CONFIG_KOUKI_WAKE_JUDGE_ENABLED)
    /* В двухуровневом режиме в лог идут три числа: вес L1, вес L2 и пороги
     * (L1 — только Kconfig, L2 — с учётом слайдера NVS). Порог L2 печатаем
     * уже масштабированным: по логу видно, что реально действует. */
    const uint8_t l2_pct = l2_threshold_percent(m_config.wake_threshold());

    m_decision_cfg.mode = (WakeDecisionMode)WAKE_CONFIG_DECISION_MODE;
    m_decision_cfg.th_l1_invoke = WAKE_CONFIG_TH_L1_INVOKE;
    m_decision_cfg.th_l1_nom = (float)CONFIG_KOUKI_WAKE_L1_THRESHOLD / 100.0f;
    m_decision_cfg.th_l2_floor = WAKE_CONFIG_TH_L2_FLOOR;
    m_decision_cfg.th_l2_nom = (float)l2_pct / 100.0f;
    m_decision_cfg.combo_threshold = WAKE_CONFIG_COMBO_THRESHOLD;
    m_decision_cfg.dynamic_k = WAKE_CONFIG_DYNAMIC_K;
    m_decision_cfg.dynamic_min = WAKE_CONFIG_DYNAMIC_MIN;
    m_decision_cfg.dynamic_max = WAKE_CONFIG_DYNAMIC_MAX;
    m_decision_cfg.tau1 = WAKE_CONFIG_TAU1;
    m_decision_cfg.tau2 = WAKE_CONFIG_TAU2;
    m_decision_cfg.alpha = WAKE_CONFIG_ALPHA;

    apply_profile(m_config.wake_profile());

    const uint8_t nvs_mode = m_config.wake_mode_nvs();
    if (nvs_mode <= 5) {
        m_decision_cfg.mode = (WakeDecisionMode)nvs_mode;
    } else if (nvs_mode != 255) {
        ESP_LOGW(TAG, "некорректный wake_mode в NVS (%u), откат на auto", (unsigned)nvs_mode);
    }

    const uint8_t nvs_combo = m_config.wake_combo_th_nvs();
    if (nvs_combo >= 10 && nvs_combo <= 95) {
        if (m_decision_cfg.mode == WAKE_DECISION_ADDITIVE || m_decision_cfg.mode == WAKE_DECISION_MARGIN_RATIO) {
            m_decision_cfg.combo_threshold = (float)nvs_combo * 2.0f / 100.0f;
        } else {
            m_decision_cfg.combo_threshold = (float)nvs_combo / 100.0f;
        }
    }

    const char *source_str = (nvs_mode == 255 || nvs_mode > 5) ? "auto" : "nvs";
    const char *mode_full = (m_decision_cfg.mode == WAKE_DECISION_HARD_CASCADE) ? "cascade" :
                            (m_decision_cfg.mode == WAKE_DECISION_ADDITIVE) ? "additive" :
                            (m_decision_cfg.mode == WAKE_DECISION_MULTIPLICATIVE) ? "multiplicative" :
                            (m_decision_cfg.mode == WAKE_DECISION_MARGIN_RATIO) ? "margin" :
                            (m_decision_cfg.mode == WAKE_DECISION_DYNAMIC) ? "dynamic" :
                            (m_decision_cfg.mode == WAKE_DECISION_LOGIT_BONUS) ? "logit_bonus" : "unknown";

    unlock_state();
    ESP_LOGI(TAG, "детектор «эй гин» готов: профиль %u, два уровня INT8 (l1 %u байт, l2 %u байт), "
                  "пороги l1 %.2f, l2 %.2f, combo %.2f, окно %d с",
             (unsigned)m_config.wake_profile(),
             (unsigned)WAKE_L1_MODEL_LEN, (unsigned)WAKE_L2_MODEL_LEN,
             (double)m_decision_cfg.th_l1_nom, (double)m_decision_cfg.th_l2_nom,
             (double)m_decision_cfg.combo_threshold, 1);
    ESP_LOGI(TAG, "wake: режим %s -> %s (combo %.2f, floor %.2f)",
             source_str, mode_full, (double)m_decision_cfg.combo_threshold, (double)m_decision_cfg.th_l2_floor);
#else
    const uint8_t th = m_config.wake_threshold();
    unlock_state();
    ESP_LOGI(TAG, "детектор «эй гин» готов: microWakeWord INT8 (%u байт), порог %u%% (%.2f), окно %d с",
             (unsigned)WAKE_MODEL_EY_GIN_LEN, (unsigned)th, (double)th / 100.0, 1);
#endif

    /* Первые секунды после старта — щелчки включения и DC-переход микрофона;
       на пороге 65 % они дают ложный хит. Глушим детектор, пока тракт не уляжется. */
    mute(10000);

    m_telemetry.init();
#ifdef ESP_PLATFORM
    if (!m_telemetry_preroll_buf) {
        m_telemetry_preroll_buf = (int16_t *)heap_caps_malloc(
            kWakeTelemetryPreRollSamples * sizeof(int16_t),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        );
    }
#else
    if (!m_telemetry_preroll_buf) {
        m_telemetry_preroll_buf = (int16_t *)malloc(kWakeTelemetryPreRollSamples * sizeof(int16_t));
    }
#endif

    return ESP_OK;
}

void Wake::deinit()
{
    m_telemetry.deinit();
    if (m_telemetry_preroll_buf) {
        free(m_telemetry_preroll_buf);
        m_telemetry_preroll_buf = nullptr;
    }
    const bool locked = lock_state();
    m_ready.store(false, std::memory_order_release);
    m_initialized = false;
    if (m_fft) {
        dl_rfft_f32_deinit(m_fft);
        m_fft = nullptr;
    }
    if (m_spectrogram) {
        free(m_spectrogram);
        m_spectrogram = nullptr;
    }
    if (m_norm_spec) {
        free(m_norm_spec);
        m_norm_spec = nullptr;
    }
    if (m_infer_arena) {
        free(m_infer_arena);
        m_infer_arena = nullptr;
    }
    if (m_judge_arena) {
        /* Арена L1 и огрублённое окно — одна аллокация, второй free не нужен. */
        free(m_judge_arena);
        m_judge_arena = nullptr;
        m_l1_spec = nullptr;
    }
    m_judge_ok = false;
    m_judge_warned = false;
    reset_locked();
    if (locked) {
        unlock_state();
    }
}

bool Wake::is_ready()
{
    return m_ready.load(std::memory_order_acquire) && m_config.wake_enabled();
}

const char *Wake::model() const
{
    return "эй гин";
}

void Wake::mute(int duration_ms)
{
    if (duration_ms > 0) {
        const int64_t until_us = esp_timer_get_time() + (int64_t)duration_ms * 1000;
        int64_t cur = m_mute_until_us.load(std::memory_order_relaxed);
        while (until_us > cur &&
               !m_mute_until_us.compare_exchange_weak(cur, until_us,
                                                       std::memory_order_release,
                                                       std::memory_order_relaxed)) {
        }
    }
    reset();
}

void Wake::reset()
{
    const bool locked = lock_state();
    reset_locked();
    m_telemetry.clear_preroll(true);
    if (locked) {
        unlock_state();
    }
}

int Wake::copy_preroll_locked(int16_t *dst, int max_samples)
{
    if (!dst || max_samples <= 0) {
        return 0;
    }

    int n = (int)m_preroll_len;
    if (n > max_samples) {
        n = max_samples;
    }
    const size_t start = (m_preroll_write + kPrerollSamples - (size_t)n) % kPrerollSamples;
    const size_t first = kPrerollSamples - start;
    if ((size_t)n <= first) {
        memcpy(dst, &m_preroll[start], (size_t)n * sizeof(int16_t));
    } else {
        memcpy(dst, &m_preroll[start], first * sizeof(int16_t));
        memcpy(dst + first, m_preroll, ((size_t)n - first) * sizeof(int16_t));
    }

    return n;
}

int Wake::get_preroll(int16_t *dst, int max_samples)
{
    if (!lock_state()) {
        return 0;
    }
    int n = copy_preroll_locked(dst, max_samples);
    unlock_state();
    return n;
}

void Wake::preroll_clear()
{
    if (!lock_state()) {
        return;
    }
    m_preroll_len = 0;
    m_preroll_write = 0;
    m_telemetry.clear_preroll(false);
    unlock_state();
}

void Wake::feed_audio(const int16_t *mono, size_t count)
{
    if (esp_timer_get_time() < m_mute_until_us.load(std::memory_order_acquire)) {
        return;
    }
    m_telemetry.feed_audio(mono, count);
}

void Wake::process_frame()
{
    memset(m_fft_buf, 0, sizeof(m_fft_buf));

    for (int i = 0; i < kFrameLen; i++) {
        m_fft_buf[i] = m_pcm_window[i] * m_hann_window[i];
    }

    dl_rfft_f32_run(m_fft, m_fft_buf);

    /* Вычисление спектра мощности */
    m_power_spec[0] = (m_fft_buf[0] * m_fft_buf[0]) / (float)kFrameLen;
    m_power_spec[kFftPoints / 2] = (m_fft_buf[1] * m_fft_buf[1]) / (float)kFrameLen;
    for (int k = 1; k < kFftPoints / 2; k++) {
        float re = m_fft_buf[2 * k];
        float im = m_fft_buf[2 * k + 1];
        m_power_spec[k] = (re * re + im * im) / (float)kFrameLen;
    }

    /* Mel-фильтры */
    float log_mel[kMelBins];
    for (int m = 0; m < kMelBins; m++) {
        int left = kMelBinEdges[m];
        int center = kMelBinEdges[m + 1];
        int right = kMelBinEdges[m + 2];
        float energy = 0.0f;

        for (int k = left; k < center; k++) {
            float w = (float)(k - left) / (float)(center - left);
            energy += m_power_spec[k] * w;
        }
        for (int k = center; k < right; k++) {
            float w = (float)(right - k) / (float)(right - center);
            energy += m_power_spec[k] * w;
        }
        log_mel[m] = logf(energy + 1e-6f);
    }

    /* Сдвиг матрицы спектрограммы на 1 фрейм влево */
    memmove(m_spectrogram, m_spectrogram + kMelBins,
            (kHistoryFrames - 1) * kMelBins * sizeof(float));
    memcpy(m_spectrogram + (kHistoryFrames - 1) * kMelBins,
           log_mel, kMelBins * sizeof(float));
}

bool Wake::feed(const int16_t *pcm, int samples)
{
    if (!m_ready.load(std::memory_order_acquire) ||
        !m_config.wake_enabled() || !pcm || samples <= 0) {
        return false;
    }

    if (esp_timer_get_time() < m_mute_until_us.load(std::memory_order_acquire)) {
        return false;
    }

    /* Буфер предзаписи наполняем всегда, когда детектор не заглушён. */
    {
        size_t n = (size_t)samples;
        const int16_t *src = pcm;
        while (n > 0) {
            const size_t space = kPrerollSamples - m_preroll_write;
            const size_t take = (n < space) ? n : space;
            memcpy(&m_preroll[m_preroll_write], src, take * sizeof(int16_t));
            m_preroll_write = (m_preroll_write + take) % kPrerollSamples;
            if (m_preroll_len < kPrerollSamples) {
                m_preroll_len += take;
                if (m_preroll_len > kPrerollSamples) {
                    m_preroll_len = kPrerollSamples;
                }
            }
            src += take;
            n -= take;
        }
    }

    if (!lock_state()) {
        return false;
    }

    if (!m_initialized || !m_fft || !m_spectrogram || !m_norm_spec || !m_infer_arena ||
        esp_timer_get_time() < m_mute_until_us.load(std::memory_order_acquire)) {
        unlock_state();
        return false;
    }

    bool detected = false;
#if defined(CONFIG_KOUKI_WAKE_JUDGE_ENABLED)
    const uint8_t cur_prof = m_config.wake_profile();
    if (cur_prof != m_active_profile) {
        apply_profile(cur_prof);
    }
#else
    const float threshold = (float)m_config.wake_threshold() / 100.0f;
#endif

    for (int i = 0; i < samples; i++) {
        int16_t val = pcm[i];
        int16_t abs_val = (val < 0) ? (int16_t)-val : val;
        if (abs_val > m_step_peak) {
            m_step_peak = abs_val;
        }

        m_step_buf[m_step_buf_len++] = (float)val / 32768.0f;

        if (m_step_buf_len >= kFrameStep) {
            m_step_buf_len = 0;

            /* Сохраняем пиковую амплитуду за шаг 160 сэмплов */
            memmove(m_frame_peak, m_frame_peak + 1, (kHistoryFrames - 1) * sizeof(int16_t));
            m_frame_peak[kHistoryFrames - 1] = m_step_peak;
            m_step_peak = 0;

            /* Блочный сдвиг окна PCM на FRAME_STEP сэмплов */
            memmove(m_pcm_window, m_pcm_window + kFrameStep, (kFrameLen - kFrameStep) * sizeof(float));
            memcpy(m_pcm_window + (kFrameLen - kFrameStep), m_step_buf, kFrameStep * sizeof(float));

            process_frame();
            if (m_frames_collected < kHistoryFrames) {
                m_frames_collected++;
            }

#if defined(CONFIG_KOUKI_WAKE_JUDGE_ENABLED)
            /* Если взведено ожидание +3 кадров для multi-offset L2: */
            if (m_pending_l2) {
                m_pending_l2_frames_left--;
                if (m_pending_l2_frames_left > 0) {
                    continue;
                }

                /* Ожидание +3 кадров (30 мс) завершено!
                 * Прогоняем L2 по 3 окнам:
                 * - смещение -3 кадра (начало на фрейме 0)
                 * - смещение  0 кадров (начало на фрейме 3)
                 * - смещение +3 кадра (начало на фрейме 6) */
                float p2_max = 0.0f;
#ifndef ESP_PLATFORM
                m_host_l2_calls++;
#endif
                for (int off = 0; off < 3; off++) {
                    const float *slice = m_spectrogram + (off * 3) * kMelBins;
                    normalize_mel_slice(slice, m_norm_spec);
                    float p2 = wake_l2_infer(m_norm_spec, m_infer_arena);
#ifndef ESP_PLATFORM
                    m_host_l2_runs++;
                    if (m_host_mock) {
                        p2 = m_host_l2_prob;
                    }
#endif
                    if (p2 > p2_max) {
                        p2_max = p2;
                    }
                }

                float score = 0.0f;
                const bool decision = EvaluateDecision(m_trigger_l1_prob, p2_max, m_decision_cfg, &score);

                // Фиксация вердикта L2 в слоте телеметрии (T131)
                m_telemetry.on_l2_verdict(p2_max, decision);

                const float l1_logged = m_trigger_l1_prob;
                if (decision) {
                    m_consecutive_hits = 0;
                    m_l1_hits_mask = 0;
                    m_pending_l2 = false;
                    reset_locked();
                    if (esp_timer_get_time() >= m_mute_until_us.load(std::memory_order_acquire)) {
                        if (m_decision_cfg.mode == WAKE_DECISION_HARD_CASCADE) {
                            ESP_LOGI(TAG, "wake подтверждён (l1=%.2f, l2=%.2f)", (double)l1_logged, (double)p2_max);
                        } else {
                            ESP_LOGI(TAG, "wake подтверждён (mode=%s, l1=%.2f, l2=%.2f, score=%.3f)",
                                     wake_decision_mode_name(m_decision_cfg.mode),
                                     (double)l1_logged, (double)p2_max, (double)score);
                        }
                        detected = true;
                    }
                } else {
                    m_consecutive_hits = 0;
                    m_l1_hits_mask = 0;
                    m_pending_l2 = false;
                    if (m_decision_cfg.mode == WAKE_DECISION_HARD_CASCADE) {
                        ESP_LOGI(TAG, "судья отклонил кандидата (l1=%.2f, l2=%.2f)", (double)l1_logged, (double)p2_max);
                    } else {
                        ESP_LOGI(TAG, "судья отклонил кандидата (mode=%s, l1=%.2f, l2=%.2f, score=%.3f)",
                                 wake_decision_mode_name(m_decision_cfg.mode),
                                 (double)l1_logged, (double)p2_max, (double)score);
                    }
                }
                continue;
            }
#endif

            m_step_counter++;

            /* Инференс каждые 10 фреймов (каждые 100 мс) для более отзывчивой реакции */
            if (m_step_counter >= 10) {
                m_step_counter = 0;

                /* Не запускаем инференс первые 30 фреймов (300 мс) после сброса */
                if (m_frames_collected < 30) {
                    m_consecutive_hits = 0;
                    m_l1_hits_mask = 0;
                    continue;
                }

                /* Энергетический фильтр: отсекает аппаратный ноль и глубокую тишину */
                int16_t window_max = 0;
                for (int f = 0; f < kHistoryFrames; f++) {
                    if (m_frame_peak[f] > window_max) {
                        window_max = m_frame_peak[f];
                    }
                }

                if (window_max < 500) {
                    m_consecutive_hits = 0;
                    m_l1_hits_mask = 0;
                    continue;
                }

                /* Стандартизация спектрограммы самого свежего окна 148x40 (смещение +6 в буфере 154) */
                const float *latest_window = m_spectrogram + (kHistoryFrames - kModelFrames) * kMelBins;
                normalize_mel_slice(latest_window, m_norm_spec);

#if defined(CONFIG_KOUKI_WAKE_JUDGE_ENABLED)
                /* Уровень 1: лёгкий детектор движения на огрублённом окне
                 * 74x20. Считается на КАЖДОМ инференсном шаге (100 мс) —
                 * второй проход по PCM не нужен, спектрограмма уже готова.
                 * Ниже порога L1 кандидата нет: сглаживание сбрасываем
                 * и судью не зовём вообще. */
                /* Fail-closed (спека §7/§9): без арены L1 судья немой, и
                 * пропускать wake нельзя. Проверяем ДО reduce_to_l1(): без
                 * этой ветки разыменовали бы nullptr и уронили станцию.
                 * Лог — однократный: причина уже записана в init(), а повтор
                 * каждые 100 мс забил бы журнал на сутки вперёд. */
                if (!m_judge_ok || !m_l1_spec) {
                    m_consecutive_hits = 0;
                    m_l1_hits_mask = 0;
                    if (!m_judge_warned) {
                        m_judge_warned = true;
                        ESP_LOGW(TAG, "судья недоступен — кандидаты отклоняются (fail-closed)");
                    }
                    continue;
                }

                reduce_to_l1();
                float l1_prob = wake_l1_infer(m_l1_spec, m_judge_arena);
#ifndef ESP_PLATFORM
                m_host_l1_calls++;
                if (m_host_mock) {
                    l1_prob = m_host_l1_prob;
                }
#endif

                const float invoke_th = (m_decision_cfg.mode == WAKE_DECISION_HARD_CASCADE)
                                            ? m_decision_cfg.th_l1_nom
                                            : m_decision_cfg.th_l1_invoke;
                bool hit = (l1_prob >= invoke_th);
                m_l1_hits_mask = ((m_l1_hits_mask << 1) | (hit ? 1 : 0)) & 0x07;
                int hits_count = ((m_l1_hits_mask & 1) ? 1 : 0) +
                                 ((m_l1_hits_mask & 2) ? 1 : 0) +
                                 ((m_l1_hits_mask & 4) ? 1 : 0);

                if (hits_count < 2) {
                    continue;
                }

                /* Сглаживание L1 («2 из 3 кадров»): кандидат обнаружен!
                 * Взводим ожидание +3 кадров для запуска multi-offset L2. */
                m_pending_l2 = true;
                m_pending_l2_frames_left = 3;
                m_trigger_l1_prob = l1_prob;

                // T131: захват сэмпла телеметрии (SPIRAM буфер под lock_state, 0 байт стека и 0 байт SRAM)
                const int preroll_copied = (m_telemetry_preroll_buf != nullptr)
                    ? copy_preroll_locked(m_telemetry_preroll_buf, (int)kWakeTelemetryPreRollSamples)
                    : 0;
                m_telemetry.on_l1_candidate(
                    l1_prob,
                    WAKE_TRIGGER_TYPE_L1_ONLY,
                    m_telemetry_preroll_buf,
                    (size_t)preroll_copied
                );
#else
                float prob = wake_model_ey_gin_infer(m_norm_spec, m_infer_arena);

                /* Диагностика: видно почти-срабатывания, по ним подбирается порог. */
                if (prob >= 0.5f) {
                    ESP_LOGD(TAG, "wake prob=%.3f (порог %.2f)", (double)prob, (double)threshold);
                }

                bool hit = false;
                if (prob >= threshold) {
                    m_consecutive_hits++;
                    if (m_consecutive_hits >= 2) {
                        hit = true;
                    }
                } else {
                    m_consecutive_hits = 0;
                }

                if (hit) {
                    m_consecutive_hits = 0;
                    reset_locked();
                    if (esp_timer_get_time() >= m_mute_until_us.load(std::memory_order_acquire)) {
                        ESP_LOGI(TAG, "распознано «эй гин»! prob=%.3f (порог NVS=%.2f)",
                                 (double)prob, (double)threshold);
                        detected = true;
                    }

                    // T131: захват сэмпла в одноуровневом режиме
                    const int preroll_copied = (m_telemetry_preroll_buf != nullptr)
                        ? copy_preroll_locked(m_telemetry_preroll_buf, (int)kWakeTelemetryPreRollSamples)
                        : 0;
#ifdef ESP_PLATFORM
                    const uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000ULL);
#else
                    const uint64_t now_ms = (uint64_t)m_frames_collected * 10ULL;
#endif
                    m_telemetry.on_l1_candidate(
                        prob,
                        WAKE_TRIGGER_TYPE_L2_CONFIRMED,
                        m_telemetry_preroll_buf,
                        (size_t)preroll_copied
                    );
                    m_telemetry.on_l2_verdict(prob, true);
                }
#endif
            }
        }
    }

    unlock_state();
    return detected;
}

void Wake::telemetry_flush()
{
#ifdef ESP_PLATFORM
    m_telemetry.trigger_flush();
#else
    m_telemetry.flush_sync(true);
#endif
}

Wake &wake()
{
    static Wake s_instance(config(), http());
    return s_instance;
}

#ifndef ESP_PLATFORM
/* Хуки host-стенда (T112 П2): в образ не попадают — ветка только для сборки
 * стендов, где нет ESP_PLATFORM. Подмена вероятностей стоит ПОСЛЕ настоящего
 * инференса (см. feed()), поэтому ни пороги, ни арифметика L1/L2 не меняются,
 * а счётчики вызовов остаются честными. */
void Wake::host_set_judge_mock(bool enabled, float l1_prob, float l2_prob)
{
    m_host_mock = enabled;
    m_host_l1_prob = l1_prob;
    m_host_l2_prob = l2_prob;
}
#endif

}  // namespace kouki

// Тонкий C-фасад: тела — по одной строке, поведение и esp_err_t 1:1 с прежним
// app_wake.c. Публичный app_wake.h не менялся.
extern "C" {

esp_err_t kouki_wake_init(void)
{
    return kouki::wake().init();
}

void kouki_wake_deinit(void)
{
    kouki::wake().deinit();
}

bool kouki_wake_is_ready(void)
{
    return kouki::wake().is_ready();
}

const char *kouki_wake_model(void)
{
    return kouki::wake().model();
}

void kouki_wake_mute(int duration_ms)
{
    kouki::wake().mute(duration_ms);
}

void kouki_wake_reset(void)
{
    kouki::wake().reset();
}

int kouki_wake_get_preroll(int16_t *dst, int max_samples)
{
    return kouki::wake().get_preroll(dst, max_samples);
}

void kouki_wake_preroll_clear(void)
{
    kouki::wake().preroll_clear();
}

bool kouki_wake_feed(const int16_t *pcm, int samples)
{
    return kouki::wake().feed(pcm, samples);
}

void kouki_wake_print_mode_diag(void)
{
    const kouki::WakeDecisionConfig &cfg = kouki::wake().decision_config();
    const uint8_t nvs_mode = kouki::config().wake_mode_nvs();
    const uint8_t nvs_combo = kouki::config().wake_combo_th_nvs();
    const char *eff_name = kouki::wake_decision_mode_name(cfg.mode);

    if (nvs_mode == 255) {
        printf("wake_mode: auto -> %s\n", eff_name);
    } else {
        printf("wake_mode: %s (NVS)\n", eff_name);
    }

    if (nvs_combo != 0) {
        printf("wake_combo_th: %u (NVS)\n", (unsigned)nvs_combo);
    } else {
        printf("wake_combo_th: %u\n", (unsigned)(cfg.combo_threshold * 100.0f + 0.5f));
    }

    printf("wake_floor: %u\n", (unsigned)(cfg.th_l2_floor * 100.0f + 0.5f));
}

kouki_wake_telemetry_pool_t *kouki_wake_get_telemetry_pool(void)
{
    return &kouki::wake().telemetry_pool();
}

void kouki_wake_telemetry_flush(void)
{
    kouki::wake().telemetry_flush();
}

}  // extern "C"
