#pragma once
/* Host-test harness for components/app_head/app_head.c.
 *
 * Includes the .c under test with the heavy BSP/FreeRTOS/esp_log surface
 * replaced by in-process fakes (tests/host_stubs/ + the fakes in
 * test_head_lock.c). The mutex is simulated as a plain int: xSemaphoreTake
 * blocks (returns 0) while locked, so any early return path that forgets to
 * release the lock is caught by an explicit assertion instead of hanging.
 *
 * Compiled with `-Itests/host_stubs` ahead of the repo include dirs so the
 * BSP/ESP headers resolve to the stubs; app_head.h and head_rail.h come
 * from components/app_head/include (real). */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Fake BSP state, inspected by the tests. */
typedef struct {
    bool initialized;
    bool torque_on;
    bool power_set;      /* current servo power rail state */
    int power_set_calls;
    int torque_calls;
    int pose_calls;
    bool rail_settled;   /* st.settled returned to app_head_init */
    bool rail_enabled;   /* st.enabled returned to app_head_init */
    int anchor_calls;    /* bsp_servo_anchor_at_boot() calls */
    /* Pose the read fake returns (defaults to 0). */
    float read_pan;
    float read_tilt;
    /* Last timed pose the head task commanded (for boot-hold proof). */
    bool pose_sent;
    float last_pan;
    float last_tilt;
    uint16_t last_move_time_ms;
    uint16_t last_moving_speed;
} head_bsp_fakes_t;

extern head_bsp_fakes_t head_fakes;

/* Reset globals that persist across subtests (app_head.c statics). */
void head_fakes_reset(void);

/* ---- include the unit under test (resolves the stubs above) ---------- */
#include "app_head.c"
