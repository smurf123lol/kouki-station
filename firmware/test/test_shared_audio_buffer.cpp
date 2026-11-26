#include "app_shared_audio_buffer.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using kouki::AudioBufferPhase;
using kouki::SharedVoiceAudioBuffer;

static int g_checks = 0;

#define CHECK(cond, msg) do {                                                 \
    g_checks++;                                                               \
    if (!(cond)) {                                                            \
        std::fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__);  \
        std::exit(1);                                                         \
    }                                                                         \
} while (0)

void test_init_and_capacity() {
    std::printf("[TEST] 1. Инициализация и емкость SharedVoiceAudioBuffer...\n");
    auto &buf = SharedVoiceAudioBuffer::instance();
    buf.deinit();
    CHECK(!buf.is_initialized(), "буфер деинициализирован");
    CHECK(buf.init(), "init() успешен");
    CHECK(buf.is_initialized(), "буфер инициализирован");
    CHECK(buf.capacity() == 2400 * 1024, "емкость ровно 2400 * 1024 байт");
    CHECK(buf.data() != nullptr, "указатель на данные валиден");
    CHECK(buf.phase() == AudioBufferPhase::Idle, "начальная фаза Idle");
}

void test_half_duplex_mutual_exclusion() {
    std::printf("[TEST] 2. Полудуплекс и взаимное исключение (Recording vs Playback)...\n");
    auto &buf = SharedVoiceAudioBuffer::instance();
    buf.force_idle();

    // Idle -> Recording
    size_t cap = 0;
    uint8_t *rec_ptr = buf.acquire_recording(&cap);
    CHECK(rec_ptr != nullptr, "acquire_recording() успешен");
    CHECK(rec_ptr == buf.data(), "указатель записи совпадает с общим буфером");
    CHECK(buf.phase() == AudioBufferPhase::Recording, "фаза Recording");

    // Попытка захвата Playback во время Recording должна провалиться
    CHECK(!buf.try_acquire(AudioBufferPhase::Playback), "Playback отвергнут во время Recording");
    CHECK(buf.acquire_playback(nullptr, 0) == nullptr, "acquire_playback возвращает nullptr");

    // Запрет освобождения чужой фазой
    CHECK(!buf.release(AudioBufferPhase::Playback), "release(Playback) отклонен в фазе Recording");
    CHECK(buf.phase() == AudioBufferPhase::Recording, "фаза осталась Recording");

    // Recording -> Idle
    buf.release_recording();
    CHECK(buf.phase() == AudioBufferPhase::Idle, "фаза вернулась в Idle после release_recording");

    // Idle -> Playback (через ScopedPhase RAII)
    {
        auto guard = buf.acquire_scoped(AudioBufferPhase::Playback);
        CHECK(static_cast<bool>(guard), "guard активен");
        CHECK(buf.phase() == AudioBufferPhase::Playback, "фаза Playback");
        CHECK(guard.data() == buf.data(), "guard.data() указывает на буфер");
        CHECK(guard.capacity() == buf.capacity(), "guard.capacity() совпадает");

        // Попытка захвата Recording во время Playback должна провалиться
        CHECK(!buf.try_acquire(AudioBufferPhase::Recording), "Recording отвергнут во время Playback");
    }
    // После выхода guard из области видимости фаза должна вернуться в Idle
    CHECK(buf.phase() == AudioBufferPhase::Idle, "фаза вернулась в Idle после уничтожения guard");
}

void test_barge_in_force_idle() {
    std::printf("[TEST] 3. Прерывание воспроизведения (force_idle / barge-in)...\n");
    auto &buf = SharedVoiceAudioBuffer::instance();
    buf.force_idle();

    CHECK(buf.try_acquire(AudioBufferPhase::Playback), "захват Playback");
    CHECK(buf.phase() == AudioBufferPhase::Playback, "фаза Playback");

    // Имитация barge-in: Speech::abort вызывает force_idle
    buf.force_idle();
    CHECK(buf.phase() == AudioBufferPhase::Idle, "force_idle сбросил фазу в Idle");

    // Теперь Recording может немедленно захватить буфер
    CHECK(buf.try_acquire(AudioBufferPhase::Recording), "Recording успешно захватил буфер после abort");
    buf.release_recording();
    CHECK(buf.phase() == AudioBufferPhase::Idle, "фаза Idle");
}

int main() {
    std::printf("=== Hostcheck: SharedVoiceAudioBuffer (T167) ===\n");
    test_init_and_capacity();
    test_half_duplex_mutual_exclusion();
    test_barge_in_force_idle();
    std::printf("=== SharedVoiceAudioBuffer: ALL %d CHECKS PASSED ===\n", g_checks);
    return 0;
}
