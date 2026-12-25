#pragma once
#include "FreeRTOS.h"

typedef void *SemaphoreHandle_t;

SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t mutex, uint32_t ticks);
BaseType_t xSemaphoreGive(SemaphoreHandle_t mutex);
