#include "led_blink.h"
#include "remote_controller.h"

#define INFINITE_TOGGLES_MIN (UINT32_MAX - 1U)

typedef struct
{
    uint32_t last_tick;
    uint32_t period_ms;
    uint32_t toggles_left;
} BlinkState;

static BlinkState blinking[LED_COUNT];
static uint32_t current_tick;

void LedBlink_Init(void)
{
    current_tick = 0U;
    for (uint8_t i = 0; i < LED_COUNT; ++i)
        blinking[i] = (BlinkState){0};
}

static void finish_blink(BlinkState *item, uint16_t bit)
{
    // Нечётный остаток означает, что состояние инвертировано.
    if (item->toggles_left & 1U)
        LedController_Set(bit, LedController_Get(bit) == 0U);

    item->toggles_left = 0U;
}

void LedBlink_Start(uint16_t mask, uint16_t count,
                    uint32_t period_ms)
{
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

        BlinkState *item = &blinking[i];
        // Повторный Start сохраняет базовое состояние, а не текущую фазу.
        finish_blink(item, bit);

        *item = (BlinkState)
        {
            .last_tick = current_tick,
            .period_ms = period_ms,
            .toggles_left = count == LED_BLINK_FOREVER
                ? UINT32_MAX : (uint32_t)count * 2U - 1U
        };
        LedController_Set(bit, LedController_Get(bit) == 0U);
    }
}

void LedBlink_Stop(uint16_t mask)
{
    for (uint8_t i = 0; i < LED_COUNT; ++i)
    {
        uint16_t bit = (uint16_t)(1U << i);
        BlinkState *item = &blinking[i];
        if ((mask & bit) && item->toggles_left != 0U)
            finish_blink(item, bit);
    }
}

void LedBlink_Update(uint32_t uptime_ms)
{
    current_tick = uptime_ms;

    for (uint8_t i = 0; i < LED_COUNT; ++i)
    {
        BlinkState *item = &blinking[i];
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
                finish_blink(item, bit);
                continue;
            }
            item->toggles_left -= steps;
        }

        item->last_tick += steps * item->period_ms;
        if (steps & 1U)
            LedController_Set(bit, LedController_Get(bit) == 0U);
    }
}

void LedBlink_Set(uint16_t mask, bool enabled)
{
    LedBlink_Stop(mask);
    LedController_Set(mask, enabled);
}
