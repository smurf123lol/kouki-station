#include "done_state.hpp"
#include <cstdio>
#include <cstring>
#include <new>
#include "app_history.h"

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#include "app_speech.h"
#include "app_wifi.h"
#include "app_config.h"
#include "app_wake.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
static const char *TAG = "kouki.fsm";
#endif

namespace kouki::voice {

#if defined(ESP_PLATFORM) && defined(CONFIG_KOUKI_SPEECH_ENABLED)

static void trim_utf8_tail_speech(char *s) noexcept {
    if (!s || s[0] == '\0') return;
    const size_t len = std::strlen(s);
    const auto *u = reinterpret_cast<const unsigned char *>(s);
    size_t i = len;
    while (i > 0 && (u[i - 1] & 0xC0u) == 0x80u) {
        i--;
    }
    if (i == len) {
        if ((u[len - 1] & 0x80u) != 0u) {
            s[len - 1] = '\0';
        }
        return;
    }
    if (i == 0) {
        s[0] = '\0';
        return;
    }
    const unsigned char lead = u[i - 1];
    size_t expected = 0;
    if ((lead & 0xE0u) == 0xC0u) {
        expected = 2;
    } else if ((lead & 0xF0u) == 0xE0u) {
        expected = 3;
    } else if ((lead & 0xF8u) == 0xF0u) {
        expected = 4;
    } else {
        s[lead < 0x80u ? i : (i - 1)] = '\0';
        return;
    }
    if ((len - (i - 1)) < expected) {
        s[i - 1] = '\0';
    }
}

DoneState::~DoneState() {
    m_stop_worker.store(true, std::memory_order_release);
    if (m_task_handle) {
        xTaskNotifyGive(m_task_handle);
    }
}

bool DoneState::init() {
    return ensure_worker_started();
}

bool DoneState::ensure_worker_started() {
    if (m_task_handle != nullptr) {
        return true;
    }

    constexpr size_t STACK_SIZE = 12288;
    if (!m_task_stack) {
        m_task_stack = static_cast<StackType_t *>(
            heap_caps_malloc(STACK_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!m_task_stack) {
            ESP_LOGW(TAG, "не удалось выделить стек fsm.speech в SPIRAM (%u байт), пробуем internal", (unsigned)STACK_SIZE);
            m_task_stack = static_cast<StackType_t *>(
                heap_caps_malloc(8192, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        }
    }

    if (m_task_stack) {
        const size_t depth = esp_ptr_external_ram(m_task_stack) ? STACK_SIZE : 8192;
        m_task_handle = xTaskCreateStaticPinnedToCore(
            speech_worker_task_entry,
            "fsm.speech",
            depth,
            this,
            5,
            m_task_stack,
            &m_task_tcb,
            0 // Core 0 (CONFIG_KOUKI_CORE_HTTP)
        );
        if (m_task_handle) {
            ESP_LOGI(TAG, "статическая долгоживущая задача воспроизведения fsm.speech создана (стек %u в %s)",
                     (unsigned)depth, esp_ptr_external_ram(m_task_stack) ? "SPIRAM" : "internal");
            return true;
        }
    }

    // Запасной динамический путь на случай сбоя статического создания
    if (xTaskCreatePinnedToCore(speech_worker_task_entry, "fsm.speech", 8192, this, 5, &m_task_handle, 0) == pdPASS) {
        ESP_LOGI(TAG, "динамическая задача воспроизведения fsm.speech создана");
        return true;
    }

    m_task_handle = nullptr;
    return false;
}

void DoneState::speech_worker_task_entry(void *arg) {
    auto *self = static_cast<DoneState *>(arg);
    if (self) {
        self->speech_worker_loop();
    }
}

void DoneState::speech_worker_loop() {
    ESP_LOGI(TAG, "долгоживущая задача воспроизведения fsm.speech ожидает команд");
    while (!m_stop_worker.load(std::memory_order_acquire)) {
        uint32_t count = ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (m_stop_worker.load(std::memory_order_acquire)) {
            break;
        }
        if (count == 0) {
            continue;
        }

        const uint32_t gen = m_req_gen;
        const uint32_t speech_gen = m_req_speech_gen;
        bool ok = false;

        if (m_req_text[0] != '\0' && m_speech_gen.load(std::memory_order_acquire) == gen && !m_interrupted.load(std::memory_order_acquire)) {
            ok = (kouki_speech_play_gen(m_req_text, speech_gen) == ESP_OK);
        }

        if (m_speech_gen.load(std::memory_order_acquire) == gen) {
            m_speech_ok.store(ok, std::memory_order_release);
            m_speech_finished.store(true, std::memory_order_release);
        }
    }
    ESP_LOGI(TAG, "задача fsm.speech завершена");
    vTaskDelete(nullptr);
}

#else

DoneState::~DoneState() = default;

#ifdef ESP_PLATFORM
bool DoneState::init() { return true; }
#endif

#endif

void DoneState::on_enter(VoiceContext& ctx, const char* /*reason*/) {
    m_speech_gen.fetch_add(1);
    m_speech_started = false;
    m_speech_finished = false;
    m_speech_ok = false;
    m_interrupted = false;
    m_next_on_interrupt = StateId::Idle;

    if (ctx.result.transcript[0] != '\0' || ctx.result.answer[0] != '\0') {
        kouki_history_push(&ctx.result);
    }

#ifdef ESP_PLATFORM
    kouki_wake_reset();
    m_entered_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);

#if defined(CONFIG_KOUKI_SPEECH_ENABLED)
    if (ctx.result.answer[0] != '\0' && !kouki_config_is_silent()) {
        const uint32_t speech_gen = kouki_speech_reserve();
        if (ensure_worker_started()) {
            m_speech_started.store(true, std::memory_order_release);
            m_speech_finished.store(false, std::memory_order_release);
            m_speech_ok.store(false, std::memory_order_release);

            m_req_gen = m_speech_gen.load(std::memory_order_acquire);
            m_req_speech_gen = speech_gen;
            std::snprintf(m_req_text, sizeof(m_req_text), "%s", ctx.result.answer);
            trim_utf8_tail_speech(m_req_text);

            xTaskNotifyGive(m_task_handle);
        } else {
            ESP_LOGE(TAG, "не удалось запустить воркер fsm.speech");
            m_speech_started.store(false, std::memory_order_release);
            m_speech_finished.store(true, std::memory_order_release);
        }
    } else {
        m_speech_finished = true;
    }
#else
    m_speech_finished = true;
#endif
#else
    (void)ctx;
    m_entered_ms = 0;
    m_speech_finished = true;
#endif
}

StateId DoneState::on_step(VoiceContext& ctx, const int16_t *pcm, size_t samples) {
#ifndef ESP_PLATFORM
    (void)pcm;
    (void)samples;
#endif
    if (m_interrupted.load()) {
        return m_next_on_interrupt.load();
    }

#ifdef ESP_PLATFORM
    // 1. Безусловно ждём завершения запущенного синтеза/воспроизведения речи (защита от гонки задач)
    if (m_speech_started.load() && !m_speech_finished.load()) {
        return StateId::Stay;
    }

    const uint64_t now = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    // 2. Если речь не озвучивалась (тихий режим, сбой TTS, [Задача записана]),
    //    удерживаем карточку минимум 2.5 с, чтобы её можно было прочесть.
    const bool tts_completed = m_speech_started.load() && m_speech_finished.load() && m_speech_ok.load();
    if (!tts_completed && (now - m_entered_ms) < DONE_CARD_HOLD_MS) {
        if (pcm && samples > 0 &&
            !kouki_speech_is_playing() && !kouki_speech_busy() &&
            kouki_wake_is_ready() && kouki_wake_feed(pcm, static_cast<int>(samples))) {
            ctx.is_wake_recording = true;
            ctx.dialogue_continue = false;
            return StateId::Recording;
        }
        return StateId::Stay;
    }
#endif

    const bool has_answer = (ctx.result.answer[0] != '\0');
    const bool has_transcript = (ctx.result.transcript[0] != '\0');
    const bool has_error = (ctx.result.error[0] != '\0');

    // Если транскрипт пуст (тишина/шум) или пришла ошибка — follow-up запрещён, streak сбрасываем
    if (!has_transcript || has_error) {
        ctx.followup_streak = 0;
        ctx.dialogue_continue = false;
        return StateId::Idle;
    }

    const bool is_ask = (has_answer && std::strcmp(ctx.result.intent, "ask") == 0);
    const bool enable_followup = (is_ask || ctx.result.requires_confirmation
#if defined(ESP_PLATFORM) && CONFIG_KOUKI_FOLLOWUP_TASK_ENABLED
                                  || true
#endif
                                 );

#ifdef ESP_PLATFORM
    const bool wifi_ok = kouki_wifi_is_connected();
    const bool window_ok = (CONFIG_KOUKI_FOLLOWUP_WINDOW_MS > 0);
#else
    const bool wifi_ok = true;
    const bool window_ok = true;
#endif

    if (enable_followup && wifi_ok && window_ok) {
        // Ограничение серии follow-up: не более 3 ходов подряд (защита от циклов)
        if (ctx.followup_streak >= 3) {
#ifdef ESP_PLATFORM
            ESP_LOGI(TAG, "Достигнут лимит цепочки диалога (followup_streak=%u), выход в IDLE",
                     (unsigned)ctx.followup_streak);
#endif
            ctx.followup_streak = 0;
            ctx.dialogue_continue = false;
            return StateId::Idle;
        }
        ctx.followup_streak++;
#ifdef ESP_PLATFORM
        ESP_LOGI(TAG, "Переход в FOLLOWUP (шаг %u из 3)", (unsigned)ctx.followup_streak);
#endif
        return StateId::Followup;
    }

    ctx.followup_streak = 0;
    ctx.dialogue_continue = false;
    return StateId::Idle;
}

void DoneState::on_interrupt(VoiceContext& /*ctx*/, const char* reason) {
    if (reason && (std::strcmp(reason, "button_start") == 0 || std::strcmp(reason, "start_recording") == 0)) {
        m_next_on_interrupt = StateId::Recording;
    } else {
        m_next_on_interrupt = StateId::Idle;
    }

#ifdef ESP_PLATFORM
    kouki_speech_abort();
#endif
    m_interrupted = true;
}

void DoneState::on_exit(VoiceContext& /*ctx*/) {
    m_speech_gen.fetch_add(1);
#ifdef ESP_PLATFORM
    kouki_speech_abort();
#endif
    m_speech_started = false;
    m_speech_finished = false;
    m_speech_ok = false;
    m_interrupted = false;
}

} // namespace kouki::voice
