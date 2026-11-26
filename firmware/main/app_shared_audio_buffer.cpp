#include "app_shared_audio_buffer.hpp"

#include <cstring>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
static const char *TAG = "kouki.audio_buf";
#else
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <chrono>
#endif

namespace kouki {

SharedVoiceAudioBuffer &SharedVoiceAudioBuffer::instance() noexcept
{
    static SharedVoiceAudioBuffer s_instance;
    return s_instance;
}

SharedVoiceAudioBuffer::~SharedVoiceAudioBuffer()
{
    deinit();
}

bool SharedVoiceAudioBuffer::init() noexcept
{
    std::lock_guard<std::mutex> lock(m_init_mutex);
    if (m_buffer != nullptr) {
        return true;
    }

#ifdef ESP_PLATFORM
    m_buffer = static_cast<uint8_t *>(heap_caps_malloc(kCapacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (m_buffer == nullptr) {
        ESP_LOGE(TAG, "не удалось выделить общий буфер (%u байт в SPIRAM)", static_cast<unsigned>(kCapacity));
        return false;
    }
    ESP_LOGI(TAG, "общий аудио-буфер сессии инициализирован (%u байт в SPIRAM)", static_cast<unsigned>(kCapacity));
#else
    m_buffer = static_cast<uint8_t *>(std::malloc(kCapacity));
    if (m_buffer == nullptr) {
        return false;
    }
#endif

    m_phase.store(AudioBufferPhase::Idle, std::memory_order_release);
    return true;
}

void SharedVoiceAudioBuffer::deinit() noexcept
{
    std::lock_guard<std::mutex> lock(m_init_mutex);
    if (m_buffer != nullptr) {
#ifdef ESP_PLATFORM
        heap_caps_free(m_buffer);
#else
        std::free(m_buffer);
#endif
        m_buffer = nullptr;
    }
    m_phase.store(AudioBufferPhase::Idle, std::memory_order_release);
}

bool SharedVoiceAudioBuffer::try_acquire(AudioBufferPhase target) noexcept
{
    if (target == AudioBufferPhase::Idle) {
        return false;
    }
    AudioBufferPhase expected = AudioBufferPhase::Idle;
    return m_phase.compare_exchange_strong(expected, target, std::memory_order_acq_rel);
}

bool SharedVoiceAudioBuffer::acquire(AudioBufferPhase target, uint32_t timeout_ms) noexcept
{
    if (!init()) {
        return false;
    }
    if (try_acquire(target)) {
        return true;
    }
    if (timeout_ms == 0) {
        return false;
    }

    constexpr uint32_t step_ms = 10;
    uint32_t waited = 0;
    while (waited < timeout_ms) {
#ifdef ESP_PLATFORM
        vTaskDelay(pdMS_TO_TICKS(step_ms));
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
#endif
        waited += step_ms;
        if (try_acquire(target)) {
            return true;
        }
    }
    return false;
}

SharedVoiceAudioBuffer::ScopedPhase SharedVoiceAudioBuffer::acquire_scoped(AudioBufferPhase target, uint32_t timeout_ms) noexcept
{
    if (acquire(target, timeout_ms)) {
        return ScopedPhase(this, target);
    }
    return ScopedPhase();
}

bool SharedVoiceAudioBuffer::release(AudioBufferPhase expected_phase) noexcept
{
    if (expected_phase == AudioBufferPhase::Idle) {
        return false;
    }
    AudioBufferPhase cur = expected_phase;
    return m_phase.compare_exchange_strong(cur, AudioBufferPhase::Idle, std::memory_order_acq_rel);
}

void SharedVoiceAudioBuffer::force_idle() noexcept
{
    m_phase.store(AudioBufferPhase::Idle, std::memory_order_release);
}

uint8_t *SharedVoiceAudioBuffer::acquire_recording(size_t *out_capacity) noexcept
{
    if (!init()) {
        return nullptr;
    }
    const AudioBufferPhase cur = m_phase.load(std::memory_order_acquire);
    if (cur == AudioBufferPhase::Recording || try_acquire(AudioBufferPhase::Recording)) {
        if (out_capacity != nullptr) {
#if defined(ESP_PLATFORM) && defined(CONFIG_KOUKI_MAX_RECORD_S)
            *out_capacity = static_cast<size_t>(CONFIG_KOUKI_MAX_RECORD_S) * 16000 * 2;
#else
            *out_capacity = 15 * 16000 * 2;
#endif
        }
        return m_buffer;
    }
#ifdef ESP_PLATFORM
    ESP_LOGW(TAG, "не удалось захватить буфер под запись (текущая фаза: %u)", static_cast<unsigned>(cur));
#endif
    return nullptr;
}

void SharedVoiceAudioBuffer::release_recording() noexcept
{
    release(AudioBufferPhase::Recording);
}

uint8_t *SharedVoiceAudioBuffer::acquire_playback(size_t *out_capacity, uint32_t timeout_ms) noexcept
{
    if (!init()) {
        return nullptr;
    }
    if (acquire(AudioBufferPhase::Playback, timeout_ms)) {
        if (out_capacity != nullptr) {
            *out_capacity = kCapacity;
        }
        return m_buffer;
    }
#ifdef ESP_PLATFORM
    ESP_LOGW(TAG, "не удалось захватить буфер под воспроизведение (текущая фаза: %u)",
             static_cast<unsigned>(m_phase.load(std::memory_order_acquire)));
#endif
    return nullptr;
}

void SharedVoiceAudioBuffer::release_playback() noexcept
{
    release(AudioBufferPhase::Playback);
}

} // namespace kouki
