#include "audio_priority.h"

#include <string.h>

/*
 * Operator-visible chirps are barge-in SFX: a wake chirp, listen prompt,
 * pickup confirmation, startle, low-battery alert or camera-mode edge must
 * preempt a normal reply that is currently playing (audio_queue preempts
 * when the incoming rank strictly exceeds the in-flight rank). Everything
 * else — baked TTS phrases (greeting/acknowledge_name/battery_low) and the
 * `__probe__` pseudo-phrase — stays NORMAL so replies queue in order.
 */
static const char *const k_barge_in[] = {
    "wake_chirp",
    "pickup_chirp",
    "startle_chirp",
    "low_battery_chirp",
    "camera_mode_entered_chirp",
    "camera_mode_exited_chirp",
};

app_audio_priority_t app_audio_priority_for_phrase(const char *phrase)
{
    if (phrase == NULL) {
        return APP_AUDIO_PRIORITY_NORMAL;
    }
    for (size_t i = 0; i < sizeof(k_barge_in) / sizeof(k_barge_in[0]); ++i) {
        if (strcmp(phrase, k_barge_in[i]) == 0) {
            return APP_AUDIO_PRIORITY_IMPORTANT;
        }
    }
    return APP_AUDIO_PRIORITY_NORMAL;
}
