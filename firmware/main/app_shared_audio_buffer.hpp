#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace kouki {

enum class AudioBufferPhase : uint8_t {
    Idle = 0,
    Recording = 1,
    Playback = 2,
};

/**
 * Единый объединенный буфер аудио ввода и вывода (T167).
 *
 * Сессионный голосовой цикл станции полудуплексный:
 * - Фаза Recording: запись микрофона в буфер (до 15 с, 480 КБ);
 * - Фаза Sending: отправка PCM/WAV на сервер;
 * - Фаза Playback: прием синтезированного ответа с сервера (до 2.4 МБ) и воспроизведение.
 *
 * Буфер размером 2.4 МБ выделяется один раз в SPIRAM при старте прошивки.
 * Это устраняет динамические malloc/free в цикле воспроизведения речи
 * и исключает фрагментацию кучи.
 */
class SharedVoiceAudioBuffer {
public:
    static constexpr size_t kCapacity = 2400u * 1024u; // 2,457,600 байт
    static constexpr size_t kAlignmentBytes = 32;

    class ScopedPhase {
    public:
        ScopedPhase() = default;
        ScopedPhase(SharedVoiceAudioBuffer *owner, AudioBufferPhase phase) noexcept
            : m_owner(owner), m_phase(phase), m_active(owner != nullptr && phase != AudioBufferPhase::Idle) {}

        ~ScopedPhase() { release(); }

        ScopedPhase(const ScopedPhase &) = delete;
        ScopedPhase &operator=(const ScopedPhase &) = delete;

        ScopedPhase(ScopedPhase &&other) noexcept
            : m_owner(other.m_owner), m_phase(other.m_phase), m_active(other.m_active) {
            other.m_owner = nullptr;
            other.m_phase = AudioBufferPhase::Idle;
            other.m_active = false;
        }

        ScopedPhase &operator=(ScopedPhase &&other) noexcept {
            if (this != &other) {
                release();
                m_owner = other.m_owner;
                m_phase = other.m_phase;
                m_active = other.m_active;
                other.m_owner = nullptr;
                other.m_phase = AudioBufferPhase::Idle;
                other.m_active = false;
            }
            return *this;
        }

        explicit operator bool() const noexcept { return m_active && m_owner != nullptr; }
        AudioBufferPhase phase() const noexcept { return m_phase; }

        uint8_t *data() noexcept { return m_active && m_owner ? m_owner->data() : nullptr; }
        const uint8_t *data() const noexcept { return m_active && m_owner ? m_owner->data() : nullptr; }
        size_t capacity() const noexcept { return m_active && m_owner ? m_owner->capacity() : 0; }

        void release() noexcept {
            if (m_active && m_owner != nullptr) {
                m_owner->release(m_phase);
                m_active = false;
                m_owner = nullptr;
                m_phase = AudioBufferPhase::Idle;
            }
        }

    private:
        SharedVoiceAudioBuffer *m_owner = nullptr;
        AudioBufferPhase m_phase = AudioBufferPhase::Idle;
        bool m_active = false;
    };

    static SharedVoiceAudioBuffer &instance() noexcept;

    SharedVoiceAudioBuffer() = default;
    ~SharedVoiceAudioBuffer();

    SharedVoiceAudioBuffer(const SharedVoiceAudioBuffer &) = delete;
    SharedVoiceAudioBuffer &operator=(const SharedVoiceAudioBuffer &) = delete;

    /** Инициализация буфера в SPIRAM (идемпотентна). */
    bool init() noexcept;
    void deinit() noexcept;
    bool is_initialized() const noexcept { return m_buffer != nullptr; }

    uint8_t *data() noexcept { return m_buffer; }
    const uint8_t *data() const noexcept { return m_buffer; }
    size_t capacity() const noexcept { return kCapacity; }
    AudioBufferPhase phase() const noexcept { return m_phase.load(std::memory_order_acquire); }

    /** Попытка захватить фазу (non-blocking). */
    bool try_acquire(AudioBufferPhase target) noexcept;

    /** Захват фазы с ожиданием до timeout_ms. */
    bool acquire(AudioBufferPhase target, uint32_t timeout_ms = 0) noexcept;

    /** RAII-захват фазы. */
    ScopedPhase acquire_scoped(AudioBufferPhase target, uint32_t timeout_ms = 0) noexcept;

    /** Освобождение фазы. */
    bool release(AudioBufferPhase expected_phase) noexcept;

    /** Принудительный сброс в Idle (например, при abort). */
    void force_idle() noexcept;

    /**
     * Захват буфера для записи голоса.
     * Возвращает указатель на буфер или nullptr при конфликте.
     * out_capacity заполняется доступным лимитом записи (CONFIG_KOUKI_MAX_RECORD_S * 16000 * 2).
     */
    uint8_t *acquire_recording(size_t *out_capacity = nullptr) noexcept;
    void release_recording() noexcept;

    /**
     * Захват буфера для воспроизведения синтезированной речи.
     * Возвращает указатель на буфер или nullptr при конфликте.
     * out_capacity заполняется полной емкостью kCapacity (2.4 МБ).
     */
    uint8_t *acquire_playback(size_t *out_capacity = nullptr, uint32_t timeout_ms = 100) noexcept;
    void release_playback() noexcept;

private:
    std::mutex m_init_mutex;
    uint8_t *m_buffer = nullptr;
    std::atomic<AudioBufferPhase> m_phase{AudioBufferPhase::Idle};
};

/** Глобальная точка доступа к сервису. */
inline SharedVoiceAudioBuffer &shared_voice_buffer() noexcept {
    return SharedVoiceAudioBuffer::instance();
}

} // namespace kouki
