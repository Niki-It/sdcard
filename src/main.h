#pragma once

#include <stdint.h>
#include "stm32f4xx.h"
#include "stm32f4xx_ll_utils.h"
#include <stm32f4xx_ll_bus.h>
#include "stm32f4xx_ll_rcc.h"
#include "stm32f4xx_ll_tim.h"

#include "SEGGER_RTT.h"

#include "NVIC.h"
#include "gpio.h"
#include "clock.h"
#include "aic3104.h"
#include "mux.h"
#include "debounce.h"
#include "i2s/i2s2.h"
#include "tusb.h"
#include "sdio/sdio.h"
#include "remote_controller/remote_controller.h"
#include "remote_controller/led_blink.h"
#include "button_combo/button_combo.h"
#include "storage/fs.h"
#include "../lib/Helix/src/pub/mp3dec.h"
#include "iwdg.h"
#include "media/mp3_decoder.h"
#include "media/wav_encoder.h"
#include "media/wav_decoder.h"
#include "media/audio_playback.h"
#include "perf_counter/perf_counter.h"
#include "i2c.h"
#include "stdbool.h"
#include "stdio.h"
#include "memory.h"
#include "amp.h"
#include "announce.h"
#include "button_combo/source.h"

/* ============================================================================
 * Результат обработки, режимы и события приложения
 * ========================================================================== */
typedef enum
{
    HANDLER_PROCESSING = 0,
    HANDLER_FINISHED,
    HANDLER_ERROR
} handler_responce_t;

typedef enum
{
    ALERT = 0,
    ACHTUNG,
    RECEIVE,
    GGS1,
    GGS2,
    APB1,
    APB2,
    ANNOUNCE,
    PHRASE,
    RECORD,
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

/* События обрабатываются синхронно. Тип определяет поле параметров. */
typedef enum
{
    ALERT_TOGGLE = 0,
    ACHTUNG_PRESSED,
    ACHTUNG_RELEASED,

    TRK_PRESSED,
    TRK_RELEASED,

    RECEIVE_SET,
    RECEIVE_START,
    RECEIVE_FINISHED,

    TRANSMISSION_START,
    TRANSMISSION_STOP,

    AUTO_ANNOUNCE_TOGGLE,
    AUTO_ANNOUNCE_FINISHED,
    ANNOUNCE_START,
    ANNOUNCE_FINISHED,
    ANNOUNCE_HOLD,
    ANNOUNCE_RELEASE,

    PHRASE_START,
    PHRASE_FINISHED,
    PHRASE_ERROR,

    RECORD_UNLOCK,
    RECORD_UNLOCK_EXPIRED,
    RECORD_CHECK_COMBINATION,
    RECORD_ERROR,

    VOLUME_CHANGE
} app_event_type_t;

typedef struct
{
    app_event_type_t type;
    source_t source;

    union
    {
        int button;                 // F1/F2 или NO_BUTTON при проверке записи
        receive_mode_t receive;     // RECEIVE_SET
        app_mode_t transmission;    // TRANSMISSION_START, TRANSMISSION_STOP

        struct
        {
            uint8_t number;
            app_mode_t output;
        } phrase;

        struct
        {
            int button;
            bool increase;
        } volume;
    };
} app_event_t;

/* ============================================================================
 * Прототипы функций
 * ========================================================================== */

int main(void);
void periph_init(void);
void SysTick_Handler(void);

/* Обработка комбинации кнопок одного пульта. */
void flush_combo(FlushContext context);

/* Миллисекунды от SysTick; переполнение учитывается при вычитании. */
extern volatile uint32_t uptime_ms;
