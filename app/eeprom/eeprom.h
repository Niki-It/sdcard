#pragma once

#include <stdint.h>

/* Номера ячеек 0..63. Все значения uint32_t допустимы. */
#define EEPROM_CELL_COUNT 64U

typedef enum
{
    EEPROM_OK = 0,
    EEPROM_EMPTY,
    EEPROM_ERROR,
    EEPROM_INVALID_ADDRESS
} EEPROM_Status_t;

/* Вызывать последовательно из основного потока, вне прерываний.
 * Init читает сектор и восстанавливает кэш без записи во Flash.
 * Read меняет *data только при EEPROM_OK.
 * Write синхронна. При заполнении стирает и заново заполняет сектор.
 * При пропадании питания во время стирания/уплотнения возможна потеря всех ячеек. */
EEPROM_Status_t EEPROM_Init(void);
EEPROM_Status_t EEPROM_Read(uint16_t address, uint32_t *data);
EEPROM_Status_t EEPROM_Write(uint16_t address, uint32_t data);
