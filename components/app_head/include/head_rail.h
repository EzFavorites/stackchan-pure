#pragma once

#include <stdbool.h>
#include "head_planner.h"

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

/* True when the head must run its first-tick anchor (read encoders, write
 * that pose back, enable torque) before any motion. On boot the recovery
 * predicate is false (bus live, rail up, torque never dropped while the
 * switch was off), so without this the first tick would fall straight into
 * idle target selection and drive to a random pose before the encoders
 * were ever read. The anchor runs exactly once, on the first tick where
 * the bus is live and the rail is up and we are not asleep. */
static inline bool head_needs_first_tick_anchor(bool bus_initialized,
                                                bool rail_off,
                                                bool sleeping,
                                                bool already_anchored)
{
    return bus_initialized && !rail_off && !sleeping && !already_anchored;
}

/* True when idle drift is permitted: at least one operator command has
 * been received (so a boot with no command HOLDS the actual pose) and the
 * boot/wake grace window has elapsed. While false, the head must hold the
 * live pose rather than pick a random idle target. */
static inline bool head_idle_drift_allowed(uint32_t now, uint32_t grace_until,
                                           bool have_command)
{
    return have_command && !head_in_grace(now, grace_until);
}
