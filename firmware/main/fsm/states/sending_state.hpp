#pragma once

#include "fsm/voice_state_base.hpp"
#include <atomic>

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

namespace kouki::voice {

class SendingState final : public VoiceStateBase {
public:
    SendingState() = default;
    ~SendingState() override;

    const char* name() const noexcept override { return "SENDING"; }
    StateId id() const noexcept override { return StateId::Sending; }

    void on_enter(VoiceContext& ctx, const char* reason) override;
    StateId on_step(VoiceContext& ctx, const int16_t *pcm, size_t samples) override;
    void on_interrupt(VoiceContext& ctx, const char* reason) override;
    void on_exit(VoiceContext& ctx) override;

    // Вызывается из воркера отправки или host-теста по завершении
    void notify_complete(StateId result_state) noexcept;

#ifdef ESP_PLATFORM
    // Предварительный запуск долгоживущего воркера отправки при старте
    bool init();
#endif

private:
    std::atomic<bool> m_in_progress{false};
    std::atomic<bool> m_finished{false};
    std::atomic<bool> m_cancelled{false};
    std::atomic<StateId> m_next_state{StateId::Stay};
    std::atomic<uint32_t> m_gen{0};
    std::atomic<bool> m_has_worker_result{false};
    kouki_voice_result_t m_worker_result{};

#ifdef ESP_PLATFORM
    StaticTask_t m_task_tcb{};
    StackType_t *m_task_stack = nullptr;
    TaskHandle_t m_task_handle = nullptr;
    std::atomic<bool> m_stop_worker{false};

    // Параметры текущего запроса на отправку (передаются через уведомление задачи)
    const uint8_t *m_req_buf = nullptr;
    size_t m_req_post_len = 0;
    uint32_t m_req_gen = 0;
    uint32_t m_req_duration_ms = 0;
    bool m_req_dialogue_continue = false;

    bool ensure_worker_started();
    void send_worker_loop();
    static void send_worker_task_entry(void *arg);
    void do_send(const uint8_t *wav_buf, size_t post_len, uint32_t gen, uint32_t duration_ms, bool dialogue_continue);
#endif
};

} // namespace kouki::voice
