#include "app_face.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 320
#define H 240

static uint16_t frame[W * H];

static uint32_t crc32_bytes(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static uint32_t frame_crc(const uint16_t *px)
{
    uint8_t bytes[W * H * 2];
    for (int i = 0; i < W * H; ++i) {
        bytes[i * 2] = (uint8_t)(px[i] & 0xFF);
        bytes[i * 2 + 1] = (uint8_t)(px[i] >> 8);
    }
    return crc32_bytes(bytes, sizeof(bytes));
}

typedef struct {
    char label[64];
    uint32_t crc;
} golden_entry_t;

static golden_entry_t golden[128];
static int golden_count;

static int load_golden(const char *path)
{
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        fprintf(stderr, "cannot open golden file %s\n", path);
        return -1;
    }
    char line[256];
    while (fgets(line, sizeof(line), f) != NULL) {
        if (line[0] == '#' || line[0] == '\n') continue;
        char label[64];
        unsigned crc;
        if (sscanf(line, "%63s %x", label, &crc) == 2 && golden_count < 128) {
            strncpy(golden[golden_count].label, label, 63);
            golden[golden_count].label[63] = '\0';
            golden[golden_count].crc = crc;
            golden_count++;
        }
    }
    fclose(f);
    return golden_count;
}

static void base_model(face_model_t *m)
{
    memset(m, 0, sizeof(*m));
    m->palette = "default";
    m->geometry = "default";
    m->decorator = NULL;
    m->bubble = NULL;
    m->battery_percent = -1;
    m->eye_curve = 0;
    m->mouth_curve = 0;
    m->cheek_blush = 0;
    m->eye_scale = 128;
    m->left_weight = 100;
    m->right_weight = 100;
    m->mouth_weight = 0;
    m->mouth_open = 0.0f;
}

static void apply_emotion_style(face_model_t *m, const char *emotion)
{
    face_style_t st;
    face_style_target(emotion, &st);
    m->eye_curve = st.eye_curve;
    m->mouth_curve = st.mouth_curve;
    m->cheek_blush = st.cheek_blush;
    m->eye_scale = st.eye_scale;
    m->left_weight = st.open_weight;
    m->right_weight = st.open_weight;
    m->mouth_weight = st.mouth_weight;
}

static void render_crc(const char *dump_dir, const char *label)
{
    if (dump_dir != NULL) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s.rgb565", dump_dir, label);
        /* sanitize ':' for filesystem */
        for (char *p = path; *p; ++p) if (*p == ':') *p = '_';
        FILE *f = fopen(path, "wb");
        if (f != NULL) {
            fwrite(frame, 2, W * H, f);
            fclose(f);
        }
    }
}

typedef struct {
    char label[64];
    uint32_t crc;
} result_t;

static result_t results[128];
static int result_count;

static void run_label(const char *label, const face_model_t *m, const char *dump_dir)
{
    face_canvas_t c = {.pixels = frame, .width = W, .height = H};
    memset(frame, 0, sizeof(frame));
    face_draw(&c, m);
    uint32_t crc = frame_crc(frame);
    if (dump_dir != NULL) render_crc(dump_dir, label);
    strncpy(results[result_count].label, label, 63);
    results[result_count].label[63] = '\0';
    results[result_count].crc = crc;
    result_count++;
}

static void add_numeric(const char *label, int value)
{
    strncpy(results[result_count].label, label, 63);
    results[result_count].label[63] = '\0';
    results[result_count].crc = (uint32_t)value;
    result_count++;
}

static void run_toast_label(const char *label, const char *level, const char *text,
                            const char *dump_dir)
{
    face_canvas_t c = {.pixels = frame, .width = W, .height = H};
    face_model_t m;
    base_model(&m);
    memset(frame, 0, sizeof(frame));
    face_draw(&c, &m);
    face_draw_toast(&c, level, text);
    uint32_t crc = frame_crc(frame);
    if (dump_dir != NULL) render_crc(dump_dir, label);
    strncpy(results[result_count].label, label, 63);
    results[result_count].label[63] = '\0';
    results[result_count].crc = crc;
    result_count++;
}

int main(int argc, char **argv)
{
    const char *golden_path = "firmware-c/tests/golden/face_golden.txt";
    const char *dump_dir = NULL;
    if (argc > 1) golden_path = argv[1];
    if (argc > 3 && strcmp(argv[2], "--dump") == 0) dump_dir = argv[3];

    if (load_golden(golden_path) <= 0) return 2;

    static const char *const emotions[] = {
        "neutral", "happy", "sad", "sleepy", "surprised", "angry", "doubt",
        "boring", "hi", "loved", "curious", "confused", "mad",
    };
    static const char *const palettes[] = {"default", "dark", "cute", "dog"};
    static const char *const geometries[] = {"default", "chibi", "wide", "sleepy"};
    static const char *const decorators[] = {
        "heart", "sweat", "dizzy", "ear", "pairing", "angry", "shy", "thinking",
    };

    face_model_t m;
    char label[64];

    base_model(&m);
    run_label("default", &m, dump_dir);

    for (size_t i = 0; i < sizeof(emotions) / sizeof(emotions[0]); ++i) {
        base_model(&m);
        apply_emotion_style(&m, emotions[i]);
        snprintf(label, sizeof(label), "emotion:%s", emotions[i]);
        run_label(label, &m, dump_dir);
    }

    for (size_t i = 0; i < sizeof(palettes) / sizeof(palettes[0]); ++i) {
        base_model(&m);
        m.palette = palettes[i];
        snprintf(label, sizeof(label), "palette:%s", palettes[i]);
        run_label(label, &m, dump_dir);
    }

    for (size_t i = 0; i < sizeof(geometries) / sizeof(geometries[0]); ++i) {
        base_model(&m);
        m.geometry = geometries[i];
        snprintf(label, sizeof(label), "geometry:%s", geometries[i]);
        run_label(label, &m, dump_dir);
    }

    for (size_t i = 0; i < sizeof(decorators) / sizeof(decorators[0]); ++i) {
        base_model(&m);
        m.decorator = decorators[i];
        snprintf(label, sizeof(label), "decorator:%s", decorators[i]);
        run_label(label, &m, dump_dir);
    }

    base_model(&m);
    m.bubble = "hi";
    run_label("bubble:hi", &m, dump_dir);
    base_model(&m);
    m.bubble = "hello there, this bubble is deliberately too long to fit";
    run_label("bubble:long", &m, dump_dir);
    base_model(&m);
    m.bubble = "wow! 123 +/- #@";
    run_label("bubble:punct", &m, dump_dir);
    base_model(&m);
    m.bubble = "";
    run_label("bubble:empty", &m, dump_dir);

    const int percents[] = {0, 9, 10, 24, 25, 49, 50, 74, 75, 100};
    for (size_t i = 0; i < sizeof(percents) / sizeof(percents[0]); ++i) {
        base_model(&m);
        m.battery_percent = percents[i];
        snprintf(label, sizeof(label), "battery:%d", percents[i]);
        run_label(label, &m, dump_dir);
    }
    base_model(&m);
    m.battery_percent = 50;
    m.battery_charging = true;
    run_label("battery:charge", &m, dump_dir);

    base_model(&m);
    m.left_closed = true;
    m.right_closed = true;
    m.left_weight = 0;
    m.right_weight = 0;
    run_label("anim:blink_closed", &m, dump_dir);

    base_model(&m);
    m.left_weight = 50;
    m.right_weight = 50;
    run_label("anim:blink_half", &m, dump_dir);

    base_model(&m);
    m.mouth_open = 0.5f;
    run_label("anim:mouth_open_50", &m, dump_dir);

    base_model(&m);
    m.mouth_open = 1.0f;
    run_label("anim:mouth_open_100", &m, dump_dir);

    base_model(&m);
    apply_emotion_style(&m, "happy");
    m.mouth_open = 0.4f;
    run_label("anim:happy_mouth_open", &m, dump_dir);

    base_model(&m);
    apply_emotion_style(&m, "happy");
    face_apply_sleep(&m);
    run_label("sleep", &m, dump_dir);

    base_model(&m);
    apply_emotion_style(&m, "happy");
    m.decorator = "heart";
    m.bubble = "yay";
    m.battery_percent = 50;
    m.battery_charging = true;
    run_label("combined:happy", &m, dump_dir);

    run_toast_label("toast:info", "info", "warn message 123!", dump_dir);
    run_toast_label("toast:warn", "warn", "warn message 123!", dump_dir);
    run_toast_label("toast:error", "error", "warn message 123!", dump_dir);

    {
        face_canvas_t c = {.pixels = frame, .width = W, .height = H};
        base_model(&m);
        memset(frame, 0, sizeof(frame));
        face_draw(&c, &m);
        face_draw_passkey(&c, 123456);
        results[result_count].crc = frame_crc(frame);
        strncpy(results[result_count].label, "passkey:123456", 63);
        results[result_count].label[63] = '\0';
        result_count++;

        base_model(&m);
        memset(frame, 0, sizeof(frame));
        face_draw(&c, &m);
        face_draw_passkey(&c, 42);
        face_draw_toast(&c, "error", "oh no");
        results[result_count].crc = frame_crc(frame);
        strncpy(results[result_count].label, "overlay:passkey_toast", 63);
        results[result_count].label[63] = '\0';
        result_count++;
    }

    /* Numeric animation goldens (Rust modifier outputs). */
    {
        int dx, dy;
        face_gaze_target_offset(false, 0, 0, true, 10.0f, 6.0f, false, 0, 0, 0, &dx, &dy);
        add_numeric("anim:gaze_tracking_dx", dx);
        add_numeric("anim:gaze_tracking_dy", dy);
        face_gaze_target_offset(false, 0, 0, true, 30.0f, 0.0f, false, 0, 0, 0, &dx, &dy);
        add_numeric("anim:gaze_clamp_dx", dx);
        face_gaze_target_offset(true, 0.2f, -0.4f, true, 10.0f, 6.0f, false, 0, 0, 0, &dx, &dy);
        add_numeric("anim:gaze_centroid_dx", dx);
        add_numeric("anim:gaze_centroid_dy", dy);
        face_gaze_target_offset(false, 0, 0, false, 0, 0, true, 1.0f, 0.0f, 0.0f, &dx, &dy);
        add_numeric("anim:gaze_point_dx", dx);
        add_numeric("anim:gaze_point_dy", dy);
    }
    {
        face_microsaccade_t ms;
        face_microsaccade_init(&ms, 0xA17E5ACCu);
        int first_t = 0, first_dx = 0, first_dy = 0, found = 0;
        for (unsigned t = 0; t < 5000; t += 33) {
            int dx, dy;
            face_microsaccade_step(&ms, t, true, &dx, &dy);
            if (!found && (dx != 0 || dy != 0)) {
                first_t = (int)t;
                first_dx = dx;
                first_dy = dy;
                found = 1;
                break;
            }
        }
        add_numeric("anim:micro_first_ms", first_t);
        add_numeric("anim:micro_first_dx", first_dx);
        add_numeric("anim:micro_first_dy", first_dy);
        int rdx, rdy;
        face_microsaccade_step(&ms, 5100, false, &rdx, &rdy);
        add_numeric("anim:micro_reset_dx", rdx);
        add_numeric("anim:micro_reset_dy", rdy);
    }
    {
        face_style_t st;
        face_style_target("neutral", &st);
        st.cheek_blush = 100;
        st.eye_curve = 10;
        st.open_weight = 100;
        face_style_apply_intent(&st, FACE_INTENT_PETTED);
        add_numeric("anim:intent_blush", st.cheek_blush);
        add_numeric("anim:intent_eye_curve", st.eye_curve);
        add_numeric("anim:intent_open_weight", st.open_weight);

        face_style_target("neutral", &st);
        st.cheek_blush = 240;
        st.eye_curve = 110;
        face_style_apply_intent(&st, FACE_INTENT_PETTED);
        add_numeric("anim:intent_blush_sat", st.cheek_blush);
        add_numeric("anim:intent_eye_curve_sat", st.eye_curve);
    }
    {
        int attention_ms = face_blink_open_ms(
            face_blink_effective_rate(128, false, true), 5200);
        int engaged_ms = face_blink_open_ms(
            face_blink_effective_rate(128, true, false), 5200);
        add_numeric("anim:blink_close_ms_attention", attention_ms);
        add_numeric("anim:blink_close_ms_engaged", engaged_ms);
    }
    add_numeric("anim:decor_heart_hold_ms", FACE_DECOR_HEART_HOLD_MS);
    add_numeric("anim:decor_sweat_hold_ms", FACE_DECOR_SWEAT_HOLD_MS);
    add_numeric("anim:decor_dizzy_hold_ms", FACE_DECOR_DIZZY_HOLD_MS);
    {
        face_mouth_from_audio_t mouth;
        face_mouth_from_audio_init(&mouth);
        float v;
        v = face_mouth_from_audio_step(&mouth, 0, false, 0.0f, 0.05f);
        add_numeric("anim:mouth_rms005_t0", (int)(v * 100000.0f));
        v = face_mouth_from_audio_step(&mouth, 33, false, 0.0f, 0.0f);
        add_numeric("anim:mouth_rms0_t33", (int)(v * 100000.0f));
        v = face_mouth_from_audio_step(&mouth, 66, false, 0.0f, 0.0f);
        add_numeric("anim:mouth_rms0_t66", (int)(v * 100000.0f));
        v = face_mouth_from_audio_step(&mouth, 100, true, 0.8f, 0.0f);
        add_numeric("anim:mouth_tx08_t100", (int)(v * 100000.0f));
        v = face_mouth_from_audio_step(&mouth, 133, false, 0.0f, 0.0f);
        add_numeric("anim:mouth_txoff_t133", (int)(v * 100000.0f));
    }

    int pass = 0, fail = 0;
    for (int i = 0; i < result_count; ++i) {
        const golden_entry_t *g = NULL;
        for (int j = 0; j < golden_count; ++j) {
            if (strcmp(results[i].label, golden[j].label) == 0) { g = &golden[j]; break; }
        }
        if (g == NULL) {
            printf("FAIL %-28s (missing golden label)\n", results[i].label);
            fail++;
        } else if (g->crc == results[i].crc) {
            printf("PASS %-28s %08x\n", results[i].label, results[i].crc);
            pass++;
        } else {
            printf("FAIL %-28s got %08x want %08x\n", results[i].label,
                   results[i].crc, g->crc);
            fail++;
        }
    }
    for (int j = 0; j < golden_count; ++j) {
        int found = 0;
        for (int i = 0; i < result_count; ++i) {
            if (strcmp(results[i].label, golden[j].label) == 0) { found = 1; break; }
        }
        if (!found) {
            printf("FAIL %-28s (golden label not rendered by C test)\n", golden[j].label);
            fail++;
        }
    }
    /* Host checks for the pure animation math ported from Rust modifiers. */
    {
        face_style_t from, to, mid;
        face_style_target("neutral", &from);
        face_style_target("happy", &to);
        face_style_ease(&mid, &from, &to, 150, 300);
        struct { const char *name; int got; int want; } chk[] = {
            {"unit:style_ease_half_eye_curve", mid.eye_curve, 35},
            {"unit:style_ease_half_cheek_blush", mid.cheek_blush, 80},
            {"unit:style_ease_half_eye_scale", mid.eye_scale, 128},
            {"unit:style_ease_half_open_weight", mid.open_weight, 100},
            {"unit:style_ease_half_mouth_weight", mid.mouth_weight, 0},
            {"unit:breath_t0_neutral", face_breath_offset_px(0, 128, false), -1},
            {"unit:breath_t1500_neutral", face_breath_offset_px(1500, 128, false), 0},
            {"unit:breath_t3000_neutral", face_breath_offset_px(3000, 128, false), 1},
            {"unit:breath_t2500_attention", face_breath_offset_px(2500, 128, true), 0},
            {"unit:blink_open_128", face_blink_open_ms(128, 5200), 5200},
            {"unit:blink_open_48", face_blink_open_ms(48, 5200), 13866},
            {"unit:blink_open_suppressed", face_blink_open_ms(0, 5200), 0},
            {"unit:blink_rate_attention", face_blink_effective_rate(48, false, true), 24},
            {"unit:blink_rate_engaged", face_blink_effective_rate(128, true, false), 255},
            {"unit:blink_rate_suppressed", face_blink_effective_rate(0, true, true), 0},
        };
        for (size_t i = 0; i < sizeof(chk) / sizeof(chk[0]); ++i) {
            if (chk[i].got == chk[i].want) {
                printf("PASS %-28s %d\n", chk[i].name, chk[i].got);
                pass++;
            } else {
                printf("FAIL %-28s got %d want %d\n", chk[i].name,
                       chk[i].got, chk[i].want);
                fail++;
            }
        }
        face_style_t sleepy;
        face_style_target("sleepy", &sleepy);
        face_style_apply_mood(&sleepy, "sleepy");
        struct { const char *name; int got; int want; } mood[] = {
            {"unit:mood_sleepy_blink", sleepy.blink_rate_scale, 19},
            {"unit:mood_sleepy_breath", sleepy.breath_depth_scale, 255},
        };
        for (size_t i = 0; i < sizeof(mood) / sizeof(mood[0]); ++i) {
            if (mood[i].got == mood[i].want) {
                printf("PASS %-28s %d\n", mood[i].name, mood[i].got);
                pass++;
            } else {
                printf("FAIL %-28s got %d want %d\n", mood[i].name,
                       mood[i].got, mood[i].want);
                fail++;
            }
        }
        uint32_t rng = 1;
        int xs = (int)face_xorshift32(&rng);
        if (xs == 270369) {
            printf("PASS %-28s %d\n", "unit:xorshift32_seed1", xs);
            pass++;
        } else {
            printf("FAIL %-28s got %d want 270369\n", "unit:xorshift32_seed1", xs);
            fail++;
        }
    }

    printf("summary: %d passed, %d failed (%d goldens)\n", pass, fail, golden_count);
    return fail == 0 ? 0 : 1;
}
