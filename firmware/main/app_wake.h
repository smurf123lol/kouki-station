#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Поднимает детектор кодового слова.
 *
 * Модели лежат в flash-партиции (CONFIG_KOUKI_WAKE_PARTITION), поэтому без
 * раздела `model` в partitions.csv детектор молча не включится: в логе будет
 * строка о том, что модель не найдена.
 *
 * @return ESP_OK, если детектор готов; ESP_ERR_NOT_FOUND — нет партиции или модели.
 */
esp_err_t kouki_wake_init(void);

/** @brief Освобождает модель и таблицу разделов. Повторный init после этого разрешён. */
void kouki_wake_deinit(void);

/** @brief true, если детектор готов принимать звук. */
bool kouki_wake_is_ready(void);

/** @brief Имя модели, которую реально загрузили (для лога и дашборда). */
const char *kouki_wake_model(void);

/**
 * Временно подавляет детектор на duration_ms миллисекунд и сбрасывает буферы.
 * Вызывается после воспроизведения тонов или речи через динамик для предотвращения
 * акустической обратной связи (ложного самовозбуждения).
 */
void kouki_wake_mute(int duration_ms);

/**
 * Сбрасывает накопленный буфер спектрограммы и PCM-окна.
 */
void kouki_wake_reset(void);

/**
 * @brief Копирует последние ~1 с микрофонного сигнала (16 кГц, моно).
 *
 * По этому буферу станция подмешивает начало записи после кодового слова и
 * отправляет кусок на ASR-подтверждение, чтобы отсечь ложные срабатывания.
 *
 * @param dst       Куда копировать (хронологический порядок).
 * @param max_samples Вместимость dst в сэмплах.
 * @return Сколько сэмплов реально записано (0, если буфер пуст).
 */
int kouki_wake_get_preroll(int16_t *dst, int max_samples);

/** @brief Очищает буфер предзаписи (например, после ложного хита). */
void kouki_wake_preroll_clear(void);

/**
 * @brief Проверяет кусок микрофонного сигнала (16 кГц, моно).
 *
 * Функция не блокирует и не выделяет память: неполный чанк складывается во
 * внутренний буфер, поэтому куски могут быть любого размера.
 *
 * @return true, если в этом куске услышали кодовое слово.
 */
bool kouki_wake_feed(const int16_t *pcm, int samples);

/**
 * @brief Печатает сводку режима wake-word (wake_mode, wake_combo_th, wake_floor) в stdout.
 */
void kouki_wake_print_mode_diag(void);

#ifdef __cplusplus
namespace kouki { class WakeTelemetryPool; }
typedef kouki::WakeTelemetryPool kouki_wake_telemetry_pool_t;
#else
typedef struct kouki_wake_telemetry_pool kouki_wake_telemetry_pool_t;
#endif

/**
 * @brief Возвращает указатель на пул телеметрии wake-word (T131).
 */
kouki_wake_telemetry_pool_t *kouki_wake_get_telemetry_pool(void);
void kouki_wake_telemetry_flush(void);

#ifdef __cplusplus
}
#endif
