#ifndef APP_WAKE_TELEMETRY_HPP
#define APP_WAKE_TELEMETRY_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <algorithm>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#endif

namespace kouki {

class Config;
class Http;


constexpr uint32_t kWakeTelemetrySampleRateHz = 16000;
constexpr size_t kWakeTelemetryPreRollSamples = 16000;   // 1000 ms @ 16 kHz
constexpr size_t kWakeTelemetryPostRollSamples = 20000;  // 1250 ms @ 16 kHz
constexpr size_t kWakeTelemetryTotalSamples = kWakeTelemetryPreRollSamples + kWakeTelemetryPostRollSamples; // 36000 (2.25 s)
constexpr size_t kWakeTelemetryPcmBytesPerSlot = kWakeTelemetryTotalSamples * sizeof(int16_t); // 72000 bytes
constexpr size_t kWakeTelemetrySlotCount = 24;
constexpr uint64_t kWakeTelemetryCooldownMs = 700;

enum class WakeTelemetrySlotState : uint8_t {
    FREE = 0,
    CAPTURING = 1,
    READY = 2,
    IN_FLIGHT = 3,
};

enum WakeTelemetryDecisionFlags : uint32_t {
    WAKE_DECISION_FLAG_NONE = 0,
    WAKE_DECISION_FLAG_L1_TRIGGERED = 1u << 0,
    WAKE_DECISION_FLAG_L2_CONFIRMED = 1u << 1,
    WAKE_DECISION_FLAG_OVERFLOW_DROPPED = 1u << 2,
};

enum WakeTelemetryTriggerType : uint16_t {
    WAKE_TRIGGER_TYPE_NONE = 0,
    WAKE_TRIGGER_TYPE_L1_ONLY = 1,
    WAKE_TRIGGER_TYPE_L2_CONFIRMED = 2,
    WAKE_TRIGGER_TYPE_NOISE_PROBE = 3,
};

struct alignas(8) WakeTelemetryHeader {
    uint64_t sample_id;
    uint64_t ts_ms;
    float l1_prob;
    float l2_prob;
    uint16_t trigger_type;
    uint16_t reserved;
    uint32_t decision_flags;
    uint8_t padding[16];
};
static_assert(sizeof(WakeTelemetryHeader) == 48, "Header must be 48 bytes");

struct WakeTelemetrySlot {
    WakeTelemetryHeader header;
    int16_t pcm[kWakeTelemetryTotalSamples];
    WakeTelemetrySlotState state;
    size_t write_offset;
};

class WakeTelemetryPool {
public:
    WakeTelemetryPool();
    ~WakeTelemetryPool();

    bool init();
    void deinit();
    bool is_initialized() const { return m_slots != nullptr; }

    /**
     * @brief Вызывается при срабатывании L1 (hits >= 2).
     * @param now_ms Текущее время в мс (от старта)
     * @param l1_prob Вероятность L1
     * @param trigger_type Тип триггера (WAKE_TRIGGER_TYPE_*)
     * @param pre_roll_src Указатель на линейный буфер предзаписи
     * @param pre_roll_len Число доступных сэмплов предзаписи
     * @return sample_id выделенного сэмпла или 0 если cooldown / нет свободных слотов.
     */
    uint64_t on_l1_trigger(uint64_t now_ms,
                           float l1_prob,
                           uint16_t trigger_type,
                           const int16_t *pre_roll_src,
                           size_t pre_roll_len);

    /**
     * @brief Дописывает поступающий PCM аудиопоток в активный захватываемый слот.
     */
    void push_audio(const int16_t *samples, size_t count);

    /**
     * @brief Обновляет вердикт L2 для сэмпла.
     */
    void update_l2_result(uint64_t sample_id, float l2_prob, bool confirmed);

    /**
     * @brief Возвращает число слотов в состоянии READY.
     */
    size_t ready_count() const;

    /**
     * @brief Захватывает пачку слотов (до max_slots) для отправки: переводит их из READY в IN_FLIGHT.
     * @param out_slots Массив указателей на слоты
     * @param max_slots Максимальное число слотов
     * @return Реальное число взятых слотов
     */
    size_t acquire_batch_for_upload(WakeTelemetrySlot **out_slots, size_t max_slots);

    /**
     * @brief Подтверждает успешную отправку сэмплов: переводит слоты из IN_FLIGHT в FREE.
     */
    void confirm_uploaded_batch(const uint64_t *accepted_ids, size_t count);

    /**
     * @brief Возвращает неотправленные слоты обратно из IN_FLIGHT в READY (при сетевой ошибке).
     */
    void revert_in_flight_batch();

    /**
     * @brief Очищает все слоты и сбрасывает счетчики (для тестов/сброса).
     */
    void reset();

    /**
     * @brief Сбрасывает кольцевой буфер предзаписи и (опционально) отменяет незавершённый захват.
     */
    void clear_preroll(bool abort_active_capture = false);

    /**
     * @brief Статистика для диагностики и тестов.
     */
    uint64_t total_captured() const { return m_total_captured; }
    uint64_t total_dropped_overflow() const { return m_total_dropped_overflow; }
    uint64_t total_cooldown_skipped() const { return m_total_cooldown_skipped; }
    uint64_t last_trigger_ms() const { return m_last_trigger_ms; }
    uint64_t active_sample_id() const {
        return (m_active_slot >= 0 && m_slots) ? m_slots[m_active_slot].header.sample_id : 0;
    }
    uint64_t last_sample_id() const { return m_last_created_sample_id; }

#ifndef ESP_PLATFORM
    WakeTelemetrySlot *host_get_slot(size_t index) {
        if (index < kWakeTelemetrySlotCount && m_slots) return &m_slots[index];
        return nullptr;
    }
    void host_set_cooldown_ms(uint64_t ms) { m_cooldown_ms = ms; }
#endif

private:
    int acquire_slot_for_capture(bool &out_overflow_dropped);

    WakeTelemetrySlot *m_slots = nullptr;
    int16_t *m_preroll_ring = nullptr;
    size_t m_preroll_write = 0;
    size_t m_preroll_count = 0;
    int m_active_slot = -1;
    uint64_t m_last_trigger_ms = 0;
    uint64_t m_last_created_sample_id = 0;
    bool m_has_triggered = false;
    uint64_t m_next_sample_id = 1;
    uint32_t m_pending_overflow_flags = 0;
    uint64_t m_cooldown_ms = kWakeTelemetryCooldownMs;

    uint64_t m_total_captured = 0;
    uint64_t m_total_dropped_overflow = 0;
    uint64_t m_total_cooldown_skipped = 0;

#ifdef ESP_PLATFORM
    SemaphoreHandle_t m_mutex = nullptr;
    bool lock();
    void unlock();
#else
    bool lock() { return true; }
    void unlock() {}
#endif
};


class WakeTelemetryUploader {
public:
    WakeTelemetryUploader(Config &config, Http &http, WakeTelemetryPool &pool);
    ~WakeTelemetryUploader();

    bool init();
    void deinit();
    bool is_initialized() const { return m_initialized; }

    void trigger_flush();
    size_t flush_batch_sync(bool force = false);
    void set_thresholds(float l1_th, float l2_th) {
        m_l1_th = l1_th;
        m_l2_th = l2_th;
    }

#ifndef ESP_PLATFORM
    void host_set_voice_idle(bool idle) { m_host_voice_idle = idle; }
#endif

private:
    static void task_entry(void *arg);
    void run();
    bool is_station_idle() const;

    Config &m_config;
    Http &m_http;
    WakeTelemetryPool &m_pool;
    bool m_initialized = false;
    bool m_stop_requested = false;
    float m_l1_th = 0.45f;
    float m_l2_th = 0.80f;

#ifdef ESP_PLATFORM
    TaskHandle_t m_task = nullptr;
#else
    bool m_host_voice_idle = true;
#endif
};

/**
 * @brief Единый фасад телеметрии wake-word (T131).
 *
 * Инкапсулирует пул сэмплов (WakeTelemetryPool) и фоновый аплоадер (WakeTelemetryUploader).
 * Вся работа со слотами, идентификаторами сэмплов и отправкой изолирована внутри.
 */
class WakeTelemetry {
public:
    WakeTelemetry(Config &config, Http &http);
    ~WakeTelemetry();

    bool init();
    void deinit();
    void reset();
    void clear_preroll(bool abort_active_capture = false) { m_pool.clear_preroll(abort_active_capture); }

    /** Дописывает микрофонный поток в активный захватываемый слот. */
    void feed_audio(const int16_t *samples, size_t count);

    /** Фиксирует обнаружение кандидата L1 и сохраняет предзапись. */
    void on_l1_candidate(float l1_prob, uint16_t trigger_type,
                         const int16_t *preroll, size_t preroll_len);

    /** Обновляет вердикт L2 для текущего активного кандидата. */
    void on_l2_verdict(float l2_prob, bool confirmed);

    /** Обновляет активные пороги профиля для логирования в манифест телеметрии. */
    void set_thresholds(float l1_th, float l2_th) { m_uploader.set_thresholds(l1_th, l2_th); }

    /** Сброс батча на сервер (фоновый триггер или синхронный). */
    void trigger_flush();
    size_t flush_sync(bool force = false);

    size_t ready_count() const { return m_pool.ready_count(); }
    uint64_t total_captured() const { return m_pool.total_captured(); }
    uint64_t active_sample_id() const { return m_pool.active_sample_id(); }

    WakeTelemetryPool &pool() { return m_pool; }
#ifndef ESP_PLATFORM
    WakeTelemetryUploader &host_uploader() { return m_uploader; }
#endif

private:
    WakeTelemetryPool m_pool;
    WakeTelemetryUploader m_uploader;
    uint64_t m_current_sample_id{0};
};

} // namespace kouki

#endif // APP_WAKE_TELEMETRY_HPP
