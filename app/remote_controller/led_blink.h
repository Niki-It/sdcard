#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "button_combo/source.h"

// Специальное значение count для бесконечного мигания.
#define LED_BLINK_FOREVER UINT16_MAX

// Вызывать после LedController_Init, до начала мигания.
void LedBlink_Init(void);

// source: REMOTE_1 или REMOTE_2. Другие значения игнорируются.
// Первое переключение сразу; отсчёт от времени последнего Update.
// Перед первым Start вызвать Update с актуальным uptime_ms.
// По завершении или Stop восстанавливается исходное состояние.
// LED_BLINK_FOREVER — бесконечное мигание.
void LedBlink_Start(source_t source, uint16_t mask, uint16_t count,
                    uint32_t period_ms);
void LedBlink_Stop(source_t source, uint16_t mask);
void LedBlink_Update(uint32_t uptime_ms);

// Установка состояния с отменой мигания выбранных LED.
void LedBlink_Set(source_t source, uint16_t mask, bool enabled);
