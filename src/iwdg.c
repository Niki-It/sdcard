
#include "iwdg.h"
#include "stm32f4xx_ll_iwdg.h"

#define IWDG_RELOAD_VALUE 2498U

void IWDG_Init(void)
{
#if IWDG_ENABLE
    /* Enable IWDG */
    LL_IWDG_Enable(IWDG);

    /* Enable write access */
    LL_IWDG_EnableWriteAccess(IWDG);

    /* Set prescaler /128 */
    LL_IWDG_SetPrescaler(IWDG, LL_IWDG_PRESCALER_128);

    /* Set reload value */
    LL_IWDG_SetReloadCounter(IWDG, IWDG_RELOAD_VALUE);

    /* Wait for register update */
    while (!LL_IWDG_IsReady(IWDG)) {}

    /* Refresh watchdog */
    LL_IWDG_ReloadCounter(IWDG);
#endif
}

void IWDT_Feed(void)
{
#if IWDG_ENABLE
    LL_IWDG_ReloadCounter(IWDG);
#endif
}
