# Host-стенды прошивки

Проверки логики станции на обычном Linux-хосте — без ESP-IDF и без платы.
Собираются системными `gcc`/`g++` против реальных исходников `firmware/main/`
с заглушками платформы (ESP-IDF, FreeRTOS, LVGL) из `support/`.

## Запуск

```bash
tools/test-host.sh             # все стенды, код 0 при успехе
tools/test-host.sh --asan      # то же под AddressSanitizer + UBSan
tools/test-host.sh --help      # справка
```

Объекты и бинарники пишутся вне репозитория — в `$WORKSPACE/_scratch/test-host-obj`
(`--asan` — в `test-host-obj-asan`, чтобы обычный прогон не пересобирался).
В самом репозитории артефактов не остаётся. Каталог `firmware/test/` в сборку
образа (`firmware/main/CMakeLists.txt`) не входит.

`--asan` нужен не «на всякий случай»: часть проверок видит только санитайзер —
выход за границу `m_fifo` в Vad (П6), утечка PCM при `ESP_ERR_TIMEOUT` в
AudioOut (П5), подтверждение известной утечки повторного `Voice::init` (П12).
Режим подставляет `-fsanitize=address,undefined -fno-omit-frame-pointer -g`
и задаёт `ASAN_OPTIONS=detect_stack_use_after_return=1:detect_leaks=1`,
`UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`,
`LSAN_OPTIONS=suppressions=firmware/test/lsan.supp`.

## Стенды

| Стенд в `test-host.sh` | Файл | Проверок | Что проверяет |
| --- | --- | --- | --- |
| `t111: C++ Voice FSM Suite` | `test_fsm.cpp` | 159 | `kouki::voice` FSM: переходы и guard'ы, прерывания, VAD-отсечки, follow-up, парсер ответа, история, settle-задержка IDLE |
| `t114: Platform Behavior` | `test_platform_behavior.cpp` | 59 | SNTP и форматирование времени, снимок VAD-метрик (`VoiceStateManager`), диспетчер питания/димминг, кольцо истории в PSRAM |
| `t115: Real UI C++ classes` | `test_ui_statemachine.cpp` | 80 | настоящие классы `kouki::ui`: тач-зоны и свайпы, VAD-дуга и интерполяция, карточка ответа, мини-сфера против тела карточки, история и OOM-повтор, настройки с опросом Wi-Fi, модалки OTA/Setup |
| `t121: Config` | `test_config.cpp` | 157 | `kouki::Config` на моке NVS: ключи 1:1, миграция `wake_mig`, `save`/`erase` (включая `ca_pem`), `is_complete`, маскирование секретов, совпадение вшитого CA с `certs/kouki-local-root.pem` |
| `t116/t118: speech hostcheck` | `test_speech_host.c` | 92 | сценарии озвучки через C-фасад: WAV/стерео, нарезка по фразам, межфразовая пауза, блокировка записи во время игры, abort/поколения, EAGAIN заголовков и тела, границы буфера ответа |
| `T121 П10: kouki::Speech` | `test_speech.cpp` | 46 | границы `wav_parse`/`stereo_expand`, `busy`/`is_playing`/`worker_active`, равенство фасада и методов класса |
| `t121: Time, History, Power` | `test_time_history_power.cpp` | 88 | `kouki::Time` (TZ, форматирование, отказ при несинхронизированном времени), `kouki::History` (кольцо, версия, фильтры, повторный `init`), `kouki::Power` (димминг, насыщение, активность) |
| `t121: Vad` | `test_vad.cpp` | 96 | `kouki::Vad`: смешанный чанк, частичный FIFO и чанк больше фрейма, streak, метрики |
| `t121: Wifi` | `test_wifi.cpp` | 160 | `kouki::Wifi`: отказы стека (netif/init/регистрация/режим/конфиг/старт), открытая сеть, backoff и его сброс по GOT_IP, `inactive_time`, `ip_len=0`, C-фасад |
| `t121: Http` (allow) | `test_http.cpp` | 50 | `kouki::Http`: запрос и разбор ответа, `diagnose_error` (TLS/DNS/нет связи), логирование только https, guard пустых аргументов |
| `t121: Http` (deny) | `test_http.cpp` + `-DHTTP_EXPECT_ALLOW_HTTP=0` | 51 | то же с запрещённым HTTP: отказ на `http://`, разрешён только `https://` |
| `t121: AudioOut + Tone` | `test_audio_out.cpp` | 142 | `kouki::AudioOut` (очередь, владение буфером, leaf-lock, `abort`, переполнение) и `kouki::Tone` (синтез, fade на краях, сигналы) |
| `t121: AudioOut + Tone` (quiet) | `test_audio_out.cpp` + `-DTONE_EXPECT_VOLUME_0` | 123 | то же при нулевой громкости сигналов: кодек не должен получать ни одного блока |
| `t121: Ota` | `test_ota.cpp` | 161 | `kouki::Ota`: проверка sha (верхний и нижний регистр), 401 и прочие статусы, порог verify-таймаута 60 с, `mark_valid`, `cert_pem`, отказ `xTaskCreate` |
| `t121: Wake + WakeVerify` (два уровня) | `test_wake.cpp` + `-DWAKE_TEST_JUDGE=1` | 269 | `kouki::Wake` (два хита L1 подряд, окно mute в мкс, энергопорог) и `kouki::WakeVerify` (WAV-заголовок: `RIFF`/`data`, отправка на сервер); плюс двухуровневый режим T112: отказ судьи L2 тихий (без тона, FSM и preroll не тронуты), «L1 ниже порога → судья не зван», подтверждение, fail-closed без арены L1, порог L2 из слайдера NVS, попарное огрубление окна 148x40 → 74x20 |
| `t121: Wake` (один уровень) | `test_wake.cpp` + `-I support/wake/legacy -DWAKE_TEST_JUDGE=0` | 251 | то же с `KOUKI_WAKE_JUDGE_ENABLED=n`: поведение 1:1 с master (порог из NVS, лог «распознано «эй гин»!»), арены L1 нет, судья не зовётся вовсе |
| `t121: Setup` | `test_setup.cpp` | 220 | `kouki::Setup`: имя SoftAP из MAC, регистрация маршрутов, валидации `/save` (SSID/URL/токен/PEM), отказ записи в NVS, консольные команды и их тексты, подъём USB-Serial-JTAG |
| `t121: Voice` | `test_voice.cpp` | 175 | `kouki::Voice`: фасад и события, `start_recording` из SENDING, тексты `print_state` и логов, известная утечка повторного `init`, инвариант одного владельца I2S |
| `t121: Station` | `test_station.cpp` | 170 | `kouki_api`: порядок инициализации 1:1 с прежним `app_main`, состав объектного графа, `main.c` как C-точка входа, все 14 текстов логов, C-фасад |

Число проверок в таблице — фактический вывод прогона; оно растёт вместе с
пунктами покрытия и не является «нормой» само по себе.

## Заглушки (`support/`)

| Каталог | Что подменяет |
| --- | --- |
| `support/esp_err.h`, `esp_log.h`, `esp_app_desc.h`, `esp_board_init.h`, `lvgl_mock.hpp` | общие заглушки ESP-IDF и LVGL для всех стендов |
| `support/log_macro.h`, `log_capture.h/.c` | перехват `ESP_LOG*`: с `-DKOUKI_TEST_LOG_CAPTURE` строки складываются в буфер 8 КБ (`kouki_test_log_count/contains/text/clear`), без флага — прежние «выключенные» макросы |
| `support/speech/` | `esp_http_client`, heap и FreeRTOS для озвучки, `stubs.c` (кодек/HTTP с хуками отказов), `speech_factories.cpp` (фабрика `kouki::audio_out()` без worker'а), отдельный `sdkconfig.h` |
| `support/setup/` | httpd (`esp_http_server.h`), SoftAP/MAC, USB-Serial-JTAG, heap и задачи для стенда портала настройки |
| `support/config_mock/` | NVS (с хуками отказа open/get/set/commit), заглушки `nvs.h`/`nvs_flash.h`/`mbedtls`, `sdkconfig.h` и символ вшитого CA |
| `support/wifi/` | `esp_wifi`, `esp_netif`, `esp_event`, `esp_timer` + хуки отказа каждого шага стека; `wifi_ap_config_t` описан целиком, как в IDF 5.5.1 |
| `support/http_mock/` | `esp_http_client` (allow и `deny/` для запрещённого HTTP), `esp_tls_errors.h` |
| `support/audio/` | кодек `esp_audio_play` с записью блоков, пика и краёв (для проверки fade), плюс `quiet/` для нулевой громкости |
| `support/ota/` | `esp_ota_ops`/`esp_https_ota`, sha256, состояния образа и отказы `xTaskCreate` |
| `support/wake/` | esp-dl `rfft`, heap, таймер и счётчики прогонов FFT; `legacy/` — второй набор `sdkconfig.h`+`esp_log.h` для сборки с выключенным судьёй (кавычечный include ищет `sdkconfig.h` рядом с `esp_log.h`, поэтому каталог идёт первым в `-I`) |
| `support/cjson/` | cJSON 1.7.19 (MIT) — копия зависимости образа, чтобы стенд не требовал ESP-IDF |

У каждого набора заглушек свой `sdkconfig.h`; все они защищены общим гвардом
`KOUKI_TEST_SDKCONFIG_SEEN`, поэтому действует первый подключённый набор, и
`CONFIG_KOUKI_*` не могут разойтись между модулями одного стенда. Значения
в стабах обязаны совпадать с реальной сборкой (`Kconfig.projbuild`): сверено
для всех `CONFIG_KOUKI_*`, включая `WIFI_TIMEOUT_S = 25`.

## Ограничения стендов

Стенд проверяет то, что наблюдаемо на хосте. Ниже — что именно НЕ проверяется
и почему; это не «дыры, которые забыли», а сознательные границы.

- **I2S и микрофон.** Чтение микрофона (`esp_get_feed_data`, `esp_codec_dev_read`,
  `i2s_channel_read`) живёт под `#ifdef ESP_PLATFORM` и на хосте недостижимо.
  Вместо поведения проверяется инвариант: во всём `firmware/main/**` (кроме
  `drivers/` и `test/`) эти функции вызываются только из `app_voice.cpp`
  (`test_i2s_owner_invariant` в `test_voice.cpp`). Реальный путь доказуем
  только на плате.
- **mbedtls.** `mbedtls_x509_crt_parse` в моке проверяет лишь маркеры PEM и
  непустое base64-тело — подделку ASN.1 стенд не поймает. В образе разбор
  настоящий.
- **httpd и SoftAP.** Портал не поднимается: маршруты вызываются напрямую,
  тело формы стенд кладёт в `httpd_req_t.body` (в IDF тела в структуре нет).
  Проверяется логика обработчиков, не сетевой стек.
- **NVS.** «Флеш» — массивы в памяти процесса; переполнение разделов, износ и
  настоящие ошибки флеша не моделируются.
- **FreeRTOS.** Задачи не запускаются планировщиком: мок запоминает
  `xTaskCreate`, а тест сам решает, когда «прогнать» задачу. Гонки планировщика
  и приоритеты на хосте не проверяются.
- **Аудио.** Кодек — счётчик блоков: сохранённые сэмплы позволяют проверить
  форму сигнала (fade, тишина, стереопара), но не качество звука на железе.
- **Модель wake-word** — сгенерированные `wake_model_ey_gin_l1.h` /
  `wake_model_ey_gin_l2.h` (static inline). Стенд проверяет наблюдаемые эффекты
  (хиты, окно mute, энергопорог) и число вызовов уровней, но не сами веса.
- **Двухуровневый отказ судьи.** Зонд по `sim/fixtures/mic` показал, что на
  дефолтных порогах (L1 45 %, L2 90 %) обученная L2 не отклоняет ни одного
  кандидата: там, где L1 срабатывает дважды, L2 даёт 0.9986+. Поэтому отказ,
  «L1 ниже порога» и подтверждение проверяются подменой вероятностей через
  хост-хук `Wake::host_set_judge_mock` (`#ifndef ESP_PLATFORM`, как у
  `Vad::host_set_mock`): подмена стоит ПОСЛЕ настоящего инференса, так что
  `reduce_to_l1()` → `wake_l1_infer()` → `wake_l2_infer()` исполняется
  по-настоящему, а пороги, счётчики и тексты логов — настоящие. Цена: подмена
  не доказывает, что модель отклоняет реальный посторонний звук; это меряется
  офлайн-метриками тренера (FP/час на выдержанном дне).
- **Режим сборки стенда Wake.** `CONFIG_*` до `test_wake.cpp` не доходят (в
  этом TU нет `sdkconfig.h`), поэтому режим задаётся макросом `-DWAKE_TEST_JUDGE`
  (0/1) и обязан быть задан: без него сборка падает с `#error`, иначе стенд
  молча мерил бы не тот режим (`support/wake/` против `support/wake/legacy/`).
- **Файловые проверки.** `test_station.cpp` и часть `test_setup.cpp` читают
  исходники `firmware/main/**` (`-DKOUKI_MAIN_DIR`) и сверяют тексты и порядок
  вызовов. Это ловит подмену строк, но не доказывает поведение — поэтому там,
  где эффект наблюдаем (моки, счётчики, перехват логов), проверяется эффект.
- **Границы wav_parse.** Кейс «11 байт» в `test_speech.cpp` проверяет только код
  возврата: обычный буфер стенда — массив `uint8_t wav[256]` на стеке, поэтому
  чтение `memcmp(wav + 8, "WAVE", 4)` при `len` 8..11 остаётся внутри массива и
  ошибки не даёт. Мутацию `len < 12` → `len < 8` (app_speech.cpp:225) стенд без
  ASAN не роняет; реальную опасность — heap-buffer-overflow при чтении за
  границей переданного буфера — показывает только кейс с буфером РОВНО `len`
  байт в куче (`std::vector<uint8_t> tiny(11, 0)`) и только под `--asan`. Предел
  закрывается отдельной задачей вместе с ужесточением guard-а.
- **Шлюз конфига стенда.** Стенд Setup собирается с ОДНИМ набором
  `CONFIG_KOUKI_*` — `support/setup/sdkconfig.h` подаётся через `-include` в
  `tools/test-host.sh`, а общий гвард `KOUKI_TEST_SDKCONFIG_SEEN` не даёт
  `support/wifi/sdkconfig.h` переопределить его позже. Так было не всегда:
  до пункта 32 ревью П11 оба TU видели РАЗНЫЕ наборы (или ни одного), и блок
  `test_seed_history`/`test_mock_done` из 6 проверок был мёртвым — 214 вместо
  220 при зелёном прогоне. Сейчас сужение конфига валит СБОРКУ: в
  `test_setup.cpp` стоят `#error`-стражи на видимость и значение
  `CONFIG_KOUKI_TEST_CONSOLE_CMDS=1` и на `CONFIG_KOUKI_WIFI_TIMEOUT_S=25`,
  а сами блоки проверок больше не обёрнуты в `#if`. Проверено мутациями:
  убрать `define` (A), снять `"${SETUP_CFG[@]}"` с C++-сборки (B) или
  поставить флаг в `0` (C) → `test-host: FAIL в шаге 'setup build'` с текстом
  стража, exit 1. Остальные стенды такой шлюз не имеют: там значение флага,
  если оно важно, сверяется отдельной проверкой.
- **Известная утечка.** Повторный `Voice::init()` не освобождает прежний буфер
  (~480 КБ) — поведение master 1:1, спека T121 §3 запрещает чинить его в
  миграции. Стенд это фиксирует (`test_repeated_init_keeps_old_buffer`), а
  LeakSanitizer получает подавление в `lsan.supp`; правило снимается вместе с
  отдельной задачей на освобождение буфера.

## Правила

- Перенос стендов — 1:1: `TEST_ASSERT` не ослаблять, кейсы не удалять, имена
  и тексты проверок сохранять.
- Новый модуль — новый стенд рядом; тест не должен требовать ESP-IDF.
- Пункт покрытия закрывается мутационным прогоном: мутация в модуле должна
  ронять тест, откат — возвращать PASS. Выживший мутант — незакрытый пункт,
  а не «и так сойдёт».
- cJSON в `support/cjson/` обновляется вместе с `espressif__cjson` в образе
  (сейчас 1.7.19; в ESP-IDF 5.5.1 лежит 1.7.18 — на поведение стенда не влияет).
