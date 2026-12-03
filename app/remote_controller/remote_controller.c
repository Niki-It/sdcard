#include "remote_controller.h"
#include "remote_transport.h"
#include <stddef.h>


#include "customcrc8/new_crc8.h"
#include <stm32f4xx_ll_bus.h>
#include <stm32f4xx_ll_gpio.h>
#include <stm32f4xx_ll_usart.h>

#define REMOTE_COUNT         2U
#define REMOTE_BAUDRATE      38400U
#define REQUEST_PERIOD_MS   10U
#define RESPONSE_TIMEOUT_MS 20U
#define REQUEST_LENGTH       4U
#define RESPONSE_LENGTH      5U
#define FRAME_MASK           0x03U

#define REMOTE_RECOVERY_EN 0

#if REMOTE_RECOVERY_EN == 1
#include "remote_recovery.h"
#endif

_Static_assert(RESPONSE_LENGTH <= REMOTE_TRANSPORT_RX_CAPACITY,
               "Transport RX buffer is too small");

typedef enum
{
    EXCHANGE_IDLE,
    EXCHANGE_WAIT_RESPONSE,
    EXCHANGE_EVENTS_PENDING
} ExchangeState;

typedef struct
{
    USART_TypeDef *usart;
    source_t source;
    ExchangeState state;
    uint32_t request_tick;
    uint8_t frame_number;
    uint16_t led_state;
    ButtonStatus buttons;
#if REMOTE_RECOVERY_EN == 1
    RemoteRecoveryContext recovery;
#endif
} ControllerContext;

static ControllerContext controllers[REMOTE_COUNT] =
{
    { .usart = UART4,  .source = REMOTE_1 },
    { .usart = USART2, .source = REMOTE_2 }
};


// --- Предварительные объявления функций ---

static void process_controller(ControllerContext *controller, uint32_t uptime_ms);
static void process_response(ControllerContext *controller, uint32_t uptime_ms);
static void start_request(ControllerContext *controller, uint32_t uptime_ms);
static void form_request(uint8_t *packet, uint8_t frame_number,
                         uint16_t led_state);
static void decode_events(ButtonStatus *buttons, const uint8_t *response);
void led_controller_usart_init(void);

// --- Получение событий приложением ---

void LedController_Update(uint32_t uptime_ms)
{
    for (uint8_t i = 0; i < REMOTE_COUNT; ++i)
        process_controller(&controllers[i], uptime_ms);
}

static void process_controller(ControllerContext *controller,
                               uint32_t uptime_ms)
{
    if (controller->state == EXCHANGE_WAIT_RESPONSE)
        process_response(controller, uptime_ms);

    // Готов к отправке и с времени последнего запроса прошло нужное время
    if (controller->state == EXCHANGE_IDLE &&
        uptime_ms - controller->request_tick >= REQUEST_PERIOD_MS)
    {
        start_request(controller, uptime_ms);
    }
}

// --- Обмен с одним пультом ---
static void process_response(ControllerContext *controller, uint32_t uptime_ms)
{
    uint8_t response[RESPONSE_LENGTH];
    bool crc_error = false;
    bool frame_error = false;

    if (RemoteTransport_TakeResponse(controller->usart, response, sizeof(response)))
    {
        crc_error = response[4] != crc(response, 4U);
        frame_error = response[0] != controller->frame_number;
        if (!crc_error && !frame_error)
        {
            #if REMOTE_RECOVERY_EN == 1
            RemoteRecovery_OnSuccess(&controller->recovery, controller->source, controller->frame_number);
            #endif
            decode_events(&controller->buttons, response);
            controller->state = EXCHANGE_EVENTS_PENDING;
            return;
        }
    }
    // запрос продолжается, ждем
    else if (uptime_ms - controller->request_tick < RESPONSE_TIMEOUT_MS)
    {
        return;
    }

    // Таймаут или ошибочный ответ: повторяем тот же кадр без Recovery.
    RemoteTransport_CancelResponse(controller->usart);

    #if REMOTE_RECOVERY_EN == 1
    RemoteRecovery_OnFailure(&controller->recovery, &controller->frame_number, crc_error, frame_error);
    #endif
    controller->state = EXCHANGE_IDLE;
}

static void start_request(ControllerContext *controller, uint32_t uptime_ms)
{
    uint8_t packet[REQUEST_LENGTH];
    form_request(packet, controller->frame_number, controller->led_state);

    const uint8_t *tx_data = packet;
    uint8_t tx_length = sizeof(packet);
    #if REMOTE_RECOVERY_EN == 1
    tx_data = RemoteRecovery_PrepareRequest(&controller->recovery, controller->source, controller->frame_number, packet, &tx_length);
    #endif

    if (RemoteTransport_Send(controller->usart, tx_data, tx_length, RESPONSE_LENGTH))
    {
        controller->request_tick = uptime_ms;
        controller->state = EXCHANGE_WAIT_RESPONSE;
    }
}

ButtonStatus LedController_GetButtons(void)
{
    for (uint8_t i = 0; i < REMOTE_COUNT; ++i)
    {
        ControllerContext *controller = &controllers[i];
        if (controller->state != EXCHANGE_EVENTS_PENDING)
            continue;

        ButtonStatus status = controller->buttons;
        status.ready = 1U;
        status.source = controller->source;

        // Подтверждение событий: разрешаем следующий номер кадра.
        controller->frame_number = (controller->frame_number + 1U) & FRAME_MASK;
        controller->state = EXCHANGE_IDLE;
        return status;
    }

    return (ButtonStatus)
    {
        .source = OUTSOURCE
    };
}

// --- Инициализация и обслуживание ---

void LedController_Init(void)
{
    for (uint8_t i = 0; i < REMOTE_COUNT; ++i)
    {
        ControllerContext *controller = &controllers[i];
        *controller = (ControllerContext){
            .usart = controller->usart,
            .source = controller->source
        };
    }
    RemoteTransport_Reset();
    led_controller_usart_init();
}

// --- Управление светодиодами ---

static ControllerContext *controller_for_source(source_t source)
{
    for (uint8_t i = 0; i < REMOTE_COUNT; ++i)
    {
        if (controllers[i].source == source)
            return &controllers[i];
    }
    return NULL;
}

void LedController_Set(source_t source, uint16_t mask, bool enabled)
{
    ControllerContext *controller = controller_for_source(source);
    if (controller == NULL)
        return;

    mask &= LED_ALL;
    if (enabled)
        controller->led_state |= mask;
    else
        controller->led_state &= (uint16_t)~mask;
}

uint16_t LedController_Get(source_t source, uint16_t mask)
{
    ControllerContext *controller = controller_for_source(source);
    return controller != NULL ? controller->led_state & mask : 0U;
}

// --- Протокол ---

static void form_request(uint8_t *packet, uint8_t frame_number,
                         uint16_t led_state)
{
    packet[0] = frame_number & FRAME_MASK;
    packet[1] = (uint8_t)((led_state >> 8) & 0x07U);
    packet[2] = (uint8_t)led_state;
    packet[3] = crc(packet, 3U);
}

static void decode_events(ButtonStatus *buttons, const uint8_t *response)
{
    uint32_t data = (uint32_t)response[3] |
                    ((uint32_t)response[2] << 8) |
                    ((uint32_t)(response[1] & 0x0FU) << 16);

    buttons->S1  = (ButtonEvent)((data >> 0)  & 0x03U);
    buttons->S2  = (ButtonEvent)((data >> 2)  & 0x03U);
    buttons->S3  = (ButtonEvent)((data >> 4)  & 0x03U);
    buttons->S4  = (ButtonEvent)((data >> 6)  & 0x03U);
    buttons->S5  = (ButtonEvent)((data >> 8)  & 0x03U);
    buttons->S6  = (ButtonEvent)((data >> 10) & 0x03U);
    buttons->S7  = (ButtonEvent)((data >> 12) & 0x03U);
    buttons->S8  = (ButtonEvent)((data >> 14) & 0x03U);
    buttons->S9  = (ButtonEvent)((data >> 16) & 0x03U);
    buttons->S10 = (ButtonEvent)((data >> 18) & 0x03U);
}

// --- Аппаратная конфигурация ---

void led_controller_clock_init(void)
{
    LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_GPIOA);
    LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_USART2);
    LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_UART4);
}

static void init_gpio(uint32_t pin, uint32_t alternate)
{
    LL_GPIO_InitTypeDef gpio = {0};
    gpio.Pin = pin;
    gpio.Mode = LL_GPIO_MODE_ALTERNATE;
    gpio.OutputType = LL_GPIO_OUTPUT_OPENDRAIN;
    gpio.Pull = LL_GPIO_PULL_NO;
    gpio.Speed = LL_GPIO_SPEED_FREQ_HIGH;
    gpio.Alternate = alternate;
    LL_GPIO_Init(GPIOA, &gpio);
}

void led_controller_gpio_init(void)
{
    init_gpio(LL_GPIO_PIN_0, LL_GPIO_AF_8); // UART4
    init_gpio(LL_GPIO_PIN_2, LL_GPIO_AF_7); // USART2
}

static void init_usart(USART_TypeDef *usart)
{
    LL_USART_InitTypeDef config = {0};
    config.BaudRate = REMOTE_BAUDRATE;
    config.DataWidth = LL_USART_DATAWIDTH_8B;
    config.StopBits = LL_USART_STOPBITS_1;
    config.Parity = LL_USART_PARITY_NONE;
    config.TransferDirection = LL_USART_DIRECTION_RX;
    config.HardwareFlowControl = LL_USART_HWCONTROL_NONE;
    config.OverSampling = LL_USART_OVERSAMPLING_16;

    LL_USART_Init(usart, &config);
    LL_USART_EnableHalfDuplex(usart);
    LL_USART_EnableIT_RXNE(usart);
    LL_USART_Enable(usart);
}

void led_controller_usart_init(void)
{
    for (uint8_t i = 0; i < REMOTE_COUNT; ++i)
        init_usart(controllers[i].usart);
}

void led_controller_nvic_init(void)
{
    NVIC_SetPriority(USART2_IRQn, 1U);
    NVIC_EnableIRQ(USART2_IRQn);
    NVIC_SetPriority(UART4_IRQn, 1U);
    NVIC_EnableIRQ(UART4_IRQn);
}
