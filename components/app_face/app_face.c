#include "app_face.h"

#include <string.h>

#define STYLE_TRANSITION_MS 300
static bool s_style_init;
static face_style_t s_style_cur;
static face_style_t s_style_from;
static face_style_t s_style_to;
static int64_t s_style_t0_us;

static bool style_equal(const face_style_t *a, const face_style_t *b)
{
    return a->eye_curve == b->eye_curve &&
           a->mouth_curve == b->mouth_curve &&
           a->cheek_blush == b->cheek_blush &&
           a->eye_scale == b->eye_scale &&
           a->blink_rate_scale == b->blink_rate_scale &&
           a->breath_depth_scale == b->breath_depth_scale &&
           a->open_weight == b->open_weight &&
           a->mouth_weight == b->mouth_weight;
}

static face_style_t style_current(const char *emotion, int64_t now_us)
{
    face_style_t target;
    face_style_target(emotion != NULL ? emotion : "neutral", &target);
    if (!s_style_init) {
        s_style_cur = s_style_from = s_style_to = target;
        s_style_t0_us = now_us;
        s_style_init = true;
        return s_style_cur;
    }
    if (!style_equal(&target, &s_style_to)) {
        s_style_from = s_style_cur;
        s_style_to = target;
        s_style_t0_us = now_us;
    }
    int elapsed_ms = (int)((now_us - s_style_t0_us) / 1000);
    if (elapsed_ms >= STYLE_TRANSITION_MS) {
        s_style_cur = s_style_to;
    } else {
        face_style_ease(&s_style_cur, &s_style_from, &s_style_to,
                        elapsed_ms, STYLE_TRANSITION_MS);
    }
    return s_style_cur;
}

void app_face_reset(void)
{
    s_style_init = false;
}

void app_face_render_frame(const app_face_frame_t *frame, uint16_t *pixels,
                           int64_t now_us)
{
    if (frame == NULL || pixels == NULL) return;

    face_style_t st = style_current(frame->emotion, now_us);
    int intent = frame->intent;
    if (intent < FACE_INTENT_IDLE || intent > FACE_INTENT_TILTED) intent = FACE_INTENT_IDLE;
    face_style_apply_intent(&st, (face_intent_t)intent);

    face_model_t model = {
        .palette = frame->palette,
        .geometry = frame->geometry,
        .decorator = frame->decorator,
        .bubble = (frame->bubble != NULL && frame->bubble[0] != '\0') ? frame->bubble : NULL,
        .battery_percent = frame->battery_percent,
        .battery_charging = frame->charging,
        .eye_curve = st.eye_curve,
        .mouth_curve = st.mouth_curve,
        .cheek_blush = st.cheek_blush,
        .eye_scale = st.eye_scale,
        .left_closed = frame->eye_closed,
        .right_closed = frame->eye_closed,
        .left_weight = frame->eye_closed ? 0 : st.open_weight,
        .right_weight = frame->eye_closed ? 0 : st.open_weight,
        .mouth_weight = st.mouth_weight,
        .mouth_open = frame->mouth_open,
        .eye_dx = frame->drift_x,
        .eye_dy = frame->drift_y + frame->breath_px,
        .mouth_dx = 0,
        .mouth_dy = frame->breath_px + frame->mouth_micro_y,
    };
    if (frame->sleeping) face_apply_sleep(&model);

    face_canvas_t canvas = {
        .pixels = pixels,
        .width = FACE_CANVAS_W,
        .height = FACE_CANVAS_H,
    };
    face_draw(&canvas, &model);
    if (frame->toast != NULL && frame->toast[0] != '\0') {
        face_draw_toast(&canvas, frame->toast_level, frame->toast);
    }
}
