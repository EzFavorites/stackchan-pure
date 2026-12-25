#pragma once

#include <stdbool.h>

/*
 * Pure servo-rail / bus-recovery predicates for the head task. Extracted so
 * the master-switch state machine is host-testable (tests/test_head_rail.c).
 *
 * Invariant: s_rail_off == true means the servo power rail is physically
 * OFF. BSP initialises the rail LOW, so the boot truth is rail off until
 * app_main raises it.
 */

/* Enabled branch should raise the rail / init the bus / torque-on this tick:
 * true when the switch was just re-enabled (torque was dropped while the
 * master switch was off), the bus is still uninitialised (switch off at
 * boot, or a failed lazy init), or the rail is physically off (runtime
 * off->on). With all three false the servo path is already live and the
 * task must NOT re-run power-on/init/torque on every tick. */
static inline bool head_enabled_needs_recovery(bool disabled_torque_dropped,
                                               bool servo_initialized,
                                               bool rail_off)
{
    return disabled_torque_dropped || !servo_initialized || rail_off;
}
