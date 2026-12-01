#include "remote_transport.h"

#include <stddef.h>
#include <string.h>
#include <stm32f4xx_ll_usart.h>

typedef enum
{
    RX_IDLE,
    RX_WAITING,
    RX_READY
} ReceiveState;

typedef struct
{
    uint8_t response[REMOTE_TRANSPORT_RX_CAPACITY];
    uint8_t response_length;
    uint8_t received;
    volatile ReceiveState state;
} TransportContext;

static TransportContext usart2_context;
static TransportContext uart4_context;

static TransportContext *get_context(USART_TypeDef *usart)
{
    if (usart == USART2)
        return &usart2_context;
    if (usart == UART4)
        return &uart4_context;
    return NULL;
}

void RemoteTransport_Reset(void)
{
    usart2_context = (TransportContext){0};
    uart4_context = (TransportContext){0};
}

static void send_sync(USART_TypeDef *usart, const uint8_t *data, uint8_t length)
{
    LL_USART_SetTransferDirection(usart, LL_USART_DIRECTION_TX);

    for (uint8_t i = 0; i < length; ++i)
    {
        while (!LL_USART_IsActiveFlag_TXE(usart)) {}
        LL_USART_TransmitData8(usart, data[i]);
    }

    while (!LL_USART_IsActiveFlag_TC(usart)) {}
    LL_USART_ClearFlag_TC(usart);
}

bool RemoteTransport_Send(
    USART_TypeDef *usart, const uint8_t *tx, 
    uint8_t tx_length, uint8_t response_length
)
{
    TransportContext *context = get_context(usart);

    if (context->state != RX_IDLE || response_length > REMOTE_TRANSPORT_RX_CAPACITY)
    {
        return false;
    }

    context->received = 0U;
    context->response_length = response_length;
    send_sync(usart, tx, tx_length);


    context->state = RX_WAITING;
    LL_USART_SetTransferDirection(usart, LL_USART_DIRECTION_RX);

    return true;
}

static void process_rx_byte(TransportContext *context, uint8_t byte)
{
    if (context->state != RX_WAITING)
        return;

    context->response[context->received++] = byte;

    if (context->received == context->response_length)
    {
        context->state = RX_READY;
    }
}

static void process_usart_irq(USART_TypeDef *usart, TransportContext *context)
{
    bool ore = LL_USART_IsActiveFlag_ORE(usart);
    bool fe = LL_USART_IsActiveFlag_FE(usart);
    bool ne = LL_USART_IsActiveFlag_NE(usart);

    if (LL_USART_IsActiveFlag_RXNE(usart))
    {
        uint8_t byte = LL_USART_ReceiveData8(usart);
        process_rx_byte(context, byte);
    }

    else if (ore || fe || ne)
    {
        LL_USART_ClearFlag_ORE(usart);
    }
}

void usart2_handler(void)
{
    process_usart_irq(USART2, &usart2_context);
}

void uart4_handler(void)
{
    process_usart_irq(UART4, &uart4_context);
}

bool RemoteTransport_TakeResponse(
    USART_TypeDef *usart, uint8_t *response, uint8_t capacity
)
{
    TransportContext *context = get_context(usart);
    if (context->state != RX_READY || capacity < context->response_length)
        return false;

    memcpy(response, context->response, context->response_length);
    context->state = RX_IDLE;
    return true;
}

void RemoteTransport_CancelResponse(USART_TypeDef *usart)
{
    TransportContext *context = get_context(usart);
    if (context != NULL)
        context->state = RX_IDLE;
}
