#pragma once

/*
 * Вариант «одноуровневый детектор» (CONFIG_KOUKI_WAKE_JUDGE_ENABLED=0) для
 * host-стенда Wake (T112 П2).
 *
 * Тот же набор CONFIG_*, что в support/wake/sdkconfig.h, кроме трёх опций
 * двухуровневого режима: судья выключен, порогов L1/L2 нет вовсе — так их и
 * не будет в символьной сборке, потому что Kconfig-зависимости
 * (`depends on KOUKI_WAKE_JUDGE_ENABLED`) не дают им появиться. Если стенд
 * соберётся только потому, что мы оставили макросы «на всякий случай», он
 * перестанет ловить ветку `#else` в app_wake.cpp — поэтому их здесь нет.
 *
 * Каталог legacy/ идёт ПЕРВЫМ в -I второй сборки, поэтому его sdkconfig.h
 * побеждает (гвард KOUKI_TEST_SDKCONFIG_SEEN, см. support/wake/sdkconfig.h).
 */
#ifndef KOUKI_TEST_SDKCONFIG_SEEN
#define KOUKI_TEST_SDKCONFIG_SEEN

#define CONFIG_KOUKI_SILENT_MODE 0
#define CONFIG_KOUKI_ALLOW_HTTP 1
#define CONFIG_KOUKI_SPEECH_ENABLED 1
#define CONFIG_KOUKI_TLS_TIMEOUT_S 10
#define CONFIG_KOUKI_WAKE_VERIFY 1
#define CONFIG_KOUKI_WAKE_VERIFY_TIMEOUT_MS 4000
/*
 * Три опции двухуровневого режима (KOUKI_WAKE_JUDGE_ENABLED, L1_THRESHOLD,
 * L2_THRESHOLD) здесь ОТСУТСТВУЮТ — так же, как их нет в сгенерированном
 * sdkconfig.h при выключенной опции: IDF не пишет «выключено» в макросы,
 * Kconfig-зависимые символы просто не появляются. Код под `#if
 * defined(CONFIG_KOUKI_WAKE_JUDGE_ENABLED)` обязан компилироваться и без них
 * (AGENTS.md п.5 — выключенная фича не оставляет висячих макросов).
 */

#endif  // KOUKI_TEST_SDKCONFIG_SEEN
