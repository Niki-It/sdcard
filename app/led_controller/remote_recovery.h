#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "button_combo/source.h"

typedef struct
{
    uint8_t failed_requests;
    bool active;
    uint32_t attempts;
    uint32_t crc_errors;
    uint32_t frame_errors;
    uint8_t padded_request[5];
} RemoteRecoveryContext;

// Нулевой контекст соответствует нормальному обмену.
void RemoteRecovery_OnSuccess(RemoteRecoveryContext *context,
                              source_t source, uint8_t frame_number);
void RemoteRecovery_OnFailure(RemoteRecoveryContext *context,
                              uint8_t *frame_number,
                              bool crc_error, bool frame_error);

// Возвращает исходный пакет либо пакет с префиксом 0xFF.
// Указатель действителен до следующего вызова для этого контекста.
const uint8_t *RemoteRecovery_PrepareRequest(RemoteRecoveryContext *context,
                                            source_t source, uint8_t frame_number,
                                            const uint8_t *packet, uint8_t *length);
