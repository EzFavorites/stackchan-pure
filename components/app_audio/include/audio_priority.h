#pragma once

#include "audio_queue.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure-C phrase -> priority mapping for the audio queue (no ESP-IDF deps,
 * host-testable).
 *
 * The audio_queue contract reserves IMPORTANT and CRITICAL for operators
 * that must preempt a normal reply (barge-in SFX / urgent announcements)
 * and BACKGROUND for background chimes. A baked TTS phrase or the probe
 * pseudo-phrase is NORMAL.
 */

/* Priority for a phrase when the caller uses the default
 * app_audio_play_phrase(). */
app_audio_priority_t app_audio_priority_for_phrase(const char *phrase);

#ifdef __cplusplus
}
#endif
