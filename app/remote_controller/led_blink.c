#include "led_blink.h"
#include "remote_controller.h"

#include <string.h>

#define INFINITE_TOGGLES_MIN (UINT32_MAX - 1U)

typedef struct
{
    uint32_t last_tick;
    uint32_t period_ms;
    uint32_t toggles_left;
} BlinkState;

static BlinkState blinking[2][LED_COUNT];
static uint32_t current_tick;

void LedBlink_Init(void)
{
    current_tick = 0U;
    memset(blinking, 0, sizeof(blinking));
}

static BlinkState *blinking_for_source(source_t source)
{
    if (source == REMOTE_1) return blinking[0];
    if (source == REMOTE_2) return blinking[1];
    return NULL;
}

static void finish_blink(source_t source, BlinkState *item, uint16_t bit)
{
    // Нечётный остаток означает, что состояние инвертировано.
    if (item->toggles_left & 1U)
        LedController_Set(source, bit, LedController_Get(source, bit) == 0U);

    item->toggles_left = 0U;
}

void LedBlink_Start(source_t source, uint16_t mask, uint16_t count,
                    uint32_t period_ms)
{
    BlinkState *items = blinking_for_source(source);
    if (items == NULL) return;

    mask &= LED_ALL;
    if (mask == 0U || count == 0U)
        return;
    if (period_ms == 0U)
        period_ms = 1U;

    for (uint8_t i = 0; i < LED_COUNT; ++i)
    {
        uint16_t bit = (uint16_t)(1U << i);
        if (!(mask & bit))
            continue;

        BlinkState *item = &items[i];
        // Повторный Start сохраняет базовое состояние, а не текущую фазу.
        finish_blink(source, item, bit);

        *item = (BlinkState)
        {
            .last_tick = current_tick,
            .period_ms = period_ms,
            .toggles_left = count == LED_BLINK_FOREVER
                ? UINT32_MAX : (uint32_t)count * 2U - 1U
        };
        LedController_Set(source, bit, LedController_Get(source, bit) == 0U);
    }
}

void LedBlink_Stop(source_t source, uint16_t mask)
{
    BlinkState *items = blinking_for_source(source);
    if (items == NULL) return;

    for (uint8_t i = 0; i < LED_COUNT; ++i)
    {
        uint16_t bit = (uint16_t)(1U << i);
        BlinkState *item = &items[i];
        if ((mask & bit) && item->toggles_left != 0U)
            finish_blink(source, item, bit);
    }
}

static void update_remote(source_t source, BlinkState *items, uint32_t uptime_ms)
{
    for (uint8_t i = 0; i < LED_COUNT; ++i)
    {
        BlinkState *item = &items[i];
        if (item->toggles_left == 0U)
            continue;

        uint32_t steps = (uptime_ms - item->last_tick) / item->period_ms;
        if (steps == 0U)
            continue;

        uint16_t bit = (uint16_t)(1U << i);

        // для бесконечного меняем последний бит toggles_left
        if (item->toggles_left >= INFINITE_TOGGLES_MIN)
        {
            item->toggles_left ^= steps & 1U;
        }
        else
        {
            if (steps >= item->toggles_left)
            {
                finish_blink(source, item, bit);
                continue;
            }
            item->toggles_left -= steps;
        }

        item->last_tick += steps * item->period_ms;
        if (steps & 1U)
            LedController_Set(source, bit, LedController_Get(source, bit) == 0U);
    }
}

void LedBlink_Update(uint32_t uptime_ms)
{
    current_tick = uptime_ms;
    update_remote(REMOTE_1, blinking[0], uptime_ms);
    update_remote(REMOTE_2, blinking[1], uptime_ms);
}

void LedBlink_Set(source_t source, uint16_t mask, bool enabled)
{
    LedBlink_Stop(source, mask);
    LedController_Set(source, mask, enabled);
}
