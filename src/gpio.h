#ifndef GPIO_H
#define GPIO_H

#include "stm32f4xx.h"
#include "stm32f4xx_ll_gpio.h"

#include "aic3104.h"
#include "mux.h"
#include "remote_controller/remote_controller.h"

#define CODEC_I2C_PORT       GPIOB
#define CODEC_I2C_SCL_PIN    LL_GPIO_PIN_10
#define CODEC_I2C_SDA_PIN    LL_GPIO_PIN_11
#define CODEC_I2C_GPIO_AF    LL_GPIO_AF_4

#define AMP_PORT        GPIOB
#define RELAY_K1         LL_GPIO_PIN_6
#define RELAY_K2         LL_GPIO_PIN_7
#define MUTE_AMP1_PIN   LL_GPIO_PIN_8
#define MUTE_AMP2_PIN   LL_GPIO_PIN_9

#define MUTE_OPER_PORT  GPIOA
#define MUTE_OPER_PIN   LL_GPIO_PIN_7

void GPIO_Init(void);

#endif