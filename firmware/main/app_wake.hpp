#ifndef APP_WAKE_HPP
#define APP_WAKE_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>

// C-совместимый заголовок фасада: подписи kouki_wake_* и типы из app_wake.h
// остаются общими для C- и C++-модулей.
#include "app_wake.h"
#include "app_config.h"

// FreeRTOS.h обязан идти раньше semphr.h — то же требование, что в
// IDF-заголовках: иначе semphr.h не находит portMAX_DELAY/TickType_t.
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "dl_rfft.h"
#include "app_wake_telemetry.hpp"

namespace kouki {

class Config;
class Http;

/**
 * Режимы принятия решений детектора кодового слова (T129).
 */
using WakeDecisionMode = wake_decision_mode_t;

/**
 * Параметры решающего правила детектора кодового слова (T129).
 */
struct WakeDecisionConfig {
    WakeDecisionMode mode = WAKE_DECISION_HARD_CASCADE;
    float th_l1_invoke = 0.35f;
    float th_l1_nom = 0.45f;
    float th_l2_floor = 0.65f;
    float th_l2_nom = 0.80f;
    float combo_threshold = 0.55f;
    float dynamic_k = 2.0f;
    float dynamic_min = 0.70f;
    float dynamic_max = 0.92f;
    float tau1 = -0.62f;
    float tau2 = 1.386f;
    float alpha = 0.30f;
};

/** Имя режима принятия решений (cascade, additive, mult, margin, dynamic, logit_bonus). */
const char *wake_decision_mode_name(WakeDecisionMode mode);

/** Вычисляет итоговое решение детектора по вероятностям L1 и L2. */
bool EvaluateDecision(float p1, float p2, const WakeDecisionConfig &cfg, float *out_score = nullptr);

/**
 * Детектор кодового слова «эй гин» (T121 П9).
 *
 * Владеет всем состоянием модуля как членами: leaf-мьютексом состояния,
 * спинлоком ленивого создания мьютекса, признаком готовности, отметкой mute,
 * FFT-инстансом, окнами/буферами кадра, спектрограммой, ареной активаций и
 * кольцом предзаписи (~1 с PCM). Прежние файловые `static`-переменные
 * (app_wake.c:38-65) переехали в класс; function-local static-буферы
 * process_frame() — тоже: их больше не нужно защищать отдельным признаком
 * инициализации.
 *
 * Зависимости приходят в конструктор: разрешение и порог детектора — из
 * Config (wake_enabled()/wake_threshold()), Http принимается по спеке §2 как
 * зависимость модуля (сам детектор в сеть не ходит — ASR-подтверждение живёт
 * в отдельном классе WakeVerify, app_wake_verify.cpp).
 *
 * ИНВАРИАНТ (AGENTS.md п.1): у I2S один владелец. Wake не читает микрофон и
 * не зовёт esp_get_feed_data/esp_codec_dev_read: PCM приходит ему готовым
 * чанком из record_task через feed(). Новых читателей микрофона класс не
 * заводит.
 *
 * Экземпляр один (см. kouki::wake()), создаётся статически при первом
 * обращении; деструктора нет — модуль живёт до перезагрузки.
 */
class Wake {
public:
    /** Размер FFT (512 точек — 32 мс при 16 кГц). */
    static constexpr int kFftPoints = 512;
    /** Длина кадра анализа: 30 мс при 16 кГц. */
    static constexpr int kFrameLen = 480;
    /** Шаг окна: 10 мс при 16 кГц. */
    static constexpr int kFrameStep = 160;
    /** Число mel-фильтров. */
    static constexpr int kMelBins = 40;
    /**
     * Число кадров модели (1 с при шаге 10 мс). Значение обязано совпадать с
     * WAKE_MODEL_FRAMES из wake_model_ey_gin.h — это проверяет static_assert
     * в app_wake.cpp. Саму 82-килобайтную модель в заголовок не тянем, чтобы
     * .hpp оставался лёгким для потребителей.
     */
    static constexpr int kModelFrames = 148;
    static constexpr int kOffsetRadius = 3;
    static constexpr int kHistoryFrames = kModelFrames + 2 * kOffsetRadius;  // 154
    static constexpr int kTotalHistoryCells = kHistoryFrames * kMelBins;     // 154 * 40 = 6160
    static constexpr int kTotalCells = kModelFrames * kMelBins;              // 148 * 40 = 5920
    /**
     * Огрублённое окно уровня 1 (T112 §1): mel-бины попарным средним 40→20,
     * кадры попарным средним 148→74. Значения обязаны совпадать с
     * WAKE_L1_MODEL_FRAMES/WAKE_L1_MEL_BINS из wake_model_ey_gin_l1.h — это
     * проверяет static_assert в app_wake.cpp (сам .hpp остаётся без модели).
     */
    static constexpr int kJudgeFrames = 74;
    static constexpr int kJudgeMelBins = 20;
    /** Размер кольца предзаписи: 24000 сэмплов = 1.5 с при 16 кГц. */
    static constexpr size_t kPrerollSamples = 24000;

    Wake(Config &config, Http &http);
    Wake(const Wake &) = delete;
    Wake &operator=(const Wake &) = delete;

    /**
     * Поднимает детектор: FFT-инстанс, окно Ханна, буферы спектрограммы,
     * нормализации и арены активаций, затем глушит детектор на 10 с
     * (щелчки включения микрофона и DC-переход тракта). Повторный вызов —
     * ESP_OK без работы.
     *
     * При CONFIG_KOUKI_WAKE_JUDGE_ENABLED=y дополнительно выделяются арена и
     * огрублённое окно судьи (L1, +17.5 КБ к 158 КБ арен — в бюджете 250 КБ
     * PSRAM из спеки §6.1). Если память под судью не нашлась, детектор
     * поднимается в двухуровневом режиме с недоступным судьёй: кандидаты
     * отклоняются (fail-closed), в лог пишется причина.
     *
     * @return ESP_OK — готов; ESP_ERR_NOT_SUPPORTED — wake_en=0 в NVS;
     *         ESP_ERR_NO_MEM — не хватило памяти под буферы.
     */
    esp_err_t init();

    /** Освобождает буферы и сбрасывает состояние. Повторный init разрешён. */
    void deinit();

    /** true, если детектор готов и в конфигурации включён wake_en. */
    bool is_ready();

    /** Имя модели, которую реально слушаем (для лога и дашборда). */
    const char *model() const;

    /**
     * Подавляет детектор на duration_ms миллисекунд (после тонов/речи через
     * динамик — чтобы не было акустической обратной связи) и сбрасывает
     * накопленные буферы.
     */
    void mute(int duration_ms);

    /** Сбрасывает спектрограмму, PCM-окно и счётчики. */
    void reset();

    /** Копирует последние ~1 с микрофона (хронологический порядок). */
    int get_preroll(int16_t *dst, int max_samples);

    /** Очищает кольцо предзаписи (например, после ложного хита). */
    void preroll_clear();

    /** Конфигурация решающего правила wake-word (T129). */
    const WakeDecisionConfig &decision_config() const { return m_decision_cfg; }

    /** Применяет пороги из профиля чувствительности (1 - Recall, 2 - Standard, 3 - Lowest FPR). */
    void apply_profile(uint8_t profile);

    /** Дописывает микрофонный поток в телеметрию активного кандидата. */
    void feed_audio(const int16_t *mono, size_t count) {
        m_telemetry.feed_audio(mono, count);
    }

    /** @brief Телеметрия сэмплов wake-word (T131). */
    WakeTelemetry &telemetry() { return m_telemetry; }
    WakeTelemetryPool &telemetry_pool() { return m_telemetry.pool(); }
    void telemetry_flush();

    /**
     * Проверяет чанк PCM 16 кГц/моно: копит шаги по 160 сэмплов, каждые
     * 100 мс прогоняет инференс и требует двух подряд хитов выше порога.
     *
     * @return true, если в этом чанке услышали кодовое слово.
     */
    bool feed(const int16_t *pcm, int samples);

#ifndef ESP_PLATFORM
    /*
     * Хуки host-стенда (T112 П2) — тот же приём, что Vad::host_set_mock
     * (app_vad.hpp:72): на плате их нет, в образ они не попадают.
     *
     * Зачем: двухуровневый отказ судьи и «L1 ниже порога» на настоящих
     * фикстурах не воспроизводятся — обученная L2 уверенно отклоняет только
     * там, где и L1 молчит, а пороги зашиты в sdkconfig.h на этапе
     * компиляции. Поэтому вероятности L1/L2 можно подменить, не трогая ни
     * пороги, ни саму арифметику ветки: подмена идёт ПОСЛЕ настоящего
     * инференса, так что путь reduce_to_l1() → wake_l1_infer() →
     * wake_l2_infer() остаётся исполненным, а стенд видит именно решение
     * порога. Счётчики вызовов при этом честные.
     */
    void host_set_judge_mock(bool enabled, float l1_prob, float l2_prob);
    /** Подмена конфигурации решения для хост-тестов (T129). */
    void host_set_decision_config(const WakeDecisionConfig &cfg) { m_decision_cfg = cfg; }
    /** Сколько раз за прогон реально звали wake_l1_infer() (уровень 1). */
    int host_judge_l1_calls() const { return m_host_l1_calls; }
    /** Сколько раз за прогон реально звали wake_l2_infer() (судья). */
    int host_judge_l2_calls() const { return m_host_l2_calls; }
    /** Сколько раз за прогон реально считались отдельные смещения L2 (multi-offset). */
    int host_judge_l2_runs() const { return m_host_l2_runs; }
    /** true, если арена L1 выделена и судья может считать. */
    bool host_judge_ready() const { return m_judge_ok && m_l1_spec != nullptr; }
    /** Последняя посчитанная нормированная спектрограмма 148x40 (или nullptr). */
    const float *host_norm_spec() const { return m_norm_spec; }
    /** Огрублённое окно уровня 1 74x20 (или nullptr): проверка попарного среднего. */
    const float *host_l1_spec() const { return m_l1_spec; }
#endif

private:
    /** Берёт leaf-мьютекс состояния (создавая его при необходимости). */
    bool lock_state();

    /** Отпускает leaf-мьютекс состояния. */
    void unlock_state();

    /** Сбрасывает накопленное. Вызывать под взятым мьютексом. */
    void reset_locked();

    /** Считает mel-спектр текущего окна и сдвигает матрицу на кадр. */
    void process_frame();

    /**
     * Двухуровневый режим: огрубляет нормированную спектрограмму 148x40 в окно
     * уровня 1 — 74x20 (mel и кадры попарным средним). Вызывать под мьютексом,
     * после того как m_norm_spec посчитан; второй проход по PCM не нужен.
     */
    void reduce_to_l1();

    Config &m_config;
    Http &m_http;

    /*
     * Leaf-мьютекс состояния (Level 2b): никогда не берёт m_lock и
     * audio_out. Защищает буферы инференса/счётчики от гонок между
     * record_task (Core 1) и reset()/mute()/deinit() из других задач
     * (Core 0).
     */
    SemaphoreHandle_t m_mutex = nullptr;
    // Защищает только ленивое создание m_mutex.
    portMUX_TYPE m_spinlock = portMUX_INITIALIZER_UNLOCKED;
    dl_fft_f32_t *m_fft = nullptr;

    // Признак «готов принимать звук» читают другие задачи без мьютекса.
    std::atomic<bool> m_ready{false};
    std::atomic<int64_t> m_mute_until_us{0};

    bool m_initialized = false;
    /* Выравнивание 16 байт, как у файловых static-массивов прежнего модуля:
     * dl_rfft_f32_run() на ESP32-S3 считает SIMD-ядром и читает вход
     * 128-битными блоками — буфер-член класса без alignas выровнен только по
     * 4 байта, и спектр получается мусорным (на host-стенде не видно: там
     * наивный DFT). */
    alignas(16) float m_hann_window[kFrameLen]{};
    alignas(16) float m_pcm_window[kFrameLen]{};
    alignas(16) float m_step_buf[kFrameStep]{};
    // Рабочие буферы process_frame(): раньше это были function-local static
    // внутри process_frame() (app_wake.c:316, :326) — теперь члены класса,
    // чтобы состояние не жило вне объекта и не требовало отдельного признака
    // инициализации.
    alignas(16) float m_fft_buf[kFftPoints]{};
    alignas(16) float m_power_spec[kFftPoints / 2 + 1]{};
    int m_step_buf_len = 0;
    float *m_spectrogram = nullptr;
    float *m_norm_spec = nullptr;
    float *m_infer_arena = nullptr;
    /*
     * Двухуровневый режим (T112 §7). Судья — это уровень 2, его арена —
     * существующая m_infer_arena (окно 148x40). Отдельная арена принадлежит
     * уровню 1 («детектор движения», окно 74x20).
     *
     * Указатели объявлены при обеих сборках, чтобы заголовок не зависел от
     * sdkconfig.h (его подключают только .cpp): при
     * KOUKI_WAKE_JUDGE_ENABLED=n они остаются nullptr, память не выделяется,
     * и одноуровневый режим работает 1:1 как раньше. Арена L1 и огрублённое
     * окно m_l1_spec выделяются одной аллокацией — окно лежит сразу за ареной,
     * смещение кратно 16 байтам, выравнивание не теряется.
     */
    float *m_judge_arena = nullptr;
    /** Огрублённое окно L1 (74x20) внутри арены, следующей за m_judge_arena. */
    float *m_l1_spec = nullptr;
    /**
     * false — судья поднялся не полностью (не нашлось памяти под арену L2 или
     * L1). Детектор продолжает слушать, но кандидаты отклоняются: fail-closed
     * из спеки §9 — «немой» судья не должен пропускать wake.
     */
    bool m_judge_ok = false;
    /**
     * Причина «судья недоступен» уже записана в журнал. Инференс идёт каждые
     * 100 мс, поэтому без флага одна и та же строка повторялась бы ~860 тыс.
     * раз в сутки и вытеснила бы из журнала всё остальное.
     */
    bool m_judge_warned = false;
    WakeDecisionConfig m_decision_cfg{};
    uint8_t m_active_profile = 0;
    int m_step_counter = 0;
    int m_frames_collected = 0;
    int16_t m_frame_peak[kHistoryFrames]{};
    int16_t m_step_peak = 0;
    int m_consecutive_hits = 0;
    uint8_t m_l1_hits_mask = 0;
    bool m_pending_l2 = false;
    int m_pending_l2_frames_left = 0;
    float m_trigger_l1_prob = 0.0f;

#ifndef ESP_PLATFORM
    /* Подмена вероятностей L1/L2 для host-стенда (см. host_set_judge_mock). */
    bool m_host_mock = false;
    float m_host_l1_prob = 0.0f;
    float m_host_l2_prob = 0.0f;
    int m_host_l1_calls = 0;
    int m_host_l2_calls = 0;
    int m_host_l2_runs = 0;
#endif

    /*
     * Кольцо последних ~1 с PCM. Нужно для двух вещей: подмешать начало
     * записи, чтобы не потерять «эй гин» и первый слог команды, и отправить
     * этот же кусок на ASR-подтверждение.
     */
    int16_t m_preroll[kPrerollSamples]{};
    size_t m_preroll_len = 0;
    size_t m_preroll_write = 0;

    int copy_preroll_locked(int16_t *dst, int max_samples);
    WakeTelemetry m_telemetry;
    int16_t *m_telemetry_preroll_buf = nullptr;
};

/*
 * Проверка на этапе компиляции: dl_rfft_f32_run() на ESP32-S3 читает вход
 * 128-битными блоками, поэтому рабочие буферы обязаны быть выровнены по 16
 * байт. Класс без alignas-полей теряет это выравнивание (был реальный провал
 * сценария wake: спектр считался мусором, вероятность хита 0.47 вместо 0.99),
 * и на host-стенде это не видно — там вместо esp-dl работает наивный DFT.
 */
static_assert(alignof(Wake) >= 16, "буферы Wake должны быть выровнены по 16 байт: dl_rfft_f32_run на S3 — SIMD");

/** Единственный экземпляр детектора кодового слова. */
Wake &wake();

}  // namespace kouki

#endif  // APP_WAKE_HPP
