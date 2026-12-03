#pragma once

#ifndef IWDG_ENABLE
#define IWDG_ENABLE  0U
#endif

void IWDG_Init(void);
void IWDT_Feed(void);

