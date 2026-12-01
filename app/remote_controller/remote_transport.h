#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stm32f405xx.h>

#define REMOTE_TRANSPORT_RX_CAPACITY 5U

// Только из основного контекста, кроме обработчиков IRQ.
// Reset предназначен для начальной инициализации до начала обмена.
void RemoteTransport_Reset(void);

// Синхронная передача, затем асинхронный приём response_length байтов.
// false: передача не началась. Данные tx используются только внутри вызова.
bool RemoteTransport_Send(USART_TypeDef *usart, const uint8_t *tx,
                          uint8_t tx_length, uint8_t response_length);
bool RemoteTransport_TakeResponse(USART_TypeDef *usart, uint8_t *response,
                                  uint8_t capacity);
void RemoteTransport_CancelResponse(USART_TypeDef *usart);

void usart2_handler(void);
void uart4_handler(void);
