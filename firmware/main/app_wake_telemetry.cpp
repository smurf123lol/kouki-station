#include "app_wake_telemetry.hpp"
#include "app_config.hpp"
#include "app_http.hpp"
#include "esp_http_client.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>

#ifdef ESP_PLATFORM
#include "app_voice.h"
#include "app_wifi.h"
#include "esp_log.h"
#include "freertos/task.h"
static const char *const TAG = "kouki.wake_telem";
#endif

namespace kouki {

WakeTelemetryPool::WakeTelemetryPool()
{
}

WakeTelemetryPool::~WakeTelemetryPool()
{
    deinit();
}

#ifdef ESP_PLATFORM
bool WakeTelemetryPool::lock()
{
    if (!m_mutex) {
        return false;
    }
    return xSemaphoreTake(m_mutex, pdMS_TO_TICKS(100)) == pdTRUE;
}

void WakeTelemetryPool::unlock()
{
    if (m_mutex) {
        xSemaphoreGive(m_mutex);
    }
}
#endif

bool WakeTelemetryPool::init()
{
#ifdef ESP_PLATFORM
    if (!m_mutex) {
        m_mutex = xSemaphoreCreateMutex();
        if (!m_mutex) {
            ESP_LOGE(TAG, "не удалось создать мьютекс пула телеметрии");
            return false;
        }
    }
#endif

    if (!lock()) {
        return false;
    }

    if (m_slots != nullptr) {
        unlock();
        return true;
    }

    const size_t total_bytes = sizeof(WakeTelemetrySlot) * kWakeTelemetrySlotCount;
#ifdef ESP_PLATFORM
    m_slots = static_cast<WakeTelemetrySlot *>(
        heap_caps_malloc(total_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!m_slots) {
        ESP_LOGW(TAG, "не удалось выделить %zu байт в PSRAM для пула телеметрии, пробуем heap", total_bytes);
        m_slots = static_cast<WakeTelemetrySlot *>(std::malloc(total_bytes));
    }
    if (!m_slots) {
        ESP_LOGE(TAG, "ошибка выделения памяти под пул телеметрии (%zu байт)", total_bytes);
        unlock();
        return false;
    }
    ESP_LOGI(TAG, "пул телеметрии wake-word инициализирован: %zu слотов (%zu КБ)",
             kWakeTelemetrySlotCount, total_bytes / 1024);
#else
    m_slots = static_cast<WakeTelemetrySlot *>(std::malloc(total_bytes));
    if (!m_slots) {
        unlock();
        return false;
    }
#endif

    std::memset(m_slots, 0, total_bytes);
    m_active_slot = -1;
    m_last_trigger_ms = 0;
    m_has_triggered = false;
    m_next_sample_id = 1;
    m_pending_overflow_flags = 0;
    m_total_captured = 0;
    m_total_dropped_overflow = 0;
    m_total_cooldown_skipped = 0;

    unlock();
    return true;
}

void WakeTelemetryPool::deinit()
{
    if (!lock()) {
        return;
    }

    if (m_slots) {
#ifdef ESP_PLATFORM
        heap_caps_free(m_slots);
#else
        std::free(m_slots);
#endif
        m_slots = nullptr;
    }
    m_active_slot = -1;

    unlock();

#ifdef ESP_PLATFORM
    if (m_mutex) {
        vSemaphoreDelete(m_mutex);
        m_mutex = nullptr;
    }
#endif
}

void WakeTelemetryPool::reset()
{
    if (!lock()) {
        return;
    }

    if (m_slots) {
        std::memset(m_slots, 0, sizeof(WakeTelemetrySlot) * kWakeTelemetrySlotCount);
    }
    m_active_slot = -1;
    m_last_trigger_ms = 0;
    m_has_triggered = false;
    m_pending_overflow_flags = 0;

    unlock();
}

int WakeTelemetryPool::acquire_slot_for_capture(bool &out_overflow_dropped)
{
    out_overflow_dropped = false;
    if (!m_slots) {
        return -1;
    }

    // 1. Ищем свободный слот
    for (size_t i = 0; i < kWakeTelemetrySlotCount; ++i) {
        if (m_slots[i].state == WakeTelemetrySlotState::FREE) {
            return static_cast<int>(i);
        }
    }

    // 2. Если свободных нет — ищем старейший слот в состоянии READY
    int oldest_ready_idx = -1;
    uint64_t oldest_id = UINT64_MAX;
    for (size_t i = 0; i < kWakeTelemetrySlotCount; ++i) {
        if (m_slots[i].state == WakeTelemetrySlotState::READY &&
            m_slots[i].header.sample_id < oldest_id) {
            oldest_id = m_slots[i].header.sample_id;
            oldest_ready_idx = static_cast<int>(i);
        }
    }

    if (oldest_ready_idx >= 0) {
        out_overflow_dropped = true;
        m_total_dropped_overflow++;
#ifdef ESP_PLATFORM
        ESP_LOGW(TAG, "переполнение пула телеметрии: слот #%d (sample_id=%llu) перезаписан",
                 oldest_ready_idx, (unsigned long long)oldest_id);
#endif
        return oldest_ready_idx;
    }

    // Все слоты заняты CAPTURING или IN_FLIGHT
    return -1;
}

uint64_t WakeTelemetryPool::on_l1_trigger(uint64_t now_ms,
                                         float l1_prob,
                                         uint16_t trigger_type,
                                         const int16_t *pre_roll_src,
                                         size_t pre_roll_len)
{
    if (!lock()) {
        return 0;
    }

    if (!m_slots) {
        unlock();
        return 0;
    }

    // Защита от дребезга (cooldown)
    if (m_has_triggered && (now_ms - m_last_trigger_ms) < m_cooldown_ms) {
        m_total_cooldown_skipped++;
        unlock();
        return 0;
    }

    // Если сейчас уже идёт активный захват в слот — даём ему завершиться
    if (m_active_slot >= 0) {
        unlock();
        return 0;
    }

    bool overflow_dropped = false;
    const int idx = acquire_slot_for_capture(overflow_dropped);
    if (idx < 0) {
        unlock();
        return 0;
    }

    WakeTelemetrySlot &s = m_slots[idx];
    std::memset(&s.header, 0, sizeof(s.header));
    const uint64_t sample_id = m_next_sample_id++;
    s.header.sample_id = sample_id;
    s.header.ts_ms = now_ms;
    s.header.l1_prob = l1_prob;
    s.header.trigger_type = trigger_type;
    s.header.decision_flags = WAKE_DECISION_FLAG_L1_TRIGGERED | m_pending_overflow_flags;
    if (overflow_dropped) {
        s.header.decision_flags |= WAKE_DECISION_FLAG_OVERFLOW_DROPPED;
    }
    m_pending_overflow_flags = 0;

    // Копирование pre-roll (до 8000 сэмплов = 500 мс)
    const size_t copy_samples = std::min(pre_roll_len, kWakeTelemetryPreRollSamples);
    if (copy_samples < kWakeTelemetryPreRollSamples) {
        std::memset(s.pcm, 0, (kWakeTelemetryPreRollSamples - copy_samples) * sizeof(int16_t));
    }
    if (pre_roll_src && copy_samples > 0) {
        std::memcpy(s.pcm + (kWakeTelemetryPreRollSamples - copy_samples),
                    pre_roll_src + (pre_roll_len - copy_samples),
                    copy_samples * sizeof(int16_t));
    }

    s.write_offset = kWakeTelemetryPreRollSamples;
    s.state = WakeTelemetrySlotState::CAPTURING;
    m_active_slot = idx;
    m_last_trigger_ms = now_ms;
    m_has_triggered = true;
    m_total_captured++;

    unlock();
    return sample_id;
}

void WakeTelemetryPool::push_audio(const int16_t *samples, size_t count)
{
    if (!samples || count == 0 || m_active_slot < 0) {
        return;
    }

    if (!lock()) {
        return;
    }

    if (!m_slots || m_active_slot < 0) {
        unlock();
        return;
    }

    WakeTelemetrySlot &s = m_slots[m_active_slot];
    if (s.state != WakeTelemetrySlotState::CAPTURING) {
        m_active_slot = -1;
        unlock();
        return;
    }

    const size_t remaining = kWakeTelemetryTotalSamples - s.write_offset;
    const size_t to_copy = std::min(remaining, count);
    std::memcpy(s.pcm + s.write_offset, samples, to_copy * sizeof(int16_t));
    s.write_offset += to_copy;

    if (s.write_offset >= kWakeTelemetryTotalSamples) {
        s.state = WakeTelemetrySlotState::READY;
        m_active_slot = -1;
    }

    unlock();
}

void WakeTelemetryPool::update_l2_result(uint64_t sample_id, float l2_prob, bool confirmed)
{
    if (sample_id == 0) {
        return;
    }

    if (!lock()) {
        return;
    }

    if (!m_slots) {
        unlock();
        return;
    }

    for (size_t i = 0; i < kWakeTelemetrySlotCount; ++i) {
        if (m_slots[i].state != WakeTelemetrySlotState::FREE &&
            m_slots[i].header.sample_id == sample_id) {
            m_slots[i].header.l2_prob = l2_prob;
            if (confirmed) {
                m_slots[i].header.decision_flags |= WAKE_DECISION_FLAG_L2_CONFIRMED;
                m_slots[i].header.trigger_type = WAKE_TRIGGER_TYPE_L2_CONFIRMED;
            }
            break;
        }
    }

    unlock();
}

size_t WakeTelemetryPool::ready_count() const
{
#ifdef ESP_PLATFORM
    if (!m_slots || !m_mutex) return 0;
    if (xSemaphoreTake(m_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return 0;
    }
#else
    if (!m_slots) return 0;
#endif

    size_t count = 0;
    for (size_t i = 0; i < kWakeTelemetrySlotCount; ++i) {
        if (m_slots[i].state == WakeTelemetrySlotState::READY) {
            count++;
        }
    }

#ifdef ESP_PLATFORM
    xSemaphoreGive(m_mutex);
#endif
    return count;
}

size_t WakeTelemetryPool::acquire_batch_for_upload(WakeTelemetrySlot **out_slots, size_t max_slots)
{
    if (!out_slots || max_slots == 0) {
        return 0;
    }

    if (!lock()) {
        return 0;
    }

    if (!m_slots) {
        unlock();
        return 0;
    }

    size_t acquired = 0;
    for (size_t i = 0; i < kWakeTelemetrySlotCount && acquired < max_slots; ++i) {
        if (m_slots[i].state == WakeTelemetrySlotState::READY) {
            m_slots[i].state = WakeTelemetrySlotState::IN_FLIGHT;
            out_slots[acquired++] = &m_slots[i];
        }
    }

    unlock();
    return acquired;
}

void WakeTelemetryPool::confirm_uploaded_batch(const uint64_t *accepted_ids, size_t count)
{
    if (!accepted_ids || count == 0) {
        return;
    }

    if (!lock()) {
        return;
    }

    if (!m_slots) {
        unlock();
        return;
    }

    for (size_t a = 0; a < count; ++a) {
        const uint64_t id = accepted_ids[a];
        for (size_t i = 0; i < kWakeTelemetrySlotCount; ++i) {
            if (m_slots[i].state == WakeTelemetrySlotState::IN_FLIGHT &&
                m_slots[i].header.sample_id == id) {
                m_slots[i].state = WakeTelemetrySlotState::FREE;
                break;
            }
        }
    }

    unlock();
}

void WakeTelemetryPool::revert_in_flight_batch()
{
    if (!lock()) {
        return;
    }

    if (!m_slots) {
        unlock();
        return;
    }

    for (size_t i = 0; i < kWakeTelemetrySlotCount; ++i) {
        if (m_slots[i].state == WakeTelemetrySlotState::IN_FLIGHT) {
            m_slots[i].state = WakeTelemetrySlotState::READY;
        }
    }

    unlock();
}


// ============================================================================
// WakeTelemetryUploader
// ============================================================================

static const char *const kWakeBoundary = "----KoukiWakeBoundary";

WakeTelemetryUploader::WakeTelemetryUploader(Config &config, Http &http, WakeTelemetryPool &pool)
    : m_config(config), m_http(http), m_pool(pool)
{
}

WakeTelemetryUploader::~WakeTelemetryUploader()
{
    deinit();
}

bool WakeTelemetryUploader::init()
{
    if (m_initialized) {
        return true;
    }
    m_stop_requested = false;
#ifdef ESP_PLATFORM
    BaseType_t ret = xTaskCreatePinnedToCore(
        task_entry,
        "kouki.wtele",
        8192,
        this,
        3,          // низкий приоритет
        &m_task,
        0           // Core 0 (CONFIG_KOUKI_CORE_HTTP)
    );
    if (ret != pdPASS) {
        return false;
    }
#endif
    m_initialized = true;
    return true;
}

void WakeTelemetryUploader::deinit()
{
    if (!m_initialized) {
        return;
    }
    m_stop_requested = true;
#ifdef ESP_PLATFORM
    if (m_task != nullptr) {
        xTaskNotifyGive(m_task);
        vTaskDelay(pdMS_TO_TICKS(50));
        m_task = nullptr;
    }
#endif
    m_initialized = false;
}

void WakeTelemetryUploader::trigger_flush()
{
#ifdef ESP_PLATFORM
    if (m_task != nullptr) {
        xTaskNotifyGive(m_task);
    }
#else
    flush_batch_sync(true);
#endif
}

void WakeTelemetryUploader::task_entry(void *arg)
{
    static_cast<WakeTelemetryUploader *>(arg)->run();
#ifdef ESP_PLATFORM
    vTaskDelete(NULL);
#endif
}

void WakeTelemetryUploader::run()
{
    while (!m_stop_requested) {
#ifdef ESP_PLATFORM
        uint32_t notified = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
        if (m_stop_requested) break;

        const bool force = (notified > 0);
        if (m_pool.ready_count() > 0) {
            flush_batch_sync(force);
        }
#else
        break;
#endif
    }
}

bool WakeTelemetryUploader::is_station_idle() const
{
#ifdef ESP_PLATFORM
    return (kouki_voice_get_state() == KOUKI_VOICE_IDLE && kouki_wifi_is_connected());
#else
    return m_host_voice_idle;
#endif
}

size_t WakeTelemetryUploader::flush_batch_sync(bool force)
{
    if (!force && !is_station_idle()) {
        return 0;
    }

    if (m_pool.ready_count() == 0) {
        return 0;
    }

    if (!force && m_pool.ready_count() < 4) {
        return 0;
    }

    WakeTelemetrySlot *batch[8] = {};
    size_t count = m_pool.acquire_batch_for_upload(batch, 8);
    if (count == 0) {
        return 0;
    }

    const char *srv_url = m_config.srv_url();
    const char *srv_token = m_config.srv_token();
    const char *dev_source = m_config.dev_source();

    char url[300];
    snprintf(url, sizeof(url), "%s/api/v1/telemetry/wake-samples/batch", srv_url ? srv_url : "");

    // 1. Формируем JSON-манифест
    char manifest[2048];
    int m_pos = snprintf(manifest, sizeof(manifest),
        R"({"batch_id":"batch_%llu","station_id":"%s","flush_reason":"%s","dropped_since_last_batch":%llu,"samples":[)",
        (unsigned long long)batch[0]->header.ts_ms,
        dev_source ? dev_source : "station",
        force ? "wake_flush" : "idle_flush",
        (unsigned long long)m_pool.total_dropped_overflow()
    );

    for (size_t i = 0; i < count; ++i) {
        const auto &hdr = batch[i]->header;
        const char *trig = (hdr.trigger_type == WAKE_TRIGGER_TYPE_L2_CONFIRMED) ? "L2_TRIGGER" : "L1_ONLY";
        int written = snprintf(manifest + m_pos, sizeof(manifest) - m_pos,
            R"(%s{"sample_id":"%llu","part_name":"audio_%u","trigger":"%s","l1_score":%.3f,"l2_score":%.3f,"l1_threshold":0.45,"l2_threshold":0.75,"captured_at_unix_ms":%llu,"sample_rate":16000,"bits_per_sample":16,"channels":1,"pcm_byte_length":48000})",
            (i > 0) ? "," : "",
            (unsigned long long)hdr.sample_id,
            (unsigned)i,
            trig,
            hdr.l1_prob,
            hdr.l2_prob,
            (unsigned long long)hdr.ts_ms
        );
        if (written > 0 && m_pos + written < (int)sizeof(manifest)) {
            m_pos += written;
        }
    }
    if (m_pos + 3 < (int)sizeof(manifest)) {
        manifest[m_pos++] = ']';
        manifest[m_pos++] = '}';
        manifest[m_pos] = '\0';
    }

    // 2. Считаем длину multipart-тела
    char part1_hdr[256];
    int part1_hdr_len = snprintf(part1_hdr, sizeof(part1_hdr),
        "--%s\r\nContent-Disposition: form-data; name=\"manifest\"\r\nContent-Type: application/json\r\n\r\n",
        kWakeBoundary);

    size_t manifest_len = strlen(manifest);

    char audio_hdrs[8][256];
    int audio_hdr_lens[8];
    for (size_t i = 0; i < count; ++i) {
        audio_hdr_lens[i] = snprintf(audio_hdrs[i], sizeof(audio_hdrs[i]),
            "\r\n--%s\r\nContent-Disposition: form-data; name=\"audio_%u\"; filename=\"audio_%u.pcm\"\r\nContent-Type: application/octet-stream\r\n\r\n",
            kWakeBoundary, (unsigned)i, (unsigned)i);
    }

    char footer[64];
    int footer_len = snprintf(footer, sizeof(footer), "\r\n--%s--\r\n", kWakeBoundary);

    constexpr size_t kPcmBytesPerSlot = kWakeTelemetryTotalSamples * sizeof(int16_t); // 48000 bytes
    size_t total_body_len = part1_hdr_len + manifest_len;
    for (size_t i = 0; i < count; ++i) {
        total_body_len += audio_hdr_lens[i] + kPcmBytesPerSlot;
    }
    total_body_len += footer_len;

    // 3. Отправка HTTP запроса
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 8000;
    cfg.buffer_size = 4096;

    esp_http_client_handle_t client = NULL;
    esp_err_t err = m_http.new_client(&cfg, &client);
    if (err != ESP_OK || !client) {
        m_pool.revert_in_flight_batch();
        return 0;
    }

    char ctype_hdr[128];
    snprintf(ctype_hdr, sizeof(ctype_hdr), "multipart/form-data; boundary=%s", kWakeBoundary);
    esp_http_client_set_header(client, "Content-Type", ctype_hdr);

    if (srv_token && srv_token[0] != '\0') {
        char auth[300];
        snprintf(auth, sizeof(auth), "Bearer %s", srv_token);
        esp_http_client_set_header(client, "Authorization", auth);
    }
    if (dev_source && dev_source[0] != '\0') {
        esp_http_client_set_header(client, "X-Station-Source", dev_source);
        esp_http_client_set_header(client, "X-Station-Id", dev_source);
    }

    err = esp_http_client_open(client, (int)total_body_len);
    if (err != ESP_OK) {
        m_pool.revert_in_flight_batch();
        esp_http_client_cleanup(client);
        return 0;
    }

    // Пишем часть 1
    if (esp_http_client_write(client, part1_hdr, part1_hdr_len) <= 0 ||
        esp_http_client_write(client, manifest, (int)manifest_len) <= 0) {
        m_pool.revert_in_flight_batch();
        esp_http_client_cleanup(client);
        return 0;
    }

    // Пишем аудио-части чанками
    constexpr size_t kChunkSize = 4096;
    bool write_ok = true;
    for (size_t i = 0; i < count && write_ok; ++i) {
        if (esp_http_client_write(client, audio_hdrs[i], audio_hdr_lens[i]) <= 0) {
            write_ok = false;
            break;
        }
        const uint8_t *pcm_bytes = reinterpret_cast<const uint8_t *>(batch[i]->pcm);
        size_t sent = 0;
        while (sent < kPcmBytesPerSlot) {
            size_t to_send = std::min(kChunkSize, kPcmBytesPerSlot - sent);
            int w = esp_http_client_write(client, reinterpret_cast<const char *>(pcm_bytes + sent), (int)to_send);
            if (w <= 0) {
                write_ok = false;
                break;
            }
            sent += (size_t)w;
        }
    }

    if (write_ok) {
        if (esp_http_client_write(client, footer, footer_len) <= 0) {
            write_ok = false;
        }
    }

    if (!write_ok) {
        m_pool.revert_in_flight_batch();
        esp_http_client_cleanup(client);
        return 0;
    }

    // 4. Ждем ответ сервера
    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status == 200) {
        uint64_t accepted_ids[8];
        for (size_t i = 0; i < count; ++i) {
            accepted_ids[i] = batch[i]->header.sample_id;
        }
        m_pool.confirm_uploaded_batch(accepted_ids, count);
        esp_http_client_cleanup(client);
        return count;
    } else {
        m_pool.revert_in_flight_batch();
        esp_http_client_cleanup(client);
        return 0;
    }
}

} // namespace kouki

