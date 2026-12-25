#pragma once
/* Minimal task.h stub for host-side app_head tests. */
#include <stdint.h>
#include "FreeRTOS.h"

BaseType_t xTaskCreate(TaskFunction_t pvTaskCode, const char *pcName,
                       uint32_t ulStackDepth, void *pvParameters,
                       UBaseType_t uxPriority, TaskHandle_t *pxCreatedTask);
void vTaskDelay(uint32_t ticks);

BaseType_t xTaskCreate(TaskFunction_t pvTaskCode, const char *pcName,
                       uint32_t ulStackDepth, void *pvParameters,
                       UBaseType_t uxPriority, TaskHandle_t *pxCreatedTask)
{
    (void)pvTaskCode;
    (void)pcName;
    (void)ulStackDepth;
    (void)pvParameters;
    (void)uxPriority;
    if (pxCreatedTask) *pxCreatedTask = (TaskHandle_t)1;
    return pdPASS;
}

void vTaskDelay(uint32_t ticks)
{
    (void)ticks;
}
