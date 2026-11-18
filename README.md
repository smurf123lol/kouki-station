# Kouki Station

Голосовая станция Kouki: круглая плата на столе, одна кнопка, ответ на экране.
Фраза записывается в WAV (PCM16, 16 кГц, моно) и уходит на `POST /api/voice`
сервера Kouki — дальше работает тот же конвейер, что и у Telegram-бота:
распознавание (sherpa-onnx на сервере), классификатор интента, диспетчер команд,
SQLite и журнал действий.

> **Правила работы:** инварианты прошивки (один владелец I2S, сессии, Kconfig, секреты) —
> [AGENTS.md](AGENTS.md); рабочий цикл и definition of done — [CONTRIBUTING.md](CONTRIBUTING.md).

## Железо

- **Waveshare ESP32-S3-Touch-LCD-1.85C, ревизия 2**: ESP32-S3R8, 16 МБ flash,
  8 МБ PSRAM, круглый LCD 360×360 (ST77916 по QSPI), тач CST816S, аудиокодек
  ES8311, энкодер микрофонов ES7210, усилитель NS4150B, расширитель GPIO TCA9554.
- Отличия ревизии 2 от первой и таблица пинов — в [docs/hardware.md](docs/hardware.md).

## Что нужно

- **ESP-IDF 5.5.1** или новее (ревизия 2 требует свежих драйверов I2S/LCD).
- Wi-Fi 2,4 ГГц и запущенный сервер Kouki, доступный по сети.

## Сборка

Канон — сервер разработки, Linux-скрипты (подробности — `docs/build.md`):

```bash
# из каталога kouki-station
tools/build-linux.sh --secret --build-dir _scratch/build-master
BUILD_DIR=_scratch/build-master tools/flash-linux.sh -p /dev/ttyACM0   # + --monitor для лога
```

Секреты (Wi-Fi, адрес сервера, токен) больше не зашиваются в образ — они живут в NVS
(см. ниже); `firmware/sdkconfig.secret` нужен только для флагов сборки вроде wake-word.

На Windows (вспомогательный путь): `. .\tools\env-idf.ps1` → `.\tools\build-native.ps1 -Secret`
→ `.\tools\flash-windows.ps1 -Port COM3`; есть и Docker-вариант `tools/build.ps1 -IdfTag 5.5.1`.

Голый `idf.py` тоже работает: `idf.py set-target esp32s3 && idf.py build && idf.py -p /dev/ttyACM0 flash monitor`.

## Настройка и секреты (NVS)

Секреты больше не зашиваются в бинарный образ: Wi-Fi, токен сервера, URL и имя источника хранятся в NVS (namespace `kouki_config`).
При первом включении станции (или после сброса) плата:
1. Показывает на экране: `Не настроено. Wi-Fi: Kouki-Setup-XXXX, Откройте http://192.168.4.1`
2. Поднимает открытую точку доступа `Kouki-Setup-XXXX` (XXXX — 2 байта MAC-адреса)
3. Открывает веб-форму настройки на `http://192.168.4.1` (ввод SSID, пароля, URL и токена)
4. Также доступна USB/Serial консоль (команды `show`, `set_wifi`, `set_token`, `set_url`, `save`, `reset`, `reboot`).

Для сброса настроек: удерживайте кнопку BOOT (GPIO 0) ≥ 10 секунд при включении питания или введите `reset` в USB-консоли.

## Настройки menuconfig

Остальные параметры — в `menuconfig` → **Kouki Station**:

| Параметр | По умолчанию | Что значит |
| --- | --- | --- |
| `KOUKI_WIFI_TIMEOUT_S` | 25 | сколько секунд ждать подключения к Wi-Fi (5–120) |
| `KOUKI_MAX_RECORD_S` | 15 | сколько секунд пишем одну фразу |
| `KOUKI_MIC_CHANNEL` | 1 | индекс канала микрофона в сыром потоке ES7210 |
| `KOUKI_MIN_AMPLITUDE` | 120 | ниже этого уровня запись считается тишиной и не уходит на сервер |
| `KOUKI_MIC_GAIN` | 6 | цифровое усиление входа (речь на этой плате тихая) |
| `KOUKI_WAKE_ENABLED` | **n** | слушать кодовое слово в простое; включается вместе с моделью esp-sr и `srmodels.bin` |
| `KOUKI_TEST_MODE` | **n** | тестовый режим: сама запишет и отправит фразу после подключения к сети |
| `KOUKI_TEST_CONSOLE_CMDS` | **n** | отладочные команды консоли (`test_seed_history`, `test_mock_done`); для симулятора |
| `KOUKI_SOUND_SIGNALS` | **y** | короткие тоны на события: старт записи, отправка, ошибка, кодовое слово (синтез в RAM) |
| `KOUKI_SIGNAL_VOLUME` | 50 | громкость сигналов в процентах (амплитуда синтеза, не громкость кодека) |
| `KOUKI_SPEECH_ENABLED` | **y** | озвучивать ответ на «Спросить»: `POST /api/speech`, WAV играется тем же кодеком |
| `KOUKI_PLAYER_PA_GPIO` | 15 | GPIO усилителя NS4150B; `-1` — не трогать |
| `KOUKI_PLAYER_VOLUME` | 80 | громкость кодека после открытия, 0–100 |

Wake-word по умолчанию выключен: станция работает по двум кнопкам на экране
(«Записать» и «Спросить»). Включение требует модели в отдельной flash-партиции
(~1 МБ) и подобранного порога — пошагово в `docs/build.md`.

## Устройство прошивки

Модули — классы в `namespace kouki` (`app_*.hpp`) с тонким C-фасадом
(`app_*.h`) для `main.c` и UI: фасад отдаёт один статический экземпляр, копий
состояния нет. Сборка объектного графа и порядок инициализации — в
`main/kouki_api.cpp`.

| Файл | Что делает |
| --- | --- |
| `main/main.c` | C-точка входа: BOOT-кнопка, `kouki_station_init()`, запуск |
| `main/kouki_api.cpp` | объектный граф станции и прежний порядок инициализации (`app_main` 1:1), C-фасад `kouki_api.h` |
| `main/app_voice.cpp` | `kouki::Voice`: запись WAV в PSRAM, отправка на `/api/voice`, разбор ответа, диагностика уровней |
| `main/app_audio_out.cpp` | `kouki::AudioOut`: очередь PCM к кодеку, владение буфером, leaf-lock, abort |
| `main/app_tone.cpp` | `kouki::Tone`: процедурный синтез и воспроизведение коротких сигналов (PCM 16 кГц в RAM) |
| `main/app_speech.cpp` | `kouki::Speech`: речь ответа, `POST /api/speech`, разбор WAV, стереопара L=R |
| `main/app_wake.cpp`, `main/app_wake_verify.cpp` | `kouki::Wake` (детектор кодового слова на esp-dl) и `kouki::WakeVerify` (подтверждение у сервера) |
| `main/app_wifi.cpp` | `kouki::Wifi`: Wi-Fi в режиме станции с переподключением |
| `main/app_http.cpp` | `kouki::Http`: HTTPS-клиент, ответ и диагностика ошибок связи |
| `main/app_config.cpp` | `kouki::Config`: настройки в NVS, миграция, маскирование секретов |
| `main/app_ota.cpp` | `kouki::Ota`: обновление прошивки через сервер, подтверждение образа |
| `main/app_setup.cpp` | `kouki::Setup`: портал настройки (SoftAP + httpd) и USB-консоль |
| `main/app_time.cpp`, `main/app_power.cpp`, `main/app_history.cpp` | `kouki::Time` (SNTP), `kouki::Power` (дисплей/димминг), `kouki::History` (кольцо в PSRAM) |
| `main/app_vad.cpp` | `kouki::Vad`: детектор речи по фреймам 30 мс |
| `main/app_ui.cpp`, `main/ui/` | `kouki::ui`: экран, тач-зоны и автомат состояний (LVGL 8.3), русские шрифты |
| `main/fsm/` | `kouki::voice`: голосовой автомат, парсер ответа сервера, история |
| `main/drivers/` | драйверы Waveshare (Apache-2.0), см. `main/drivers/README.md` |
| `components/audio_board/` | инициализация кодека ES8311/ES7210 и чтение микрофона |

Host-стенды модулей (без платы и ESP-IDF): `firmware/test/`, запуск
`tools/test-host.sh` — см. [firmware/test/README.md](firmware/test/README.md).

Инструмент подготовки датасетов wake-word `tools/wake-lab` переехал из этого репозитория
в отдельный: [`modules/kouki-tools-wake-lab`](../modules/kouki-tools-wake-lab).

## Документация

- [docs/hardware.md](docs/hardware.md) — плата, пины, отличия ревизий.
- [docs/protocol.md](docs/protocol.md) — что и как отправляется на сервер.
- [docs/decisions.md](docs/decisions.md) — почему ESP-IDF, почему кнопка, почему WAV.

## Безопасность

Модель угроз, что осознанно не защищено и как обращаться с токеном — [docs/security.md](docs/security.md).
