/* STM32F405RG, сектор 11, VDD 2,7..3,6 В, программирование по 32 бита.
 * Вызовы сериализованы основным циклом. Другие операции Flash одновременно запрещены. */
#include "eeprom.h"
#include <stdbool.h>
#include <stddef.h>
#include "stm32f4xx.h"

#define SECTOR_START  0x080E0000UL
#define SECTOR_END    0x08100000UL
#define SLOT_COUNT    ((SECTOR_END - SECTOR_START) / 8U)

#if EEPROM_CELL_COUNT == 0 || EEPROM_CELL_COUNT >= SLOT_COUNT
#error "Invalid EEPROM cell count"
#endif

static uint32_t values[EEPROM_CELL_COUNT];
static bool present[EEPROM_CELL_COUNT];
static uint32_t next_slot;
static bool ready;

/* Аппаратная часть. Эти символы определены в STM32F405xx_FLASH.ld. */
extern const uint8_t __eeprom_start__[];
extern const uint8_t __eeprom_end__[];

#define FLASH_ERRORS (FLASH_SR_OPERR | FLASH_SR_WRPERR | FLASH_SR_PGAERR | \
                      FLASH_SR_PGPERR | FLASH_SR_PGSERR)

static bool layout_ok(void)
{
    return (uintptr_t)__eeprom_start__ == SECTOR_START &&
           (uintptr_t)__eeprom_end__ == SECTOR_END;
}

static volatile uint32_t *slot_ptr(uint32_t slot)
{
    return (volatile uint32_t *)(uintptr_t)(SECTOR_START + slot * 8U);
}

static bool flash_begin(void)
{
    if ((FLASH->SR & FLASH_SR_BSY) || !(FLASH->CR & FLASH_CR_LOCK)) return false;
    FLASH->KEYR = 0x45670123U;
    FLASH->KEYR = 0xCDEF89ABU;
    if (FLASH->CR & FLASH_CR_LOCK) return false;
    FLASH->SR = FLASH_ERRORS | FLASH_SR_EOP;
    return true;
}

static void flash_end(void)
{
    FLASH->CR = FLASH_CR_LOCK;
}

/* Сбрасываем кэш данных интерфейса Flash перед проверочным чтением. */
static bool flash_finish(void)
{
    while (FLASH->SR & FLASH_SR_BSY) { }
    const uint32_t status = FLASH->SR;
    FLASH->CR = 0U;
    FLASH->SR = FLASH_ERRORS | FLASH_SR_EOP;
    const uint32_t acr = FLASH->ACR;
    FLASH->ACR = acr & ~FLASH_ACR_DCEN;
    FLASH->ACR = (acr & ~FLASH_ACR_DCEN) | FLASH_ACR_DCRST;
    FLASH->ACR = acr & ~FLASH_ACR_DCEN;
    FLASH->ACR = acr;
    __DSB();
    return (status & FLASH_ERRORS) == 0U;
}

static bool program_word(volatile uint32_t *dst, uint32_t value)
{
    if (*dst != UINT32_MAX) return false;
    if (value == UINT32_MAX) return true;
    FLASH->CR = FLASH_CR_PSIZE_1 | FLASH_CR_PG;
    *dst = value;
    __DSB();
    return flash_finish() && *dst == value;
}

/* В проекте IWDG включён до инициализации звука. Во время долгого стирания
 * код и литералы должны быть в RAM. Линковщик включает .RamFunc в .data.
 * Ограничиваем число перезагрузок IWDG на случай зависания контроллера. */
__attribute__((section(".RamFunc"), noinline))
static void erase_from_ram(void)
{
    uint32_t budget = 168000000U;
    IWDG->KR = 0xAAAAU;
    FLASH->CR |= FLASH_CR_STRT;
    __DSB();
    while (FLASH->SR & FLASH_SR_BSY)
    {
        if (budget != 0U && (--budget & 4095U) == 0U)
            IWDG->KR = 0xAAAAU;
    }
    IWDG->KR = 0xAAAAU;
}

static bool erase_sector(void)
{
    const uint32_t mask = __get_PRIMASK();
    __disable_irq();
    FLASH->CR = FLASH_CR_PSIZE_1 | FLASH_CR_SER | (11U << 3U);
    erase_from_ram();
    const bool ok = flash_finish();
    __set_PRIMASK(mask);
    if (!ok) return false;
    for (uint32_t i = 0; i < SLOT_COUNT; ++i)
    {
        volatile uint32_t *p = slot_ptr(i);
        if (p[0] != UINT32_MAX || p[1] != UINT32_MAX) return false;
    }
    return true;
}

/* Журнал. Первое слово — номер и его инверсия, второе — данные.
 * Инверсия помогает выявить неполную запись номера без увеличения записи. */
static uint32_t make_tag(uint16_t address)
{
    return ((uint32_t)(uint16_t)~address << 16U) | address;
}

EEPROM_Status_t EEPROM_Init(void)
{
    ready = false;
    if (!layout_ok()) return EEPROM_ERROR;
    for (unsigned i = 0; i < EEPROM_CELL_COUNT; ++i) present[i] = false;
    next_slot = 0U;
    for (uint32_t i = 0; i < SLOT_COUNT; ++i)
    {
        volatile uint32_t *p = slot_ptr(i);
        const uint32_t tag = p[0];
        const uint32_t data = p[1];
        if (tag == UINT32_MAX && data == UINT32_MAX) continue;
        next_slot = i + 1U;  /* Не используем заново частично записанную пару. */
        const uint16_t address = (uint16_t)tag;
        if (address < EEPROM_CELL_COUNT && tag == make_tag(address))
        {
            values[address] = data;
            present[address] = true;
        }
    }
    ready = true;
    return EEPROM_OK;
}

EEPROM_Status_t EEPROM_Read(uint16_t address, uint32_t *data)
{
    if (address >= EEPROM_CELL_COUNT) return EEPROM_INVALID_ADDRESS;
    if (!ready || data == NULL) return EEPROM_ERROR;
    if (!present[address]) return EEPROM_EMPTY;
    *data = values[address];
    return EEPROM_OK;
}

static bool append(uint16_t address, uint32_t data)
{
    if (next_slot >= SLOT_COUNT) return false;
    volatile uint32_t *p = slot_ptr(next_slot++);
    /* Сначала данные, затем признак завершённой записи. */
    return program_word(&p[1], data) && program_word(&p[0], make_tag(address));
}

static bool compact(uint16_t address, uint32_t data)
{
    if (!erase_sector()) return false;
    next_slot = 0U;
    for (uint16_t i = 0; i < EEPROM_CELL_COUNT; ++i)
    {
        if (i == address || !present[i]) continue;
        if (!append(i, values[i])) return false;
    }
    return append(address, data);
}

EEPROM_Status_t EEPROM_Write(uint16_t address, uint32_t data)
{
    if (address >= EEPROM_CELL_COUNT) return EEPROM_INVALID_ADDRESS;
    if (!ready) return EEPROM_ERROR;
    if (present[address] && values[address] == data) return EEPROM_OK;
    if (!flash_begin()) return EEPROM_ERROR;

    const bool full = next_slot >= SLOT_COUNT;
    const bool ok = full ? compact(address, data) : append(address, data);
    flash_end();
    if (!ok)
    {
        /* После неудачного стирания/переноса кэш может расходиться с Flash. */
        if (full) ready = false;
        return EEPROM_ERROR;
    }
    values[address] = data;
    present[address] = true;
    return EEPROM_OK;
}
