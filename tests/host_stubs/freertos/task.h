#pragma once
/* Minimal task.h stub for host-side app_head tests. */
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

/* Captured by xTaskCreate so the host test can drive head_task directly.
 * head_task is an infinite while(1) loop, so vTaskDelay longjmps back to
 * the test after one loop iteration (setjmp is installed by the test). */
#include <setjmp.h>

static TaskFunction_t s_test_task_fn;
static void *s_test_task_arg;
static int s_test_task_runs;
static jmp_buf s_test_task_env;
static int s_test_task_armed;
static uint32_t s_test_task_delayed_ticks;
static int s_test_task_delay_count;   /* vTaskDelay calls in this run_once */
/* Recorded by the WithCaps create path so host tests can assert the memory
 * caps / core affinity the firmware actually asks for (a stub that discards
 * them would let a SPIRAM->INTERNAL regression pass silently). */
static uint32_t s_test_task_caps;
static int s_test_task_core;
static const char *s_test_task_name;

BaseType_t xTaskCreate(TaskFunction_t pvTaskCode, const char *pcName,
                       uint32_t ulStackDepth, void *pvParameters,
                       UBaseType_t uxPriority, TaskHandle_t *pxCreatedTask)
{
    (void)pcName;
    (void)ulStackDepth;
    (void)uxPriority;
    s_test_task_fn = pvTaskCode;
    s_test_task_arg = pvParameters;
    if (pxCreatedTask) *pxCreatedTask = (TaskHandle_t)1;
    return pdPASS;
}

BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t pvTaskCode,
                                           const char *pcName,
                                           uint32_t ulStackDepth,
                                           void *pvParameters,
                                           UBaseType_t uxPriority,
                                           TaskHandle_t *pxCreatedTask,
                                           int xCoreID,
                                           uint32_t uxMemoryCaps)
{
    s_test_task_core = xCoreID;
    s_test_task_caps = uxMemoryCaps;
    s_test_task_name = pcName;
    return xTaskCreate(pvTaskCode, pcName, ulStackDepth, pvParameters,
                       uxPriority, pxCreatedTask);
}

void vTaskDelay(uint32_t ticks)
{
    s_test_task_delayed_ticks += ticks;
    /* head_task loops `while(1){ vTaskDelay(...); ...body... }`. The first
     * delay in a run_once is consumed so the body executes once; the second
     * (top of the next iteration) longjmps back to the test. */
    s_test_task_delay_count++;
    if (s_test_task_armed && s_test_task_delay_count >= 2) {
        longjmp(s_test_task_env, 1);
    }
}

/* Host-test driver: run the captured task until vTaskDelay returns us.
 * Installs setjmp on the first call; each call executes one loop iteration
 * (delay at the top of head_task -> longjmp -> back here). */
static int test_task_run_once(void)
{
    if (!s_test_task_fn) return 0;
    if (setjmp(s_test_task_env) == 0) {
        s_test_task_delay_count = 0;
        s_test_task_armed = 1;
        s_test_task_fn(s_test_task_arg);
        s_test_task_armed = 0;
    }
    s_test_task_runs++;
    return 1;
}

static void test_task_reset_capture(void)
{
    s_test_task_fn = 0;
    s_test_task_arg = 0;
    s_test_task_runs = 0;
    s_test_task_armed = 0;
    s_test_task_delayed_ticks = 0;
    s_test_task_caps = 0;
    s_test_task_core = 0;
    s_test_task_name = 0;
}
