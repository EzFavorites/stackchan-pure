#pragma once
/* Minimal task.h stub for the app_core host test: declares the surface only
 * (the setjmp runner variant is not needed; the test provides definitions). */
#include <stdint.h>
#include "FreeRTOS.h"

BaseType_t xTaskCreate(TaskFunction_t pvTaskCode, const char *pcName,
                       uint32_t ulStackDepth, void *pvParameters,
                       UBaseType_t uxPriority, TaskHandle_t *pxCreatedTask);
BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t pvTaskCode,
                                           const char *pcName,
                                           uint32_t ulStackDepth,
                                           void *pvParameters,
                                           UBaseType_t uxPriority,
                                           TaskHandle_t *pxCreatedTask,
                                           int xCoreID,
                                           uint32_t uxMemoryCaps);
void vTaskDelay(uint32_t ticks);
