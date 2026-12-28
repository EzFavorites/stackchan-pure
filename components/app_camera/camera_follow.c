#include "camera_follow.h"

camera_follow_action_t camera_follow_edge(bool tracking, bool *prev)
{
    bool was = *prev;
    *prev = tracking;
    if (tracking && !was) {
        return CAMERA_FOLLOW_RESYNC;
    }
    if (!tracking && was) {
        return CAMERA_FOLLOW_RELEASE;
    }
    return CAMERA_FOLLOW_NONE;
}