#include "main.h"
#include "settings.h"
#include "storage/record_files.h"
#include "eeprom/eeprom.h"
#include "string.h"

/* Настройка громкости */
#define VOLUME_STEP_DB       2    // Шаг, дБ
#define VOLUME_STEP_COUNT    15   // Количество шагов
#define VOLUME_FILE_BASE_DB  (-5) // Базовая громкость файлов, дБ

/* 0 — громкость по каналу, 1 — отдельная громкость Ф1/Ф2 */
#define PHRASE_VOLUME_POLICY 0

#define DEBOUNCE_PERIOD_MS          1U
#define ACHTUNG_DEBOUNCE_THRESHOLD  5U
#define TRK_DEBOUNCE_THRESHOLD      15U
#define BUTTON_COMBO_TIMEOUT_MS     150U
#define ACHTUNG_INITIAL_LEVEL       true
#define TRK_INITIAL_LEVEL           true
#define INITIAL_ACTIVE_MODES        0U

#define SD_MISSING_MODE_TIME_MS     1000U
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

/* ГГС/АПБ могут освободить один канал. Фразе нужен весь плеер. */
#define ANNOUNCE_INTERRUPT_STOP_ALL     0U
#define ANNOUNCE_INTERRUPT_DROP_CHANNEL 1U
#ifndef ANNOUNCE_INTERRUPT_POLICY
#define ANNOUNCE_INTERRUPT_POLICY       ANNOUNCE_INTERRUPT_DROP_CHANNEL
#endif

/* Порядок для ANNOUNCE3: чередовать папки или проигрывать их по очереди. */
#ifndef ANNOUNCE3_ORDER
#define ANNOUNCE3_ORDER                 ANNOUNCE_ORDER_ALTERNATE
#endif

/* Ручной ANNOUNCE: остановка после последнего файла или повтор до отпускания. */
#define ANNOUNCE_MANUAL_STOP_AT_END      0U
#define ANNOUNCE_MANUAL_LOOP             1U
#ifndef ANNOUNCE_MANUAL_END_POLICY
#define ANNOUNCE_MANUAL_END_POLICY       ANNOUNCE_MANUAL_LOOP
#endif

#if ANNOUNCE_MANUAL_END_POLICY != ANNOUNCE_MANUAL_STOP_AT_END && ANNOUNCE_MANUAL_END_POLICY != ANNOUNCE_MANUAL_LOOP
#error "Invalid ANNOUNCE_MANUAL_END_POLICY"
#endif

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
    // режим receive
    receive_mode_t receive_mode;
    prm_hold_t prm_hold[2];
    bool receive_start_failed;
    uint32_t receive_timeout_started_ms;
    // режим announce
    bool auto_announce_1;
    bool auto_announce_2;
    announce_sequence_t auto_announce_sequence;
    announce_sequence_t manual_announce_sequence;
    audio_file_t auto_announce_file;
    audio_file_t manual_announce_file;
    bool auto_announce_file_ready;
    bool auto_announce_waiting;
    uint32_t auto_announce_wait_started_ms;
    uint32_t auto_announce_wait_ms;
    bool manual_announce_waiting;
    uint32_t manual_announce_wait_started_ms;
    uint32_t manual_announce_wait_ms;
    uint8_t announce_channels;
    bool announce_audio_running;
    int announce_button;
    // режим фразы
    uint8_t phrase_number;
    int phrase_output;
    uint8_t phrase_channel;
    // режим записи
    bool unlock_record;
    uint32_t unlock_record_started_ms;
    int record_button;
    bool record_invalid;
    bool record_storage_locked;
    // громкость
    uint8_t volume[VOLUME_COUNT]; /* Код ослабления без D7. */
} app_runtime_t;

static const char *const mode_names[MODE_COUNT] = {
    "ALERT", "ACHTUNG", "RECEIVE", "GGS1", "GGS2", "APB1", "APB2",
    "ANNOUNCE", "PHRASE", "RECORD"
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
static void process_achtung_button(void);
static void process_trk_button(void);
static void update_indication(void);
static void volume_init(void);
static uint16_t transmission_led_for_mode(app_mode_t mode);
static uint16_t phrase_led_mask(uint8_t number, app_mode_t output);

static void app_runtime_init(void)
{
    memset(&app, 0, sizeof(app));
    app.active_modes = INITIAL_ACTIVE_MODES;
    app.last_achtung = ACHTUNG_INITIAL_LEVEL;
    app.last_trk = TRK_INITIAL_LEVEL;
    app.receive_mode = RECEIVE_AUTO;
    app.announce_button = NO_BUTTON;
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

// main.c — инициализация и основной цикл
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

// state_machine.c — источники, линии и активные режимы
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

// mode_policy.c — правила допуска и вытеснения. Аппаратных вызовов здесь нет.
typedef enum
{
    GROUP_ACHTUNG, GROUP_ALERT, GROUP_TX, GROUP_RX, GROUP_RECORD,
    GROUP_PHRASE, GROUP_ANNOUNCE, GROUP_COUNT
} mode_group_t;

static const mode_group_t mode_group[MODE_COUNT] = {
    [ACHTUNG] = GROUP_ACHTUNG, [ALERT] = GROUP_ALERT,
    [GGS1] = GROUP_TX, [GGS2] = GROUP_TX, [APB1] = GROUP_TX, [APB2] = GROUP_TX,
    [RECEIVE] = GROUP_RX, [RECORD] = GROUP_RECORD,
    [PHRASE] = GROUP_PHRASE, [ANNOUNCE] = GROUP_ANNOUNCE
};

typedef enum
{
    RULE_DENY = 0, RULE_KEEP, RULE_STOP,
    RULE_DENY_SHARED, RULE_STOP_SHARED,  // Конфликт только на общем канале
    RULE_START_ANN,                     // ANNOUNCE_START_POLICY
    RULE_INTERRUPT_ANN                  // ANNOUNCE_INTERRUPT_POLICY
} conflict_rule_t;

/* Строка — запрос, столбец — активная группа. Направление задаёт приоритет.
 * Передачи на разных линиях независимы. У PHRASE и ANNOUNCE один плеер
 * даже при разных выходах. Повторный запуск не меняет владельца. */
static const uint8_t conflict_rules[GROUP_COUNT][GROUP_COUNT] = {
    //                  ACHTUNG     ALERT      TX                RX                RECORD     PHRASE            ANNOUNCE
    [GROUP_ACHTUNG]  = {RULE_DENY, RULE_STOP, RULE_STOP,        RULE_STOP,        RULE_STOP, RULE_STOP,        RULE_STOP},
    [GROUP_ALERT]    = {RULE_DENY, RULE_DENY, RULE_STOP,        RULE_STOP,        RULE_STOP, RULE_STOP,        RULE_STOP},
    [GROUP_TX]       = {RULE_DENY, RULE_DENY, RULE_DENY_SHARED, RULE_STOP,        RULE_STOP, RULE_STOP_SHARED, RULE_INTERRUPT_ANN},
    [GROUP_RX]       = {RULE_DENY, RULE_DENY, RULE_DENY,        RULE_DENY,        RULE_STOP, RULE_STOP_SHARED, RULE_KEEP},
    [GROUP_RECORD]   = {RULE_DENY, RULE_DENY, RULE_DENY,        RULE_DENY,        RULE_DENY, RULE_STOP,        RULE_STOP},
    [GROUP_PHRASE]   = {RULE_DENY, RULE_DENY, RULE_DENY_SHARED, RULE_DENY_SHARED, RULE_DENY, RULE_DENY,        RULE_STOP},
    [GROUP_ANNOUNCE] = {RULE_DENY, RULE_DENY, RULE_START_ANN,   RULE_KEEP,        RULE_DENY, RULE_DENY,        RULE_DENY}
};

typedef struct
{
    app_mode_t mode;
    source_t source;
    int button;                  // ANNOUNCE, RECORD
    uint8_t phrase_number;       // PHRASE
    app_mode_t phrase_output;
} mode_request_t;

typedef struct
{
    bool allowed;
    uint32_t stop_modes;
    uint8_t start_channels;
    uint8_t remaining_announce_channels;
} transition_plan_t;

_Static_assert(MODE_COUNT <= 32, "active_modes must fit in uint32_t");

static uint8_t output_channels(app_mode_t output)
{
    if (output == RECEIVE) return CHANNEL_PRM;
    const transmission_line_config_t *line = transmission_line_for_mode(output);
    return line != NULL ? line->channel_mask : 0U;
}

static uint8_t requested_channels(const mode_request_t *request)
{
    switch (request->mode)
    {
        case ALERT:    return ALERT_CHANNELS;
        case ACHTUNG:  return ACHTUNG_CHANNELS;
        case ANNOUNCE: return ANNOUNCE_CHANNELS & (CHANNEL_1 | CHANNEL_2);
        case PHRASE:   return output_channels(request->phrase_output);
        case RECORD:   return 0U;  // Эксклюзивный режим без выходных каналов
        default:       return output_channels(request->mode);
    }
}

static uint8_t active_channels(const app_runtime_t *state, app_mode_t active)
{
    if (active == PHRASE) return state->phrase_channel;
    if (active == ANNOUNCE) return state->announce_channels;
    return output_channels(active);
}

/* Любой отказ отбрасывает весь план, включая уже намеченные остановки. */
static transition_plan_t resolve_conflicts(const app_runtime_t *state, const mode_request_t *request)
{
    const transition_plan_t denied = {0};
    if ((unsigned)request->mode >= MODE_COUNT) return denied;

    const mode_group_t incoming = mode_group[request->mode];
    transition_plan_t plan = {
        .start_channels = requested_channels(request),
        .remaining_announce_channels = state->announce_channels
    };
    if (plan.start_channels == 0U && request->mode != RECORD) return denied;

    for (app_mode_t active = ALERT; active < MODE_COUNT; ++active)
    {
        if ((state->active_modes & MODE_MASK(active)) == 0U) continue;
        const conflict_rule_t rule = conflict_rules[incoming][mode_group[active]];
        const uint8_t shared = plan.start_channels & active_channels(state, active);
        switch (rule)
        {
            case RULE_KEEP:
                break;
            case RULE_STOP:
                plan.stop_modes |= MODE_MASK(active);
                break;
            case RULE_DENY_SHARED:
                if (shared != 0U) return denied;
                break;
            case RULE_STOP_SHARED:
                if (shared != 0U)
                    plan.stop_modes |= MODE_MASK(active);
                break;
            case RULE_START_ANN:
                if (shared != 0U)
                {
                    if (ANNOUNCE_START_POLICY == ANNOUNCE_START_REJECT_ALL) return denied;
                    plan.start_channels &= (uint8_t)~shared;
                    if (plan.start_channels == 0U) return denied;
                }
                break;
            case RULE_INTERRUPT_ANN:
                if (shared != 0U)
                {
                    plan.remaining_announce_channels &= (uint8_t)~shared;
                    if (ANNOUNCE_INTERRUPT_POLICY == ANNOUNCE_INTERRUPT_STOP_ALL ||
                        plan.remaining_announce_channels == 0U)
                        plan.stop_modes |= MODE_MASK(ANNOUNCE);
                }
                break;
            case RULE_DENY:
            default:
                return denied;
        }
    }

    if (plan.stop_modes & MODE_MASK(ANNOUNCE)) plan.remaining_announce_channels = 0U;
    plan.allowed = true;
    return plan;
}

// mode_actions.c — вход и выход из режимов
/* Только действия входа/выхода. Условия допуска находятся в диспетчере. */
static void activate_mode(app_mode_t mode, source_t source, bool is_holding)
{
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

/* Проверка настроек: коды 118..127 означают Mute. */
#if VOLUME_STEP_DB < 1 || VOLUME_STEP_DB > 58 || \
    VOLUME_STEP_COUNT < 1 || VOLUME_STEP_COUNT > 58 || \
    VOLUME_FILE_BASE_DB > 0 || VOLUME_FILE_BASE_DB < -58
#error "Invalid volume settings"
#endif
#if (2 * VOLUME_STEP_DB * VOLUME_STEP_COUNT) > AIC3104_VOLUME_MAX_CODE || \
    (2 * (VOLUME_STEP_DB * VOLUME_STEP_COUNT - VOLUME_FILE_BASE_DB)) > AIC3104_VOLUME_MAX_CODE
#error "Volume range exceeds codec non-mute codes 0..117"
#endif
#if PHRASE_VOLUME_POLICY != 0 && PHRASE_VOLUME_POLICY != 1
#error "PHRASE_VOLUME_POLICY must be 0 or 1"
#endif

/* Один код ослабления = номинально 0,5 дБ. BYPASS: база 0 дБ. */
#define VOLUME_STEP_CODE       (VOLUME_STEP_DB * 2)
#define VOLUME_RANGE_CODE      (VOLUME_STEP_CODE * VOLUME_STEP_COUNT)
#define VOLUME_FILE_BASE_CODE  (-VOLUME_FILE_BASE_DB * 2)

#if (VOLUME_STEP_DB * VOLUME_STEP_COUNT) < 10
#error "Volume range must be at least 10 dB"
#endif

static bool volume_is_file(volume_target_t target)
{
    return target == VOLUME_ANNOUNCE ||
           target == VOLUME_PHRASE_1 || target == VOLUME_PHRASE_2 ||
           target == VOLUME_ALERT || target == VOLUME_ACHTUNG;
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
                line->start_i2s(hardware);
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
    if (!aic3104_line1lp_right_lop_bypass(app.volume[VOLUME_RECEIVE]))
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
    line->start_bypass(app.volume[transmission_volume_target(mode)]);
    unmute_amplifiers(line->amplifier_channel);

    activate_mode(mode, source, true);
}

static void end_transmission(app_mode_t mode)
{
    const transmission_line_config_t *line = transmission_line_for_mode(mode);

    line->stop_bypass();
    mute_amplifier(line->amplifier_channel);

    deactivate_mode(mode);
}
static void set_auto_announce_1(bool enabled)
{
    app.auto_announce_1 = enabled;

    printf("AUTO_ANNOUNCE_1: %u\r\n", (unsigned)enabled);
}

static void set_auto_announce_2(bool enabled)
{
    app.auto_announce_2 = enabled;

    printf("AUTO_ANNOUNCE_2: %u\r\n", (unsigned)enabled);
}
static void reset_auto_announce_sequence(void)
{
    announce_folder_t folder = ANNOUNCE_FOLDER_BOTH;

    if (app.auto_announce_1 && !app.auto_announce_2) folder = ANNOUNCE_FOLDER_1;
    if (!app.auto_announce_1 && app.auto_announce_2) folder = ANNOUNCE_FOLDER_2;

    announce_sequence_reset(&app.auto_announce_sequence, folder, ANNOUNCE3_ORDER, true);
    app.auto_announce_file_ready = false;
    app.auto_announce_waiting = false;
    app.auto_announce_wait_started_ms = 0U;
    app.auto_announce_wait_ms = 0U;
}

static void disable_auto_announce(void)
{
    if (app.auto_announce_1) set_auto_announce_1(false);
    if (app.auto_announce_2) set_auto_announce_2(false);
    reset_auto_announce_sequence();
}

static void start_auto_announce_delay(void)
{
    app.auto_announce_file_ready = false;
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

static uint16_t announce_led_mask(int button, uint8_t channels)
{
    uint16_t mask = 0U;

    if (button == B_F1) mask |= LED_F1;
    if (button == B_F2) mask |= LED_F2;

    if (channels & CHANNEL_1) mask |= LED_GGS1;
    if (channels & CHANNEL_2) mask |= LED_GGS2;

    return mask;
}

static void end_announce(void)
{
    bool automatic = app.modes[ANNOUNCE].source == OUTSOURCE;
    bool silent = app.modes[ANNOUNCE].started_without_sd;
    if (!silent) stop_announce_audio();

    deactivate_mode(ANNOUNCE);
    app.announce_channels = 0U;
    app.announce_button = NO_BUTTON;
    app.manual_announce_waiting = false;
    if (!silent) playback_restore_usb();

    if (automatic && (app.auto_announce_1 || app.auto_announce_2))
    {
        if (sd_is_available()) start_auto_announce_delay();
        else disable_auto_announce();
    }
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

static bool start_phrase(source_t source, uint8_t number, app_mode_t output, uint8_t channel)
{
    if (number != 1U && number != 2U) return false;
    bool oper = channel == CHANNEL_PRM;
    const transmission_line_config_t *line = transmission_line_for_mode(output);

    if (oper)
    {
        if (output != RECEIVE) return false;
    }
    else if (line == NULL || line->channel_mask != channel) return false;

    if (sd_is_available())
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

            if (!aic3104_i2s_right_lop(hardware))
            {
                printf("PHRASE OPER: codec setup failed\r\n");
                playback_restore_usb();
                return false;
            }
        }
        else
        {
            mute_amplifier(line->amplifier_channel);
            swich_relay(line->relay_number, transmission_relay_for_mode(output));
            line->start_i2s(hardware);
        }

        FRESULT result = audio_playback_start(filename);

        if (result != FR_OK)
        {
            printf("PHRASE START ERROR: %s (%d)\r\n", filename, (int)result);
            if (audio_playback_is_file_open()) audio_playback_stop();

            if (oper) aic3104_i2s_right_lop_stop();
            else line->stop_i2s();

            playback_restore_usb();
            return false;
        }

        if (oper) unmute_oper();
        else unmute_amplifiers(line->amplifier_channel);
        printf("PHRASE START: %s, output=%s\r\n", filename, oper ? "OPER" : mode_names[output]);
    }

    app.phrase_number = number;
    app.phrase_output = (int)output;
    app.phrase_channel = channel;
    activate_file_mode(PHRASE, source, false);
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

static void change_volume(volume_target_t target, bool increase, source_t source)
{
    if (target == VOLUME_ALERT || target == VOLUME_ACHTUNG)
        return;

    int min_code = volume_is_file(target) ? VOLUME_FILE_BASE_CODE : 0;
    int max_code = min_code + VOLUME_RANGE_CODE;
    int next = app.volume[target];

    LedBlink_Start(source, increase ? LED_PLUS : LED_MINUS, 1, 200);

    next += increase ? -VOLUME_STEP_CODE : VOLUME_STEP_CODE;

    if (next < min_code) next = min_code;
    if (next > max_code) next = max_code;

    if (next == app.volume[target]) return;

    uint8_t routes = volume_routes(target);
    if (routes != 0U && !aic3104_apply_volume(routes, (uint8_t)next))
    {
        printf("VOLUME ERROR: target=%u\r\n", (unsigned)target);
        return;
    }
    app.volume[target] = (uint8_t)next;
    /* При ошибке Flash оставляем уже применённую громкость до выключения. */
    if (EEPROM_Write((uint16_t)target, (uint32_t)next) != EEPROM_OK)
        printf("EEPROM WRITE ERROR: target=%u\r\n", (unsigned)target);
    printf("VOLUME: target=%u hardware=%u\r\n",
           (unsigned)target, (unsigned)next);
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

static handler_responce_t process_manual_announce(void)
{
    if (app.manual_announce_waiting)
    {
        if (!interval_expired(uptime_ms, app.manual_announce_wait_started_ms, app.manual_announce_wait_ms))
        {
            return HANDLER_PROCESSING;
        }

        app.manual_announce_waiting = false;

        if (!announce_sequence_next(&app.manual_announce_sequence, &app.manual_announce_file))
        {
            return HANDLER_FINISHED;
        }

        if (play_announce_file(&app.manual_announce_file, app.announce_channels) != FR_OK)
        {
            if (!sd_is_available()) return HANDLER_ERROR;
            app.manual_announce_wait_started_ms = uptime_ms;
            app.manual_announce_wait_ms = (uint32_t)app.manual_announce_file.delay * 1000U;
            app.manual_announce_waiting = true;
        }

        return HANDLER_PROCESSING;
    }

    handler_responce_t result = process_announce();

    if (result != HANDLER_PROCESSING)
    {
        if (!sd_is_available()) return HANDLER_ERROR;
        if (result == HANDLER_FINISHED)
        {
            printf("ANNOUNCE FILE FINISHED: %s\r\n", app.manual_announce_file.pathfile);
        }

        stop_announce_audio();
        app.manual_announce_wait_started_ms = uptime_ms;
        app.manual_announce_wait_ms = (uint32_t)app.manual_announce_file.delay * 1000U;
        app.manual_announce_waiting = true;
    }

    return HANDLER_PROCESSING;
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

    if (mode_is_active(ANNOUNCE) && app.modes[ANNOUNCE].source == OUTSOURCE)
    {
        return HANDLER_FINISHED;
    }

    if (app.auto_announce_waiting)
    {
        if (!interval_expired(uptime_ms, app.auto_announce_wait_started_ms, app.auto_announce_wait_ms))
        {
            return HANDLER_FINISHED;
        }

        app.auto_announce_waiting = false;
    }

    if (!app.auto_announce_file_ready)
    {
        if (!announce_sequence_next(&app.auto_announce_sequence, &app.auto_announce_file))
        {
            return HANDLER_ERROR;
        }

        app.auto_announce_file_ready = true;
    }

    return HANDLER_PROCESSING;
}

// input_events.c — преобразование комбинаций кнопок в события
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

/* Преобразование комбинаций не проверяет состояние машины.
 * Каждое правило — независимый if с полным условием. */
void flush_combo(FlushContext context)
{
    int record_button = NO_BUTTON;
    if (context.count == 1U &&
        (context_has(context, B_F1, LONG_EVENT) || context_has(context, B_F1, NO_EVENT)))
        record_button = B_F1;
    if (context.count == 1U &&
        (context_has(context, B_F2, LONG_EVENT) || context_has(context, B_F2, NO_EVENT)))
        record_button = B_F2;
    if (context.count > 0U)
        process_state_event(RECORD_CHECK_COMBINATION, context.source, record_button);

    if (context.count == 2U && context_has(context, B_F1, LONG_EVENT) &&
        context_has(context, B_F2, LONG_EVENT))
        process_state_event(RECORD_UNLOCK, context.source, NO_BUTTON);

    if (context_has(context, B_ALERT, SHORT_EVENT) || context_has(context, B_ALERT, DOUBLE_SHORT) || context_has(context, B_ALERT, LONG_EVENT))
        process_state_event(ALERT_TOGGLE, context.source, NO_BUTTON);

    process_prm_combo(context);

    if (context.count == 1U &&
        context_has(context, B_F1, DOUBLE_SHORT))
        process_state_event(AUTO_ANNOUNCE_1_TOGGLE, context.source, NO_BUTTON);

    if (context.count == 1U &&
        context_has(context, B_F2, DOUBLE_SHORT))
        process_state_event(AUTO_ANNOUNCE_2_TOGGLE, context.source, NO_BUTTON);

    if (context.count == 1U &&
        context_has(context, B_F1, LONG_EVENT))
        process_state_event(ANNOUNCE_1_HOLD, context.source, NO_BUTTON);

    if (context.count == 1U &&
        context_has(context, B_F2, LONG_EVENT))
        process_state_event(ANNOUNCE_2_HOLD, context.source, NO_BUTTON);

    if (context_has(context, B_F1, NO_EVENT))
        process_state_event(ANNOUNCE_1_RELEASE, context.source, NO_BUTTON);

    if (context_has(context, B_F2, NO_EVENT))
        process_state_event(ANNOUNCE_2_RELEASE, context.source, NO_BUTTON);

    if (context.count == 1U &&
        context_has(context, B_GGS1, LONG_EVENT))
        process_state_event(GGS1_HOLD, context.source, NO_BUTTON);

    if (context.count == 1U &&
        context_has(context, B_GGS2, LONG_EVENT))
        process_state_event(GGS2_HOLD, context.source, NO_BUTTON);

    if (context.count == 1U &&
        context_has(context, B_APB, LONG_EVENT))
        process_state_event(APB1_HOLD, context.source, NO_BUTTON);

    if (context.count == 1U &&
        context_has(context, B_PRD, LONG_EVENT))
        process_state_event(APB2_HOLD, context.source, NO_BUTTON);

    if (context.count == 2U && context_has(context, B_GGS1, LONG_EVENT) &&
        context_has(context, B_GGS2, LONG_EVENT))
    {
        process_state_event(GGS1_HOLD, context.source, NO_BUTTON);
        process_state_event(GGS2_HOLD, context.source, NO_BUTTON);
    }

    if (context.count == 2U && context_has(context, B_GGS1, LONG_EVENT) &&
        context_has(context, B_PRD, LONG_EVENT))
    {
        process_state_event(GGS1_HOLD, context.source, NO_BUTTON);
        process_state_event(APB2_HOLD, context.source, NO_BUTTON);
    }

    if (context.count == 2U && context_has(context, B_APB, LONG_EVENT) &&
        context_has(context, B_GGS2, LONG_EVENT))
    {
        process_state_event(APB1_HOLD, context.source, NO_BUTTON);
        process_state_event(GGS2_HOLD, context.source, NO_BUTTON);
    }

    if (context.count == 2U && context_has(context, B_APB, LONG_EVENT) &&
        context_has(context, B_PRD, LONG_EVENT))
    {
        process_state_event(APB1_HOLD, context.source, NO_BUTTON);
        process_state_event(APB2_HOLD, context.source, NO_BUTTON);
    }

    if (context_has(context, B_GGS1, NO_EVENT))
        process_state_event(GGS1_RELEASE, context.source, NO_BUTTON);

    if (context_has(context, B_GGS2, NO_EVENT))
        process_state_event(GGS2_RELEASE, context.source, NO_BUTTON);

    if (context_has(context, B_APB, NO_EVENT))
        process_state_event(APB1_RELEASE, context.source, NO_BUTTON);

    if (context_has(context, B_PRD, NO_EVENT))
        process_state_event(APB2_RELEASE, context.source, NO_BUTTON);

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

    if (context.count == 2U &&
        context_has(context, B_GGS1, LONG_EVENT) &&
        context_has(context, B_PLUS, SHORT_EVENT))
        process_state_event(VOLUME_UP, context.source, B_GGS1);

    if (context.count == 2U &&
        context_has(context, B_GGS1, LONG_EVENT) &&
        context_has(context, B_MINUS, SHORT_EVENT))
        process_state_event(VOLUME_DOWN, context.source, B_GGS1);

    if (context.count == 2U &&
        context_has(context, B_GGS2, LONG_EVENT) &&
        context_has(context, B_PLUS, SHORT_EVENT))
        process_state_event(VOLUME_UP, context.source, B_GGS2);

    if (context.count == 2U &&
        context_has(context, B_GGS2, LONG_EVENT) &&
        context_has(context, B_MINUS, SHORT_EVENT))
        process_state_event(VOLUME_DOWN, context.source, B_GGS2);

    if (context.count == 2U &&
        context_has(context, B_APB, LONG_EVENT) &&
        context_has(context, B_PLUS, SHORT_EVENT))
        process_state_event(VOLUME_UP, context.source, B_APB);

    if (context.count == 2U &&
        context_has(context, B_APB, LONG_EVENT) &&
        context_has(context, B_MINUS, SHORT_EVENT))
        process_state_event(VOLUME_DOWN, context.source, B_APB);

    if (context.count == 2U &&
        context_has(context, B_PRD, LONG_EVENT) &&
        context_has(context, B_PLUS, SHORT_EVENT))
        process_state_event(VOLUME_UP, context.source, B_PRD);

    if (context.count == 2U &&
        context_has(context, B_PRD, LONG_EVENT) &&
        context_has(context, B_MINUS, SHORT_EVENT))
        process_state_event(VOLUME_DOWN, context.source, B_PRD);

    if (context.count == 2U &&
        context_has(context, B_PRM, LONG_EVENT) &&
        context_has(context, B_PLUS, SHORT_EVENT))
        process_state_event(VOLUME_UP, context.source, B_PRM);

    if (context.count == 2U &&
        context_has(context, B_PRM, LONG_EVENT) &&
        context_has(context, B_MINUS, SHORT_EVENT))
        process_state_event(VOLUME_DOWN, context.source, B_PRM);

    if (context.count == 2U &&
        context_has(context, B_F1, LONG_EVENT) &&
        context_has(context, B_PLUS, SHORT_EVENT))
        process_state_event(VOLUME_UP, context.source, B_F1);

    if (context.count == 2U &&
        context_has(context, B_F1, LONG_EVENT) &&
        context_has(context, B_MINUS, SHORT_EVENT))
        process_state_event(VOLUME_DOWN, context.source, B_F1);

    if (context.count == 2U &&
        context_has(context, B_F2, LONG_EVENT) &&
        context_has(context, B_PLUS, SHORT_EVENT))
        process_state_event(VOLUME_UP, context.source, B_F2);

    if (context.count == 2U &&
        context_has(context, B_F2, LONG_EVENT) &&
        context_has(context, B_MINUS, SHORT_EVENT))
        process_state_event(VOLUME_DOWN, context.source, B_F2);
}

// mode_actions.c — запуск объявления на уже выбранных каналах
static bool start_announce(source_t source, int button, uint8_t channels)
{
    bool available = sd_is_available();
    if (available && app.record_storage_locked) return false;
    if (available && source != OUTSOURCE)
    {
        announce_sequence_reset(&app.manual_announce_sequence,
                                button == B_F1 ? ANNOUNCE_FOLDER_1 : ANNOUNCE_FOLDER_2,
                                ANNOUNCE_ORDER_SEQUENTIAL,
                                ANNOUNCE_MANUAL_END_POLICY == ANNOUNCE_MANUAL_LOOP);

        if (!announce_sequence_next(&app.manual_announce_sequence, &app.manual_announce_file))
        {
            printf("ANNOUNCE: no files for F%d\r\n", button == B_F1 ? 1 : 2);
            return false;
        }
    }

    if (available)
    {
        const audio_file_t *file = source == OUTSOURCE
            ? &app.auto_announce_file : &app.manual_announce_file;
        tud_disconnect();
        if (play_announce_file(file, channels) != FR_OK)
        {
            playback_restore_usb();
            return false;
        }
    }

    app.announce_button = button;
    app.announce_channels = channels;
    app.manual_announce_waiting = false;
    activate_file_mode(ANNOUNCE, source, source != OUTSOURCE);
    return true;
}

// state_machine.c — исполнение плана после проверки всех активных режимов
typedef enum
{
    STOP_FINISH,  // Штатное завершение
    STOP_ABORT    // Вытеснение или ошибка, временную запись не сохраняем
} stop_reason_t;

static void stop_mode(app_mode_t mode, stop_reason_t reason)
{
    switch (mode)
    {
        case ALERT:    end_alert(); break;
        case ACHTUNG:  end_achtung(); break;
        case RECEIVE:  end_receive(); break;
        case GGS1: case GGS2: case APB1: case APB2:
            end_transmission(mode);
            break;
        case ANNOUNCE: end_announce(); break;
        case PHRASE:   end_phrase(); break;
        case RECORD:   end_record(reason == STOP_ABORT); break;
        default:       break;
    }
}

static bool execute_transition(const mode_request_t *request, const transition_plan_t *plan)
{
    /* Порядок прежний — ПРМ, линии, объявление, фраза, запись.
     * При вытеснении запись всегда отменяем. */
    for (app_mode_t active = ALERT; active < MODE_COUNT; ++active)
    {
        if (plan->stop_modes & MODE_MASK(active))
            stop_mode(active, STOP_ABORT);
        else if (active == ANNOUNCE && plan->remaining_announce_channels != app.announce_channels)
            set_announce_channels(plan->remaining_announce_channels);
    }

    switch (request->mode)
    {
        case ALERT:    start_alert(request->source); break;
        case ACHTUNG:  start_achtung(); break;
        case RECEIVE:  start_receive(); break;
        case GGS1: case GGS2: case APB1: case APB2:
            start_transmission(request->mode, request->source);
            break;
        case ANNOUNCE:
            return start_announce(request->source, request->button, plan->start_channels);
        case RECORD:
            return start_record(request->source, request->button);
        case PHRASE:
            return start_phrase(request->source, request->phrase_number,
                                request->phrase_output, plan->start_channels);
        default:
            return false;
    }
    return mode_is_active(request->mode);
}

static bool request_mode(mode_request_t request)
{
    const transition_plan_t plan = resolve_conflicts(&app, &request);
    if (!plan.allowed) return false;

    /* Проверяем файл до остановки объявления, как и в исходной прошивке. */
    if (request.mode == PHRASE)
    {
        if (request.phrase_number != 1U && request.phrase_number != 2U) return false;
        if ((plan.stop_modes & MODE_MASK(ANNOUNCE)) && sd_is_available() &&
            (app.record_storage_locked ||
             !record_phrase_available(record_files[request.phrase_number - 1U].filename)))
            return false;
    }
    return execute_transition(&request, &plan);
}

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
            if (mode_is_active(RECORD)) return;
            if (app.unlock_record)
            {
                clear_record_unlock("cancelled");
                break;
            }
            if (mode_is_active(ANNOUNCE) && app.modes[ANNOUNCE].is_holding) return;
            enable_record_unlock();
            break;

        case RECORD_UNLOCK_EXPIRED:
            if (source == OUTSOURCE && app.unlock_record) clear_record_unlock("expired");
            break;

        case RECORD_ERROR:
            if (source == OUTSOURCE && mode_is_active(RECORD)) stop_mode(RECORD, STOP_ABORT);
            break;

        case ALERT_TOGGLE:
            if (!remote_source(source) || mode_is_active(ACHTUNG)) return;
            if (mode_is_active(ALERT))
                stop_mode(ALERT, STOP_FINISH);
            else
                request_mode((mode_request_t){.mode = ALERT, .source = source});
            break;

        case ACHTUNG_PRESSED:
            if (source == OUTSOURCE)
                request_mode((mode_request_t){.mode = ACHTUNG, .source = source});
            break;

        case ACHTUNG_RELEASED:
            if (source == OUTSOURCE && mode_is_active(ACHTUNG))
                stop_mode(ACHTUNG, STOP_FINISH);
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
            if (mode_is_active(RECEIVE) && !receive_requested()) stop_mode(RECEIVE, STOP_FINISH);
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
            if (source == OUTSOURCE && receive_requested() && !app.receive_start_failed)
                request_mode((mode_request_t){.mode = RECEIVE, .source = source});
            break;

        case RECEIVE_FINISHED:
            if (source == OUTSOURCE && app.receive_mode == RECEIVE_AUTO &&
                app.last_trk && mode_is_active(RECEIVE)) stop_mode(RECEIVE, STOP_FINISH);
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
            request_mode((mode_request_t){.mode = mode, .source = source});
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
            if (mode_is_active(mode) && app.modes[mode].source == source) stop_mode(mode, STOP_FINISH);
            break;
        }

        case AUTO_ANNOUNCE_1_TOGGLE:
        case AUTO_ANNOUNCE_2_TOGGLE:
            if (!mode_is_active(ALERT) && !mode_is_active(ACHTUNG))
            {
                if (mode_is_active(ANNOUNCE) && app.modes[ANNOUNCE].source == OUTSOURCE)
                {
                    if (sd_minimum_active(ANNOUNCE)) return;
                    stop_mode(ANNOUNCE, STOP_FINISH);
                    if (!sd_is_available()) return;
                }
                if (event == AUTO_ANNOUNCE_1_TOGGLE) set_auto_announce_1(!app.auto_announce_1);
                else set_auto_announce_2(!app.auto_announce_2);
                reset_auto_announce_sequence();
                /* Без карты одна попытка занять каналы, без ожидания и повторов. */
                if (!sd_is_available() && (app.auto_announce_1 || app.auto_announce_2) &&
                    !request_mode((mode_request_t){
                        .mode = ANNOUNCE, .source = OUTSOURCE, .button = NO_BUTTON
                    }))
                    disable_auto_announce();
            }
            break;

        case AUTO_ANNOUNCE_FINISHED:
            if (source != OUTSOURCE) return;
            if (mode_is_active(ANNOUNCE) && app.modes[ANNOUNCE].source == OUTSOURCE)
                stop_mode(ANNOUNCE, STOP_FINISH);
            disable_auto_announce();
            printf("AUTO_ANNOUNCE: no files, disabled\r\n");
            break;

        case ANNOUNCE_START:
        case ANNOUNCE_1_HOLD:
        case ANNOUNCE_2_HOLD:
        {
            button = NO_BUTTON;
            if (event == ANNOUNCE_START)
            {
                if (source != OUTSOURCE || !(app.auto_announce_1 || app.auto_announce_2)) return;
            }
            else
            {
                if (!remote_source(source)) return;
                button = event == ANNOUNCE_1_HOLD ? B_F1 : B_F2;
            }
            request_mode((mode_request_t){
                .mode = (event != ANNOUNCE_START && app.unlock_record) ? RECORD : ANNOUNCE,
                .source = source, .button = button
            });
            break;
        }

        case ANNOUNCE_1_RELEASE:
        case ANNOUNCE_2_RELEASE:
            if (!remote_source(source)) return;
            button = event == ANNOUNCE_1_RELEASE ? B_F1 : B_F2;
            if (mode_is_active(RECORD))
            {
                if (app.modes[RECORD].source == source && app.record_button == button &&
                    !sd_minimum_active(RECORD))
                    stop_mode(RECORD, app.record_invalid ? STOP_ABORT : STOP_FINISH);
                return;
            }
            if (!mode_is_active(ANNOUNCE)) return;
            if (app.modes[ANNOUNCE].source == source && app.modes[ANNOUNCE].is_holding &&
                app.announce_button == button && !sd_minimum_active(ANNOUNCE)) stop_mode(ANNOUNCE, STOP_FINISH);
            break;

        case ANNOUNCE_FINISHED:
            if (source == OUTSOURCE && mode_is_active(ANNOUNCE) &&
                app.modes[ANNOUNCE].source == OUTSOURCE) stop_mode(ANNOUNCE, STOP_FINISH);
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
            if (!remote_source(source)) return;
            uint8_t number = 1U;
            app_mode_t output = RECEIVE;
            switch (event)
            {
                case PHRASE_1_PRM: break;
                case PHRASE_1_GGS1: output = GGS1; break;
                case PHRASE_1_GGS2: output = GGS2; break;
                case PHRASE_1_APB1: output = APB1; break;
                case PHRASE_1_APB2: output = APB2; break;
                case PHRASE_2_PRM: number = 2U; break;
                case PHRASE_2_GGS1: number = 2U; output = GGS1; break;
                case PHRASE_2_GGS2: number = 2U; output = GGS2; break;
                case PHRASE_2_APB1: number = 2U; output = APB1; break;
                case PHRASE_2_APB2: number = 2U; output = APB2; break;
                default: return;
            }
            request_mode((mode_request_t){
                .mode = PHRASE, .source = source,
                .phrase_number = number, .phrase_output = output
            });
            break;
        }

        case PHRASE_FINISHED:
        case PHRASE_ERROR:
            if (source == OUTSOURCE && mode_is_active(PHRASE))
                stop_mode(PHRASE, event == PHRASE_ERROR ? STOP_ABORT : STOP_FINISH);
            break;

        case VOLUME_UP:
        case VOLUME_DOWN:
        {
            if (!remote_source(source)) return;
            app_mode_t mode;
            volume_target_t target;
            switch (button)
            {
                case B_GGS1: mode = GGS1; target = VOLUME_GGS1; break;
                case B_GGS2: mode = GGS2; target = VOLUME_GGS2; break;
                case B_APB: mode = APB1; target = VOLUME_APB1; break;
                case B_PRD: mode = APB2; target = VOLUME_APB2; break;
                case B_PRM:
                    /* Удержание уже проверено в комбинации ПРМ с +/−. */
                    if (mode_is_active(RECEIVE))
                        change_volume(VOLUME_RECEIVE, event == VOLUME_UP, source);
                    return;
                case B_F1:
                case B_F2:
                    if (mode_is_active(RECORD))
                    {
#if PHRASE_VOLUME_POLICY == 1
                        mode = RECORD;
                        if (button != app.record_button) return;
                        target = button == B_F1 ? VOLUME_PHRASE_1 : VOLUME_PHRASE_2;
#else
                        /* Регулировки в RECORD нет. Общее правило invalidation
                         * в RECORD_CHECK_COMBINATION остаётся без изменений. */
                        return;
#endif
                    }
                    else
                    {
                        mode = ANNOUNCE;
                        if (button != app.announce_button) return;
                        target = VOLUME_ANNOUNCE;
                    }
                    break;
                default: return;
            }
            if (!mode_is_active(mode) || app.modes[mode].source != source ||
                !app.modes[mode].is_holding) return;
            if (mode == RECORD && !app.record_invalid) invalidate_record();
            change_volume(target, event == VOLUME_UP, source);
            break;
        }
        default:
            break;
    }
}

static void process_state_logic(void)
{
    if (mode_is_active(ALERT) && process_siren() == HANDLER_ERROR) stop_mode(ALERT, STOP_ABORT);
    if (mode_is_active(ACHTUNG) && process_siren() == HANDLER_ERROR) stop_mode(ACHTUNG, STOP_ABORT);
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
            if (!sd_minimum_active(ANNOUNCE)) stop_mode(ANNOUNCE, STOP_FINISH);
        }
        else if (app.modes[ANNOUNCE].source == OUTSOURCE)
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
        else if (process_manual_announce() != HANDLER_PROCESSING)
        {
            stop_mode(ANNOUNCE, STOP_FINISH);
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
        if (result == HANDLER_FINISHED) stop_mode(RECORD, STOP_FINISH);
        else if (result == HANDLER_ERROR)
            process_state_event(RECORD_ERROR, OUTSOURCE, NO_BUTTON);
    }
    if (app.unlock_record && process_record_unlock() == HANDLER_FINISHED)
        process_state_event(RECORD_UNLOCK_EXPIRED, OUTSOURCE, NO_BUTTON);

    if (app.auto_announce_1 || app.auto_announce_2)
    {
        if (!sd_is_available())
        {
            /* При потере SD в паузе не начинать новое объявление. */
            if (!app.modes[ANNOUNCE].started_without_sd || app.modes[ANNOUNCE].source != OUTSOURCE)
                disable_auto_announce();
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
            app.auto_announce_file_ready = false;

            /* При потере SD не планируем следующий файл. */
            if (!sd_is_available())
            {
                disable_auto_announce();
            }
            else if (!mode_is_active(ANNOUNCE) || app.modes[ANNOUNCE].source != OUTSOURCE)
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

// indication.c
// Индикация — производная от состояния приложения.
typedef enum
{
    INDICATION_OFF,
    INDICATION_ON,
    INDICATION_RECEIVE_FORCED_ON,
    INDICATION_RECEIVE_FORCED_OFF,
    INDICATION_AUTO_ANNOUNCE,
    INDICATION_RECORD_UNLOCK,
    INDICATION_RECORD,
    INDICATION_ALERT,
    INDICATION_ACHTUNG
} indication_t;

static const uint16_t indication_period_ms[] =
{
    /* Интервал между переключениями светодиода ПРМ. */
    [INDICATION_RECEIVE_FORCED_ON] = 500U,
    [INDICATION_RECEIVE_FORCED_OFF] = 150U,
    [INDICATION_AUTO_ANNOUNCE] = 300U,
    [INDICATION_RECORD_UNLOCK] = 150U,
    [INDICATION_RECORD] = 100U,
    [INDICATION_ALERT] = 300U,
    [INDICATION_ACHTUNG] = 100U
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

static void update_remote_indication(source_t source, uint8_t *previous)
{
    uint8_t indication[LED_COUNT] = {INDICATION_OFF};

    // Общие настройки действуют на обоих пультах.
    if (app.auto_announce_1)
        set_indication(indication, LED_F1, INDICATION_AUTO_ANNOUNCE);
    if (app.auto_announce_2)
        set_indication(indication, LED_F2, INDICATION_AUTO_ANNOUNCE);

    // Ручные режимы отображаются только у владельца, автоматические — у обоих.
    for (app_mode_t mode = GGS1; mode <= APB2; ++mode)
    {
        if (mode_visible_on(mode, source))
            set_indication(indication, transmission_led_for_mode(mode) | LED_MICRO, INDICATION_ON);
    }
    if (mode_visible_on(ANNOUNCE, source))
        set_indication(indication, announce_led_mask(app.announce_button,
                                                    app.announce_channels), INDICATION_ON);
    if (mode_visible_on(PHRASE, source))
        set_indication(indication, phrase_led_mask(app.phrase_number,
                                                  (app_mode_t)app.phrase_output), INDICATION_ON);

    /* ПРМ общий для обоих пультов. В AUTO свет горит до конца тайм-аута. */
    if (app.receive_mode == RECEIVE_FORCED_ON)
        set_indication(indication, LED_PRM, INDICATION_RECEIVE_FORCED_ON);
    else if (app.receive_mode == RECEIVE_FORCED_OFF)
        set_indication(indication, LED_PRM, INDICATION_RECEIVE_FORCED_OFF);
    else if (mode_is_active(RECEIVE))
        set_indication(indication, LED_PRM, INDICATION_ON);

    // Разрешение записи общее, сама запись имеет владельца.
    if (app.unlock_record)
        set_indication(indication, LED_F1 | LED_F2, INDICATION_RECORD_UNLOCK);
    if (mode_visible_on(RECORD, source))
    {
        set_indication(indication, app.record_button == B_F1 ? LED_F1 : LED_F2, INDICATION_RECORD);
        set_indication(indication, LED_MICRO, INDICATION_ON);
    }

    // Тревога перекрывает всю индикацию на обоих пультах.
    if (mode_is_active(ACHTUNG))
        set_indication(indication, LED_ALL, INDICATION_ACHTUNG);
    else if (mode_is_active(ALERT))
        set_indication(indication, LED_ALL, INDICATION_ALERT);

    // Не перезапускаем мигание, если требуемая индикация не изменилась.
    for (uint8_t i = 0; i < LED_COUNT; ++i)
    {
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
    update_remote_indication(REMOTE_1, previous[0]);
    update_remote_indication(REMOTE_2, previous[1]);
}

/* Обработчик системного таймера: только счётчик, без логики режимов. */
void SysTick_Handler(void)
{
    uptime_ms++;
}