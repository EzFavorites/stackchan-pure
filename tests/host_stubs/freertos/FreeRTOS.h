#pragma once
/* Minimal FreeRTOS.h stub for host-side app_head tests (single-threaded). */
#include <stdint.h>

typedef int BaseType_t;
typedef unsigned int UBaseType_t;
typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);

#define pdPASS 1
#define portMAX_DELAY 0xFFFFFFFFu
#define pdMS_TO_TICKS(ms) ((uint32_t)(ms))
#define tskNO_AFFINITY 0x7fffffff
