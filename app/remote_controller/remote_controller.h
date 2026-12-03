#pragma once

#include <stdint.h>
#include <stdbool.h>

#include "button_combo/source.h"

// Светодиоды
#define LED_VD1  (1U << 0)
#define LED_PRM  LED_VD1

#define LED_VD2  (1U << 1)
#define LED_GGS1 LED_VD2

#define LED_VD3  (1U << 2)
#define LED_F1   LED_VD3

#define LED_VD4  (1U << 3)
#define LED_GGS2 LED_VD4

#define LED_VD5  (1U << 4)
#define LED_F2   LED_VD5

#define LED_VD6  (1U << 5)
#define LED_APB  LED_VD6

#define LED_VD7  (1U << 6)
#define LED_MINUS LED_VD7

#define LED_VD8  (1U << 7)
#define LED_PRD  LED_VD8

#define LED_VD9  (1U << 8)
#define LED_ALERT LED_VD9

#define LED_VD10 (1U << 9)
#define LED_PLUS LED_VD10

#define LED_VD11 (1U << 10)
#define LED_MICRO LED_VD11


#define LED_COUNT 11U
#define LED_ALL ((1U << LED_COUNT) - 1U)

// События кнопок
typedef enum
{
    NO_EVENT,
    SHORT_EVENT,
    DOUBLE_SHORT,
    LONG_EVENT
} ButtonEvent;

typedef struct
{
    uint8_t ready;
    source_t source;

    ButtonEvent S1;
    ButtonEvent S2;
    ButtonEvent S3;
    ButtonEvent S4;
    ButtonEvent S5;
    ButtonEvent S6;
    ButtonEvent S7;
    ButtonEvent S8;
    ButtonEvent S9;
    ButtonEvent S10;
} ButtonStatus;

// Инициализация и обслуживание
void LedController_Init(void);
void LedController_Update(uint32_t uptime_ms);
ButtonStatus LedController_GetButtons(void);

// Управление светодиодами конкретного пульта (REMOTE_1 или REMOTE_2).
// Другие source: Set ничего не делает, Get возвращает 0.
/// @brief Зажечь или погасить указанные светодиоды enabled = true (зажечь) enabled = false (погасить)
void LedController_Set(source_t source, uint16_t mask, bool enabled);
// Текущая выходная маска (не подтверждённое состояние пульта).
uint16_t LedController_Get(source_t source, uint16_t mask);

// Настройка периферии. Init вызывает только настройку USART.
void led_controller_clock_init(void);
void led_controller_gpio_init(void);
void led_controller_usart_init(void);
void led_controller_nvic_init(void);

// Вызываются из соответствующих обработчиков IRQ.
void usart2_handler(void);
void uart4_handler(void);
