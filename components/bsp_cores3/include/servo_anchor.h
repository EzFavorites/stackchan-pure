#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Pure anchor-goal mapping for the SCSCL boot / wake / re-enable anchor.
 * Extracted so the no-clamp contract is host-testable (tests/test_servo_anchor.c).
 *
 * The anchor reads the live encoder and writes it back as the goal before
 * torque-on. The goal must be the RAW position read from
 * SCSCL_PRESENT_POSITION_L, verbatim: the commanded-pose clamp
 * (PAN_LIMIT_DEG / TILT_LIMIT_DEG) is deliberately bypassed, because a
 * naturally sagged head can rest outside the command range (e.g. tilt 56.6°
 * = raw 872 while TILT_LIMIT_DEG=30). Clamping the goal would make
 * torque-on dash the servo back into range — the exact "anchor dashes"
 * regression this guards against. read==write bit-for-bit means torque-on
 * holds the servo in place (zero motion).
 */

static inline void servo_anchor_goal_from_raw(uint16_t yaw_raw, uint16_t pitch_raw,
                                              uint16_t *goal_yaw, uint16_t *goal_pitch)
{
    if (goal_yaw != NULL) *goal_yaw = yaw_raw;
    if (goal_pitch != NULL) *goal_pitch = pitch_raw;
}
