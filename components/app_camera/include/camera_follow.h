#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Camera-follow hold gate edge actions (07b45e2: the tracking-hold release
 * must run at the top of the camera loop, before the `!want` idle continue). */
typedef enum {
    CAMERA_FOLLOW_NONE = 0, /* tracking state unchanged */
    CAMERA_FOLLOW_RESYNC,   /* tracking just enabled: restart step cadence */
    CAMERA_FOLLOW_RELEASE,  /* tracking just stopped: release the hold */
} camera_follow_action_t;

/* Pure edge detector for the camera-follow hold gate.
 *
 * `tracking` is `follow && woken` for the current loop pass; `*prev` is the
 * value from the previous pass. Returns the transition action and stores
 * `tracking` back into `*prev`. Kept pure so the hold-release edge (the
 * 07b45e2 fix) is host-testable even when the servos are disabled, where
 * app_head_look_at()/app_head_set_track_pose() return early and the release
 * cannot be observed through /state. */
camera_follow_action_t camera_follow_edge(bool tracking, bool *prev);

#ifdef __cplusplus
}
#endif