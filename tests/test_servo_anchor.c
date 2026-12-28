/* Host test: pure servo-anchor goal mapping (no clamp).
 * The anchor reads SCSCL_PRESENT_POSITION_L raw and writes it back verbatim
 * before torque-on. A naturally sagged head can rest OUTSIDE the commanded
 * pose range (e.g. tilt 56.6° = raw 872 while TILT_LIMIT_DEG=30); clamping
 * the goal would make torque-on dash the servo back into range. This test
 * pins the no-clamp contract: goal == raw for both in-range and out-of-range
 * positions (read==write bit-for-bit -> torque-on holds, zero motion). */
#include "servo_anchor.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    /* In-range positions pass through unchanged. */
    uint16_t gy = 0, gp = 0;
    servo_anchor_goal_from_raw(512, 512, &gy, &gp);
    assert(gy == 512 && gp == 512);

    /* Out-of-range natural rest (tilt 56.6° = raw 872, pan 1.6° = raw ~530):
     * the goal is the verbatim raw, NOT clamped to the 30°/60° range. */
    servo_anchor_goal_from_raw(530, 872, &gy, &gp);
    assert(gy == 530);
    assert(gp == 872);

    /* Extreme raw values (full 0..1023 range). */
    servo_anchor_goal_from_raw(0, 1023, &gy, &gp);
    assert(gy == 0 && gp == 1023);

    /* NULL out-pointers must be tolerated. */
    servo_anchor_goal_from_raw(100, 200, NULL, NULL);

    printf("servo_anchor: all assertions passed\n");
    return 0;
}
