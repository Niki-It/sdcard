#include "remote_recovery.h"

#include <stdio.h>
#include <string.h>

#define MAX_FAILED_REQUESTS 20U
#define SHIFT_PERIOD         4U
#define LOG_PERIOD         100U
#define FRAME_MASK           0x03U
#define PADDING_BYTE         0xFFU

static const char *remote_name(source_t source)
{
    switch (source)
    {
        case REMOTE_1: return "remote1";
        case REMOTE_2: return "remote2";
        default:       return "unknown";
    }
}

void RemoteRecovery_OnSuccess(RemoteRecoveryContext *context,
                              source_t source, uint8_t frame_number)
{
    if (context->active)
    {
        printf("RECOVERY OK: %s, attempt %lu, frame %u\r\n",
               remote_name(source), (unsigned long)context->attempts,
               (unsigned)frame_number);
    }
    context->active = false;
    context->failed_requests = 0U;
    context->attempts = 0U;
}

void RemoteRecovery_OnFailure(RemoteRecoveryContext *context,
                              uint8_t *frame_number,
                              bool crc_error, bool frame_error)
{
    if (crc_error)   context->crc_errors++;
    if (frame_error) context->frame_errors++;

    if (!context->active)
    {
        if (++context->failed_requests < MAX_FAILED_REQUESTS)
            return;
        context->active = true;
    }

    // Перебираем номера кадров только в режиме восстановления.
    *frame_number = (*frame_number + 1U) & FRAME_MASK;
}

static void print_diagnostics(const RemoteRecoveryContext *context,
                              source_t source, uint8_t frame_number)
{
    uint32_t phase = ((context->attempts - 1U) / SHIFT_PERIOD) % 4U;
    printf("RECOVERY: %s, attempt %lu, frame %u, phase %lu\r\n",
           remote_name(source), (unsigned long)context->attempts,
           (unsigned)frame_number, (unsigned long)phase);
    printf("CRC=%lu FRAME=%lu\r\n",
           (unsigned long)context->crc_errors,
           (unsigned long)context->frame_errors);
}

const uint8_t *RemoteRecovery_PrepareRequest(RemoteRecoveryContext *context,
                                            source_t source, uint8_t frame_number,
                                            const uint8_t *packet, uint8_t *length)
{
    if (!context->active)
        return packet;

    ++context->attempts;
    if (context->attempts % LOG_PERIOD == 0U)
        print_diagnostics(context, source, frame_number);

    // После каждого полного перебора номеров смещаем границу на один байт.
    if (context->attempts > 1U &&
        (context->attempts - 1U) % SHIFT_PERIOD == 0U &&
        *length < sizeof(context->padded_request))
    {
        context->padded_request[0] = PADDING_BYTE;
        memcpy(context->padded_request + 1U, packet, *length);
        ++*length;
        return context->padded_request;
    }
    return packet;
}
