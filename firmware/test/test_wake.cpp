// Host-стенд T121 П9: классы kouki::Wake и kouki::WakeVerify и их C-фасады.
//
// Плата не нужна: мьютeкс/задача FreeRTOS, esp-dl rfft, heap_caps и время
// заменены моками (support/wake), HTTP-клиент ASR-проверки — общим моком
// support/http_mock. Что проверяется:
//   * детектор: включение через NVS wake_en, повторный init, deinit/reinit,
//     ESP_ERR_NO_MEM на FFT и на буферах (без течи буферов), mute 2.5 с после
//     init и явный mute(), сброс буферов, кольцо предзаписи и его переполнение;
//   * распознавание считается по-настоящему: реальные фикстуры
//     sim/fixtures/mic/*.wav идут через настоящую модель microWakeWord
//     (заменён только rfft — наивный DFT с тем же форматом выхода);
//   * ASR-подтверждение: WAV-заголовок и тело POST /api/transcribe, Bearer,
//     разбор transcript, ACCEPTED/REJECTED/UNAVAILABLE по статусам, отказ
//     второго запуска при PENDING, сброс состояния только после завершения;
//   * матчинг «эй гин» по вариантам распознавания Whisper.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "app_config.h"
#include "app_wake.h"
#include "app_wake.hpp"
#include "app_wake_verify.h"
#include "app_wake_verify.hpp"
#include "esp_http_client.h"
#include "log_capture.h"
#include "nvs_mock.h"
#include "wake_mock.h"

/* Тот же инвариант, но уже на стенде: если кто-то снимет alignas с буферов
 * класса, host-сборка это заметит (в отличие от поведения DFT-мока). */
static_assert(alignof(kouki::Wake) >= 16, "буферы Wake должны быть выровнены по 16 байт: dl_rfft_f32_run на S3 — SIMD");

/*
 * Режим сборки стенда (T112 П2).
 *
 * Свой макрос, а не CONFIG_KOUKI_WAKE_JUDGE_ENABLED: этот TU не подключает
 * sdkconfig.h, поэтому до препроцессора теста CONFIG_* не доходят (проверено
 * `g++ -dM -E`). Каждый режим — своя сборка tools/test-host.sh:
 *   judge=y → -DWAKE_TEST_JUDGE=1, каталог support/wake/   (два уровня);
 *   judge=n → -DWAKE_TEST_JUDGE=0, каталог support/wake/legacy (1:1 с master).
 * Значение обязательное: молчаливый дефолт скрыл бы рассинхрон флагов сборки.
 */
#if !defined(WAKE_TEST_JUDGE)
#error "WAKE_TEST_JUDGE не задан: стенд Wake собирается в двух режимах, см. tools/test-host.sh"
#endif
static constexpr bool kJudge = WAKE_TEST_JUDGE != 0;

static int g_checks = 0;

#define CHECK(cond, msg) do {                                                 \
    g_checks++;                                                               \
    if (!(cond)) {                                                            \
        std::fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__);  \
        std::exit(1);                                                         \
    }                                                                         \
} while (0)

namespace {

const char *const kNs = KOUKI_CONFIG_NVS_NAMESPACE;

// Размер чанка, которым record_task кормит детектор (fsm/voice_context.hpp:18).
constexpr int kChunk = 1024;

/** Порог L1 из Kconfig стенда (support/wake/sdkconfig.h) в долях. */
constexpr float kStandL1Threshold = 45.0f / 100.0f;

/**
 * Сколько сэмплов скормить, чтобы прошло ровно `steps` инференсных шагов.
 *
 * Кадр — 160 сэмплов; инференс идёт на кадрах 30, 40, 50… (первый шаг на 30-м
 * кадре — app_wake.cpp:589), то есть на N кадрах шагов N/10 - 2. Один шаг =
 * 100 мс.
 */
int samples_for_steps(int steps)
{
    /* В двухуровневом режиме multi-offset L2 ожидает +3 кадра (3*160 сэмплов)
     * для захвата будущего контекста перед запуском L2. */
    return 1600 * (steps + 2) + (kJudge ? 3 * 160 : 0);
}

/** Каталог репозитория от __FILE__ (firmware/test/test_wake.cpp). */
std::string repo_root()
{
    std::string test_file(__FILE__);
    const size_t slash = test_file.find_last_of('/');
    const std::string test_dir = slash == std::string::npos ? "." : test_file.substr(0, slash);
    return test_dir + "/../..";
}

/** Читает PCM из WAV-фикстуры (16 кГц, моно, 16 бит, заголовок 44 байта). */
std::vector<int16_t> load_wav(const std::string &path)
{
    std::FILE *fp = std::fopen(path.c_str(), "rb");
    CHECK(fp != nullptr, "фикстура открывается");
    std::vector<unsigned char> raw(65536);
    const size_t read = std::fread(raw.data(), 1, raw.size(), fp);
    std::fclose(fp);
    CHECK(read > 44, "фикстура не пустая");
    raw.resize(read);
    CHECK(std::memcmp(raw.data(), "RIFF", 4) == 0, "фикстура — RIFF");
    CHECK(std::memcmp(raw.data() + 8, "WAVE", 4) == 0, "фикстура — WAVE");

    std::vector<int16_t> pcm;
    pcm.reserve((read - 44) / 2);
    for (size_t i = 44; i + 1 < read; i += 2) {
        pcm.push_back(static_cast<int16_t>(raw[i] | (raw[i + 1] << 8)));
    }
    return pcm;
}

/** Кормит детектор чанками как record_task: по 1024 сэмпла. */
int feed_chunks(const std::vector<int16_t> &pcm)
{
    int hits = 0;
    size_t pos = 0;
    while (pos < pcm.size()) {
        size_t n = pcm.size() - pos;
        if (n > static_cast<size_t>(kChunk)) {
            n = static_cast<size_t>(kChunk);
        }
        if (kouki_wake_feed(pcm.data() + pos, static_cast<int>(n))) {
            hits++;
        }
        pos += n;
    }
    return hits;
}

/** База «часов» моков: растёт от теста к тесту, чтобы дедлайны прошлых
 *  тестов (mute_until_us живёт в классе) оставались в прошлом. */
long long g_clock_base_us = 0;

/** Общий сброс перед каждым тестом: чистая NVS, конфигурация, моки, детектор. */
void reset_all(bool wake_enabled = true, uint8_t threshold = 65, uint8_t wake_mode = 255, uint8_t combo_th = 0)
{
    /* Классы — единственные экземпляры на процесс (фабрики kouki::wake() и
     * kouki::wake_verify()), поэтому состояние от прошлого теста снимаем
     * явно: deinit() детектора и reset() проверки. */
    kouki_wake_deinit();
    kouki_wake_verify_reset();

    nvs_mock_reset();
    nvs_mock_seed_u8(kNs, "cfg_ver", KOUKI_CONFIG_VERSION);
    nvs_mock_seed_str(kNs, "srv_url", "http://192.168.1.20:5300");
    nvs_mock_seed_str(kNs, "srv_token", "0123456789abcdef");
    nvs_mock_seed_u8(kNs, "wake_en", wake_enabled ? 1 : 0);
    nvs_mock_seed_u8(kNs, "wake_th", threshold);
    if (wake_mode != 255) {
        nvs_mock_seed_u8(kNs, "wake_mode", wake_mode);
    }
    if (combo_th != 0) {
        nvs_mock_seed_u8(kNs, "wake_combo_th", combo_th);
    }
    /* Уже мигрированная запись (app_config.cpp:122-132): без этого флага
     * значения >= 90 одноразово переводятся в 65, и проверка верхней границы
     * слайдера мерила бы миграцию, а не порог. */
    nvs_mock_seed_u8(kNs, "wake_mig", 1);
    CHECK(kouki_config_init() == ESP_OK, "init() конфигурации -> ESP_OK");

    wake_mock_reset();
    http_mock_reset();

    /* mute_until_us — член класса и переживает deinit(), а часы моков
     * сбрасываются в ноль. База времени растёт от теста к тесту, поэтому
     * дедлайн глушения прошлого теста гарантированно в прошлом; затем глушим
     * на 1 мс и прокручиваем ещё — окно глушения закрыто. */
    g_clock_base_us += 3600LL * 1000 * 1000;
    wake_mock_advance_us(g_clock_base_us);
    kouki_wake_mute(1);
    wake_mock_advance_us(10 * 1000 * 1000);
}

/** Тишина: нули столько сэмплов. */
std::vector<int16_t> make_silence(size_t samples)
{
    return std::vector<int16_t>(samples, 0);
}

/** Тихое монотонное заполнение — ниже энергетического порога 500. */
std::vector<int16_t> make_quiet(size_t samples)
{
    std::vector<int16_t> pcm(samples);
    for (size_t i = 0; i < samples; i++) {
        pcm[i] = static_cast<int16_t>((i % 8) - 4);
    }
    return pcm;
}

/** Прямоугольный сигнал заданной амплитуды: пик окна равен `peak`. */
std::vector<int16_t> make_loud(size_t samples, int16_t peak)
{
    std::vector<int16_t> pcm(samples);
    for (size_t i = 0; i < samples; i++) {
        pcm[i] = (i % 2 == 0) ? peak : static_cast<int16_t>(-peak);
    }
    return pcm;
}

}  // namespace

// ------------------------------------------------- инициализация детектора ---



static void test_init_disabled()
{
    std::printf("[TEST] 1. wake_en=0: init -> ESP_ERR_NOT_SUPPORTED, детектор не готов...\n");
    reset_all(false);

    CHECK(kouki_wake_init() == ESP_ERR_NOT_SUPPORTED, "init при wake_en=0 -> NOT_SUPPORTED");
    CHECK(!kouki_wake_is_ready(), "детектор не готов");
    CHECK(wake_mock_rfft_inits() == 0, "FFT не создавали, если фича выключена");
    CHECK(wake_mock_heap_caps_calls() == 0, "буферы не выделяли, если фича выключена");
    CHECK(kouki_wake_feed(make_silence(64).data(), 64) == false, "feed при выключенной фиче -> false");
    CHECK(std::strcmp(kouki_wake_model(), "эй гин") == 0, "имя модели прежнее");
}

static void test_init_and_reinit()
{
    std::printf("[TEST] 2. init: FFT + буферы, повторный init — без работы...\n");
    reset_all();

    /* Двухуровневый режим добавляет четвёртую аллокацию — арену уровня 1
     * вместе с огрублённым окном (одна аллокация, app_wake.cpp:293). */
    const int kBuffers = kJudge ? 4 : 3;

    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    CHECK(kouki_wake_is_ready(), "детектор готов");
    CHECK(wake_mock_rfft_inits() == 1, "FFT-инстанс создан один раз");
    CHECK(wake_mock_heap_caps_calls() == kBuffers,
          kJudge ? "четыре буфера: спектрограмма, нормализация, арена L2, арена L1 + окно"
                 : "три буфера: спектрограмма, нормализация, арена");
    CHECK(wake_mock_heap_caps_spiram_calls() == kBuffers, "все буферы сначала просят PSRAM, как в образе");
    /* Мьютекс состояния создаётся лениво и живёт столько же, сколько класс:
     * reset_all() уже вызвал deinit() до сброса счётчиков моков, поэтому здесь
     * ноль созданий означает «мьютекс переиспользован, а не пересоздан». */
    CHECK(wake_mock_semaphore_creates() == 0, "мьютекс состояния не пересоздаётся на init");
    CHECK(wake_mock_semaphore_takes() > 0, "init берёт мьютекс состояния");

    CHECK(kouki_wake_init() == ESP_OK, "повторный init -> ESP_OK");
    CHECK(wake_mock_rfft_inits() == 1, "повторный init не создаёт второй FFT");
    CHECK(wake_mock_heap_caps_calls() == kBuffers, "повторный init не выделяет буферы заново");

    kouki_wake_deinit();
    CHECK(!kouki_wake_is_ready(), "после deinit детектор не готов");
    CHECK(kouki_wake_init() == ESP_OK, "init после deinit разрешён");
    CHECK(wake_mock_rfft_inits() == 2, "после deinit FFT создаётся заново");
    CHECK(wake_mock_semaphore_creates() == 0, "deinit/init не пересоздают мьютекс");
}

static void test_init_no_mem()
{
    std::printf("[TEST] 3. init: нехватка FFT/буферов -> ESP_ERR_NO_MEM, повторный init работает...\n");
    reset_all();

    wake_mock_fail_next_rfft_init();
    CHECK(kouki_wake_init() == ESP_ERR_NO_MEM, "нет FFT-инстанса -> NO_MEM");
    CHECK(!kouki_wake_is_ready(), "после ошибки детектор не готов");

    /* Буфер спектрограммы: PSRAM и INTERNAL — два вызова подряд. */
    wake_mock_fail_heap_caps_malloc(2);
    CHECK(kouki_wake_init() == ESP_ERR_NO_MEM, "нет памяти под спектрограмму -> NO_MEM");

    /* Арена активаций — третий по счёту буфер; первые два должны освободиться. */
    wake_mock_fail_heap_caps_malloc(0);
    CHECK(kouki_wake_init() == ESP_OK, "после освобождения буферов init проходит");
}

/*
 * Нехватка памяти ИМЕННО под арену уровня 1 (T112 П2, спека §7/§9).
 *
 * Отказ судьи не должен валить станцию: init() возвращает ESP_OK, детектор
 * готов и продолжает считать спектрограмму, но кандидаты отклоняются
 * (fail-closed) — без судьи пропускать wake нельзя. Проверка идёт настоящим
 * путём: мок heap_caps отказывает четвёртой аллокации (её заказывает только
 * двухуровневая ветка), а не подменяет признак готовности.
 */
static void test_judge_no_mem_fail_closed()
{
    std::printf("[TEST] 19. нет памяти под арену L1: детектор жив, кандидаты отклоняются...\n");
    reset_all();

    /* Первые три аллокации (спектрограмма, нормализация, арена L2) проходят,
     * четвёртая и пятая (PSRAM и INTERNAL для арены L1) — отказ. */
    wake_mock_fail_heap_caps_malloc_after(3, 2);
    CHECK(kouki_wake_init() == ESP_OK, "без арены L1 init всё равно ESP_OK (станция работает по кнопке)");
    CHECK(kouki_wake_is_ready(), "детектор готов: спектрограмма и судья L2 на месте");
    CHECK(!kouki::wake().host_judge_ready(), "судья помечен недоступным");
    if (kJudge) {
        /* Арена L1: сначала PSRAM, потом INTERNAL — две попытки поверх трёх
         * прежних буферов. */
        CHECK(wake_mock_heap_caps_calls() == 5, "две попытки на арену L1 (PSRAM и INTERNAL)");
    } else {
        CHECK(wake_mock_heap_caps_calls() == 3, "одноуровневый режим арену L1 не просит");
    }

    kouki_test_log_clear();
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();

    const std::vector<int16_t> pcm = load_wav(repo_root() + "/sim/fixtures/mic/ey_gin.wav");
    if (kJudge) {
        /* Заказ сбоя уже исчерпан (две попытки в init) — дальше выделений нет
         * вовсе, поэтому feed() просто проверяет признак готовности судьи. */
        CHECK(feed_chunks(pcm) == 0, "кандидат отклонён: без судьи wake не пропускается (fail-closed)");
        CHECK(kouki_test_log_contains("судья недоступен — кандидаты отклоняются (fail-closed)"),
              "причина названа в журнале");
        CHECK(kouki::wake().host_judge_l1_calls() == 0,
              "до инференса L1 дело не дошло: арена не выделена");

        /* Вторая прокрутка того же окна: warning однократный, журнал не забит. */
        kouki_test_log_clear();
        kouki_wake_reset();
        CHECK(feed_chunks(pcm) == 0, "и на второй прокрутке хита нет");
        CHECK(kouki_test_log_count() == 0, "предупреждение про fail-closed печатается один раз");
    } else {
        /* В одноуровневом режиме нет ни арены L1, ни fail-closed: детектор
         * работает ровно как на master и на фикстуре срабатывает. */
        CHECK(feed_chunks(pcm) == 1, "одноуровневый режим ловит «эй гин» как прежде");
        CHECK(kouki_test_log_contains("распознано «эй гин»!"), "лог одноуровневого хита дословно прежний");
    }
}

static void test_mute_after_init()
{
    std::printf("[TEST] 4. init глушит детектор на 10 с (старт микрофона и сети)...\n");
    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    kouki_wake_reset();

    const std::vector<int16_t> pcm = make_quiet(4096);
    CHECK(!kouki_wake_feed(pcm.data(), static_cast<int>(pcm.size())), "в окне mute хита нет");
    CHECK(wake_mock_rfft_runs() == 0, "в окне mute FFT не считает");

    wake_mock_advance_us(10100 * 1000);
    kouki_wake_feed(pcm.data(), static_cast<int>(pcm.size()));
    CHECK(wake_mock_rfft_runs() > 0, "после окна mute звук снова обрабатывается");
}

static void test_mute_and_reset_facade()
{
    std::printf("[TEST] 5. mute(): окно глушения, reset() не ломает готовность...\n");
    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    /* mute_until_us — абсолютное время: окно глушения от init() (10 с)
     * прокручиваем, а не обнуляем часы. */
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();

    kouki_wake_mute(1000);
    const std::vector<int16_t> pcm = make_quiet(2048);
    CHECK(!kouki_wake_feed(pcm.data(), static_cast<int>(pcm.size())), "в окне mute звук не обрабатывают");
    const int runs_before = wake_mock_rfft_runs();

    wake_mock_advance_us(1100 * 1000);
    kouki_wake_feed(pcm.data(), static_cast<int>(pcm.size()));
    CHECK(wake_mock_rfft_runs() > runs_before, "после окна mute FFT снова считает");

    kouki_wake_reset();
    CHECK(kouki_wake_is_ready(), "reset() не снимает готовность");
    CHECK(kouki_wake_feed(nullptr, 10) == false, "пустой PCM -> false");
    CHECK(kouki_wake_feed(pcm.data(), 0) == false, "нулевая длина -> false");
}

static void test_preroll_ring()
{
    std::printf("[TEST] 6. кольцо предзаписи: порядок, переполнение, очистка...\n");
    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    /* mute_until_us — абсолютное время: окно глушения от init() (10 с)
     * прокручиваем, а не обнуляем часы. */
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();

    /* Кольцо предзаписи переживает и reset(), и deinit() — как в образе
     * (wake_reset_locked() его не трогает). Поэтому чистим явно. */
    kouki_wake_preroll_clear();
    std::vector<int16_t> dst(28000, -1);
    CHECK(kouki_wake_get_preroll(dst.data(), static_cast<int>(dst.size())) == 0, "пустое кольцо -> 0");

    std::vector<int16_t> first(1000);
    for (size_t i = 0; i < first.size(); i++) {
        first[i] = static_cast<int16_t>(i);
    }
    kouki_wake_feed(first.data(), static_cast<int>(first.size()));
    CHECK(kouki_wake_get_preroll(dst.data(), 5000) == 1000, "в кольце 1000 сэмплов");
    CHECK(dst[0] == 0 && dst[999] == 999, "порядок хронологический");

    /* Второй кусок: кольцо продолжается, читаем только хвост. */
    std::vector<int16_t> second(500);
    for (size_t i = 0; i < second.size(); i++) {
        second[i] = static_cast<int16_t>(10000 + i);
    }
    kouki_wake_feed(second.data(), static_cast<int>(second.size()));
    CHECK(kouki_wake_get_preroll(dst.data(), 300) == 300, "просят 300 — отдают 300");
    CHECK(dst[0] == 10000 + 200 && dst[299] == 10000 + 499, "вернули последние 300 сэмплов по порядку");

    /* Переполнение: 28000 сэмплов при кольце 24000 — остаются последние 24000. */
    std::vector<int16_t> big(28000);
    for (size_t i = 0; i < big.size(); i++) {
        big[i] = static_cast<int16_t>(i % 30000);
    }
    kouki_wake_feed(big.data(), static_cast<int>(big.size()));
    CHECK(kouki_wake_get_preroll(dst.data(), static_cast<int>(dst.size())) == 24000,
          "кольцо не больше 24000 сэмплов");
    CHECK(dst[0] == static_cast<int16_t>(27999 - 23999) && dst[23999] == static_cast<int16_t>(27999),
          "в кольце последние 24000 сэмплов");

    kouki_wake_preroll_clear();
    CHECK(kouki_wake_get_preroll(dst.data(), static_cast<int>(dst.size())) == 0, "после clear кольцо пусто");
}

static void test_energy_filter()
{
    std::printf("[TEST] 7. энергетический фильтр: тишина не даёт хита...\n");
    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    /* mute_until_us — абсолютное время: окно глушения от init() (10 с)
     * прокручиваем, а не обнуляем часы. */
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();

    const std::vector<int16_t> silence = make_silence(32000);
    CHECK(feed_chunks(silence) == 0, "на нулях хита нет");
    CHECK(wake_mock_rfft_runs() > 0, "FFT при этом считается (фильтр — по пикам, не по FFT)");

    const std::vector<int16_t> quiet = make_quiet(32000);
    CHECK(feed_chunks(quiet) == 0, "на амплитуде ниже 500 хита нет");
}

// ------------------------------------- распознавание на реальных фикстурах ---

static void test_fixture_wake_word()
{
    std::printf("[TEST] 8. фикстура ey_gin.wav: детектор срабатывает...\n");
    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    /* mute_until_us — абсолютное время: окно глушения от init() (10 с)
     * прокручиваем, а не обнуляем часы. */
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();

    const std::vector<int16_t> pcm = load_wav(repo_root() + "/sim/fixtures/mic/ey_gin.wav");
    CHECK(pcm.size() > 16000, "фикстура длиннее секунды");
    const int hits = feed_chunks(pcm);
    CHECK(hits == 1, "на реальной записи «эй гин» ровно один хит");
    CHECK(wake_mock_rfft_runs() > 100, "FFT считался по-настоящему (инференс шёл)");

    /* Хит сбрасывает буферы: кольцо предзаписи пусто, детектор готов дальше. */
    CHECK(kouki_wake_is_ready(), "после хита детектор остаётся готовым");
}

static void test_fixture_threshold()
{
    std::printf("[TEST] 9. порог берётся из Config (NVS), на ходу меняется...\n");
    reset_all(true, 65);
    CHECK(kouki_wake_init() == ESP_OK, "init с порогом 65 -> ESP_OK");
    /* mute_until_us — абсолютное время: окно глушения от init() (10 с)
     * прокручиваем, а не обнуляем часы. */
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();
    CHECK(kouki_config_get_wake_threshold() == 65, "порог из NVS прочитан");

    if (kJudge) {
        /*
         * Двухуровневый режим (T131): 3 дискретных профиля в NVS (wake_prof:
         * 1 = Recall [L1*L2>=0.65], 2 = Стандарт [0.80], 3 = Строгий [0.90]).
         * При l1=0.90, l2=0.75 произведение = 0.675:
         *   - профиль 2 (Стандарт, порог 0.80) отклоняет;
         *   - профиль 1 (Recall, порог 0.65, floor 0.55) подтверждает;
         *   - профиль 3 (Строгий, порог 0.90) отклоняет.
         */
        CHECK(kouki_config_set_wake_profile(2) == ESP_OK, "профиль 2 (Стандарт) принят");
        kouki::wake().host_set_judge_mock(true, 0.60f, 0.48f);
        const int std_hits = feed_chunks(make_loud(samples_for_steps(6), 3000));
        CHECK(std_hits == 0, "профиль 2 (Стандарт) отклоняет кандидата с l1=0.60, l2=0.48");

        CHECK(kouki_config_set_wake_profile(1) == ESP_OK, "профиль 1 (Recall) принят");
        wake_mock_advance_us(10500 * 1000);
        kouki_wake_reset();
        CHECK(feed_chunks(make_loud(samples_for_steps(6), 3000)) == 1,
              "профиль 1 (Recall) подтверждает того же кандидата");

        CHECK(kouki_config_set_wake_profile(3) == ESP_OK, "профиль 3 (Строгий) принят");
        wake_mock_advance_us(10500 * 1000);
        kouki_wake_reset();
        CHECK(feed_chunks(make_loud(samples_for_steps(6), 3000)) == 0,
              "профиль 3 (Строгий) отклоняет того же кандидата");

        CHECK(kouki_config_set_wake_profile(2) == ESP_OK, "возврат профиля 2");
        kouki::wake().host_set_judge_mock(false, 0.0f, 0.0f);
    } else {
        std::vector<int16_t> bystander = load_wav(repo_root() + "/sim/fixtures/mic/bystander_speech.wav");
        CHECK(feed_chunks(bystander) == 0, "на посторонней речи при пороге 65 хита нет");

        /* Порог меняется на ходу — следующий проход должен поймать ложный хит. */
        CHECK(kouki_config_set_wake_threshold(10) == ESP_OK, "порог 10 принят");
        /* mute_until_us — абсолютное время: окно глушения от init() (10 с)
         * прокручиваем, а не обнуляем часы. */
        wake_mock_advance_us(10500 * 1000);
        kouki_wake_reset();
        CHECK(feed_chunks(bystander) > 0, "при пороге 10 та же речь даёт ложный хит");
    }

    CHECK(kouki_config_set_wake_threshold(5) == ESP_ERR_INVALID_ARG, "порог вне 10..95 отбивается");
}

static void test_ready_follows_config()
{
    std::printf("[TEST] 10. is_ready учитывает выключенный в конфигурации wake_en...\n");
    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    CHECK(kouki_wake_is_ready(), "готов");

    CHECK(kouki_config_set_wake_enabled(false) == ESP_OK, "выключили фичу на ходу");
    CHECK(!kouki_wake_is_ready(), "готовность снята без deinit");
    const std::vector<int16_t> pcm = make_quiet(2048);
    wake_mock_advance_us(10500 * 1000);
    CHECK(!kouki_wake_feed(pcm.data(), static_cast<int>(pcm.size())), "feed при wake_en=0 -> false");

    CHECK(kouki_config_set_wake_enabled(true) == ESP_OK, "включили обратно");
    CHECK(kouki_wake_is_ready(), "готовность вернулась");
}

/*
 * Пункт 22 ревью П9 (мутант m04): «два хита подряд», а не «один».
 *
 * Зонд по реальным фикстурам показал окно, где поведение различается: запись
 * «эй гин», обрезанная до 500 мс и добитая тишиной, на пороге 10..20 даёт у
 * кода ноль хитов (модель срабатывает ОДИН раз, а нужно два подряд), а у
 * мутанта `>= 1` — ровно один хит. На более длинных обрезках оба варианта
 * совпадают, поэтому кейс привязан именно к 500 мс.
 */
static void test_two_hits_required()
{
    std::printf("[TEST] 16. хит только после двух инференсов подряд (m04)...\n");

    if (kJudge) {
        /* Двухуровневый режим: «два подряд» относится к хитам L1, а судья
         * спрашивается один раз на кандидата. Проверяем ровно это: один шаг
         * L1 выше порога — хита нет и судья не зван; два подряд — хит.
         * Настоящие фикстуры здесь не годятся: их «одиночное» срабатывание
         * зависит от модели, а не от правила. */
        reset_all();
        CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
        wake_mock_advance_us(10500 * 1000);
        kouki_wake_reset();
        kouki::wake().host_set_judge_mock(true, 0.90f, 0.95f);

        CHECK(feed_chunks(make_loud(samples_for_steps(1), 3000)) == 0,
              "один хит L1 хитом не считается");
        CHECK(kouki::wake().host_judge_l2_calls() == 0, "и судья не зван: кандидата ещё нет");

        wake_mock_advance_us(200 * 1000);
        kouki_wake_reset();
        CHECK(feed_chunks(make_loud(samples_for_steps(2), 3000)) == 1,
              "два хита L1 подряд + судья = хит");
        CHECK(kouki::wake().host_judge_l2_calls() == 1, "судья спрошен один раз на кандидата");
        kouki::wake().host_set_judge_mock(false, 0.0f, 0.0f);
        return;
    }

    const std::vector<int16_t> full = load_wav(repo_root() + "/sim/fixtures/mic/ey_gin.wav");

    for (uint8_t th : {(uint8_t)10, (uint8_t)20}) {
        reset_all(true, th);
        CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
        wake_mock_advance_us(10500 * 1000);
        kouki_wake_reset();

        const size_t n = 16u * 500u;  // 500 мс: ровно одно срабатывание модели
        std::vector<int16_t> part(full.begin(), full.begin() + (long)n);
        const std::vector<int16_t> silence(32000, 0);
        part.insert(part.end(), silence.begin(), silence.end());

        CHECK(feed_chunks(part) == 0,
              "одно срабатывание модели хитом не считается (нужно два подряд)");
    }

    /* Полная запись — хит есть: требование «два подряд» не блокирует детектор. */
    reset_all(true, 10);
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();
    CHECK(feed_chunks(full) == 1, "на полной записи ровно один хит");
}

/*
 * Пункт 23 ревью П9 (мутант m08): окно mute считается в миллисекундах,
 * а esp_timer_get_time() отдаёт микросекунды.
 *
 * Мутант записывает в m_mute_until_us «текущее время + duration_ms» без
 * множителя 1000, то есть глушит на 1 мс вместо 1 с. Проверка через 5 мс после
 * mute(): у оригинала FFT ещё не считается, у мутанта — уже считается.
 */
static void test_mute_window_units()
{
    std::printf("[TEST] 17. окно mute в мс, а не в мкс (m08)...\n");
    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();

    kouki_wake_mute(1000);
    const int runs_before = wake_mock_rfft_runs();
    wake_mock_advance_us(5000);  /* 5 мс: mutate-версия уже «отпустила» */
    const std::vector<int16_t> pcm = make_quiet(2048);
    kouki_wake_feed(pcm.data(), static_cast<int>(pcm.size()));
    CHECK(wake_mock_rfft_runs() == runs_before,
          "через 5 мс из 1000 мс окно mute ещё не закрыто");

    /* И закрывается по-настоящему: через 1 с FFT снова считает. */
    wake_mock_advance_us(1000 * 1000);
    kouki_wake_feed(pcm.data(), static_cast<int>(pcm.size()));
    CHECK(wake_mock_rfft_runs() > runs_before, "после 1 с окно mute закрыто");
}

/*
 * Пункт 24 ревью П9 (мутанты m10/m34): энергетический порог 500 по пику окна
 * и оба размера WAV-заголовка (RIFF и data).
 *
 * Порог проверяется на реальной записи «эй гин», масштабированной по пику:
 * с пиком 400 (ниже 500) детектор молчит даже на пороге вероятности 10, с
 * пиком 520 — срабатывает. Мутант m10 со снятым фильтром даёт по два хита в
 * обоих случаях, поэтому сравнение различает ветки.
 */
static void test_energy_threshold_and_wav_sizes()
{
    std::printf("[TEST] 18. порог энергии 500 по пику и оба размера WAV...\n");
    const std::vector<int16_t> full = load_wav(repo_root() + "/sim/fixtures/mic/ey_gin.wav");

    int source_peak = 0;
    for (int16_t v : full) {
        const int a = v < 0 ? -v : v;
        if (a > source_peak) {
            source_peak = a;
        }
    }
    CHECK(source_peak > 0, "в фикстуре есть ненулевые сэмплы");

    auto scaled_to = [&](int peak) {
        std::vector<int16_t> out = full;
        for (int16_t &v : out) {
            v = static_cast<int16_t>((long)v * peak / source_peak);
        }
        return out;
    };

    // Пик 400 < 500: фильтр отсекает окно ДО инференса, хита нет даже при
    // самом низком пороге (мутант m10 здесь даёт два хита).
    reset_all(true, 10);
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();
    CHECK(feed_chunks(scaled_to(400)) == 0,
          "пик окна 400 (ниже 500) отсекается энергетическим фильтром");
    if (kJudge) {
        CHECK(kouki::wake().host_judge_l1_calls() == 0,
              "до L1 дело не дошло: окно отсечено по энергии");
    }

    // Пик 520 > 500: фильтр пропускает, детектор срабатывает.
    reset_all(true, 10);
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();
    if (kJudge) {
        /* Порог L1 из Kconfig (45 %) при слайдере 10 даёт порог L2 50 %;
         * настоящая L2 на этой записи даёт 0.9986 — хит будет и без подмены,
         * но подменяем L1, чтобы кейс не зависел от весов модели. */
        kouki::wake().host_set_judge_mock(true, 0.90f, 0.9986f);
    }
    CHECK(feed_chunks(scaled_to(520)) > 0, "пик окна 520 проходит фильтр и ловится");
    if (kJudge) {
        kouki::wake().host_set_judge_mock(false, 0.0f, 0.0f);
    }

    // WAV-заголовок: RIFF-размер = 36 + data, data-размер = 2 * N.
    reset_all();
    const std::vector<int16_t> pcm(1234, 1000);
    http_mock_set_response(200, "{\"transcript\": \"эй гин\"}");
    CHECK(kouki_wake_verify_start(pcm.data(), static_cast<int>(pcm.size())) == ESP_OK, "запуск -> ESP_OK");
    CHECK(wake_mock_run_task(), "задача прогнана");
    const char *body = http_mock_written_body();
    CHECK(body != nullptr, "тело записано");
    const unsigned char *b = reinterpret_cast<const unsigned char *>(body);
    const uint32_t data_bytes = 2u * 1234u;
    const uint32_t data_field = (uint32_t)b[40] | ((uint32_t)b[41] << 8);
    CHECK(data_field == data_bytes, "data-размер = 2 * N");
    const uint32_t riff_field = (uint32_t)b[4] | ((uint32_t)b[5] << 8);
    CHECK(riff_field == 36u + data_bytes, "RIFF-размер = 36 + data (мутант m34 его портит)");
}

// ---------------------------------------- двухуровневый режим (T112 П2) ------

/*
 * Почему двухуровневые кейсы идут через host_set_judge_mock, а не через
 * настоящие фикстуры.
 *
 * Зонд по sim/fixtures/mic (ey_gin, bystander_speech, bystander_tv,\n * followup_speech) показал: на дефолтных порогах (L1 45 %,
 * L2 90 %) обученная L2 НИ РАЗУ не отклоняет кандидата — там, где L1
 * срабатывает дважды, L2 даёт 0.9986…0.9998. Отказ воспроизводится только
 * при L1 = 1 %, то есть ценой пересборки sdkconfig стенда; обрезки слова,
 * подмешивание ТВ и снижение громкости тоже не помогают (L2 остаётся
 * 0.9986+). Поэтому вероятности подменяются хуком ПОСЛЕ настоящего
 * инференса: путь reduce_to_l1() → wake_l1_infer() → wake_l2_infer()
 * исполняется по-настоящему, пороги и арифметика ветки — тоже, а стенд
 * видит именно решение порога. Побочный эффект: счётчики вызовов L1/L2
 * честные, поэтому «L1 ниже порога → судья не зван» проверяется как факт,
 * а не как намерение.
 */

static void test_judge_rejects_candidate()
{
    std::printf("[TEST] 20. отказ судьи: тихо, без тона, FSM не тронут, preroll цел...\n");
    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();
    kouki_wake_preroll_clear();

    if (!kJudge) {
        /* Одноуровневый режим: хуков судьи нет вовсе — так и должно быть
         * (ветка #else). Проверяем, что проба не «протекла» в API. */
        CHECK(!kouki::wake().host_judge_ready(), "в одноуровневом режиме судьи нет");
        return;
    }

    /* L1 уверенно выше порога, L2 — ниже: два хита L1 дают кандидата, судья
     * его отклоняет. */
    kouki::wake().host_set_judge_mock(true, 0.80f, 0.10f);

    /* Наполняем кольцо предзаписи осмысленным сигналом: после отказа оно
     * обязано остаться нетронутым (станция продолжает слушать). */
    const std::vector<int16_t> warmup = make_loud(24000, 3000);
    kouki_wake_feed(warmup.data(), static_cast<int>(warmup.size()));
    std::vector<int16_t> before(28000, 0);
    const int preroll_before = kouki_wake_get_preroll(before.data(), static_cast<int>(before.size()));
    CHECK(preroll_before == 24000, "кольцо заполнено перед проверкой");

    /* Счёт окна начинаем с чистого состояния: прогрев выше прокрутил 100
     * кадров и уже дал кандидатов, а нам нужен ровно один. reset() кадры и
     * счётчик «два подряд» обнуляет, кольцо предзаписи — нет (это и
     * проверяется ниже). */
    kouki_wake_reset();
    kouki_test_log_clear();
    const int l2_before = kouki::wake().host_judge_l2_calls();
    const std::vector<int16_t> pcm = make_loud(samples_for_steps(2), 3000);
    const int hits = feed_chunks(pcm);

    CHECK(hits == 0, "отказ судьи не даёт хита: feed() вернул false");
    CHECK(kouki::wake().host_judge_l2_calls() - l2_before == 1, "на два хита L1 — ровно один вызов судьи");
    CHECK(kouki_test_log_contains("судья отклонил кандидата"), "отказ записан в журнал");
    CHECK(!kouki_test_log_contains("wake подтверждён"), "подтверждения не было");

    /* Тихий отказ: кольцо предзаписи цело — иначе начало следующей фразы
     * пропало бы, а станция должна продолжать слушать. */
    std::vector<int16_t> after(28000, 0);
    const int preroll_after = kouki_wake_get_preroll(after.data(), static_cast<int>(after.size()));
    CHECK(preroll_after == 24000, "кольцо предзаписи не очищено отказом");

    /* FSM не тронут: единственный вход в запись — feed()==true
     * (fsm/states/idle_state.cpp:59-61), а он вернул false. Тон играется при
     * входе в Recording, значит и его не было. Проверяем и то, что сам
     * детектор тон не зовёт вовсе: у него нет такой зависимости. */
    CHECK(kouki_wake_is_ready(), "детектор остаётся готовым после отказа");
    std::FILE *f = std::fopen((repo_root() + "/firmware/main/app_wake.cpp").c_str(), "rb");
    CHECK(f != nullptr, "app_wake.cpp читается для инварианта «тон не у детектора»");
    std::string src;
    for (int ch = std::fgetc(f); ch != EOF; ch = std::fgetc(f)) {
        src.push_back(static_cast<char>(ch));
    }
    std::fclose(f);
    CHECK(src.find("kouki_tone") == std::string::npos, "детектор не зовёт тон");

    /* И дальше детектор жив: настоящая запись проходит и подтверждается. */
    kouki::wake().host_set_judge_mock(false, 0.0f, 0.0f);
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();
    const std::vector<int16_t> wav = load_wav(repo_root() + "/sim/fixtures/mic/ey_gin.wav");
    CHECK(feed_chunks(wav) == 1, "после отказа настоящая запись ловится как прежде");
}

static void test_judge_l1_below_threshold()
{
    std::printf("[TEST] 21. L1 ниже порога: судья не зовётся вовсе...\n");
    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();

    if (!kJudge) {
        CHECK(!kouki::wake().host_judge_ready(), "одноуровневый режим: судьи нет");
        return;
    }

    /* L1 заведомо ниже порога, L2 — заведомо выше: если бы судья звался, хит
     * был бы. Ноль хитов здесь доказывает, что до L2 дело не дошло. */
    kouki::wake().host_set_judge_mock(true, 0.30f, 0.99f);
    kouki_test_log_clear();
    const std::vector<int16_t> pcm = make_loud(samples_for_steps(4), 3000);
    CHECK(feed_chunks(pcm) == 0, "хита нет: L1 не дотянул до порога");
    CHECK(kouki::wake().host_judge_l1_calls() >= 4, "L1 считался на каждом инференсном шаге");
    CHECK(kouki::wake().host_judge_l2_calls() == 0, "судья не вызван ни разу");
    CHECK(!kouki_test_log_contains("судья отклонил"), "и отклонять нечего было");
}

static void test_judge_confirms_candidate()
{
    std::printf("[TEST] 22. подтверждение судьи: хит, лог с двумя числами...\n");
    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();

    if (!kJudge) {
        return;
    }

    kouki::wake().host_set_judge_mock(true, 0.90f, 0.95f);
    kouki_test_log_clear();
    const std::vector<int16_t> pcm = make_loud(samples_for_steps(6), 3000);
    CHECK(feed_chunks(pcm) == 1, "два хита L1 + судья выше порога = один хит");
    CHECK(kouki::wake().host_judge_l2_calls() == 1, "судья спрошен ровно один раз");
    CHECK(kouki_test_log_contains("wake подтверждён (mode=mult, l1=0.90, l2=0.95"),
          "в журнале оба числа — по ним разбирают ложные срабатывания");
}

/*
 * Калиброванные 3 профиля чувствительности в двухуровневом режиме (T131):
 * профиль 1 (Recall), профиль 2 (Стандарт), профиль 3 (Строгий).
 */
static void test_judge_threshold_from_nvs()
{
    std::printf("[TEST] 23. профили wake_prof из NVS (Recall / Стандарт / Строгий)...\n");

    struct Case {
        uint8_t profile;
        const char *expected;
        const char *why;
    };
    const Case cases[] = {
        {1, "пороги l1 0.30, l2 0.60, combo 0.25", "профиль 1 (Recall)"},
        {2, "пороги l1 0.40, l2 0.65, combo 0.30", "профиль 2 (Стандарт)"},
        {3, "пороги l1 0.30, l2 0.50, combo 0.55", "профиль 3 (Строгий)"},
    };

    for (const Case &c : cases) {
        reset_all(true, 65);
        CHECK(kouki_config_set_wake_profile(c.profile) == ESP_OK, "профиль принят");
        kouki_test_log_clear();
        CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
        if (kJudge) {
            CHECK(kouki_test_log_contains(c.expected), c.why);
            CHECK(kouki_test_log_contains("-> multiplicative"), "режим multiplicative активен");
        } else {
            CHECK(kouki_test_log_contains("microWakeWord INT8"), "одноуровневый лог дословно прежний");
        }
    }
    reset_all();
}

/*
 * reduce_to_l1(): окно 148x40 огрубляется в 74x20 попарным средним — ровно та
 * же операция, что у тренера (tools/train_wake_pair.py). Ошибка в ней (сдвиг
 * на единицу, среднее вместо суммы, мел-бины по строкам вместо кадров) даёт
 * L1 не те признаки, и детектор деградирует молча, поэтому сверяем арифметику
 * по всем ячейкам, а не выборочно.
 */
static void test_judge_reduce_to_l1()
{
    std::printf("[TEST] 24. огрубление окна 148x40 -> 74x20 попарным средним...\n");
    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();

    if (!kJudge) {
        CHECK(!kouki::wake().host_judge_ready(), "одноуровневый режим: окна L1 нет");
        return;
    }

    const std::vector<int16_t> pcm = make_loud(samples_for_steps(1), 3000);
    feed_chunks(pcm);

    const float *norm = kouki::wake().host_norm_spec();
    const float *l1 = kouki::wake().host_l1_spec();
    CHECK(norm != nullptr, "нормированная спектрограмма есть");
    CHECK(l1 != nullptr, "огрублённое окно L1 есть");

    int mismatches = 0;
    float worst = 0.0f;
    for (int f = 0; f < 74; f++) {
        for (int m = 0; m < 20; m++) {
            const float a = norm[(2 * f) * 40 + 2 * m];
            const float b = norm[(2 * f) * 40 + 2 * m + 1];
            const float c = norm[(2 * f + 1) * 40 + 2 * m];
            const float d = norm[(2 * f + 1) * 40 + 2 * m + 1];
            const float want = 0.25f * (a + b + c + d);
            const float got = l1[f * 20 + m];
            const float diff = want > got ? want - got : got - want;
            if (diff > 1e-6f) {
                mismatches++;
                if (diff > worst) {
                    worst = diff;
                }
            }
        }
    }
    CHECK(mismatches == 0, "все 1480 ячеек окна L1 = среднее своего блока 2x2");
    CHECK(worst <= 1e-6f, "расхождение не больше 1e-6");
}

static void test_decision_truth_table()
{
    std::printf("[TEST] 25. truth-table всех 5 режимов решения (T129 П4)...\n");

    kouki::WakeDecisionConfig base_cfg{};
    base_cfg.th_l1_invoke = 0.35f;
    base_cfg.th_l1_nom = 0.45f;
    base_cfg.th_l2_floor = 0.65f;
    base_cfg.th_l2_nom = 0.80f;

    // 1. HARD_CASCADE (th_l1_nom 0.45, th_l2_nom 0.80)
    {
        base_cfg.mode = WAKE_DECISION_HARD_CASCADE;
        float s = 0.0f;
        CHECK(kouki::EvaluateDecision(1.0f, 1.0f, base_cfg, &s) == true, "cascade (1,1) -> true");
        CHECK(kouki::EvaluateDecision(1.0f, 0.90f, base_cfg, &s) == true, "cascade (1,0.9) -> true");
        CHECK(kouki::EvaluateDecision(0.99f, 0.79f, base_cfg, &s) == false, "cascade (0.99,0.79) -> false (l2 ниже nom)");
        CHECK(kouki::EvaluateDecision(0.62f, 0.91f, base_cfg, &s) == true, "cascade (0.62,0.91) -> true");
        CHECK(kouki::EvaluateDecision(0.44f, 0.99f, base_cfg, &s) == false, "cascade (0.44,0.99) -> false (l1 ниже nom)");
        CHECK(kouki::EvaluateDecision(0.35f, 0.40f, base_cfg, &s) == false, "cascade (0.35,0.40) -> false");
        CHECK(kouki::EvaluateDecision(0.0f, 1.0f, base_cfg, &s) == false, "cascade (0,1) -> false");
    }

    // 2. ADDITIVE (floor 0.65, combo 1.35)
    {
        base_cfg.mode = WAKE_DECISION_ADDITIVE;
        base_cfg.combo_threshold = 1.35f;
        float s = 0.0f;
        CHECK(kouki::EvaluateDecision(1.0f, 1.0f, base_cfg, &s) == true, "add (1,1) -> true");
        CHECK(kouki::EvaluateDecision(1.0f, 0.90f, base_cfg, &s) == true, "add (1,0.9) -> true");
        CHECK(kouki::EvaluateDecision(0.99f, 0.79f, base_cfg, &s) == true, "add (0.99,0.79) -> true");
        CHECK(kouki::EvaluateDecision(0.62f, 0.91f, base_cfg, &s) == true, "add (0.62,0.91) -> true");
        CHECK(kouki::EvaluateDecision(0.44f, 0.99f, base_cfg, &s) == true, "add (0.44,0.99) -> true");
        CHECK(kouki::EvaluateDecision(0.35f, 0.40f, base_cfg, &s) == false, "add (0.35,0.40) -> false (floor)");
        CHECK(kouki::EvaluateDecision(0.0f, 1.0f, base_cfg, &s) == false, "add (0,1) -> false (sum 1.0 < 1.35)");
        CHECK(kouki::EvaluateDecision(1.0f, 0.64f, base_cfg, &s) == false, "add floor rejects 0.64");
    }

    // 3. MULTIPLICATIVE (floor 0.65, combo 0.55)
    {
        base_cfg.mode = WAKE_DECISION_MULTIPLICATIVE;
        base_cfg.combo_threshold = 0.55f;
        float s = 0.0f;
        CHECK(kouki::EvaluateDecision(1.0f, 1.0f, base_cfg, &s) == true, "mult (1,1) -> true");
        CHECK(kouki::EvaluateDecision(1.0f, 0.90f, base_cfg, &s) == true, "mult (1,0.9) -> true");
        CHECK(kouki::EvaluateDecision(0.99f, 0.79f, base_cfg, &s) == true, "mult (0.99,0.79) -> true");
        CHECK(kouki::EvaluateDecision(0.62f, 0.91f, base_cfg, &s) == true, "mult (0.62,0.91) -> true");
        CHECK(kouki::EvaluateDecision(0.44f, 0.99f, base_cfg, &s) == false, "mult (0.44,0.99) -> false (0.4356 < 0.55)");
        CHECK(kouki::EvaluateDecision(0.35f, 0.40f, base_cfg, &s) == false, "mult (0.35,0.40) -> false (floor)");
        CHECK(kouki::EvaluateDecision(0.0f, 1.0f, base_cfg, &s) == false, "mult (0,1) -> false");
        CHECK(kouki::EvaluateDecision(1.0f, 0.64f, base_cfg, &s) == false, "mult floor rejects 0.64");
    }

    // 4. MARGIN_RATIO (floor 0.65, nom 0.45/0.80, combo 1.15)
    {
        base_cfg.mode = WAKE_DECISION_MARGIN_RATIO;
        base_cfg.combo_threshold = 1.15f;
        float s = 0.0f;
        CHECK(kouki::EvaluateDecision(1.0f, 1.0f, base_cfg, &s) == true, "margin (1,1) -> true");
        CHECK(kouki::EvaluateDecision(1.0f, 0.90f, base_cfg, &s) == true, "margin (1,0.9) -> true");
        CHECK(kouki::EvaluateDecision(0.99f, 0.79f, base_cfg, &s) == true, "margin (0.99,0.79) -> true");
        CHECK(kouki::EvaluateDecision(0.62f, 0.91f, base_cfg, &s) == true, "margin (0.62,0.91) -> true");
        CHECK(kouki::EvaluateDecision(0.44f, 0.99f, base_cfg, &s) == true, "margin (0.44,0.99) -> true");
        CHECK(kouki::EvaluateDecision(0.35f, 0.40f, base_cfg, &s) == false, "margin (0.35,0.40) -> false (floor)");
        CHECK(kouki::EvaluateDecision(0.0f, 1.0f, base_cfg, &s) == false, "margin (0,1) -> false");
        CHECK(kouki::EvaluateDecision(1.0f, 0.64f, base_cfg, &s) == false, "margin floor rejects 0.64");
    }

    // 5. DYNAMIC_THRESHOLD (floor 0.65, k 2.0, base 0.80, min 0.70, max 0.92)
    {
        base_cfg.mode = WAKE_DECISION_DYNAMIC;
        base_cfg.dynamic_k = 2.0f;
        base_cfg.dynamic_min = 0.70f;
        base_cfg.dynamic_max = 0.92f;
        float s = 0.0f;
        CHECK(kouki::EvaluateDecision(1.0f, 1.0f, base_cfg, &s) == true, "dynamic (1,1) -> true");
        CHECK(s >= 0.699f && s <= 0.701f, "dynamic (1,1) clamp to min 0.70");

        CHECK(kouki::EvaluateDecision(1.0f, 0.90f, base_cfg, &s) == true, "dynamic (1,0.9) -> true");
        CHECK(kouki::EvaluateDecision(0.99f, 0.79f, base_cfg, &s) == true, "dynamic (0.99,0.79) -> true (0.79 >= 0.70)");
        CHECK(kouki::EvaluateDecision(0.62f, 0.91f, base_cfg, &s) == true, "dynamic (0.62,0.91) -> true");
        CHECK(kouki::EvaluateDecision(0.44f, 0.99f, base_cfg, &s) == true, "dynamic (0.44,0.99) -> true");
        CHECK(kouki::EvaluateDecision(0.35f, 0.40f, base_cfg, &s) == false, "dynamic (0.35,0.40) -> false (floor)");
        CHECK(kouki::EvaluateDecision(0.0f, 1.0f, base_cfg, &s) == false, "dynamic (0,1) -> false (p1 < invoke)");

        kouki::EvaluateDecision(0.20f, 0.93f, base_cfg, &s);
        CHECK(s >= 0.919f && s <= 0.921f, "dynamic clamp to max 0.92");
    }

    // 6. LOGIT_BONUS (floor 0.65, tau1 0.0, tau2 1.386, alpha 0.40)
    {
        base_cfg.mode = WAKE_DECISION_LOGIT_BONUS;
        base_cfg.th_l2_floor = 0.65f;
        base_cfg.tau1 = 0.0f;       // logit(0.5) = 0
        base_cfg.tau2 = 1.386f;     // logit(0.8) ~ 1.3863
        base_cfg.alpha = 0.40f;
        float s = 0.0f;

        // p2 < floor (0.60 < 0.65) -> отказ независимо от p1
        CHECK(kouki::EvaluateDecision(0.99f, 0.60f, base_cfg, &s) == false, "logit_bonus floor 0.65 отсекает p2=0.60");

        // p1 ниже tau1: p1=0.40 -> z1 = log(0.4/0.6) = -0.405 < 0.0 -> бонус 0 -> s_logit = z2
        // p2=0.75 -> z2 = log(0.75/0.25) = 1.0986 < 1.386 -> false
        CHECK(kouki::EvaluateDecision(0.40f, 0.75f, base_cfg, &s) == false, "logit_bonus без бонуса при p1 < tau1");

        // С бонусом: p1=0.85 -> z1=1.7346, excess=1.7346
        // p2=0.75 -> z2=1.0986, s_logit = 1.0986 + 0.4 * 1.7346 = 1.792 >= 1.386 -> true!
        CHECK(kouki::EvaluateDecision(0.85f, 0.75f, base_cfg, &s) == true, "logit_bonus срабатывает с бонусом");
    }
}

static void test_decision_modes_feed()
{
    std::printf("[TEST] 26. сквозной feed по модам: логирование и срабатывание (T129 П4)...\n");
    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();

    if (!kJudge) {
        return;
    }

    // 1. MULTIPLICATIVE: L1=0.62, L2=0.91 -> score=0.564 >= 0.55 -> хит
    {
        kouki::WakeDecisionConfig cfg = kouki::wake().decision_config();
        cfg.mode = WAKE_DECISION_MULTIPLICATIVE;
        cfg.combo_threshold = 0.55f;
        cfg.th_l1_invoke = 0.35f;
        cfg.th_l2_floor = 0.65f;
        kouki::wake().host_set_decision_config(cfg);

        kouki::wake().host_set_judge_mock(true, 0.62f, 0.91f);
        kouki_test_log_clear();
        const std::vector<int16_t> pcm = make_loud(samples_for_steps(2), 3000);
        CHECK(feed_chunks(pcm) == 1, "mult хит при p1=0.62, p2=0.91");
        CHECK(kouki_test_log_contains("wake подтверждён (mode=mult, l1=0.62, l2=0.91, score=0.564)"),
              "лог подтверждения mult с score 0.564");

        // Отказ: L1=0.62, L2=0.70 -> score=0.434 < 0.55
        wake_mock_advance_us(1000 * 1000);
        kouki_wake_reset();
        kouki::wake().host_set_judge_mock(true, 0.62f, 0.70f);
        kouki_test_log_clear();
        CHECK(feed_chunks(pcm) == 0, "mult отказ при score < 0.55");
        CHECK(kouki_test_log_contains("судья отклонил кандидата (mode=mult, l1=0.62, l2=0.70, score=0.434)"),
              "лог отклонения mult с score 0.434");
    }

    // 2. ADDITIVE: L1=0.44, L2=0.99 -> score=1.430 >= 1.35 -> хит
    {
        kouki::WakeDecisionConfig cfg = kouki::wake().decision_config();
        cfg.mode = WAKE_DECISION_ADDITIVE;
        cfg.combo_threshold = 1.35f;
        cfg.th_l1_invoke = 0.35f;
        cfg.th_l2_floor = 0.65f;
        kouki::wake().host_set_decision_config(cfg);

        wake_mock_advance_us(1000 * 1000);
        kouki_wake_reset();
        kouki::wake().host_set_judge_mock(true, 0.44f, 0.99f);
        kouki_test_log_clear();
        const std::vector<int16_t> pcm = make_loud(samples_for_steps(2), 3000);
        CHECK(feed_chunks(pcm) == 1, "additive хит при p1=0.44, p2=0.99");
        CHECK(kouki_test_log_contains("wake подтверждён (mode=additive, l1=0.44, l2=0.99, score=1.430)"),
              "лог подтверждения additive с score 1.430");
    }

    // 3. HARD_CASCADE: байт-в-байт совпадение со старым форматом
    {
        kouki::WakeDecisionConfig cfg = kouki::wake().decision_config();
        cfg.mode = WAKE_DECISION_HARD_CASCADE;
        cfg.th_l1_nom = 0.45f;
        cfg.th_l2_nom = 0.80f;
        kouki::wake().host_set_decision_config(cfg);

        wake_mock_advance_us(1000 * 1000);
        kouki_wake_reset();
        kouki::wake().host_set_judge_mock(true, 0.80f, 0.95f);
        kouki_test_log_clear();
        const std::vector<int16_t> pcm = make_loud(samples_for_steps(2), 3000);
        CHECK(feed_chunks(pcm) == 1, "cascade хит");
        CHECK(kouki_test_log_contains("wake подтверждён (l1=0.80, l2=0.95)"),
              "cascade лог без префикса mode=");

        wake_mock_advance_us(1000 * 1000);
        kouki_wake_reset();
        kouki::wake().host_set_judge_mock(true, 0.80f, 0.60f);
        kouki_test_log_clear();
        CHECK(feed_chunks(pcm) == 0, "cascade отказ");
        CHECK(kouki_test_log_contains("судья отклонил кандидата (l1=0.80, l2=0.60)"),
              "cascade лог отклонения без префикса mode=");
    }

    // 4. LOGIT_BONUS: L1=0.85, L2=0.75 -> z1=1.735, z2=1.099, s_logit=1.792 -> score~0.857 -> хит
    {
        kouki::WakeDecisionConfig cfg = kouki::wake().decision_config();
        cfg.mode = WAKE_DECISION_LOGIT_BONUS;
        cfg.th_l1_invoke = 0.35f;
        cfg.th_l2_floor = 0.65f;
        cfg.tau1 = 0.0f;
        cfg.tau2 = 1.386f;
        cfg.alpha = 0.40f;
        kouki::wake().host_set_decision_config(cfg);

        wake_mock_advance_us(1000 * 1000);
        kouki_wake_reset();
        kouki::wake().host_set_judge_mock(true, 0.85f, 0.75f);
        kouki_test_log_clear();
        const std::vector<int16_t> pcm = make_loud(samples_for_steps(2), 3000);
        CHECK(feed_chunks(pcm) == 1, "logit_bonus хит");
        CHECK(kouki_test_log_contains("wake подтверждён (mode=logit_bonus, l1=0.85, l2=0.75,"),
              "лог подтверждения logit_bonus");

        wake_mock_advance_us(1000 * 1000);
        kouki_wake_reset();
        kouki::wake().host_set_judge_mock(true, 0.40f, 0.75f);
        kouki_test_log_clear();
        CHECK(feed_chunks(pcm) == 0, "logit_bonus отказ без бонуса");
        CHECK(kouki_test_log_contains("судья отклонил кандидата (mode=logit_bonus, l1=0.40, l2=0.75,"),
              "лог отклонения logit_bonus");
    }
}

static void test_nvs_mode_fallback()
{
    std::printf("[TEST] 27. выбор режима из NVS и авто-откат при мусоре (T129 П4)...\n");
    if (!kJudge) {
        return;
    }

    // NVS 255 -> auto
    {
        reset_all(true, 65, 255);
        kouki_test_log_clear();
        CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
        CHECK(kouki_test_log_contains("wake: режим auto -> "), "NVS 255 даёт режим auto");
    }

    // NVS 2 -> multiplicative
    {
        reset_all(true, 65, 2, 55);
        kouki_test_log_clear();
        CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
        CHECK(kouki_test_log_contains("wake: режим nvs -> multiplicative (combo 0.55, floor 0.55)"),
              "NVS 2 даёт режим multiplicative с combo 0.55");
        CHECK(kouki::wake().decision_config().mode == WAKE_DECISION_MULTIPLICATIVE, "эффективная мода = mult");
    }

    // NVS 5 -> logit_bonus
    {
        reset_all(true, 65, 5, 55);
        kouki_test_log_clear();
        CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
        CHECK(kouki_test_log_contains("wake: режим nvs -> logit_bonus"),
              "NVS 5 даёт режим logit_bonus");
        CHECK(kouki::wake().decision_config().mode == WAKE_DECISION_LOGIT_BONUS, "эффективная мода = logit_bonus");
    }

    // NVS мусор 99 -> warning и fallback на auto
    {
        reset_all(true, 65);
        nvs_mock_seed_u8(kNs, "wake_mode", 99);
        CHECK(kouki_config_init() == ESP_OK, "config init");
        kouki_test_log_clear();
        CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
        CHECK(kouki_test_log_contains("некорректный wake_mode в NVS (99), откат на auto"),
              "мусорный wake_mode логирует warning");
        CHECK(kouki_test_log_contains("wake: режим auto -> "), "откат на auto в логе");
    }
}

static void test_l1_smoothing_and_multi_offset()
{
    std::printf("[TEST] 28. T130: сглаживание L1 (2 из 3) и multi-offset L2 (3 прогона)...\n");
    if (!kJudge) {
        return;
    }
    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "init -> ESP_OK");
    wake_mock_advance_us(10500 * 1000);
    kouki_wake_reset();

    // 1. Одиночный импульс L1 не триггерит L2
    kouki::wake().host_set_judge_mock(true, 0.80f, 0.95f);
    CHECK(feed_chunks(make_loud(samples_for_steps(1), 3000)) == 0, "1 импульс L1 не вызывает L2");
    CHECK(kouki::wake().host_judge_l2_calls() == 0, "L2 не вызывался");

    // 2. Два импульса L1 взводят L2, и multi-offset выполняет ровно 3 прогона L2 (-3, 0, +3)
    wake_mock_advance_us(1000 * 1000);
    kouki_wake_reset();
    kouki::wake().host_set_judge_mock(true, 0.90f, 0.95f);
    CHECK(feed_chunks(make_loud(samples_for_steps(2), 3000)) == 1, "2 импульса -> хит L2");
    CHECK(kouki::wake().host_judge_l2_calls() == 1, "вызов L2 ровно один раз");
    CHECK(kouki::wake().host_judge_l2_runs() == 3, "multi-offset L2 выполнил 3 прогона");
}

// --------------------------------------------------- ASR-подтверждение ------

static void test_matches()
{
    std::printf("[TEST] 11. матчинг «эй гин» по вариантам Whisper...\n");

    /* Сверка регистронезависимая: живой замер Whisper дал «Эй, Динь», и
     * регистрозависимый strstr (поведение старого master) отклонял настоящий
     * хит — запись обрывалась через ~3 с. Теперь регистр и «ь» не мешают. */
    CHECK(kouki_wake_verify_matches("эй гин"), "точное совпадение");
    CHECK(kouki_wake_verify_matches("джин"), "слово семейства «джин»");
    CHECK(kouki_wake_verify_matches("Джин, включи свет"), "слово в начале фразы");
    CHECK(kouki_wake_verify_matches("Пейдем!"), "короткое обращение с префиксом «пей»");
    CHECK(kouki_wake_verify_matches("эдит!"), "короткое обращение с префиксом «эд»");
    CHECK(kouki_wake_verify_matches("эй гин включи свет в комнате"), "слово в длинной фразе ловится");
    CHECK(kouki_wake_verify_matches("Эй, Дин!"), "живой замер Whisper с заглавной — принимается");
    CHECK(kouki_wake_verify_matches("Эй, Динь"), "мягкий знак в конце не мешает");
    CHECK(kouki_wake_verify_matches("Эдик"), "короткое обращение с «эд» капсом");
    CHECK(kouki_wake_verify_matches("ГИН"), "«ГИН» капсом принимается");

    CHECK(!kouki_wake_verify_matches(""), "пустая строка -> не совпало");
    CHECK(!kouki_wake_verify_matches(nullptr), "NULL -> не совпало");
    CHECK(!kouki_wake_verify_matches("Странно работает."), "посторонняя речь -> не совпало");
    CHECK(!kouki_wake_verify_matches("[музыка]"), "шумовая метка -> не совпало");
    CHECK(!kouki_wake_verify_matches("включи свет в комнате пожалуйста"), "длинная фраза без слова -> нет");
}

static void test_verify_start_args()
{
    std::printf("[TEST] 12. start(): пустой PCM / повторный запуск при PENDING...\n");
    reset_all();

    const std::vector<int16_t> pcm = make_quiet(1600);
    CHECK(kouki_wake_verify_start(nullptr, 10) == ESP_ERR_INVALID_ARG, "NULL PCM -> INVALID_ARG");
    CHECK(kouki_wake_verify_start(pcm.data(), 0) == ESP_ERR_INVALID_ARG, "нулевая длина -> INVALID_ARG");
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_IDLE, "состояние осталось IDLE");

    http_mock_set_response(200, "{\"transcript\": \"эй гин\"}");
    CHECK(kouki_wake_verify_start(pcm.data(), static_cast<int>(pcm.size())) == ESP_OK, "запуск -> ESP_OK");
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_PENDING, "состояние PENDING");
    CHECK(wake_mock_task_creates() == 1, "задача создана");
    CHECK(wake_mock_last_task_stack() == 8192, "стек 8192, как в образе");
    CHECK(wake_mock_last_task_priority() == 1, "приоритет tskIDLE_PRIORITY+1");
    CHECK(std::strcmp(wake_mock_last_task_name(), "wake_verify") == 0, "имя задачи прежнее");

    CHECK(kouki_wake_verify_start(pcm.data(), static_cast<int>(pcm.size())) == ESP_ERR_INVALID_STATE,
          "второй запуск при PENDING -> INVALID_STATE");

    /* reset() не трогает состояние, пока задача в полёте. */
    kouki_wake_verify_reset();
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_PENDING, "reset при PENDING — no-op");

    CHECK(wake_mock_run_task(), "задача прогнана");
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_ACCEPTED, "ответ «эй гин» -> ACCEPTED");
    CHECK(std::strcmp(kouki_wake_verify_last_transcript(), "эй гин") == 0, "текст сохранён");

    kouki_wake_verify_reset();
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_IDLE, "reset после завершения -> IDLE");
    CHECK(std::strcmp(kouki_wake_verify_last_transcript(), "") == 0, "reset чистит текст");
}

static void test_verify_request_shape()
{
    std::printf("[TEST] 13. POST /api/transcribe: URL, WAV-заголовок, Bearer...\n");
    reset_all();

    const std::vector<int16_t> pcm(400, 1000);
    http_mock_set_response(200, "{\"transcript\": \"Пейдем!\"}");
    CHECK(kouki_wake_verify_start(pcm.data(), static_cast<int>(pcm.size())) == ESP_OK, "запуск -> ESP_OK");
    CHECK(wake_mock_run_task(), "задача прогнана");
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_ACCEPTED, "«Пейдем!» -> ACCEPTED");

    const esp_http_client_config_t *cfg = http_mock_last_config();
    CHECK(cfg != nullptr, "клиент создавали");
    CHECK(cfg->method == HTTP_METHOD_POST, "метод POST");
    CHECK(std::strcmp(cfg->url, "http://192.168.1.20:5300/api/transcribe") == 0, "URL собран из srv_url");
    CHECK(cfg->timeout_ms == 4000, "таймаут из CONFIG_KOUKI_WAKE_VERIFY_TIMEOUT_MS");
    CHECK(cfg->buffer_size == 4096, "буфер прежний");

    const char *ctype = http_mock_header("Content-Type");
    CHECK(ctype != nullptr && std::strcmp(ctype, "audio/wav") == 0, "Content-Type: audio/wav");
    const char *auth = http_mock_header("Authorization");
    CHECK(auth != nullptr && std::strcmp(auth, "Bearer 0123456789abcdef") == 0, "Authorization: Bearer токен");

    /* Тело — WAV: 44 байта заголовка + 2 байта на сэмпл. */
    CHECK(http_mock_written_bytes() == 44 + 400 * 2, "отправлено ровно 44 + 2*N байт");
    const char *body = http_mock_written_body();
    CHECK(body != nullptr, "тело записано");
    CHECK(std::memcmp(body, "RIFF", 4) == 0, "RIFF на месте");
    CHECK(std::memcmp(body + 8, "WAVE", 4) == 0, "WAVE на месте");
    CHECK(std::memcmp(body + 12, "fmt ", 4) == 0, "fmt на месте");
    const unsigned char *b = reinterpret_cast<const unsigned char *>(body);
    CHECK(b[20] == 1, "PCM");
    CHECK(b[22] == 1, "моно");
    CHECK(b[24] == 0x80 && b[25] == 0x3E, "частота 16000");
    CHECK(b[34] == 16, "16 бит на сэмпл");
    CHECK(std::memcmp(body + 36, "data", 4) == 0, "data на месте");
    CHECK(b[40] == 0x20 && b[41] == 0x03, "размер data = 800 байт");
    CHECK(b[44] == 0xE8 && b[45] == 0x03, "первый сэмпл 1000 в little-endian");
}

static void test_verify_outcomes()
{
    std::printf("[TEST] 14. исходы проверки: REJECTED, 422, 5xx, нет transcript...\n");
    const std::vector<int16_t> pcm(200, 700);

    reset_all();
    http_mock_set_response(200, "{\"transcript\": \"Странно работает.\"}");
    CHECK(kouki_wake_verify_start(pcm.data(), static_cast<int>(pcm.size())) == ESP_OK, "запуск -> ESP_OK");
    CHECK(wake_mock_run_task(), "задача прогнана");
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_REJECTED, "посторонний текст -> REJECTED");
    CHECK(std::strcmp(kouki_wake_verify_last_transcript(), "Странно работает.") == 0, "текст сохранён для лога");

    reset_all();
    http_mock_set_response(422, "{\"error\":\"no speech\"}");
    CHECK(kouki_wake_verify_start(pcm.data(), static_cast<int>(pcm.size())) == ESP_OK, "запуск -> ESP_OK");
    CHECK(wake_mock_run_task(), "задача прогнана");
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_REJECTED, "HTTP 422 -> REJECTED");

    reset_all();
    http_mock_set_response(500, "{}");
    CHECK(kouki_wake_verify_start(pcm.data(), static_cast<int>(pcm.size())) == ESP_OK, "запуск -> ESP_OK");
    CHECK(wake_mock_run_task(), "задача прогнана");
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_UNAVAILABLE, "HTTP 500 -> UNAVAILABLE");

    reset_all();
    http_mock_set_response(200, "{\"text\": \"эй гин\"}");
    CHECK(kouki_wake_verify_start(pcm.data(), static_cast<int>(pcm.size())) == ESP_OK, "запуск -> ESP_OK");
    CHECK(wake_mock_run_task(), "задача прогнана");
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_UNAVAILABLE, "нет поля transcript -> UNAVAILABLE");

    reset_all();
    http_mock_set_response(200, "{\"transcript\": \"джин\"}");
    CHECK(kouki_wake_verify_start(pcm.data(), static_cast<int>(pcm.size())) == ESP_OK, "запуск -> ESP_OK");
    CHECK(wake_mock_run_task(), "задача прогнана");
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_ACCEPTED, "«джин» -> ACCEPTED");
}

static void test_verify_failures()
{
    std::printf("[TEST] 15. сбои проверки: open, запись, нет клиента, нет задачи...\n");
    const std::vector<int16_t> pcm(200, 700);

    reset_all();
    http_mock_fail_open(ESP_FAIL);
    CHECK(kouki_wake_verify_start(pcm.data(), static_cast<int>(pcm.size())) == ESP_OK, "запуск -> ESP_OK");
    CHECK(wake_mock_run_task(), "задача прогнана");
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_UNAVAILABLE, "open fail -> UNAVAILABLE");

    reset_all();
    http_mock_set_response(200, "{\"transcript\": \"эй гин\"}");
    http_mock_fail_write(0);
    CHECK(kouki_wake_verify_start(pcm.data(), static_cast<int>(pcm.size())) == ESP_OK, "запуск -> ESP_OK");
    CHECK(wake_mock_run_task(), "задача прогнана");
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_UNAVAILABLE, "сбой записи -> UNAVAILABLE");

    reset_all();
    http_mock_fail_next_init();
    CHECK(kouki_wake_verify_start(pcm.data(), static_cast<int>(pcm.size())) == ESP_OK, "запуск -> ESP_OK");
    CHECK(wake_mock_run_task(), "задача прогнана");
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_UNAVAILABLE, "нет клиента -> UNAVAILABLE");

    reset_all();
    wake_mock_fail_next_task_create();
    CHECK(kouki_wake_verify_start(pcm.data(), static_cast<int>(pcm.size())) == ESP_ERR_NO_MEM,
          "нет задачи -> NO_MEM");
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_UNAVAILABLE, "состояние UNAVAILABLE");
    CHECK(!wake_mock_run_task(), "запускать нечего");

    /* После ошибки запуск снова возможен (буфер и job освобождены). */
    http_mock_set_response(200, "{\"transcript\": \"эй гин\"}");
    CHECK(kouki_wake_verify_start(pcm.data(), static_cast<int>(pcm.size())) == ESP_OK, "повторный запуск -> ESP_OK");
    CHECK(wake_mock_run_task(), "задача прогнана");
    CHECK(kouki_wake_verify_state() == KOUKI_WAKE_VERIFY_ACCEPTED, "повторный запуск работает");
}

// ------------------------------------------------------------------ фасад ---

static void test_facade()
{
    std::printf("[TEST] 16. C-фасад проксирует классы 1:1...\n");
    reset_all();
    CHECK(kouki_wake_init() == kouki::wake().init(), "kouki_wake_init проксирует класс");
    CHECK(kouki_wake_is_ready() == kouki::wake().is_ready(), "kouki_wake_is_ready проксирует класс");
    CHECK(std::strcmp(kouki_wake_model(), kouki::wake().model()) == 0, "kouki_wake_model проксирует класс");
    CHECK(kouki_wake_verify_state() == kouki::wake_verify().state(), "состояние verify проксируется");
    CHECK(std::strcmp(kouki_wake_verify_last_transcript(), kouki::wake_verify().last_transcript()) == 0,
          "текст verify проксируется");
    CHECK(kouki_wake_verify_matches("эй гин") == kouki::WakeVerify::matches("эй гин"),
          "matches проксируется статическим методом");
}

// --------------------------------------------------------------- запуск -----


// ----------------------------------------------------------- телеметрия -----

static void test_telemetry_pool()
{
    std::printf("[TEST] 24. T131: kouki::WakeTelemetryPool (PSRAM-буфер, cooldown, кольцо, сброс)...\n");

    kouki::WakeTelemetryPool pool;
    CHECK(!pool.is_initialized(), "новый пул не инициализирован");
    CHECK(pool.init(), "pool.init() успешен");
    CHECK(pool.is_initialized(), "pool.is_initialized() == true");
    CHECK(pool.ready_count() == 0, "начальный ready_count == 0");
    CHECK(pool.total_captured() == 0, "total_captured == 0");
    CHECK(pool.total_dropped_overflow() == 0, "total_dropped_overflow == 0");
    CHECK(pool.total_cooldown_skipped() == 0, "total_cooldown_skipped == 0");

    // 1. Предзапись и первый триггер L1
    std::vector<int16_t> preroll(kouki::kWakeTelemetryPreRollSamples);
    for (size_t i = 0; i < preroll.size(); ++i) {
        preroll[i] = static_cast<int16_t>(i + 1);
    }

    uint64_t id1 = pool.on_l1_trigger(1000, 0.85f, kouki::WAKE_TRIGGER_TYPE_L1_ONLY,
                                       preroll.data(), preroll.size());
    CHECK(id1 != 0, "первый sample_id ненулевой");
    CHECK(pool.total_captured() == 1, "total_captured == 1");
    CHECK(pool.ready_count() == 0, "в процессе захвата ready_count == 0");

    auto *slot0 = pool.host_get_slot(0);
    CHECK(slot0 != nullptr, "slot0 доступен через host_get_slot");
    CHECK(slot0->state == kouki::WakeTelemetrySlotState::CAPTURING, "состояние слота CAPTURING");
    CHECK(slot0->header.sample_id == id1, "header.sample_id совпадает с возвращённым id1");
    CHECK(slot0->header.ts_ms > 0, "header.ts_ms заполнен");
    CHECK(slot0->header.l1_prob == 0.85f, "header.l1_prob сохранён");
    CHECK(slot0->header.trigger_type == kouki::WAKE_TRIGGER_TYPE_L1_ONLY, "trigger_type L1_ONLY");
    CHECK((slot0->header.decision_flags & kouki::WAKE_DECISION_FLAG_L1_TRIGGERED) != 0, "флаг L1_TRIGGERED взведен");
    CHECK(slot0->pcm[0] == 1 && slot0->pcm[kouki::kWakeTelemetryPreRollSamples - 1] == static_cast<int16_t>(kouki::kWakeTelemetryPreRollSamples),
          "предзапись скопирована верно");

    // 2. Повторный триггер во время активного захвата связывается с текущим слотом (не теряя L2 ID)
    uint64_t id_reattach = pool.on_l1_trigger(1200, 0.90f, kouki::WAKE_TRIGGER_TYPE_L1_ONLY,
                                              preroll.data(), preroll.size());
    CHECK(id_reattach == id1, "повторный триггер во время захвата возвращает активный id1");
    CHECK(slot0->header.l1_prob == 0.90f, "более высокий l1_prob обновляет активный слот");

    // 3. Дозапись аудиопотока (post-roll 20000 сэмплов = 5 чанков по 4000)
    std::vector<int16_t> audio_chunk(4000, 100);
    for (int chunk = 0; chunk < 4; ++chunk) {
        pool.push_audio(audio_chunk.data(), audio_chunk.size());
        CHECK(slot0->state == kouki::WakeTelemetrySlotState::CAPTURING, "до окончания post-roll слот всё ещё CAPTURING");
    }
    CHECK(pool.ready_count() == 0, "еще не READY перед последней порцией");
    pool.push_audio(audio_chunk.data(), audio_chunk.size());
    CHECK(slot0->state == kouki::WakeTelemetrySlotState::READY, "после post-roll слот перешел в READY");
    CHECK(pool.ready_count() == 1, "ready_count == 1");
    CHECK(slot0->pcm[kouki::kWakeTelemetryPreRollSamples] == 100 &&
          slot0->pcm[kouki::kWakeTelemetryTotalSamples - 1] == 100,
          "post-roll данные записаны корректно");

    // 3б. Cooldown после завершения захвата (< 700 мс): новый слот не создаётся, счётчик инкрементируется
    uint64_t id_cool = pool.on_l1_trigger(1500, 0.90f, kouki::WAKE_TRIGGER_TYPE_L1_ONLY,
                                          preroll.data(), preroll.size());
    CHECK(id_cool == id1, "cooldown возвращает last_created_sample_id");
    CHECK(pool.total_cooldown_skipped() == 1, "total_cooldown_skipped == 1");
    CHECK(pool.total_captured() == 1, "новый слот не создан во время cooldown");

    // 4. Обновление вердикта L2
    pool.update_l2_result(id1, 0.92f, true);
    CHECK(slot0->header.l2_prob == 0.92f, "l2_prob обновлен");
    CHECK(slot0->header.trigger_type == kouki::WAKE_TRIGGER_TYPE_L2_CONFIRMED, "trigger_type обновлен до L2_CONFIRMED");
    CHECK((slot0->header.decision_flags & kouki::WAKE_DECISION_FLAG_L2_CONFIRMED) != 0, "флаг L2_CONFIRMED взведен");

    // 5. Захват пачки (acquire_batch_for_upload) и возврат при ошибке сети (revert)
    kouki::WakeTelemetrySlot *batch[10] = {};
    size_t acquired = pool.acquire_batch_for_upload(batch, 10);
    CHECK(acquired == 1, "взяли 1 готовый слот");
    CHECK(batch[0] == slot0, "взят слот 0");
    CHECK(slot0->state == kouki::WakeTelemetrySlotState::IN_FLIGHT, "слот перешел в IN_FLIGHT");
    CHECK(pool.ready_count() == 0, "ready_count стал 0 во время отправки");

    pool.revert_in_flight_batch();
    CHECK(slot0->state == kouki::WakeTelemetrySlotState::READY, "после ошибки слот вернулся в READY");
    CHECK(pool.ready_count() == 1, "ready_count снова 1");

    // 6. Подтверждение отправки (confirm_uploaded_batch)
    acquired = pool.acquire_batch_for_upload(batch, 10);
    CHECK(acquired == 1, "повторный acquire успешен");
    uint64_t accepted_ids[1] = { id1 };
    pool.confirm_uploaded_batch(accepted_ids, 1);
    CHECK(slot0->state == kouki::WakeTelemetrySlotState::FREE, "после confirm слот освобожден (FREE)");
    CHECK(pool.ready_count() == 0, "ready_count == 0 после освобождения");

    // 7. Переполнение пула слотов (ring buffer overwrite)
    for (size_t s = 0; s < kouki::kWakeTelemetrySlotCount; ++s) {
        uint64_t id = pool.on_l1_trigger(3000 + s * 2000, 0.8f, kouki::WAKE_TRIGGER_TYPE_L1_ONLY,
                                         preroll.data(), preroll.size());
        CHECK(id != 0, "слот успешно захвачен");
        std::vector<int16_t> full_postroll(kouki::kWakeTelemetryPostRollSamples, 50);
        pool.push_audio(full_postroll.data(), full_postroll.size());
    }
    CHECK(pool.ready_count() == kouki::kWakeTelemetrySlotCount, "все 24 слота заполнены и READY");
    CHECK(pool.total_dropped_overflow() == 0, "переполнений еще не было");

    // Триггерим 25-й сэмпл: должен вытеснить самый старый READY слот (slot 0)
    uint64_t id25 = pool.on_l1_trigger(60000, 0.85f, kouki::WAKE_TRIGGER_TYPE_L1_ONLY,
                                        preroll.data(), preroll.size());
    CHECK(id25 != 0, "25-й сэмпл выделен через вытеснение");
    CHECK(pool.total_dropped_overflow() == 1, "total_dropped_overflow инкрементирован");
    CHECK(slot0->state == kouki::WakeTelemetrySlotState::CAPTURING, "slot0 вытеснен и стал CAPTURING");
    CHECK((slot0->header.decision_flags & kouki::WAKE_DECISION_FLAG_OVERFLOW_DROPPED) != 0,
          "слот получил флаг WAKE_DECISION_FLAG_OVERFLOW_DROPPED");

    // 8. C-фасад и интеграция в Wake
    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "kouki_wake_init успешен");
    kouki_wake_telemetry_pool_t *wpool = kouki_wake_get_telemetry_pool();
    CHECK(wpool != nullptr, "kouki_wake_get_telemetry_pool возвращает не null");
    CHECK(wpool->is_initialized(), "пул в Wake инициализирован при wake_init");

    // Проверяем clear_preroll(true): незавершённый CAPTURING-слот дозакрывается в READY с тишиной в хвосте, pre-roll очищается
    wpool->push_audio(preroll.data(), preroll.size());
    uint64_t id_abort = wpool->on_l1_trigger(70000, 0.85f, kouki::WAKE_TRIGGER_TYPE_L1_ONLY, nullptr, 0);
    CHECK(id_abort != 0 && wpool->active_sample_id() == id_abort, "активный слот открыт до reset");
    kouki_wake_reset();
    CHECK(wpool->active_sample_id() == 0, "kouki_wake_reset закрывает незавершённый захват");
    CHECK(wpool->ready_count() == 1, "закрытый при reset слот сохранён в READY (не потерян для L2)");

    kouki_wake_deinit();
    CHECK(!wpool->is_initialized(), "пул освобожден при wake_deinit");
}


// -------------------------------------------------- выгрузка телеметрии -----

static void test_telemetry_uploader()
{
    std::printf("[TEST] 25. T131: kouki::WakeTelemetryUploader (HTTP multipart/form-data, retry/revert, CLI)...\n");

    reset_all();
    CHECK(kouki_wake_init() == ESP_OK, "kouki_wake_init успешен");

    kouki::Wake &w = kouki::wake();
    kouki::WakeTelemetryPool &pool = w.telemetry_pool();
    kouki::WakeTelemetryUploader &uploader = w.telemetry().host_uploader();

    CHECK(uploader.is_initialized(), "uploader is_initialized == true");

    // 1. Пустой пул -> отправка 0
    size_t flushed = uploader.flush_batch_sync(false);
    CHECK(flushed == 0, "при пустом пуле flushed == 0");

    // 2. Добавляем 1 сэмпл в READY
    std::vector<int16_t> preroll(kouki::kWakeTelemetryPreRollSamples, 10);
    uint64_t id1 = pool.on_l1_trigger(1000, 0.88f, kouki::WAKE_TRIGGER_TYPE_L1_ONLY, preroll.data(), preroll.size());
    CHECK(id1 != 0, "триггер 1 успешен");
    std::vector<int16_t> postroll(kouki::kWakeTelemetryPostRollSamples, 20);
    pool.push_audio(postroll.data(), postroll.size());
    CHECK(pool.ready_count() == 1, "1 слот в READY");

    // 3. Не idle -> отказ отправки
    uploader.host_set_voice_idle(false);
    flushed = uploader.flush_batch_sync(false);
    CHECK(flushed == 0, "не idle -> отказ отправки");

    // 4. Idle, но < 4 слотов и не force -> отказ отправки
    uploader.host_set_voice_idle(true);
    flushed = uploader.flush_batch_sync(false);
    CHECK(flushed == 0, "ready < 4 и не force -> отказ отправки");

    // 5. Успешная отправка с force = true (wake_flush)
    http_mock_reset();
    http_mock_set_response(200, "{\"accepted_ids\":[1]}");
    flushed = uploader.flush_batch_sync(true);
    CHECK(flushed == 1, "force=true успешно отправил 1 слот");
    CHECK(pool.ready_count() == 0, "после отправки ready_count стал 0");

    // Проверяем заголовки и тело HTTP
    const esp_http_client_config_t *last_cfg = http_mock_last_config();
    CHECK(last_cfg != nullptr, "http запрос был совершен");
    CHECK(std::strstr(last_cfg->url, "/api/v1/telemetry/wake-samples/batch") != nullptr, "URL запроса правильный");

    const char *ctype = http_mock_header("Content-Type");
    CHECK(ctype != nullptr && std::strstr(ctype, "multipart/form-data; boundary=----KoukiWakeBoundary") != nullptr,
          "заголовок Content-Type содержит boundary");

    const char *auth = http_mock_header("Authorization");
    CHECK(auth != nullptr && std::strstr(auth, "Bearer ") != nullptr,
          "заголовок Authorization передан");

    CHECK(http_mock_written_bytes() > 48000, "отправлено больше 48 КБ (манифест + PCM сэмпл)");

    // 6. Ошибка сети и возврат слотов (revert)
    uint64_t id2 = pool.on_l1_trigger(10000, 0.91f, kouki::WAKE_TRIGGER_TYPE_L1_ONLY, preroll.data(), preroll.size());
    CHECK(id2 != 0, "триггер 2 успешен");
    pool.push_audio(postroll.data(), postroll.size());
    CHECK(pool.ready_count() == 1, "снова 1 слот в READY");

    http_mock_reset();
    http_mock_set_response(500, "{\"error\":\"server error\"}");
    flushed = uploader.flush_batch_sync(true);
    CHECK(flushed == 0, "при HTTP 500 flushed == 0");
    CHECK(pool.ready_count() == 1, "слот возвращен в READY (revert)");

    // 7. C-фасад kouki_wake_telemetry_flush
    kouki_wake_telemetry_flush();
    kouki_wake_deinit();
}

int main()
{
    std::printf("=== T121 П9: kouki::Wake + kouki::WakeVerify ===\n");

    test_init_disabled();
    test_init_and_reinit();
    test_init_no_mem();
    test_judge_no_mem_fail_closed();
    test_mute_after_init();
    test_mute_and_reset_facade();
    test_preroll_ring();
    test_energy_filter();
    test_two_hits_required();
    test_mute_window_units();
    test_energy_threshold_and_wav_sizes();
    test_fixture_wake_word();
    test_fixture_threshold();
    test_ready_follows_config();
    test_matches();
    test_verify_start_args();
    test_verify_request_shape();
    test_verify_outcomes();
    test_verify_failures();
    test_facade();
    test_decision_truth_table();

    /* Двухуровневые кейсы — в конце: они подменяют вероятности хуком, и хотя
     * каждый начинается с reset_all()/init(), так проще видеть в выводе, что
     * весь прежний набор (1:1 с master) прошёл до них. */
    test_judge_rejects_candidate();
    test_judge_l1_below_threshold();
    test_judge_confirms_candidate();
    test_judge_threshold_from_nvs();
    test_judge_reduce_to_l1();
    test_decision_modes_feed();
    test_nvs_mode_fallback();
    test_l1_smoothing_and_multi_offset();
    test_telemetry_pool();
    test_telemetry_uploader();

    std::printf("=== Wake (%s): %d проверок PASS ===\n", kJudge ? "два уровня" : "один уровень", g_checks);
    return 0;
}
