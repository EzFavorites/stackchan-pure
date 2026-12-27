#include "camera_pace.h"

camera_pace_t camera_frame_pace(uint32_t now_ms, uint32_t slot_ms,
                                uint32_t min_interval_ms, bool force)
{
    camera_pace_t out;

    if (min_interval_ms == 0u || slot_ms == CAMERA_PACE_NO_SLOT) {
        out.process = true;
        out.slot = now_ms;
        return out;
    }

    /* Wrap-safe "elapsed since the slot >= interval", valid across the
     * uint32 millisecond rollover for gaps far below 2^31 ms. */
    uint32_t elapsed_ms = (uint32_t)(now_ms - slot_ms);
    out.process = force || elapsed_ms >= min_interval_ms;
    if (!out.process) {
        out.slot = slot_ms; /* skipped frames never move the schedule */
        return out;
    }

    if (elapsed_ms >= 2u * min_interval_ms) {
        out.slot = now_ms; /* resync: never chase a long-stale schedule */
    } else {
        out.slot = slot_ms + min_interval_ms;
    }
    return out;
}
