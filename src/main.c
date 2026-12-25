#include "main.h"
#include "settings.h"
#include "storage/record_files.h"
#include "eeprom/eeprom.h"
#include "string.h"

/* Настройка громкости */
#define VOLUME_STEP_DB               2     // Шаг, дБ
#define VOLUME_STEP_COUNT            15    // Количество шагов
#define VOLUME_FILE_BASE_DB          (-5)  // Базовая громкость файлов на ГГС/АПБ, дБ

/* ОПЕР (УМ3-5). Итоговые уровни на максимальной громкости, дБ. */
#define VOLUME_OPER_BYPASS_BASE_DB   (-20) // ПРМ, аналоговый вход
#define VOLUME_OPER_FILE_BASE_DB     (-25) // Ф1/Ф2 на ПРМ, включая базовые -5 дБ

/* Дополнительное ослабление для стенда, целые дБ. 0 отключает поправку.
 * На ГГС/АПБ поправка распространяется также на ALERT и ACHTUNG.
 * Выбирается только одна поправка. В EEPROM она не записывается. */
#ifndef VOLUME_ALL_MINUS
#define VOLUME_ALL_MINUS             (-20)     // ГГС1, ГГС2, АПБ, ПРД и файлы на них
#endif
#ifndef VOLUME_OPER_MINUS
#define VOLUME_OPER_MINUS            (-20)     // ПРМ и файлы на ОПЕР
#endif

/* 0 — громкость по каналу, 1 — отдельная громкость Ф1/Ф2 */
#define PHRASE_VOLUME_POLICY 0

#define DEBOUNCE_PERIOD_MS          1U
#define ACHTUNG_DEBOUNCE_THRESHOLD  5U
#define TRK_DEBOUNCE_THRESHOLD      15U
#define BUTTON_COMBO_TIMEOUT_MS     75U
#define VOLUME_FEEDBACK_MS          200U
#define ACHTUNG_INITIAL_LEVEL       true
#define TRK_INITIAL_LEVEL           true
#define INITIAL_ACTIVE_MODES        0U

#define SD_MISSING_MODE_TIME_MS     1000U
#define RECORD_SHORT_TIMEOUT_MS     5000U  // Между короткими нажатиями Ф1 и Ф2
#define UNLOCK_RECORD_TIMEOUT_MS    15000U
#define CHANNEL_1                   (1U << 0)
#define CHANNEL_2                   (1U << 1)
#define CHANNEL_PRM                 (1U << 2)
#define ANNOUNCE_CHANNELS           (CHANNEL_1 | CHANNEL_2)

/* CHANNEL_1 = ГГС1, CHANNEL_2 = ГГС2, оба канала = CHANNEL_1 | CHANNEL_2. */
#define ALERT_CHANNELS              (CHANNEL_1 | CHANNEL_2)
#define ACHTUNG_CHANNELS            (CHANNEL_1 | CHANNEL_2)

#if (ALERT_CHANNELS == 0U) || ((ALERT_CHANNELS & ~(CHANNEL_1 | CHANNEL_2)) != 0U)
#error "ALERT_CHANNELS: select CHANNEL_1, CHANNEL_2 or both"
#endif

#if (ACHTUNG_CHANNELS == 0U) || ((ACHTUNG_CHANNELS & ~(CHANNEL_1 | CHANNEL_2)) != 0U)
#error "ACHTUNG_CHANNELS: select CHANNEL_1, CHANNEL_2 or both"
#endif

/* При старте: отказ при занятом канале или воспроизведение на свободных. */
#define ANNOUNCE_START_REJECT_ALL       0U
#define ANNOUNCE_START_USE_FREE         1U
#ifndef ANNOUNCE_START_POLICY
#define ANNOUNCE_START_POLICY           ANNOUNCE_START_REJECT_ALL
#endif

/* При занятии канала ГГС/АПБ/фразой: остановить всё или освободить только канал. */
#define ANNOUNCE_INTERRUPT_STOP_ALL     0U
#define ANNOUNCE_INTERRUPT_DROP_CHANNEL 1U
#ifndef ANNOUNCE_INTERRUPT_POLICY
#define ANNOUNCE_INTERRUPT_POLICY       ANNOUNCE_INTERRUPT_DROP_CHANNEL
#endif

/* Порядок для ANNOUNCE3: чередовать папки или проигрывать их по очереди. */
#ifndef ANNOUNCE3_ORDER
#define ANNOUNCE3_ORDER                 ANNOUNCE_ORDER_ALTERNATE
#endif

/* Биты папок не зависят от выходных каналов ГГС. */
#define ANNOUNCE_F1_MASK (1U << 0)
#define ANNOUNCE_F2_MASK (1U << 1)

#if ANNOUNCE_START_POLICY != ANNOUNCE_START_REJECT_ALL && ANNOUNCE_START_POLICY != ANNOUNCE_START_USE_FREE
#error "Invalid ANNOUNCE_START_POLICY"
#endif

#if ANNOUNCE_INTERRUPT_POLICY != ANNOUNCE_INTERRUPT_STOP_ALL && ANNOUNCE_INTERRUPT_POLICY != ANNOUNCE_INTERRUPT_DROP_CHANNEL
#error "Invalid ANNOUNCE_INTERRUPT_POLICY"
#endif

#define MODE_MASK(mode)             (UINT32_C(1) << (mode))
#define NO_BUTTON                   (-1)
#define NO_OUTPUT                   (-1)

/* В C кнопка B_GGS из Python называется B_GGS1.
 * Привязка APB взята из Python: B_APB -> APB1, B_PRD -> APB2. */
typedef enum
{
    ALERT = 0, ACHTUNG, RECEIVE, GGS1, GGS2, APB1, APB2,
    ANNOUNCE, PHRASE, RECORD, 
    MODE_COUNT
} app_mode_t;

/* Выбранный режим общий для двух пультов. Бит RECEIVE в active_modes
 * показывает, открыт ли сейчас аудиотракт. */
typedef enum
{
    RECEIVE_AUTO = 0,
    RECEIVE_FORCED_ON,
    RECEIVE_FORCED_OFF
} receive_mode_t;

/* Удержание отслеживается на каждом пульте до отпускания ПРМ. */
typedef enum
{
    PRM_IDLE = 0,
    PRM_HELD_ALONE,
    PRM_HELD_IN_COMBO
} prm_hold_t;

/* Номера 0..7 одновременно служат постоянными адресами ячеек EEPROM. */
typedef enum
{
    VOLUME_RECEIVE  = 0,
    VOLUME_GGS1     = 1,
    VOLUME_GGS2     = 2,
    VOLUME_APB1     = 3,
    VOLUME_APB2     = 4,
    VOLUME_ANNOUNCE = 5,
    VOLUME_PHRASE_1 = 6,
    VOLUME_PHRASE_2 = 7,
    VOLUME_ALERT, VOLUME_ACHTUNG, VOLUME_COUNT
} volume_target_t;

/* Логические линии не зависят от нумерации отдельных микросхем. */
typedef enum
{
    TRANSMISSION_LINE_1,
    TRANSMISSION_LINE_2,
    TRANSMISSION_LINE_COUNT
} transmission_line_t;

typedef struct
{
    uint8_t mux_number;
    uint8_t relay_number;
    uint8_t amplifier_channel;
    uint8_t channel_mask;
    void (*start_bypass)(uint8_t hardware);
    void (*stop_bypass)(void);
    void (*start_i2s)(uint8_t hardware);
    void (*stop_i2s)(void);
} transmission_line_config_t;

static const transmission_line_config_t transmission_lines[TRANSMISSION_LINE_COUNT] =
{
    [TRANSMISSION_LINE_1] =
    {
        .mux_number = 1U,
        .relay_number = 0U,
        .amplifier_channel = 0U,
        .channel_mask = CHANNEL_1,
        .start_bypass = aic3104_line1rp_hprout_bypass,
        .stop_bypass = aic3104_line1rp_hprout_bypass_stop,
        .start_i2s = aic3104_i2s_hprout,
        .stop_i2s = aic3104_i2s_hprout_stop
    },
    [TRANSMISSION_LINE_2] =
    {
        .mux_number = 2U,
        .relay_number = 1U,
        .amplifier_channel = 1U,
        .channel_mask = CHANNEL_2,
        .start_bypass = aic3104_line1lp_hplout_bypass,
        .stop_bypass = aic3104_line1lp_hplout_bypass_stop,
        .start_i2s = aic3104_i2s_hplout,
        .stop_i2s = aic3104_i2s_hplout_stop
    }
};

typedef struct
{
    source_t source;
    bool is_holding;
    bool started_without_sd;
    uint32_t started_ms;
} mode_params_t;

typedef struct
{
    // состояние машины
    uint32_t active_modes;
    mode_params_t modes[MODE_COUNT];
    // кнопки trk и achtung
    bool last_achtung;
    bool last_trk;
    // Удержания bypass по пультам. Ноль означает отсутствие кнопки.
    struct {
        uint16_t down;      /* Последний ответ пульта, до окна комбинаций. */
        uint16_t first;     /* Первая кнопка, если оба LONG попали в одно окно. */
        uint16_t blocked;   /* После трёх кнопок ждём их отпускания. */
        uint16_t waiting;   /* Одиночный запрос на линию другого пульта. */
    } bypass_keys[2];
    // режим receive
    receive_mode_t receive_mode;
    prm_hold_t prm_hold[2];
    bool receive_start_failed;
    uint32_t receive_timeout_started_ms;
    // ANNOUNCE: выбор папок общий, удержания раздельные для двух пультов.
    uint8_t announce_folders;
    uint32_t announce_blink_started_ms;
    uint8_t announce_next[2]; /* В RAM, только для одиночных папок. */
    uint8_t announce_held[2];
    uint8_t announce_stop_on_release[2];
    uint8_t announce_stop_after_file;
    uint8_t announce_last_stop; /* Только для индикации последней отключённой папки. */
    announce_sequence_t auto_announce_sequence;
    audio_file_t auto_announce_file;
    bool auto_announce_waiting;
    uint32_t auto_announce_wait_started_ms;
    uint32_t auto_announce_wait_ms;
    uint8_t announce_channels;
    bool announce_audio_running;

    // режим фразы
    uint8_t phrase_number;
    int phrase_output;
    uint8_t phrase_channel;
    /* Кнопки, уже сработавшие при переходе из bypass. До отпускания, по пультам. */
    uint16_t phrase_consumed[2];
    // режим записи
    struct {
        uint16_t first; /* Маска первой кнопки, 0 — нет ожидания. */
        uint32_t started_ms;
    } record_short[2];
    bool unlock_record;
    uint32_t unlock_record_started_ms;
    int record_button;
    bool record_invalid;
    bool record_storage_locked;
    // громкость
    uint8_t volume[VOLUME_COUNT]; /* Код ослабления без D7. */
    struct {
        uint16_t held;              /* LONG до отпускания, раздельно по пультам. */
        volume_target_t target;     /* Для короткой вспышки между пределами. */
        uint16_t pulse_led;
        uint32_t pulse_ms;
    } volume_keys[2];
} app_runtime_t;

static const char *const mode_names[MODE_COUNT] = {
    "ALERT", "ACHTUNG", "RECEIVE", "GGS1", "GGS2", "APB1", "APB2",
    "ANNOUNCE", "PHRASE", "RECORD"
};
static const uint32_t mode_compatibility[MODE_COUNT] = {
    [ALERT] = 0U,
    [ACHTUNG] = 0U,
    [RECEIVE] = MODE_MASK(ANNOUNCE) | MODE_MASK(PHRASE),
    [GGS1] = MODE_MASK(GGS2) | MODE_MASK(APB2) | MODE_MASK(ANNOUNCE) | MODE_MASK(PHRASE),
    [GGS2] = MODE_MASK(GGS1) | MODE_MASK(APB1) | MODE_MASK(ANNOUNCE) | MODE_MASK(PHRASE),
    [APB1] = MODE_MASK(GGS2) | MODE_MASK(APB2) | MODE_MASK(ANNOUNCE) | MODE_MASK(PHRASE),
    [APB2] = MODE_MASK(GGS1) | MODE_MASK(APB1) | MODE_MASK(ANNOUNCE) | MODE_MASK(PHRASE),
    [ANNOUNCE] = MODE_MASK(RECEIVE) | MODE_MASK(GGS1) | MODE_MASK(GGS2) |
                 MODE_MASK(APB1) | MODE_MASK(APB2),
    [PHRASE] = MODE_MASK(RECEIVE) | MODE_MASK(GGS1) | MODE_MASK(GGS2) |
               MODE_MASK(APB1) | MODE_MASK(APB2),
    [RECORD] = 0U
};

// Пины с антидребезгом
typedef enum {
    DEBOUNCE_INPUT_ACHTUNG,
    DEBOUNCE_INPUT_TRK,
    DEBOUNCE_INPUT_COUNT
} debounce_input_t;

static pin_debounce_t debounced_pins[DEBOUNCE_INPUT_COUNT] = {
    [DEBOUNCE_INPUT_ACHTUNG] = {
        .port = GPIOC,
        .pin = LL_GPIO_PIN_15,
        .threshold = ACHTUNG_DEBOUNCE_THRESHOLD,
        .raw_state = 1,
        .state = 1
    },
    [DEBOUNCE_INPUT_TRK] = {
        .port = GPIOC,
        .pin = LL_GPIO_PIN_13,
        .threshold = TRK_DEBOUNCE_THRESHOLD,
        .raw_state = 1,
        .state = 1
     }
};

// Отсчитывает миллисекунды
volatile uint32_t uptime_ms = 0;

static app_runtime_t app;
static settings_t settings;

static void process_state_event(app_event_t event, source_t source, int button);
static void process_state_logic(void);
static void track_bypass_keys(const ButtonStatus *status);
static void process_achtung_button(void);
static void process_trk_button(void);
static void update_indication(void);
static void volume_init(void);
static void clear_record_unlock(const char *reason);
static uint16_t transmission_led_for_mode(app_mode_t mode);
static uint16_t phrase_led_mask(uint8_t number, app_mode_t output);

static void app_runtime_init(void)
{
    memset(&app, 0, sizeof(app));
    app.active_modes = INITIAL_ACTIVE_MODES;
    app.last_achtung = ACHTUNG_INITIAL_LEVEL;
    app.last_trk = TRK_INITIAL_LEVEL;
    app.receive_mode = RECEIVE_AUTO;
    app.record_button = NO_BUTTON;
    app.phrase_output = NO_OUTPUT;
    for (unsigned i = 0; i < MODE_COUNT; ++i)
        app.modes[i].source = OUTSOURCE;

}

/* Проверка интервала безопасна при переполнении uint32_t uptime_ms.
 * Обслуживание должно выполняться чаще полного оборота таймера (~49.7 суток). */
static bool interval_expired(uint32_t now, uint32_t started, uint32_t duration)
{
    return (uint32_t)(now - started) >= duration;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    app_runtime_init();
    button_combo_init(BUTTON_COMBO_TIMEOUT_MS);

    IWDG_Init();
    periph_init();
    fs_unit(true);
    settings = settings_read();
    app.record_storage_locked = !record_files_recover() && sd_is_available();
    tusb_init();
    printf("Firmware started v1.0\n");

    if (app.record_storage_locked)
    {
        tud_disconnect();
    }
    aic3104_init();
    aic3104_init_clocking();
    volume_init();


    i2s_dma_init();
    debounce_init(debounced_pins, DEBOUNCE_INPUT_COUNT, DEBOUNCE_PERIOD_MS);

    for (unsigned line = 0U; line < TRANSMISSION_LINE_COUNT; ++line)
    {
        mute_amplifier(transmission_lines[line].amplifier_channel);
    }

    while (1)
    {
        LedBlink_Update(uptime_ms);
        pin_polling();
        debounce_process(uptime_ms);
        if (!audio_playback_is_file_open() && !wav_recording_is_open())
            fs_poll(uptime_ms);
        process_achtung_button();
        process_trk_button();

        LedController_Update(uptime_ms);

        ButtonStatus button_status = LedController_GetButtons();
        track_bypass_keys(&button_status);
        process_button_combinations(&button_status, uptime_ms);

        process_state_logic();
        update_indication();
        tud_task();
        
        IWDT_Feed();
    }
}

// Инициализация переиферии
void periph_init(void)
{
    /* Отладочный журнал и системное тактирование. */
    SEGGER_RTT_Init();
    SEGGER_RTT_SetFlagsUpBuffer(0, SEGGER_RTT_MODE_NO_BLOCK_SKIP);

    Clock_Init();
    SystemCoreClockUpdate();
    SysTick_Config(SystemCoreClock / 1000);

    /* Порты, прерывания и интерфейсы периферии. */
    GPIO_Init();
    NVIC_Init();

    LedController_Init();
    LedBlink_Init();
    i2c_init();

    /* Счётчик измерения производительности. */
    perf_counter_init();
}

static bool remote_source(source_t source)
{
    return source == REMOTE_1 || source == REMOTE_2;
}

static const transmission_line_config_t *transmission_line_for_mode(app_mode_t mode)
{
    switch (mode)
    {
        case GGS1:
        case APB1:
            return &transmission_lines[TRANSMISSION_LINE_1];

        case GGS2:
        case APB2:
            return &transmission_lines[TRANSMISSION_LINE_2];

        default:
            return NULL;
    }
}

static relay_port_t transmission_relay_for_mode(app_mode_t mode)
{
    return mode == GGS1 || mode == GGS2 ? GGS : APB;
}

static bool mode_is_active(app_mode_t mode)
{
    return (app.active_modes & MODE_MASK(mode)) != 0U;
}

static bool modes_are_compatible(app_mode_t first, app_mode_t second)
{
    return (mode_compatibility[first] & MODE_MASK(second)) != 0U &&
           (mode_compatibility[second] & MODE_MASK(first)) != 0U;
}

/* Только действия входа/выхода. Условия допуска находятся в диспетчере. */
static void activate_mode(app_mode_t mode, source_t source, bool is_holding)
{
    app.record_short[0].first = app.record_short[1].first = 0U;
    if (app.unlock_record && mode != RECORD)
        clear_record_unlock("mode started");

    app.modes[mode] = (mode_params_t){.source = source, .is_holding = is_holding};
    app.active_modes |= MODE_MASK(mode);
    printf("START %s: source=%u holding=%u\r\n", mode_names[mode],
           (unsigned)source, (unsigned)is_holding);
}

/* Секунда индикации нужна только при заведомо недоступной карте на входе. */
static void activate_file_mode(app_mode_t mode, source_t source, bool is_holding)
{
    activate_mode(mode, source, is_holding);
    app.modes[mode].started_without_sd = !sd_is_available();
    app.modes[mode].started_ms = uptime_ms;
}

static bool sd_minimum_active(app_mode_t mode)
{
    return app.modes[mode].started_without_sd &&
           !interval_expired(uptime_ms, app.modes[mode].started_ms, SD_MISSING_MODE_TIME_MS);
}

static handler_responce_t process_without_sd(app_mode_t mode)
{
    return sd_minimum_active(mode) ? HANDLER_PROCESSING : HANDLER_FINISHED;
}

static void deactivate_mode(app_mode_t mode)
{
    app.active_modes &= ~MODE_MASK(mode);
    app.modes[mode] = (mode_params_t){.source = OUTSOURCE};
    printf("END %s\r\n", mode_names[mode]);
}

/* Базовая шкала должна помещаться в 0..117. Дополнительное ослабление
 * может вывести часть ступеней в Mute, поэтому проверяется отдельно. */
#if VOLUME_ALL_MINUS > 0 || VOLUME_OPER_MINUS > 0
#error "Volume offsets must be zero or negative"
#endif
#if VOLUME_STEP_DB < 1 || VOLUME_STEP_DB > 58 || \
    VOLUME_STEP_COUNT < 1 || VOLUME_STEP_COUNT > 58 || \
    VOLUME_FILE_BASE_DB > 0 || VOLUME_FILE_BASE_DB < -58 || \
    VOLUME_OPER_BYPASS_BASE_DB > 0 || VOLUME_OPER_BYPASS_BASE_DB < -58 || \
    VOLUME_OPER_FILE_BASE_DB > 0 || VOLUME_OPER_FILE_BASE_DB < -58
#error "Invalid volume settings"
#endif
#if (2 * VOLUME_STEP_DB * VOLUME_STEP_COUNT) > AIC3104_VOLUME_MAX_CODE || \
    (2 * (VOLUME_STEP_DB * VOLUME_STEP_COUNT - VOLUME_FILE_BASE_DB)) > AIC3104_VOLUME_MAX_CODE || \
    (2 * (VOLUME_STEP_DB * VOLUME_STEP_COUNT - VOLUME_OPER_BYPASS_BASE_DB)) > AIC3104_VOLUME_MAX_CODE || \
    (2 * (VOLUME_STEP_DB * VOLUME_STEP_COUNT - VOLUME_OPER_FILE_BASE_DB)) > AIC3104_VOLUME_MAX_CODE
#error "Volume range exceeds codec non-mute codes 0..117"
#endif
#if PHRASE_VOLUME_POLICY != 0 && PHRASE_VOLUME_POLICY != 1
#error "PHRASE_VOLUME_POLICY must be 0 or 1"
#endif

/* Номинально один код соответствует 0,5 дБ. База BYPASS равна 0 дБ. */
#define VOLUME_STEP_CODE       (VOLUME_STEP_DB * 2)
#define VOLUME_RANGE_CODE      (VOLUME_STEP_CODE * VOLUME_STEP_COUNT)
#define VOLUME_FILE_BASE_CODE  (-VOLUME_FILE_BASE_DB * 2)

#if VOLUME_STEP_CODE != 4 || VOLUME_STEP_COUNT != 15
#error "Volume control requires 16 levels spaced by 4 register codes"
#endif

static bool volume_is_file(volume_target_t target)
{
    return target == VOLUME_ANNOUNCE ||
           target == VOLUME_PHRASE_1 || target == VOLUME_PHRASE_2 ||
           target == VOLUME_ALERT || target == VOLUME_ACHTUNG;
}

/* Смещение только на выходе. Не приводим сумму к uint8_t до проверки:
 * даже при большом ослаблении код не должен переполниться и вернуть звук. */
static uint8_t output_volume_code(int code, int minus_db)
{
    const int64_t shifted = (int64_t)code - 2LL * minus_db;
    return shifted > AIC3104_VOLUME_MAX_CODE ? AIC3104_VOLUME_MUTE_CODE
                                             : (uint8_t)shifted;
}

/* ОПЕР: сохраняем шаг 4 кода на всех 16 уровнях без коррекции по дБ.
 * Код фразы уже включает базу файла. Заменяем её базой ОПЕР только
 * при выводе в регистр, формат данных EEPROM остаётся прежним. */
static uint8_t oper_volume_code(uint8_t code, bool file_playback)
{
    const int base_code = -2 * (file_playback ? VOLUME_OPER_FILE_BASE_DB
                                             : VOLUME_OPER_BYPASS_BASE_DB);
    const int offset = (int)code - (file_playback ? VOLUME_FILE_BASE_CODE : 0);
    return output_volume_code(base_code + offset, VOLUME_OPER_MINUS);
}

/* Проценты -> целые дБ -> аппаратный код ослабления. */
static uint8_t volume_percent_to_code(uint8_t percent, bool file_playback)
{
    int db;

    if (percent >= 50)
        db = ((int)percent - 100 + (percent >= 100 ? 2 : -2)) / 5;
    else
        db = -10 - ((VOLUME_STEP_DB * VOLUME_STEP_COUNT - 10) *
                    (50 - percent) + 25) / 50;

    if (file_playback)
        db += VOLUME_FILE_BASE_DB;

    if (db > 0)
        db = 0;

    return (uint8_t)(-db * 2);
}

#if EEPROM_CELL_COUNT < 8
#error "Volume settings require EEPROM cells 0..7"
#endif

static void volume_init(void)
{
    const bool ready = EEPROM_Init() == EEPROM_OK;
    if (!ready) printf("EEPROM INIT ERROR\r\n");

    for (unsigned i = 0; i < VOLUME_ALERT; ++i)
    {
        const uint32_t base = volume_is_file((volume_target_t)i) ? VOLUME_FILE_BASE_CODE : 0U;
        uint32_t code;
        app.volume[i] = (uint8_t)(base + VOLUME_RANGE_CODE);
#if PHRASE_VOLUME_POLICY == 0
        /* Для фраз используется громкость канала. */
        if (i == VOLUME_PHRASE_1 || i == VOLUME_PHRASE_2) continue;
#endif
        if (!ready) continue;
        EEPROM_Status_t status = EEPROM_Read((uint16_t)i, &code);
        if (status == EEPROM_EMPTY) continue;
        /* Проверяем все 32 бита до приведения к коду AIC3104. */
        if (status == EEPROM_OK && code >= base && code <= base + VOLUME_RANGE_CODE &&
            (code - base) % VOLUME_STEP_CODE == 0U)
            app.volume[i] = (uint8_t)code;
        else
            printf("EEPROM INVALID VOLUME: target=%u\r\n", i);
    }

    /* Обе аварийные громкости по-прежнему задаются через settings. */
    app.volume[VOLUME_ALERT] = volume_percent_to_code(settings.alarm_volume, true);
    app.volume[VOLUME_ACHTUNG] = volume_percent_to_code(settings.fire_volume, true);
}

static bool playback_line_enabled(const transmission_line_config_t *line, uint8_t channels)
{
    return (channels & line->channel_mask) != 0U;
}

static void playback_set_amplifiers(uint8_t channels, bool enabled)
{
    for (unsigned i = 0U; i < TRANSMISSION_LINE_COUNT; ++i)
    {
        const transmission_line_config_t *line = &transmission_lines[i];

        if (playback_line_enabled(line, channels))
        {
            if (enabled)
            {
                unmute_amplifiers(line->amplifier_channel);
            }
            else
            {
                mute_amplifier(line->amplifier_channel);
            }
        }
    }
}

/* hardware используется только при enabled == true; при остановке передаём 0U. */
static void playback_set_i2s(uint8_t channels, bool enabled, uint8_t hardware)
{
    for (unsigned i = 0U; i < TRANSMISSION_LINE_COUNT; ++i)
    {
        const transmission_line_config_t *line = &transmission_lines[i];

        if (playback_line_enabled(line, channels))
        {
            if (enabled)
            {
                line->start_i2s(output_volume_code(hardware, VOLUME_ALL_MINUS));
            }
            else
            {
                line->stop_i2s();
            }
        }
    }
}

/* Потерянная карта уже снята с регистрации. USB в этом случае сообщает
 * об отсутствии носителя. Блокируем только доступ к незакрытым файлам. */
static void restore_usb(bool unresolved)
{
    app.record_storage_locked = sd_is_available() && unresolved;
    if (app.record_storage_locked)
        printf("SD: unresolved file state, USB remains disconnected\r\n");
    else
        tud_connect();
}

static void playback_restore_usb(void)
{
    restore_usb(app.record_storage_locked || audio_playback_is_file_open());
}

static void playback_start_mode(
    app_mode_t mode,
    source_t source,
    uint8_t channels,
    const char *filename,
    uint8_t hardware
)
{
    /* Тревога всегда занимает реальный тракт, даже без SD. */
    bool use_file = sd_is_available() && !app.record_storage_locked &&
                    filename != NULL && filename[0] != '\0';
    if (use_file) tud_disconnect();

    for (unsigned i = 0U; i < TRANSMISSION_LINE_COUNT; ++i)
    {
        const transmission_line_config_t *line = &transmission_lines[i];
        if (playback_line_enabled(line, channels))
            swich_relay(line->relay_number, GGS);
    }

    playback_set_amplifiers(channels, false);
    aic3104_soft_reset();
    aic3104_init_clocking();
    playback_set_i2s(channels, true, hardware);

    FRESULT result = audio_playback_start_siren(use_file ? filename : NULL);
    if (result != FR_OK)
    {
        printf("%s START ERROR: %d\r\n", mode_names[mode], (int)result);
        playback_set_i2s(channels, false, 0U);
        playback_restore_usb();
        return;
    }

    if (use_file && !audio_playback_is_file_open()) playback_restore_usb();
    playback_set_amplifiers(channels, true);
    activate_mode(mode, source, false);
}

static void playback_end_mode(app_mode_t mode, uint8_t channels)
{
    playback_set_amplifiers(channels, false);

    if (audio_playback_is_active() || audio_playback_is_file_open())
    {
        FRESULT result = audio_playback_stop();

        if (result != FR_OK)
        {
            printf("%s STOP ERROR: %d\r\n", mode_names[mode], (int)result);
        }
    }

    playback_set_i2s(channels, false, 0U);
    deactivate_mode(mode);
    playback_restore_usb();
}

static void start_alert(source_t source)
{
    playback_start_mode(ALERT, source, ALERT_CHANNELS, settings.alarm_file,
                        app.volume[VOLUME_ALERT]);
}

static void end_alert(void)
{
    playback_end_mode(ALERT, ALERT_CHANNELS);
}

static void start_achtung(void)
{
    playback_start_mode(ACHTUNG, OUTSOURCE, ACHTUNG_CHANNELS, settings.fire_file,
                        app.volume[VOLUME_ACHTUNG]);
}

static void end_achtung(void)
{
    playback_end_mode(ACHTUNG, ACHTUNG_CHANNELS);
}

static bool receive_requested(void)
{
    return app.receive_mode == RECEIVE_FORCED_ON ||
           (app.receive_mode == RECEIVE_AUTO && !app.last_trk);
}

static void start_receive(void)
{
    mute_oper();
    /* Third physical input: X2 (X0/X1 are the two remotes). */
    switch_mux(SIG_TRK);
    const uint8_t hardware = oper_volume_code(app.volume[VOLUME_RECEIVE], false);
    if (!aic3104_line1lp_right_lop_bypass(hardware))
    {
        /* Повторяем настройку только по новой команде или сигналу TRK. */
        app.receive_start_failed = true;
        printf("RECEIVE: codec setup failed\r\n");
        return;
    }
    /* Источник звука — TRK. Тракт общий для обоих пультов. */
    activate_mode(RECEIVE, OUTSOURCE, false);
    unmute_oper();
}

static void end_receive(void)
{
    mute_oper();
    aic3104_line1lp_right_lop_bypass_stop();
    deactivate_mode(RECEIVE);
    app.receive_timeout_started_ms = 0U;
}

static volume_target_t transmission_volume_target(app_mode_t mode)
{
    switch (mode)
    {
        case GGS1: return VOLUME_GGS1;
        case GGS2: return VOLUME_GGS2;
        case APB1: return VOLUME_APB1;
        default: return VOLUME_APB2; /* Вызывается только для ГГС/АПБ. */
    }
}


static uint16_t transmission_led_for_mode(app_mode_t mode)
{
    switch (mode)
    {
        case GGS1: return LED_GGS1;
        case GGS2: return LED_GGS2;
        case APB1: return LED_APB;
        case APB2: return LED_PRD;
        default:   return 0U;
    }
}
static void start_transmission(app_mode_t mode, source_t source)
{
    const transmission_line_config_t *line = transmission_line_for_mode(mode);

    mux_channel_t input = source == REMOTE_1 ? MUX_CHANNEL_X0 : MUX_CHANNEL_X1;

    mux_select(line->mux_number, input);
    swich_relay(line->relay_number, transmission_relay_for_mode(mode));
    const uint8_t code = app.volume[transmission_volume_target(mode)];
    line->start_bypass(output_volume_code(code, VOLUME_ALL_MINUS));
    unmute_amplifiers(line->amplifier_channel);

    activate_mode(mode, source, true);
}

#define BYPASS_LINE_1_KEYS ((1U << B_GGS1) | (1U << B_APB))
#define BYPASS_LINE_2_KEYS ((1U << B_GGS2) | (1U << B_PRD))

static uint16_t bypass_line_keys(app_mode_t mode)
{
    return transmission_line_for_mode(mode)->channel_mask == CHANNEL_1
        ? BYPASS_LINE_1_KEYS : BYPASS_LINE_2_KEYS;
}

static void end_transmission(app_mode_t mode)
{
    /* Фраза и тревога также завершают bypass, но без передачи владения. */
    for (unsigned i = 0; i < 2U; ++i)
        app.bypass_keys[i].waiting &= (uint16_t)~bypass_line_keys(mode);

    const transmission_line_config_t *line = transmission_line_for_mode(mode);

    line->stop_bypass();
    mute_amplifier(line->amplifier_channel);

    deactivate_mode(mode);
}
static uint8_t announce_folder_bit(int button)
{
    return button == B_F1 ? ANNOUNCE_F1_MASK : ANNOUNCE_F2_MASK;
}

/* При смене набора папок начинаем с первого файла. Только одиночный
 * запуск по LONG использует позицию последнего успешного старта. */
static void set_announce_folders(uint8_t folders, bool resume)
{
    uint8_t changed = app.announce_folders ^ folders;
    if (changed) app.announce_blink_started_ms = uptime_ms;
    app.announce_folders = folders;
    app.announce_stop_after_file &= folders;
    app.announce_last_stop &= app.announce_stop_after_file;
    for (unsigned p = 0U; p < 2U; ++p)
    {
        app.announce_held[p] &= (uint8_t)~changed;
        app.announce_stop_on_release[p] &= (uint8_t)~changed;
    }
    app.auto_announce_waiting = false;
    if (!folders) return;

    announce_folder_t folder = ANNOUNCE_FOLDER_BOTH;
    if (folders == ANNOUNCE_F1_MASK) folder = ANNOUNCE_FOLDER_1;
    if (folders == ANNOUNCE_F2_MASK) folder = ANNOUNCE_FOLDER_2;
    announce_sequence_reset(&app.auto_announce_sequence, folder, ANNOUNCE3_ORDER, true);
    if (resume && folder != ANNOUNCE_FOLDER_BOTH)
    {
        unsigned i = folder == ANNOUNCE_FOLDER_1 ? 0U : 1U;
        if (app.announce_next[i] != 0U)
            app.auto_announce_sequence.next_number[i] = app.announce_next[i];
    }
}

static void start_auto_announce_delay(void)
{
    app.auto_announce_waiting = true;
    app.auto_announce_wait_started_ms = uptime_ms;
    app.auto_announce_wait_ms = (uint32_t)app.auto_announce_file.delay * 1000U;
}

static void stop_announce_audio(void)
{
    playback_set_amplifiers(app.announce_channels, false);

    if (audio_playback_is_active() || audio_playback_is_file_open())
    {
        FRESULT result = audio_playback_stop();

        if (result != FR_OK)
        {
            printf("ANNOUNCE STOP ERROR: %d\r\n", (int)result);
        }
    }

    playback_set_i2s(app.announce_channels, false, 0U);
    app.announce_audio_running = false;
}

static FRESULT play_announce_file(const audio_file_t *file, uint8_t channels)
{
    playback_set_amplifiers(channels, false);

    for (unsigned i = 0U; i < TRANSMISSION_LINE_COUNT; ++i)
    {
        const transmission_line_config_t *line = &transmission_lines[i];

        if (playback_line_enabled(line, channels))
        {
            swich_relay(line->relay_number, GGS);
        }
    }

    /* Не сбрасываем кодек: соседний канал может передавать звук через bypass. */
    playback_set_i2s(channels, true, app.volume[VOLUME_ANNOUNCE]);

    FRESULT result = audio_playback_start(file->pathfile);

    if (result != FR_OK)
    {
        if (audio_playback_is_active() || audio_playback_is_file_open())
        {
            FRESULT stop_result = audio_playback_stop();

            if (stop_result != FR_OK)
            {
                printf("ANNOUNCE STOP ERROR: %d\r\n", (int)stop_result);
            }
        }

        playback_set_i2s(channels, false, 0U);
        printf("ANNOUNCE PLAYBACK ERROR: %s (%d)\r\n", file->pathfile, (int)result);
        return result;
    }

    app.announce_audio_running = true;
    playback_set_amplifiers(channels, true);
    printf("ANNOUNCE PLAYBACK START: %s\r\n", file->pathfile);
    return FR_OK;
}

static uint16_t announce_led_mask(uint8_t channels)
{
    uint16_t mask = 0U;
    if (channels & CHANNEL_1) mask |= LED_GGS1;
    if (channels & CHANNEL_2) mask |= LED_GGS2;
    return mask;
}

static void end_announce(void)
{
    bool silent = app.modes[ANNOUNCE].started_without_sd;
    if (!silent) stop_announce_audio();
    deactivate_mode(ANNOUNCE);
    app.announce_channels = 0U;
    if (!silent) playback_restore_usb();

    /* Завершение, ошибка и вытеснение одинаково завершают текущий файл. */
    if (silent || !sd_is_available())
        set_announce_folders(0U, false);
    else if (app.announce_stop_after_file)
        set_announce_folders(app.announce_folders & ~app.announce_stop_after_file, false);

    if (app.announce_folders) start_auto_announce_delay();
}

static void set_announce_channels(uint8_t channels)
{
    if (app.modes[ANNOUNCE].started_without_sd)
    {
        app.announce_channels = channels;
        return;
    }

    uint8_t removed = (uint8_t)(app.announce_channels & (uint8_t)~channels);

    playback_set_amplifiers(removed, false);

    if (app.announce_audio_running)
    {
        playback_set_i2s(removed, false, 0U);
    }

    /* Декодирование и воспроизведение на оставшихся каналах не прерываются. */
    app.announce_channels = channels;
    printf("ANNOUNCE: channels=%u\r\n", (unsigned)channels);
}

static uint16_t phrase_led_mask(uint8_t number, app_mode_t output)
{
    uint16_t mask = number == 1U ? LED_F1 : LED_F2;

    if (output == RECEIVE)
        mask |= LED_PRM;
    else
        mask |= transmission_led_for_mode(output);

    return mask;
}

static volume_target_t phrase_volume_target(uint8_t number, app_mode_t output)
{
#if PHRASE_VOLUME_POLICY == 1
    (void)output;
    return number == 1U ? VOLUME_PHRASE_1 : VOLUME_PHRASE_2;
#else
    (void)number;
    return output == RECEIVE ? VOLUME_RECEIVE : transmission_volume_target(output);
#endif
}

static bool start_phrase(source_t source, uint8_t number, app_mode_t output,
                         uint8_t channel, bool from_bypass)
{
    if (number != 1U && number != 2U) return false;
    bool oper = channel == CHANNEL_PRM;
    const transmission_line_config_t *line = transmission_line_for_mode(output);

    if (oper)
    {
        if (output != RECEIVE) return false;
    }
    else if (line == NULL || line->channel_mask != channel) return false;

    const bool available = sd_is_available();
    if (from_bypass && !available) return false;
    if (available)
    {
        if (app.record_storage_locked) return false;

        const char *filename = record_files[number - 1U].filename;
        uint8_t hardware = app.volume[phrase_volume_target(number, output)];
#if PHRASE_VOLUME_POLICY == 0
        hardware += VOLUME_FILE_BASE_CODE;
#endif

        tud_disconnect();

        if (oper)
        {
            mute_oper();

            if (!aic3104_i2s_right_lop(oper_volume_code(hardware, true)))
            {
                printf("PHRASE OPER: codec setup failed\r\n");
                playback_restore_usb();
                return false;
            }
        }
        else
        {
            if (from_bypass)
            {
                /* Направление реле не меняется. Останавливаем только свою линию. */
                end_transmission(output);
            }
            else
            {
                mute_amplifier(line->amplifier_channel);
                swich_relay(line->relay_number, transmission_relay_for_mode(output));
            }
            line->start_i2s(output_volume_code(hardware, VOLUME_ALL_MINUS));
        }

        FRESULT result = audio_playback_start(filename);

        if (result != FR_OK)
        {
            printf("PHRASE START ERROR: %s (%d)\r\n", filename, (int)result);
            if (audio_playback_is_file_open()) audio_playback_stop();

            if (oper) aic3104_i2s_right_lop_stop();
            else line->stop_i2s();

            playback_restore_usb();
            /* Файл не запустился: возвращаем ещё удерживаемую передачу. */
            if (from_bypass) start_transmission(output, source);
            return false;
        }

        if (oper) unmute_oper();
        else unmute_amplifiers(line->amplifier_channel);
        printf("PHRASE START: %s, output=%s\r\n", filename, oper ? "OPER" : mode_names[output]);
    }

    app.phrase_number = number;
    app.phrase_output = (int)output;
    app.phrase_channel = channel;
    activate_mode(PHRASE, source, false);
    app.modes[PHRASE].started_without_sd = !available;
    app.modes[PHRASE].started_ms = uptime_ms;
    return true;
}
static void end_phrase(void)
{
    if (!app.modes[PHRASE].started_without_sd && app.phrase_output != NO_OUTPUT)
    {
        bool oper = app.phrase_channel == CHANNEL_PRM;
        const transmission_line_config_t *line = transmission_line_for_mode((app_mode_t)app.phrase_output);

        if (oper || line != NULL)
        {
            if (oper) mute_oper();
            else mute_amplifier(line->amplifier_channel);

            FRESULT result = audio_playback_stop();

            if (result != FR_OK)
            {
                printf("PHRASE STOP ERROR: %d\r\n", (int)result);
            }

            if (oper) aic3104_i2s_right_lop_stop();
            else line->stop_i2s();

            playback_restore_usb();
        }
    }

    deactivate_mode(PHRASE);
    app.phrase_number = 0U;
    app.phrase_output = NO_OUTPUT;
    app.phrase_channel = 0U;
}
static void enable_record_unlock(void)
{
    app.record_short[0].first = app.record_short[1].first = 0U;
    app.unlock_record = true;
    app.unlock_record_started_ms = uptime_ms;

    printf("UNLOCK_RECORD: on\r\n");
}
static void clear_record_unlock(const char *reason)
{
    app.unlock_record = false;
    app.unlock_record_started_ms = 0U;

    printf("UNLOCK_RECORD: %s\r\n", reason);
}

static const record_file_paths_t *record_paths_for_button(int button)
{
    if (button == B_F1) return &record_files[0];
    if (button == B_F2) return &record_files[1];
    return NULL;
}

static bool start_record(source_t source, int button)
{
    const record_file_paths_t *paths = record_paths_for_button(button);
    bool available = sd_is_available();
    if (paths == NULL || (available && app.record_storage_locked)) return false;

    clear_record_unlock("consumed");
    if (available)
    {
        tud_disconnect();
        FRESULT result = record_recover_file(paths);
        if (result != FR_OK)
        {
            printf("RECORD RECOVERY ERROR: %d\r\n", (int)result);
            restore_usb(true);
            return false;
        }

        mux_channel_t input = source == REMOTE_1 ? MUX_CHANNEL_X0 : MUX_CHANNEL_X1;
        playback_set_amplifiers(CHANNEL_1 | CHANNEL_2, false);
        mux_select(2U, input);
        aic3104_soft_reset();
        aic3104_init_clocking();
        aic3104_line1lp_i2s();

        result = wav_recording_start(paths->temporary);
        if (result != FR_OK)
        {
            printf("RECORD START ERROR: %s (%d)\r\n", paths->temporary, (int)result);
            bool unresolved = wav_recording_is_open();
            if (!unresolved && sd_is_available())
                unresolved = record_discard_file(paths) != FR_OK;
            restore_usb(unresolved);
            return false;
        }
        printf("RECORD START: %s\r\n", paths->temporary);
    }

    app.record_button = button;
    app.record_invalid = false;
    activate_file_mode(RECORD, source, true);
    return true;
}

static void invalidate_record(void)
{

#if PHRASE_VOLUME_POLICY == 1
    app.record_invalid = true;
    printf("RECORD: invalid\r\n");
#endif

}

static void end_record(bool invalid)
{
    if (!app.modes[RECORD].started_without_sd)
    {
        const record_file_paths_t *paths = record_paths_for_button(app.record_button);
        invalid = invalid || !sd_is_available();
        FRESULT result = invalid ? wav_recording_abort() : wav_recording_end();
        if (result != FR_OK)
        {
            invalid = true;
            printf("RECORD END ERROR: %d\r\n", (int)result);
        }

        bool unresolved = wav_recording_is_open() || paths == NULL;
        if (!unresolved && sd_is_available())
        {
            result = record_finish_file(paths, &invalid);
            unresolved = result != FR_OK;
            if (unresolved) printf("RECORD FILE ERROR: %d\r\n", (int)result);
        }
        restore_usb(unresolved);
        printf("RECORD END: button=%d invalid=%u\r\n", app.record_button, (unsigned)invalid);
    }

    deactivate_mode(RECORD);
    app.record_button = NO_BUTTON;
    app.record_invalid = false;
}

/* Только маршруты выбранного владельца.
 * В независимой политике громкость фразы в RECORD сохраняется без изменения тракта. */
static uint8_t volume_routes(volume_target_t target)
{
    switch (target)
    {
        case VOLUME_RECEIVE:
            return mode_is_active(RECEIVE) ? AIC3104_VOLUME_RECEIVE : 0U;
        case VOLUME_GGS1: case VOLUME_APB1: return AIC3104_VOLUME_BYPASS_1;
        case VOLUME_GGS2: case VOLUME_APB2: return AIC3104_VOLUME_BYPASS_2;
        case VOLUME_ANNOUNCE:
            if (!app.announce_audio_running) return 0U;
            return ((app.announce_channels & CHANNEL_1) ? AIC3104_VOLUME_I2S_1 : 0U) |
                   ((app.announce_channels & CHANNEL_2) ? AIC3104_VOLUME_I2S_2 : 0U);
        default: return 0U;
    }
}

/* Общие правила выбора канала для регулировки и индикации.
 * VOLUME_COUNT означает, что для этой кнопки сейчас нет регулировки. */
static volume_target_t volume_target_for_button(source_t source, int button)
{
    if (!remote_source(source) || mode_is_active(ALERT) || mode_is_active(ACHTUNG))
        return VOLUME_COUNT;

    app_mode_t mode;
    volume_target_t target;
    switch (button)
    {
        case NO_BUTTON:
            /* В AUTO без TRK одиночные +/− не меняют сохранённый уровень. */
            if (app.receive_mode == RECEIVE_AUTO && !mode_is_active(RECEIVE))
                return VOLUME_COUNT;
            return VOLUME_RECEIVE;
        case B_PRM:
            return VOLUME_RECEIVE;
        case B_GGS1: mode = GGS1; target = VOLUME_GGS1; break;
        case B_GGS2: mode = GGS2; target = VOLUME_GGS2; break;
        case B_APB:  mode = APB1; target = VOLUME_APB1; break;
        case B_PRD:  mode = APB2; target = VOLUME_APB2; break;
        case B_F1:
        case B_F2:
            if (mode_is_active(RECORD))
            {
#if PHRASE_VOLUME_POLICY == 1
                if (button != app.record_button) return VOLUME_COUNT;
                mode = RECORD;
                target = button == B_F1 ? VOLUME_PHRASE_1 : VOLUME_PHRASE_2;
#else
                return VOLUME_COUNT;
#endif
            }
            else
            {
                /* Громкость доступна и в паузе, и до отпускания второго LONG. */
                unsigned p = source == REMOTE_1 ? 0U : 1U;
                return (app.announce_held[p] & announce_folder_bit(button))
                    ? VOLUME_ANNOUNCE : VOLUME_COUNT;
            }
            break;
        default: return VOLUME_COUNT;
    }

    if (!mode_is_active(mode) || app.modes[mode].source != source ||
        !app.modes[mode].is_holding)
        return VOLUME_COUNT;
    return target;
}

static int volume_base_code(volume_target_t target)
{
    return volume_is_file(target) ? VOLUME_FILE_BASE_CODE : 0;
}

static void change_volume(volume_target_t target, bool increase, source_t source)
{
    if (target == VOLUME_ALERT || target == VOLUME_ACHTUNG)
        return;

    int min_code = volume_base_code(target);
    int max_code = min_code + VOLUME_RANGE_CODE;
    int next = app.volume[target];

    next += increase ? -VOLUME_STEP_CODE : VOLUME_STEP_CODE;

    if (next < min_code) next = min_code;
    if (next > max_code) next = max_code;

    if (next == app.volume[target]) return;

    uint8_t routes = volume_routes(target);
    const uint8_t hardware = target == VOLUME_RECEIVE
                             ? oper_volume_code((uint8_t)next, false)
                             : output_volume_code(next, VOLUME_ALL_MINUS);
    if (routes != 0U && !aic3104_apply_volume(routes, hardware))
    {
        printf("VOLUME ERROR: target=%u\r\n", (unsigned)target);
        return;
    }
    app.volume[target] = (uint8_t)next;
    /* На границах update_remote_indication() включает быстрое мигание. */
    unsigned index = source == REMOTE_1 ? 0U : 1U;
    app.volume_keys[index].target = target;
    app.volume_keys[index].pulse_ms = uptime_ms;
    app.volume_keys[index].pulse_led = (next == min_code || next == max_code)
        ? 0U : (increase ? LED_PLUS : LED_MINUS);
    /* При ошибке Flash оставляем уже применённую громкость до выключения. */
    if (EEPROM_Write((uint16_t)target, (uint32_t)next) != EEPROM_OK)
        printf("EEPROM WRITE ERROR: target=%u\r\n", (unsigned)target);
    printf("VOLUME: target=%u code=%u hardware=%u%s\r\n",
           (unsigned)target, (unsigned)next, (unsigned)hardware,
           hardware == AIC3104_VOLUME_MUTE_CODE ? " MUTE" : "");
}

/* Периодические обработчики не содержат блокирующих ожиданий. */
static handler_responce_t process_siren(void)
{
    bool had_file = audio_playback_is_file_open();
    /* Короткий файл может повторяться из кэша FatFs. Проверяем SD между
     * синхронными чтениями с тем же периодом, что и в простое. */
    if (had_file) fs_poll(uptime_ms);
    FRESULT result = audio_playback_task();
    if (result != FR_OK)
    {
        printf("SIREN PLAYBACK ERROR: %d\r\n", (int)result);
        return HANDLER_ERROR;
    }

    /* После переключения на синтез карта плееру больше не нужна. */
    if (had_file && !audio_playback_is_file_open()) playback_restore_usb();
    return HANDLER_PROCESSING;
}

static handler_responce_t process_record(void)
{
    if (app.modes[RECORD].started_without_sd) return process_without_sd(RECORD);

    FRESULT result = wav_recording_task();

    if (result != FR_OK)
    {
        printf("RECORD TASK ERROR: %d\r\n", (int)result);
        return HANDLER_ERROR;
    }

    return HANDLER_PROCESSING;
}
static handler_responce_t process_announce(void)
{
    FRESULT result = audio_playback_task();

    if (result != FR_OK)
    {
        printf("ANNOUNCE PLAYBACK ERROR: %d\r\n", (int)result);
        return HANDLER_ERROR;
    }

    return audio_playback_is_active() ? HANDLER_PROCESSING : HANDLER_FINISHED;
}

static handler_responce_t process_phrase(void)
{
    if (app.modes[PHRASE].started_without_sd) return process_without_sd(PHRASE);

    FRESULT result = audio_playback_task();

    if (result != FR_OK)
    {
        printf("PHRASE PLAYBACK ERROR: %d\r\n", (int)result);
        return HANDLER_ERROR;
    }

    return audio_playback_is_active() ? HANDLER_PROCESSING : HANDLER_FINISHED;
}
static handler_responce_t process_record_unlock(void)
{
    return interval_expired(uptime_ms, app.unlock_record_started_ms, UNLOCK_RECORD_TIMEOUT_MS)
           ? HANDLER_FINISHED : HANDLER_PROCESSING;
}
static handler_responce_t process_auto_announce(void)
{
    if (app.record_storage_locked) return HANDLER_FINISHED;

    if (mode_is_active(ANNOUNCE)) return HANDLER_FINISHED;

    if (app.auto_announce_waiting)
    {
        if (!interval_expired(uptime_ms, app.auto_announce_wait_started_ms, app.auto_announce_wait_ms))
        {
            return HANDLER_FINISHED;
        }

        app.auto_announce_waiting = false;
    }

    return announce_sequence_next(&app.auto_announce_sequence, &app.auto_announce_file)
        ? HANDLER_PROCESSING : HANDLER_ERROR;
}

/* NO_EVENT возвращает в AUTO только после отдельного удержания ПРМ
 * на том же пульте. ПРМ вместе с +/− меняет только громкость. */
static void process_prm_combo(FlushContext context)
{
    if (!remote_source(context.source)) return;
    prm_hold_t *hold = &app.prm_hold[context.source == REMOTE_1 ? 0 : 1];

    if (context_has(context, B_PRM, LONG_EVENT))
    {
        /* Повторный LONG_EVENT после отпускания +/− всё ещё часть комбинации. */
        if (context.count > 1U) *hold = PRM_HELD_IN_COMBO;
        else if (*hold == PRM_IDLE) *hold = PRM_HELD_ALONE;
    }
    else if (context_has(context, B_PRM, NO_EVENT))
    {
        if (*hold == PRM_HELD_ALONE)
            process_state_event(RECEIVE_SET_AUTO, context.source, NO_BUTTON);
        *hold = PRM_IDLE;
    }
    else if (context_has(context, B_PRM, SHORT_EVENT))
    {
        *hold = PRM_IDLE;
        if (context.count == 1U)
            process_state_event(RECEIVE_SET_FORCED_ON, context.source, NO_BUTTON);
    }
    else if (context_has(context, B_PRM, DOUBLE_SHORT))
    {
        *hold = PRM_IDLE;
        if (context.count == 1U)
            process_state_event(RECEIVE_SET_FORCED_OFF, context.source, NO_BUTTON);
    }
}

#define VOLUME_KEY_MASK ((1U << B_PLUS) | (1U << B_MINUS))

/* Возвращаем кнопку режима, если удерживается ровно одна. */
static int held_mode_button(uint16_t held)
{
    uint16_t modes = held & ~VOLUME_KEY_MASK;
    if (modes == 0U) return NO_BUTTON;
    for (unsigned i = 0; i < BUTTON_COMBO_COUNT; ++i)
        if (modes == (1U << i)) return (int)i;
    return BUTTON_COMBO_COUNT; /* Неоднозначный выбор, регулировки нет. */
}

static void process_volume_combo(FlushContext context)
{
    if (!remote_source(context.source)) return;
    unsigned index = context.source == REMOTE_1 ? 0U : 1U;
    uint16_t previous = app.volume_keys[index].held;
    uint16_t held = previous & ~context.mask;
    for (unsigned i = 0; i < BUTTON_COMBO_COUNT; ++i)
        if (context_has(context, i, LONG_EVENT))
            held |= (uint16_t)(1U << i);
    app.volume_keys[index].held = held;

    /* Сборщик добавляет уже удерживаемые LONG в новые комбинации.
     * Повторное появление того же LONG до отпускания не даёт второй шаг. */
    uint16_t keys = context.mask & VOLUME_KEY_MASK;
    if (keys != (1U << B_PLUS) && keys != (1U << B_MINUS)) return;
    bool up = keys == (1U << B_PLUS);
    ButtonEvent event = context.events[up ? B_PLUS : B_MINUS];
    if (event == LONG_EVENT && (previous & keys)) return;
    if (event != SHORT_EVENT && event != DOUBLE_SHORT && event != LONG_EVENT)
        return;

    int button = held_mode_button(held);
    if (context.count == 1U && button == NO_BUTTON)
        process_state_event(up ? VOLUME_UP : VOLUME_DOWN, context.source, NO_BUTTON);
    else if (context.count == 2U && button >= 0 && button < (int)BUTTON_COMBO_COUNT &&
             context_has(context, (uint8_t)button, LONG_EVENT))
        process_state_event(up ? VOLUME_UP : VOLUME_DOWN, context.source, button);
}

/* Сборщик может повторять LONG при изменении комбинации. После запуска
 * фразы ни канал, ни удерживаемая Ф не должны включиться повторно.
 * NO_EVENT пропускаем дальше, в том числе для учёта кнопок громкости. */
static void filter_phrase_holds(FlushContext *context)
{
    if (!remote_source(context->source)) return;
    unsigned index = context->source == REMOTE_1 ? 0U : 1U;
    uint16_t *consumed = &app.phrase_consumed[index];
    if ((*consumed & context->mask) == 0U) return;
    for (unsigned i = 0; i < BUTTON_COMBO_COUNT; ++i)
    {
        uint16_t bit = (uint16_t)(1U << i);
        if ((*consumed & context->mask & bit) == 0U) continue;
        if (context->events[i] == NO_EVENT)
            *consumed &= (uint16_t)~bit;
        else if (context->events[i] == LONG_EVENT)
        {
            context->mask &= (uint16_t)~bit;
            --context->count;
        }
    }
}

/* Ф1/Ф2 приходит отдельно или вместе с LONG уже включённого канала.
 * Таймер комбинаций не ограничивает время с начала передачи. */
static bool process_held_phrase(FlushContext context)
{
    if (!remote_source(context.source) || context.count == 0U || context.count > 2U)
        return false;
    bool f1 = context_has(context, B_F1, SHORT_EVENT) || context_has(context, B_F1, LONG_EVENT);
    bool f2 = context_has(context, B_F2, SHORT_EVENT) || context_has(context, B_F2, LONG_EVENT);
    if (f1 == f2) return false;

    static const struct {
        uint8_t key;
        app_mode_t mode;
        app_event_t first, second;
    } targets[] = {
        {B_GGS1, GGS1, PHRASE_1_GGS1, PHRASE_2_GGS1},
        {B_GGS2, GGS2, PHRASE_1_GGS2, PHRASE_2_GGS2},
        {B_APB,  APB1, PHRASE_1_APB1, PHRASE_2_APB1},
        {B_PRD,  APB2, PHRASE_1_APB2, PHRASE_2_APB2}
    };
    unsigned index = context.source == REMOTE_1 ? 0U : 1U;
    int held = held_mode_button(app.volume_keys[index].held & ~app.phrase_consumed[index]);
    for (unsigned i = 0U; i < sizeof(targets) / sizeof(targets[0]); ++i)
    {
        uint8_t key = targets[i].key;
        if (held != key) continue;
        bool released = context_has(context, key, NO_EVENT);
        if (context.count == 2U && !context_has(context, key, LONG_EVENT) && !released)
            return false;
        app_mode_t mode = targets[i].mode;
        if (!mode_is_active(mode) || app.modes[mode].source != context.source)
            return false;

        process_state_event(f1 ? targets[i].first : targets[i].second, context.source, key);
        int fn = f1 ? B_F1 : B_F2;
        if (context_has(context, fn, LONG_EVENT))
            app.phrase_consumed[index] |= (uint16_t)(1U << fn);
        /* Если отпускание попало в тот же пакет, его ещё нужно обработать. */
        if (released)
            app.phrase_consumed[index] &= (uint16_t)~(1U << key);
        return !released;
    }
    return false;
}

/* Сборщик объединяет LONG и задерживает NO_EVENT. Учитываем порядок
 * нажатий и сразу отменяем ожидание, если второй пульт уже отпустил кнопку. */
static void track_bypass_keys(const ButtonStatus *status)
{
    if (!status->ready || !remote_source(status->source)) return;
    unsigned p = status->source == REMOTE_1 ? 0U : 1U;
    uint16_t down = 0U;
    if (status->S2 == LONG_EVENT) down |= 1U << B_GGS1;
    if (status->S4 == LONG_EVENT) down |= 1U << B_GGS2;
    if (status->S6 == LONG_EVENT) down |= 1U << B_APB;
    if (status->S8 == LONG_EVENT) down |= 1U << B_PRD;

    if (down == app.bypass_keys[p].down) return;
    app.bypass_keys[p].down = down;
    app.bypass_keys[p].waiting = 0U;
    app.bypass_keys[p].blocked &= down;
    if ((down & (down - 1U)) == 0U)
        app.bypass_keys[p].first = down;
    else if (down != BYPASS_LINE_1_KEYS && down != BYPASS_LINE_2_KEYS)
    {
        app.bypass_keys[p].first = 0U;
        /* Несовместимая пара плюс кнопка другой линии. */
        if ((down & BYPASS_LINE_1_KEYS) == BYPASS_LINE_1_KEYS ||
            (down & BYPASS_LINE_2_KEYS) == BYPASS_LINE_2_KEYS)
            app.bypass_keys[p].blocked = down;
    }
}

static const struct {
    uint8_t key;
    app_mode_t mode;
    app_event_t hold, release;
} bypass_buttons[] = {
    {B_GGS1, GGS1, GGS1_HOLD, GGS1_RELEASE},
    {B_APB,  APB1, APB1_HOLD, APB1_RELEASE},
    {B_GGS2, GGS2, GGS2_HOLD, GGS2_RELEASE},
    {B_PRD,  APB2, APB2_HOLD, APB2_RELEASE}
};

static void process_bypass_combo(FlushContext context)
{
    if (!remote_source(context.source)) return;
    unsigned p = context.source == REMOTE_1 ? 0U : 1U;
    unsigned other = 1U - p;
    const unsigned count = sizeof(bypass_buttons) / sizeof(bypass_buttons[0]);
    uint16_t held = 0U;
    for (unsigned i = 0; i < count; ++i)
        if (context_has(context, bypass_buttons[i].key, LONG_EVENT))
            held |= (uint16_t)(1U << bypass_buttons[i].key);

    /* Только отпускание владельца разрешает передачу. Сначала выключаем
     * старый тракт, затем включаем новый через штатный диспетчер. */
    for (unsigned i = 0; i < count; ++i)
    {
        uint8_t key = bypass_buttons[i].key;
        app_mode_t mode = bypass_buttons[i].mode;
        if (!context_has(context, key, NO_EVENT)) continue;
        app.bypass_keys[p].waiting &= (uint16_t)~(1U << key);
        if (!mode_is_active(mode) || app.modes[mode].source != context.source) continue;

        uint16_t keys = bypass_line_keys(mode);
        /* LONG из старого пакета уже мог закончиться в окне 75 мс. */
        uint16_t local = 0U;
        if (context.count == 2U && app.bypass_keys[p].down == held)
            local = held & keys & (uint16_t)~app.bypass_keys[p].blocked;
        uint16_t next = local ? local : (app.bypass_keys[other].waiting & keys);
        source_t source = local ? context.source : (other == 0U ? REMOTE_1 : REMOTE_2);
        process_state_event(bypass_buttons[i].release, context.source, NO_BUTTON);
        for (unsigned j = 0; j < count; ++j)
            if (next == (1U << bypass_buttons[j].key))
                process_state_event(bypass_buttons[j].hold, source, NO_BUTTON);
    }

    /* Две разные линии работают независимо. На одной линии оставляем
     * первого владельца, даже когда оба нажатия попали в один пакет. */
    if (context.count == 2U)
    {
        if (held == BYPASS_LINE_1_KEYS || held == BYPASS_LINE_2_KEYS)
        {
            /* Уже обработанный LONG не возобновляет передачу после тревоги. */
            held &= app.bypass_keys[p].first & (uint16_t)~app.volume_keys[p].held;
        }
        else if (!(held & BYPASS_LINE_1_KEYS) || !(held & BYPASS_LINE_2_KEYS))
            return;
    }
    else if (context.count != 1U) return;

    held &= (uint16_t)~app.bypass_keys[p].blocked;
    for (unsigned i = 0; i < count; ++i)
    {
        uint16_t bit = (uint16_t)(1U << bypass_buttons[i].key);
        if (!(held & bit)) continue;
        app_mode_t mode = bypass_buttons[i].mode;
        process_state_event(bypass_buttons[i].hold, context.source, NO_BUTTON);
        if (context.count != 1U || app.bypass_keys[p].down != bit) continue;
        for (app_mode_t active = GGS1; active <= APB2; ++active)
            if (mode_is_active(active) && app.modes[active].source != context.source &&
                transmission_line_for_mode(active) == transmission_line_for_mode(mode))
                app.bypass_keys[p].waiting = bit;
    }
}

/* Ф1 и Ф2 могут прийти в одном окне или в двух разных. Отпускание
 * после SHORT не считается новым нажатием. Другие команды отменяют пару. */
static void process_record_short(FlushContext context)
{
    if (!remote_source(context.source) || app.unlock_record || mode_is_active(RECORD)) return;
    unsigned p = context.source == REMOTE_1 ? 0U : 1U;
    uint16_t keys = 0U;
    for (unsigned i = 0U; i < BUTTON_COMBO_COUNT; ++i)
    {
        if (!(context.mask & (1U << i)) || context.events[i] == NO_EVENT) continue;
        if ((i != B_F1 && i != B_F2) || context.events[i] != SHORT_EVENT)
        {
            app.record_short[p].first = 0U;
            return;
        }
        keys |= (uint16_t)(1U << i);
    }
    if (!keys) return;

    uint32_t now = uptime_ms;
    uint16_t first = app.record_short[p].first;
    if (first && interval_expired(now, app.record_short[p].started_ms, RECORD_SHORT_TIMEOUT_MS))
        first = 0U;

    if ((first | keys) == ((1U << B_F1) | (1U << B_F2)))
        process_state_event(RECORD_UNLOCK, context.source, NO_BUTTON);
    else
    {
        app.record_short[p].first = keys;
        app.record_short[p].started_ms = now;
    }
}

void flush_combo(FlushContext context)
{
    filter_phrase_holds(&context);
    if (context.count == 0U) return;
    if (process_held_phrase(context))
    {
        app.record_short[context.source == REMOTE_1 ? 0U : 1U].first = 0U;
        process_volume_combo(context);
        return;
    }

    int record_button = NO_BUTTON;
    if (context.count == 1U &&
        (context_has(context, B_F1, LONG_EVENT) || context_has(context, B_F1, NO_EVENT)))
        record_button = B_F1;
    if (context.count == 1U &&
        (context_has(context, B_F2, LONG_EVENT) || context_has(context, B_F2, NO_EVENT)))
        record_button = B_F2;
    if (context.count > 0U)
        process_state_event(RECORD_CHECK_COMBINATION, context.source, record_button);

    process_record_short(context);

    if (context_has(context, B_ALERT, SHORT_EVENT) || context_has(context, B_ALERT, DOUBLE_SHORT) || context_has(context, B_ALERT, LONG_EVENT))
        process_state_event(ALERT_TOGGLE, context.source, NO_BUTTON);

    process_prm_combo(context);

    if (context.count == 1U &&
        context_has(context, B_F1, DOUBLE_SHORT))
        process_state_event(AUTO_ANNOUNCE_1_TOGGLE, context.source, NO_BUTTON);

    if (context.count == 1U &&
        context_has(context, B_F2, DOUBLE_SHORT))
        process_state_event(AUTO_ANNOUNCE_2_TOGGLE, context.source, NO_BUTTON);

    /* Сборщик повторяет LONG при добавлении +/−. Учитываем только первый
     * LONG, даже если он сразу пришёл вместе с кнопкой громкости. */
    if (remote_source(context.source) && (context.count == 1U ||
        (context.count == 2U && (context.mask & VOLUME_KEY_MASK) && !app.unlock_record)))
    {
        uint16_t held = app.volume_keys[context.source == REMOTE_1 ? 0U : 1U].held;
        if (context_has(context, B_F1, LONG_EVENT) && !(held & (1U << B_F1)))
            process_state_event(ANNOUNCE_1_HOLD, context.source, NO_BUTTON);
        if (context_has(context, B_F2, LONG_EVENT) && !(held & (1U << B_F2)))
            process_state_event(ANNOUNCE_2_HOLD, context.source, NO_BUTTON);
    }

    if (context_has(context, B_F1, NO_EVENT))
        process_state_event(ANNOUNCE_1_RELEASE, context.source, NO_BUTTON);

    if (context_has(context, B_F2, NO_EVENT))
        process_state_event(ANNOUNCE_2_RELEASE, context.source, NO_BUTTON);

    process_bypass_combo(context);

    if (context.count == 2U &&
        context_has(context, B_F1, SHORT_EVENT) &&
        context_has(context, B_PRM, SHORT_EVENT))
        process_state_event(PHRASE_1_PRM, context.source, NO_BUTTON);

    if (context.count == 2U &&
        context_has(context, B_F1, SHORT_EVENT) &&
        context_has(context, B_GGS1, SHORT_EVENT))
        process_state_event(PHRASE_1_GGS1, context.source, NO_BUTTON);

    if (context.count == 2U &&
        context_has(context, B_F1, SHORT_EVENT) &&
        context_has(context, B_GGS2, SHORT_EVENT))
        process_state_event(PHRASE_1_GGS2, context.source, NO_BUTTON);

    if (context.count == 2U &&
        context_has(context, B_F1, SHORT_EVENT) &&
        context_has(context, B_APB, SHORT_EVENT))
        process_state_event(PHRASE_1_APB1, context.source, NO_BUTTON);

    if (context.count == 2U &&
        context_has(context, B_F1, SHORT_EVENT) &&
        context_has(context, B_PRD, SHORT_EVENT))
        process_state_event(PHRASE_1_APB2, context.source, NO_BUTTON);

    if (context.count == 2U &&
        context_has(context, B_F2, SHORT_EVENT) &&
        context_has(context, B_PRM, SHORT_EVENT))
        process_state_event(PHRASE_2_PRM, context.source, NO_BUTTON);

    if (context.count == 2U &&
        context_has(context, B_F2, SHORT_EVENT) &&
        context_has(context, B_GGS1, SHORT_EVENT))
        process_state_event(PHRASE_2_GGS1, context.source, NO_BUTTON);

    if (context.count == 2U &&
        context_has(context, B_F2, SHORT_EVENT) &&
        context_has(context, B_GGS2, SHORT_EVENT))
        process_state_event(PHRASE_2_GGS2, context.source, NO_BUTTON);

    if (context.count == 2U &&
        context_has(context, B_F2, SHORT_EVENT) &&
        context_has(context, B_APB, SHORT_EVENT))
        process_state_event(PHRASE_2_APB1, context.source, NO_BUTTON);

    if (context.count == 2U &&
        context_has(context, B_F2, SHORT_EVENT) &&
        context_has(context, B_PRD, SHORT_EVENT))
        process_state_event(PHRASE_2_APB2, context.source, NO_BUTTON);

    process_volume_combo(context);
}

static bool try_start_announce(void)
{
    if (mode_is_active(RECORD) || mode_is_active(ANNOUNCE) || mode_is_active(PHRASE) ||
        mode_is_active(ALERT) || mode_is_active(ACHTUNG)) return false;
    uint8_t requested = ANNOUNCE_CHANNELS & (CHANNEL_1 | CHANNEL_2);
    uint8_t channels = requested;
    if (mode_is_active(GGS1) || mode_is_active(APB1)) channels &= (uint8_t)~CHANNEL_1;
    if (mode_is_active(GGS2) || mode_is_active(APB2)) channels &= (uint8_t)~CHANNEL_2;
    if (channels == 0U || (ANNOUNCE_START_POLICY == ANNOUNCE_START_REJECT_ALL &&
                           channels != requested)) return false;

    bool available = sd_is_available();
    if (available && app.record_storage_locked) return false;
    if (available)
    {
        tud_disconnect();
        if (play_announce_file(&app.auto_announce_file, channels) != FR_OK)
        {
            playback_restore_usb();
            return false;
        }
        /* В чередовании не читаем и не меняем позиции одиночных папок. */
        const announce_sequence_t *seq = &app.auto_announce_sequence;
        if (seq->folder != ANNOUNCE_FOLDER_BOTH)
        {
            unsigned i = seq->folder == ANNOUNCE_FOLDER_1 ? 0U : 1U;
            app.announce_next[i] = seq->next_number[i];
        }
    }

    app.announce_channels = channels;
    activate_file_mode(ANNOUNCE, OUTSOURCE, false);
    return true;
}

/* Добавление второй папки и двойное нажатие меняют очередь сразу. */
static void toggle_announce_folder(uint8_t bit, bool resume)
{
    bool was_enabled = (app.announce_folders & bit) != 0U;
    if (mode_is_active(ANNOUNCE))
    {
        if (sd_minimum_active(ANNOUNCE)) return;
        end_announce();
        if (!sd_is_available()) return;
    }
    uint8_t folders = was_enabled ? (app.announce_folders & ~bit)
                                  : (app.announce_folders | bit);
    set_announce_folders(folders, resume);
    if (folders && !sd_is_available() && !try_start_announce())
        set_announce_folders(0U, false);
}

static void release_announce_key(source_t source, int button)
{
    unsigned p = source == REMOTE_1 ? 0U : 1U;
    uint8_t bit = announce_folder_bit(button);
    bool stop = (app.announce_stop_on_release[p] & bit) != 0U;
    app.announce_held[p] &= (uint8_t)~bit;
    app.announce_stop_on_release[p] &= (uint8_t)~bit;
    if (!stop) return;

    if (mode_is_active(ANNOUNCE))
    {
        if (!(app.announce_stop_after_file & bit)) app.announce_last_stop = bit;
        app.announce_stop_after_file |= bit;
    }
    else /* В паузе доигрывать нечего. */
        set_announce_folders(app.announce_folders & ~bit, false);
}

/* Входы/выходы разрешает только этот диспетчер.
 * Выбор ПРМ сохраняется, пока тракт занят более приоритетным режимом. */
static void process_state_event(app_event_t event, source_t source, int button)
{
    /* Комбинации обрабатываются раньше process_state_logic(). Не позволяем
     * просроченному разрешению запустить запись на границе тайм-аута. */
    if (app.unlock_record && process_record_unlock() == HANDLER_FINISHED)
        clear_record_unlock("expired");

    switch (event)
    {
        case RECORD_CHECK_COMBINATION:
            if (mode_is_active(RECORD) && app.modes[RECORD].source == source &&
                button != app.record_button && !app.record_invalid)
                invalidate_record();
            break;

        case RECORD_UNLOCK:
            if (!remote_source(source)) return;
            if (mode_is_active(RECORD) || app.unlock_record) return;
            enable_record_unlock();
            break;

        case RECORD_UNLOCK_EXPIRED:
            if (source == OUTSOURCE && app.unlock_record) clear_record_unlock("expired");
            break;

        case RECORD_ERROR:
            if (source == OUTSOURCE && mode_is_active(RECORD)) end_record(true);
            break;

        case ALERT_TOGGLE:
            if (!remote_source(source) || mode_is_active(ACHTUNG)) return;
            if (mode_is_active(ALERT))
            {
                end_alert();
                return;
            }
            if (mode_is_active(RECEIVE)) end_receive();
            for (app_mode_t mode = GGS1; mode <= APB2; ++mode)
                if (mode_is_active(mode)) end_transmission(mode);
            if (mode_is_active(ANNOUNCE)) end_announce();
            if (mode_is_active(PHRASE)) end_phrase();
            if (mode_is_active(RECORD)) end_record(true);
            start_alert(source);
            break;

        case ACHTUNG_PRESSED:
            if (source != OUTSOURCE || mode_is_active(ACHTUNG)) return;
            if (mode_is_active(ALERT)) end_alert();
            if (mode_is_active(RECEIVE)) end_receive();
            for (app_mode_t mode = GGS1; mode <= APB2; ++mode)
                if (mode_is_active(mode)) end_transmission(mode);
            if (mode_is_active(ANNOUNCE)) end_announce();
            if (mode_is_active(PHRASE)) end_phrase();
            if (mode_is_active(RECORD)) end_record(true);
            start_achtung();
            break;

        case ACHTUNG_RELEASED:
            if (source == OUTSOURCE && mode_is_active(ACHTUNG))
                end_achtung();
            break;

        case RECEIVE_SET_FORCED_ON:
        case RECEIVE_SET_FORCED_OFF:
        case RECEIVE_SET_AUTO:
        {
            if (!remote_source(source) || mode_is_active(ALERT) || mode_is_active(ACHTUNG)) return;
            receive_mode_t next = RECEIVE_AUTO;
            if (event == RECEIVE_SET_FORCED_ON) next = RECEIVE_FORCED_ON;
            if (event == RECEIVE_SET_FORCED_OFF) next = RECEIVE_FORCED_OFF;

            /* Повторный выбор AUTO сохраняет уже идущую задержку выключения. */
            if (next == app.receive_mode && !app.receive_start_failed) return;
            app.receive_mode = next;
            app.receive_start_failed = false;
            app.receive_timeout_started_ms = 0U;
            if (mode_is_active(RECEIVE) && !receive_requested()) end_receive();
            break;
        }

        case TRK_PRESSED:
            if (source == OUTSOURCE && app.receive_mode == RECEIVE_AUTO)
                app.receive_start_failed = false;
            break;

        case TRK_RELEASED:
            /* Начало реального интервала — подтверждённый фронт TRK,
             * а не последний вызов периодического обработчика. */
            if (source == OUTSOURCE && app.receive_mode == RECEIVE_AUTO && mode_is_active(RECEIVE))
                app.receive_timeout_started_ms = uptime_ms;
            break;

        case RECEIVE_START:
            if (source != OUTSOURCE || !receive_requested() || mode_is_active(RECEIVE) ||
                app.receive_start_failed) return;
            for (app_mode_t mode = ALERT; mode < MODE_COUNT; ++mode)
                if (mode_is_active(mode) && mode != RECORD && !modes_are_compatible(RECEIVE, mode))
                    return;
            if (mode_is_active(PHRASE) && app.phrase_channel == CHANNEL_PRM) end_phrase();
            if (mode_is_active(RECORD)) end_record(true);
            start_receive();
            break;

        case RECEIVE_FINISHED:
            if (source == OUTSOURCE && app.receive_mode == RECEIVE_AUTO &&
                app.last_trk && mode_is_active(RECEIVE)) end_receive();
            break;

        case GGS1_HOLD:
        case GGS2_HOLD:
        case APB1_HOLD:
        case APB2_HOLD:
        {
            if (!remote_source(source)) return;
            app_mode_t mode = GGS1;
            if (event == GGS2_HOLD) mode = GGS2;
            if (event == APB1_HOLD) mode = APB1;
            if (event == APB2_HOLD) mode = APB2;
            if (mode_is_active(mode)) return;
            /* Сначала все проверки; при отказе ничего не вытесняется. */
            for (app_mode_t active = ALERT; active < MODE_COUNT; ++active)
                if (mode_is_active(active) && active != RECEIVE && active != RECORD &&
                    !modes_are_compatible(mode, active)) return;
            if (mode_is_active(RECEIVE)) end_receive();
            uint8_t channel = transmission_line_for_mode(mode)->channel_mask;
            if (mode_is_active(ANNOUNCE) && (app.announce_channels & channel) != 0U)
            {
                uint8_t remaining = (uint8_t)(app.announce_channels & (uint8_t)~channel);
                if (ANNOUNCE_INTERRUPT_POLICY == ANNOUNCE_INTERRUPT_STOP_ALL || remaining == 0U)
                    end_announce();
                else set_announce_channels(remaining);
            }
            if (mode_is_active(PHRASE) && app.phrase_channel == channel) end_phrase();
            if (mode_is_active(RECORD)) end_record(true);
            start_transmission(mode, source);
            break;
        }

        case GGS1_RELEASE:
        case GGS2_RELEASE:
        case APB1_RELEASE:
        case APB2_RELEASE:
        {
            if (!remote_source(source)) return;
            app_mode_t mode = GGS1;
            if (event == GGS2_RELEASE) mode = GGS2;
            if (event == APB1_RELEASE) mode = APB1;
            if (event == APB2_RELEASE) mode = APB2;
            if (mode_is_active(mode) && app.modes[mode].source == source) end_transmission(mode);
            break;
        }

        case AUTO_ANNOUNCE_1_TOGGLE:
        case AUTO_ANNOUNCE_2_TOGGLE:
            if (!remote_source(source) || mode_is_active(ALERT) || mode_is_active(ACHTUNG)) return;
            toggle_announce_folder(event == AUTO_ANNOUNCE_1_TOGGLE
                                   ? ANNOUNCE_F1_MASK : ANNOUNCE_F2_MASK, false);
            break;

        case AUTO_ANNOUNCE_FINISHED:
            if (source != OUTSOURCE) return;
            if (mode_is_active(ANNOUNCE)) end_announce();
            set_announce_folders(0U, false);
            printf("ANNOUNCE: no files, disabled\r\n");
            break;

        case ANNOUNCE_START:
            if (source == OUTSOURCE && app.announce_folders) try_start_announce();
            break;

        case ANNOUNCE_1_HOLD:
        case ANNOUNCE_2_HOLD:
        {
            if (!remote_source(source) || mode_is_active(RECORD) ||
                mode_is_active(ALERT) || mode_is_active(ACHTUNG)) return;
            button = event == ANNOUNCE_1_HOLD ? B_F1 : B_F2;
            if (app.unlock_record)
            {
                if (mode_is_active(RECEIVE) || mode_is_active(GGS1) ||
                    mode_is_active(GGS2) || mode_is_active(APB1) || mode_is_active(APB2)) return;
                if (mode_is_active(ANNOUNCE)) end_announce();
                if (mode_is_active(PHRASE)) end_phrase();
                start_record(source, button);
                return;
            }
            unsigned p = source == REMOTE_1 ? 0U : 1U;
            uint8_t bit = announce_folder_bit(button);
            if (app.announce_held[p] & bit) return;
            if (app.announce_folders & bit)
                app.announce_stop_on_release[p] |= bit;
            else
                toggle_announce_folder(bit, true);
            app.announce_held[p] |= app.announce_folders & bit;
            break;
        }

        case ANNOUNCE_1_RELEASE:
        case ANNOUNCE_2_RELEASE:
            if (!remote_source(source)) return;
            button = event == ANNOUNCE_1_RELEASE ? B_F1 : B_F2;
            release_announce_key(source, button);
            if (mode_is_active(RECORD) && app.modes[RECORD].source == source &&
                app.record_button == button && !sd_minimum_active(RECORD))
                end_record(app.record_invalid);
            break;

        case ANNOUNCE_FINISHED:
            if (source == OUTSOURCE && mode_is_active(ANNOUNCE)) end_announce();
            break;

        case PHRASE_1_PRM:
        case PHRASE_1_GGS1:
        case PHRASE_1_GGS2:
        case PHRASE_1_APB1:
        case PHRASE_1_APB2:
        case PHRASE_2_PRM:
        case PHRASE_2_GGS1:
        case PHRASE_2_GGS2:
        case PHRASE_2_APB1:
        case PHRASE_2_APB2:
        {
            if (!remote_source(source) || mode_is_active(RECORD) || mode_is_active(PHRASE) ||
                mode_is_active(ALERT) || mode_is_active(ACHTUNG)) return;
            uint8_t number = 1U;
            app_mode_t output = RECEIVE;
            uint8_t channel = CHANNEL_PRM;
            switch (event)
            {
                case PHRASE_1_PRM: break;
                case PHRASE_1_GGS1: output = GGS1; channel = CHANNEL_1; break;
                case PHRASE_1_GGS2: output = GGS2; channel = CHANNEL_2; break;
                case PHRASE_1_APB1: output = APB1; channel = CHANNEL_1; break;
                case PHRASE_1_APB2: output = APB2; channel = CHANNEL_2; break;
                case PHRASE_2_PRM: number = 2U; break;
                case PHRASE_2_GGS1: number = 2U; output = GGS1; channel = CHANNEL_1; break;
                case PHRASE_2_GGS2: number = 2U; output = GGS2; channel = CHANNEL_2; break;
                case PHRASE_2_APB1: number = 2U; output = APB1; channel = CHANNEL_1; break;
                case PHRASE_2_APB2: number = 2U; output = APB2; channel = CHANNEL_2; break;
                default: return;
            }
            /* Для двух коротких нажатий по-прежнему нужен свободный канал.
             * Заменить действующий bypass может только его владелец. */
            bool from_bypass = button != NO_BUTTON;
            if (from_bypass)
            {
                if (channel == CHANNEL_PRM || !mode_is_active(output) ||
                    app.modes[output].source != source || !app.modes[output].is_holding ||
                    !sd_is_available() || app.record_storage_locked ||
                    !record_phrase_available(record_files[number - 1U].filename)) return;
            }
            else if ((channel == CHANNEL_PRM && mode_is_active(RECEIVE)) ||
                (channel == CHANNEL_1 && (mode_is_active(GGS1) || mode_is_active(APB1))) ||
                (channel == CHANNEL_2 && (mode_is_active(GGS2) || mode_is_active(APB2)))) return;

            if (mode_is_active(ANNOUNCE))
            {
                if (!from_bypass && sd_is_available() && (app.record_storage_locked ||
                    !record_phrase_available(record_files[number - 1U].filename))) return;
                end_announce();
            }

            if (start_phrase(source, number, output, channel, from_bypass) && from_bypass)
            {
                unsigned index = source == REMOTE_1 ? 0U : 1U;
                app.phrase_consumed[index] |= (uint16_t)(1U << button);
            }
            break;
        }

        case PHRASE_FINISHED:
            if (source == OUTSOURCE && mode_is_active(PHRASE)) end_phrase();
            break;

        case PHRASE_ERROR:
            if (source == OUTSOURCE && mode_is_active(PHRASE)) end_phrase();
            break;

        case VOLUME_UP:
        case VOLUME_DOWN:
        {
            volume_target_t target = volume_target_for_button(source, button);
            if (target == VOLUME_COUNT) return;
            if (target == VOLUME_ANNOUNCE)
            {
                /* Нажатие +/− отменяет остановку при отпускании даже на пределе громкости. */
                unsigned p = source == REMOTE_1 ? 0U : 1U;
                app.announce_stop_on_release[p] &= (uint8_t)~announce_folder_bit(button);
            }
            if ((target == VOLUME_PHRASE_1 || target == VOLUME_PHRASE_2) &&
                !app.record_invalid)
                invalidate_record();
            change_volume(target, event == VOLUME_UP, source);
            break;
        }
        default:
            break;
    }
}

static void process_state_logic(void)
{
    for (unsigned p = 0U; p < 2U; ++p)
        if (app.record_short[p].first &&
            interval_expired(uptime_ms, app.record_short[p].started_ms, RECORD_SHORT_TIMEOUT_MS))
            app.record_short[p].first = 0U;

    if (mode_is_active(ALERT) && process_siren() == HANDLER_ERROR) end_alert();
    if (mode_is_active(ACHTUNG) && process_siren() == HANDLER_ERROR) end_achtung();
    /* Проверяем уровень TRK и после возврата в AUTO, и после освобождения тракта. */
    if (!mode_is_active(RECEIVE) && receive_requested() && !app.receive_start_failed)
        process_state_event(RECEIVE_START, OUTSOURCE, NO_BUTTON);
    else if (mode_is_active(RECEIVE) && app.receive_mode == RECEIVE_AUTO && app.last_trk &&
             interval_expired(uptime_ms, app.receive_timeout_started_ms,
                              (uint32_t)settings.receive_time * 1000U))
        process_state_event(RECEIVE_FINISHED, OUTSOURCE, NO_BUTTON);
    if (mode_is_active(ANNOUNCE))
    {
        if (!sd_is_available())
        {
            /* При потере карты во время работы нет минимальной задержки. */
            if (!sd_minimum_active(ANNOUNCE)) end_announce();
        }
        else
        {
            handler_responce_t result = process_announce();

            if (result != HANDLER_PROCESSING)
            {
                if (result == HANDLER_FINISHED)
                {
                    printf("ANNOUNCE FILE FINISHED: %s\r\n", app.auto_announce_file.pathfile);
                }

                process_state_event(ANNOUNCE_FINISHED, OUTSOURCE, NO_BUTTON);
            }
        }
    }
    if (mode_is_active(PHRASE))
    {
        handler_responce_t result = process_phrase();

        if (result == HANDLER_FINISHED)
            process_state_event(PHRASE_FINISHED, OUTSOURCE, NO_BUTTON);
        else if (result == HANDLER_ERROR)
            process_state_event(PHRASE_ERROR, OUTSOURCE, NO_BUTTON);
    }
    if (mode_is_active(RECORD))
    {
        handler_responce_t result = process_record();
        if (result == HANDLER_FINISHED) end_record(false);
        else if (result == HANDLER_ERROR)
            process_state_event(RECORD_ERROR, OUTSOURCE, NO_BUTTON);
    }
    if (app.unlock_record && process_record_unlock() == HANDLER_FINISHED)
        process_state_event(RECORD_UNLOCK_EXPIRED, OUTSOURCE, NO_BUTTON);

    if (app.announce_folders)
    {
        if (!sd_is_available())
        {
            /* При потере SD в паузе не начинать новое объявление. */
            if (!app.modes[ANNOUNCE].started_without_sd)
                set_announce_folders(0U, false);
            return;
        }

        handler_responce_t result = process_auto_announce();

        if (result == HANDLER_ERROR)
        {
            process_state_event(AUTO_ANNOUNCE_FINISHED, OUTSOURCE, NO_BUTTON);
        }
        else if (result == HANDLER_PROCESSING)
        {
            process_state_event(ANNOUNCE_START, OUTSOURCE, NO_BUTTON);

            /* При потере SD не планируем следующий файл. */
            if (!sd_is_available())
            {
                set_announce_folders(0U, false);
            }
            else if (!mode_is_active(ANNOUNCE))
            {
                start_auto_announce_delay();
            }
        }
    }
}

// Сухой контакт ППК
static void process_achtung_button(void)
{
    bool current_signal = debounced_pins[DEBOUNCE_INPUT_ACHTUNG].state != 0U;

    if (current_signal == app.last_achtung)
    {
        return;
    }

    app.last_achtung = current_signal;

    if (!current_signal)
    {
        process_state_event(ACHTUNG_PRESSED, OUTSOURCE, NO_BUTTON);
    }
    else
    {
        process_state_event(ACHTUNG_RELEASED, OUTSOURCE, NO_BUTTON);
    }
}

// Сигнал TRK
static void process_trk_button(void)
{
    bool current_signal = debounced_pins[DEBOUNCE_INPUT_TRK].state != 0U;

    if (current_signal == app.last_trk)
    {
        return;
    }

    app.last_trk = current_signal;

    if (!current_signal)
    {
        process_state_event(TRK_PRESSED, OUTSOURCE, NO_BUTTON);
    }
    else
    {
        process_state_event(TRK_RELEASED, OUTSOURCE, NO_BUTTON);
    }
}

// Индикация — производная от состояния приложения.
typedef enum
{
    INDICATION_OFF,
    INDICATION_ON,
    INDICATION_RECEIVE_FORCED_ON,
    INDICATION_RECEIVE_FORCED_OFF,
    INDICATION_AUTO_ANNOUNCE,
    INDICATION_ANNOUNCE_ENDING,
    INDICATION_RECORD_UNLOCK,
    INDICATION_RECORD,
    INDICATION_ALERT,
    INDICATION_ACHTUNG,
    INDICATION_VOLUME_LIMIT
} indication_t;

static const uint16_t indication_period_ms[] =
{
    /* Интервал между переключениями светодиода ПРМ. */
    [INDICATION_RECEIVE_FORCED_ON] = 500U,
    [INDICATION_RECEIVE_FORCED_OFF] = 150U,
    [INDICATION_AUTO_ANNOUNCE] = 300U,
    [INDICATION_ANNOUNCE_ENDING] = 100U,
    [INDICATION_RECORD_UNLOCK] = 150U,
    [INDICATION_RECORD] = 100U,
    [INDICATION_ALERT] = 300U,
    [INDICATION_ACHTUNG] = 100U,
    [INDICATION_VOLUME_LIMIT] = 100U
};

static void set_indication(uint8_t *indication, uint16_t mask, indication_t value)
{
    for (uint8_t i = 0; i < LED_COUNT; ++i)
    {
        if (mask & (1U << i))
            indication[i] = value;
    }
}

static bool mode_visible_on(app_mode_t mode, source_t source)
{
    return mode_is_active(mode) &&
           (app.modes[mode].source == source || app.modes[mode].source == OUTSOURCE);
}

/* Светодиоды +/− показывают предел выбранного канала. Коды ослабления
 * растут при уменьшении громкости. Пределы считаем по логической шкале. */
static void set_volume_indication(source_t source, uint8_t *indication)
{
    unsigned index = source == REMOTE_1 ? 0U : 1U;
    int button = held_mode_button(app.volume_keys[index].held);
    volume_target_t target = volume_target_for_button(source, button);
    if (target != app.volume_keys[index].target ||
        interval_expired(uptime_ms, app.volume_keys[index].pulse_ms, VOLUME_FEEDBACK_MS))
        app.volume_keys[index].pulse_led = 0U;

    if (target == VOLUME_COUNT) return;
    int base = volume_base_code(target);
    if (app.volume[target] == base)
        set_indication(indication, LED_PLUS, INDICATION_VOLUME_LIMIT);
    else if (app.volume[target] == base + VOLUME_RANGE_CODE)
        set_indication(indication, LED_MINUS, INDICATION_VOLUME_LIMIT);
    else
        set_indication(indication, app.volume_keys[index].pulse_led, INDICATION_ON);
}

/* Одинаковая фаза для обеих папок и обоих пультов. LED не получают
 * независимых таймеров при подключении второй папки. */
static indication_t shared_blink(indication_t type, uint32_t now, uint32_t started)
{
    uint32_t period = indication_period_ms[type];
    return ((now - started) / period) & 1U ? INDICATION_OFF : INDICATION_ON;
}

static void update_remote_indication(source_t source, uint8_t *previous, uint32_t now)
{
    uint8_t indication[LED_COUNT] = {INDICATION_OFF};

    /* Отключённую папку гасим сразу. Быстро мигает только последняя,
     * когда после текущего файла воспроизведение полностью остановится. */
    uint8_t remaining = app.announce_folders & (uint8_t)~app.announce_stop_after_file;
    uint8_t visible = remaining ? remaining : app.announce_last_stop;
    indication_t blink = remaining ? INDICATION_AUTO_ANNOUNCE : INDICATION_ANNOUNCE_ENDING;
    if (visible & ANNOUNCE_F1_MASK) set_indication(indication, LED_F1, blink);
    if (visible & ANNOUNCE_F2_MASK) set_indication(indication, LED_F2, blink);

    // Ручные режимы отображаются только у владельца, автоматические — у обоих.
    for (app_mode_t mode = GGS1; mode <= APB2; ++mode)
    {
        if (mode_visible_on(mode, source))
            set_indication(indication, transmission_led_for_mode(mode) | LED_MICRO, INDICATION_ON);
    }
    if (mode_visible_on(ANNOUNCE, source))
        set_indication(indication, announce_led_mask(app.announce_channels), INDICATION_ON);
    if (mode_visible_on(PHRASE, source))
        set_indication(indication, phrase_led_mask(app.phrase_number,
                                                  (app_mode_t)app.phrase_output), INDICATION_ON);

    /* В AUTO активный приём виден на обоих пультах. Пока приёма нет,
     * удержание ПРМ подсвечивает кнопку только на этом пульте. */
    if (app.receive_mode == RECEIVE_FORCED_ON)
        set_indication(indication, LED_PRM, INDICATION_RECEIVE_FORCED_ON);
    else if (app.receive_mode == RECEIVE_FORCED_OFF)
        set_indication(indication, LED_PRM, INDICATION_RECEIVE_FORCED_OFF);
    else if (mode_is_active(RECEIVE) ||
             app.prm_hold[source == REMOTE_1 ? 0U : 1U] != PRM_IDLE)
        set_indication(indication, LED_PRM, INDICATION_ON);

    // Разрешение записи общее, сама запись имеет владельца.
    if (app.unlock_record)
        set_indication(indication, LED_F1 | LED_F2 | LED_MICRO, INDICATION_RECORD_UNLOCK);
    if (mode_visible_on(RECORD, source))
    {
        set_indication(indication, app.record_button == B_F1 ? LED_F1 : LED_F2, INDICATION_RECORD);
        set_indication(indication, LED_MICRO, INDICATION_ON);
    }

    set_volume_indication(source, indication);

    // Тревога перекрывает всю индикацию на обоих пультах.
    if (mode_is_active(ACHTUNG))
        set_indication(indication, LED_ALL, INDICATION_ACHTUNG);
    else if (mode_is_active(ALERT))
        set_indication(indication, LED_ALL, INDICATION_ALERT);

    // Не перезапускаем мигание, если требуемая индикация не изменилась.
    for (uint8_t i = 0; i < LED_COUNT; ++i)
    {
        if (indication[i] == INDICATION_AUTO_ANNOUNCE || indication[i] == INDICATION_ANNOUNCE_ENDING)
            indication[i] = shared_blink((indication_t)indication[i], now, app.announce_blink_started_ms);
        else if (indication[i] == INDICATION_RECORD_UNLOCK)
            indication[i] = shared_blink(INDICATION_RECORD_UNLOCK, now, app.unlock_record_started_ms);

        if (indication[i] == previous[i])
            continue;

        uint16_t bit = (uint16_t)(1U << i);
        if (indication[i] <= INDICATION_ON)
            LedBlink_Set(source, bit, indication[i] == INDICATION_ON);
        else
        {
            LedBlink_Set(source, bit, false);
            LedBlink_Start(source, bit, LED_BLINK_FOREVER,
                           indication_period_ms[indication[i]]);
        }
        previous[i] = indication[i];
    }
}

static void update_indication(void)
{
    static uint8_t previous[2][LED_COUNT];
    uint32_t now = uptime_ms;
    update_remote_indication(REMOTE_1, previous[0], now);
    update_remote_indication(REMOTE_2, previous[1], now);
}

/* Обработчик системного таймера: только счётчик, без логики режимов. */
void SysTick_Handler(void)
{
    uptime_ms++;
}