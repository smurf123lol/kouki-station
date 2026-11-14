#pragma once

/*
 * Единственный набор CONFIG_* на единицу трансляции.
 *
 * Заголовки -I перекрывают друг друга (у каждого стенда свой sdkconfig.h), а
 * `#include "sdkconfig.h"` из вложенного заглушечного esp_log.h ищет файл
 * сначала в СВОЁМ каталоге — поэтому в один TU могли попасть два разных
 * набора, и выигрывал не тот. Гвард делает так, что действует ПЕРВЫЙ
 * подключённый набор, а остальные молча выключаются: стенд задаёт нужный
 * конфиг через -include или порядок -I (находка ревью П11, T121).
 */
#ifndef KOUKI_TEST_SDKCONFIG_SEEN
#define KOUKI_TEST_SDKCONFIG_SEEN

/*
 * Макросы Kconfig, которые видит app_wake_verify.cpp на стенде Wake (T121 П9).
 *
 * Значения — как в символьной сборке (tools/build-linux.sh --sim --sim-mic):
 * ASR-подтверждение включено, таймаут 4000 мс. Сам детектор от Kconfig не
 * зависит (включается через NVS wake_en), но флаги verify нужны, чтобы
 * app_wake_verify.cpp собирался без висячих макросов (AGENTS.md п.5).
 */
#define CONFIG_KOUKI_SILENT_MODE 0
#define CONFIG_KOUKI_ALLOW_HTTP 1
#define CONFIG_KOUKI_SPEECH_ENABLED 1
#define CONFIG_KOUKI_TLS_TIMEOUT_S 10
#define CONFIG_KOUKI_WAKE_VERIFY 1
#define CONFIG_KOUKI_WAKE_VERIFY_TIMEOUT_MS 4000

/*
 * Двухуровневый детектор (T112 П2) — как в символьной сборке по умолчанию:
 * судья включён, пороги 45 % и 90 % (спека §7). Обратная совместимость
 * (KOUKI_WAKE_JUDGE_ENABLED=0) проверяется ВТОРОЙ сборкой этого же стенда
 * через каталог legacy/ — там этих трёх макросов нет.
 */
#define CONFIG_KOUKI_WAKE_JUDGE_ENABLED 1
#define CONFIG_KOUKI_WAKE_L1_THRESHOLD 45
#define CONFIG_KOUKI_WAKE_L2_THRESHOLD 80

#endif  // KOUKI_TEST_SDKCONFIG_SEEN
