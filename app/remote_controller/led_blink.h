#pragma once

#include <stdbool.h>
#include <stdint.h>

// Специальное значение count для бесконечного мигания.
#define LED_BLINK_FOREVER UINT16_MAX

// Вызывать после LedController_Init, до начала мигания.
void LedBlink_Init(void);

// Первое переключение сразу; время отсчитывается от uptime_ms.
// По завершении или Stop восстанавливается исходное состояние.
// count: 0 — без изменений, 1..65534 — число циклов,
// LED_BLINK_FOREVER — бесконечное мигание.
void LedBlink_Start(uint16_t mask, uint16_t count,
                    uint32_t period_ms, uint32_t uptime_ms);
void LedBlink_Stop(uint16_t mask);
void LedBlink_Update(uint32_t uptime_ms);

// Установка состояния с отменой мигания выбранных LED.
void LedBlink_Set(uint16_t mask, bool enabled);
