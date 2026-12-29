/* Host regression test for the B4 gate: app_core_init()/apply_settings()
 * must NOT touch the servo (app_head_set_enabled) unless settings are
 * loaded AND readable. Compiles the REAL app_core.c against fakes for its
 * whole extern surface + real cJSON, so removing the gate (e.g. dropping
 * app_settings_loaded()) fails the build/test.
 *
 * No ESP-IDF: host stubs supply the esp_* headers; cJSON comes from
 * managed_components. */
#include "esp_app_desc.h"

#include "app_core.h"
#include "app_settings.h"
#include "app_runtime.h"
#include "app_sensors.h"
#include "app_sidecar.h"
#include "app_health.h"
#include "app_ota.h"
#include "bsp_cores3.h"
#include "app_audio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"


#include <stdio.h>
#include <string.h>

#include <cJSON.h>


/* ---- test observable state -------------------------------------- */
static int g_head_set_enabled_calls;
static bool g_head_set_enabled_last;
static bool g_settings_loaded;
static bool g_settings_get_ok;
static app_settings_t g_settings;

static int g_auto_release_calls;
static int g_trims_calls;
static int g_lcd_calls;
static int g_camera_follow_calls;
static int g_backlight_calls;
static int g_runtime_get_calls;
static int g_head_offsets_calls;
static int g_reload_flags_calls;
static int g_touch_cb_calls;
static int g_sidecar_cb_calls;
static int g_time_settings_calls;

static void reset_state(void)
{
    g_head_set_enabled_calls = 0;
    g_head_set_enabled_last = false;
    g_settings_loaded = false;
    g_settings_get_ok = false;
    memset(&g_settings, 0, sizeof(g_settings));
    g_settings.servo_enabled = true;   /* worst case cfg (see gate comment) */
    g_auto_release_calls = 0;
    g_trims_calls = 0;
    g_lcd_calls = 0;
    g_camera_follow_calls = 0;
    g_backlight_calls = 0;
    g_runtime_get_calls = 0;
    g_head_offsets_calls = 0;
    g_reload_flags_calls = 0;
    g_touch_cb_calls = 0;
    g_sidecar_cb_calls = 0;
    g_time_settings_calls = 0;
}

/* ---- fakes for app_core.c extern surface ------------------------- */

/* app_settings. Model the REAL contract: app_settings_get() returns the
 * in-RAM config with ESP_OK once the module is initialised — "loaded" is a
 * separate bool. When settings are NOT loaded the in-RAM config is the
 * DEFAULT one; the RON default for servo_enabled is now FALSE (owner), but
 * the tests below use a cfg with servo_enabled=true as the WORST CASE to
 * pin the gate: a regression that drops app_settings_loaded() must never
 * apply any cfg (even one that would enable the servo) before the settings
 * file is actually read. */
bool app_settings_loaded(void) { return g_settings_loaded; }
esp_err_t app_settings_get(app_settings_t *out)
{
    if (!g_settings_get_ok) return ESP_FAIL;
    *out = g_settings;
    return ESP_OK;
}

/* app_head */
void app_head_set_auto_torque_release_ms(uint32_t ms) { (void)ms; g_auto_release_calls++; }
void app_head_set_enabled(bool enabled)
{
    g_head_set_enabled_calls++;
    g_head_set_enabled_last = enabled;
}
void app_head_set_offsets(float yaw, float tilt) { (void)yaw; (void)tilt; g_head_offsets_calls++; }
void app_head_look_at(float pan, float tilt, uint32_t hold) { (void)pan; (void)tilt; (void)hold; }
void app_head_set_sleeping(bool s) { (void)s; }
void app_head_set_torque(bool t) { (void)t; }
void app_head_get_target(float *p, float *t) { if (p) *p = 0; if (t) *t = 0; }
void app_head_get_actual(bool *v, float *p, float *t) { if (v) *v = false; if (p) *p = 0; if (t) *t = 0; }
void app_head_get_offsets(float *y, float *t) { if (y) *y = 0; if (t) *t = 0; }

/* bsp_cores3 */
esp_err_t bsp_servo_set_trims(float pan, float tilt) { (void)pan; (void)tilt; g_trims_calls++; return ESP_OK; }
esp_err_t bsp_power_set_backlight(uint8_t v) { (void)v; g_backlight_calls++; return ESP_OK; }
void bsp_py32_set_leds(const uint16_t *v, size_t n) { (void)v; (void)n; }
void bsp_py32_get_servo_power_status(bsp_servo_power_status_t *out)
{
    if (out) { out->enabled = false; out->attempts = 0; out->settled = true; }
}
int bsp_audio_volume_pct(void) { return 70; }
bool bsp_audio_muted(void) { return false; }

/* app_avatar */
void app_avatar_set_lcd_enabled(bool e) { (void)e; g_lcd_calls++; }
void app_avatar_set_camera_follow(bool e) { (void)e; g_camera_follow_calls++; }
void app_avatar_reload_flags(void) { g_reload_flags_calls++; }
void app_avatar_set_sleeping(bool s) { (void)s; }
void app_avatar_set_emotion(const char *e, uint32_t h) { (void)e; (void)h; }
void app_avatar_set_mood(const char *m) { (void)m; }
void app_avatar_set_palette(const char *p) { (void)p; }
void app_avatar_set_geometry(const char *g) { (void)g; }
void app_avatar_set_decorator(const char *n, uint32_t h) { (void)n; (void)h; }
void app_avatar_push_toast(const char *l, const char *m) { (void)l; (void)m; }
void app_avatar_set_camera_mode(bool e) { (void)e; }
bool app_avatar_camera_mode(void) { return false; }
void app_avatar_set_last_reply(bool ok, uint32_t seq, const char *text)
{ (void)ok; (void)seq; (void)text; }
void app_avatar_start_listen(uint32_t d) { (void)d; }
void app_avatar_enter_pairing(uint32_t d) { (void)d; }
void app_avatar_enter_thinking(uint32_t h) { (void)h; }
void app_avatar_exit_thinking(void) {}
void app_avatar_reset_holds(void) {}
void app_avatar_get(app_avatar_snapshot_t *out)
{
    if (out) { memset(out, 0, sizeof(*out)); }
}
void app_avatar_get_blit_stats(app_avatar_blit_stats_t *out)
{
    if (out) { memset(out, 0, sizeof(*out)); }
}
bool app_avatar_is_sleeping(void) { return false; }
bool app_avatar_play_motion(const char *m) { (void)m; return true; }
esp_err_t app_avatar_play_dance(const app_dance_kf_t *f, size_t n)
{ (void)f; (void)n; return ESP_OK; }

/* app_runtime */
void app_runtime_get(app_runtime_state_t *out)
{
    g_runtime_get_calls++;
    if (out) memset(out, 0, sizeof(*out));
}
bool app_runtime_set_palette(const char *p) { (void)p; return true; }
bool app_runtime_set_mood(const char *m) { (void)m; return true; }
bool app_runtime_set_face_geometry(const char *g) { (void)g; return true; }
bool app_runtime_set_head_offsets(float y, float t) { (void)y; (void)t; return true; }
bool app_runtime_valid_palette(const char *p) { return p != NULL; }
bool app_runtime_valid_mood(const char *m) { return m != NULL; }
bool app_runtime_valid_face_geometry(const char *g) { return g != NULL; }

/* app_sensors */
void app_sensors_set_body_touch_cb(app_sensors_body_touch_cb_t cb)
{ (void)cb; g_touch_cb_calls++; }
esp_err_t app_sensors_get(app_sensors_snapshot_t *out)
{
    if (out) memset(out, 0, sizeof(*out));
    return ESP_OK;
}
int app_sensors_get_history(app_sensors_snapshot_t *out, uint32_t *age, int max)
{ (void)out; (void)age; (void)max; return 0; }
int app_sensors_battery_percent(void) { return -1; }
int app_sensors_battery_voltage_mv(void) { return -1; }

/* app_sidecar */
void app_sidecar_set_reply_cb(app_sidecar_reply_cb_t cb) { (void)cb; g_sidecar_cb_calls++; }
void app_sidecar_trigger_listen(uint32_t d) { (void)d; }

/* app_audio */
esp_err_t app_audio_play_phrase(const char *p, const char *l) { (void)p; (void)l; return ESP_OK; }
esp_err_t app_audio_stop(void) { return ESP_OK; }

/* app_health */
void app_health_record(app_event_kind_t k, const char *m) { (void)k; (void)m; }
char *app_health_tasks_json(void) { return strdup("[]"); }
char *app_health_events_json(void) { return strdup("[]"); }

/* app_boot */
bool app_boot_is_recovery(void) { return false; }
uint32_t app_boot_crash_streak(void) { return 0; }

/* app_ota */
int app_ota_running_slot(void) { return -1; }
app_ota_image_t app_ota_boot_image(void) { return APP_OTA_IMG_UNKNOWN; }

/* app_time */
void app_time_on_settings_changed(void) { g_time_settings_calls++; }

/* FreeRTOS: declarations from host_stubs_core/freertos/task.h. */
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t depth,
                       void *param, UBaseType_t prio, TaskHandle_t *handle)
{
    (void)fn; (void)name; (void)depth; (void)param; (void)prio;
    if (handle) *handle = (TaskHandle_t)1;
    return pdPASS;
}
BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t fn, const char *name,
                                           uint32_t depth, void *param,
                                           UBaseType_t prio, TaskHandle_t *handle,
                                           int core, uint32_t caps)
{
    (void)fn; (void)name; (void)depth; (void)param; (void)prio; (void)core; (void)caps;
    if (handle) *handle = (TaskHandle_t)1;
    return pdPASS;
}
void vTaskDelay(uint32_t ticks) { (void)ticks; }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return NULL; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t m, uint32_t t) { (void)m; (void)t; return pdPASS; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t m) { (void)m; return pdPASS; }

/* esp_* */
int64_t esp_timer_get_time(void) { return 0; }
const esp_app_desc_t *esp_app_get_description(void)
{
    static esp_app_desc_t d = {"test"};
    return &d;
}
size_t esp_get_free_heap_size(void) { return 0; }
size_t heap_caps_get_free_size(uint32_t caps) { (void)caps; return 0; }
size_t heap_caps_get_minimum_free_size(uint32_t caps) { (void)caps; return 0; }

/* app_settings_set_audio + app_core_set_audio: app_core.c defines
 * app_core_set_audio which calls app_settings_set_audio. */
esp_err_t app_settings_set_audio(int v, bool m) { (void)v; (void)m; return ESP_OK; }

/* ---- test harness -------------------------------------------------- */
static int failures;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                   \
        }                                                                 \
    } while (0)

/* B4: the settings gate must stop the servo from being enabled when the
 * settings file is not loaded. A regression that drops
 * `app_settings_loaded()` from the gate would let app_head_set_enabled
 * run with the worst-case cfg (servo_enabled=true) and fail this test. */
static void test_init_gate_blocks_servo_when_not_loaded(void)
{
    reset_state();
    g_settings_loaded = false;
    /* Worst-case cfg (servo_enabled=true), NOT the RON default (now false):
     * this pins the gate invariant — no cfg may reach the servo before the
     * settings file is read, whatever the cfg says. */
    g_settings_get_ok = true;
    g_settings.servo_enabled = true;

    CHECK(app_core_init() == ESP_OK);
    CHECK(g_head_set_enabled_calls == 0);   /* gate: servo untouched */
    CHECK(g_auto_release_calls == 0);
    CHECK(g_trims_calls == 0);
    CHECK(g_lcd_calls == 0);
    CHECK(g_camera_follow_calls == 0);
    /* Non-gated init work still runs. */
    CHECK(g_runtime_get_calls == 1);
    CHECK(g_head_offsets_calls == 1);
    CHECK(g_reload_flags_calls == 1);
    CHECK(g_touch_cb_calls == 1);
    CHECK(g_sidecar_cb_calls == 1);
}

static void test_init_gate_blocks_servo_when_get_fails(void)
{
    reset_state();
    g_settings_loaded = true;
    g_settings_get_ok = false;

    CHECK(app_core_init() == ESP_OK);
    CHECK(g_head_set_enabled_calls == 0);
    CHECK(g_auto_release_calls == 0);
    CHECK(g_trims_calls == 0);
}

/* Positive: settings loaded + readable → servo enabled from cfg. */
static void test_init_gate_applies_servo_when_loaded(void)
{
    reset_state();
    g_settings_loaded = true;
    g_settings_get_ok = true;
    g_settings.servo_enabled = true;

    CHECK(app_core_init() == ESP_OK);
    CHECK(g_head_set_enabled_calls == 1);
    CHECK(g_head_set_enabled_last == true);
    CHECK(g_auto_release_calls == 1);
    CHECK(g_trims_calls == 1);
    CHECK(g_lcd_calls == 1);
    CHECK(g_camera_follow_calls == 1);
}

static void test_apply_settings_gate_blocks_servo_when_not_loaded(void)
{
    reset_state();
    g_settings_loaded = false;
    g_settings_get_ok = false;

    CHECK(app_core_apply_settings() == ESP_OK);
    CHECK(g_head_set_enabled_calls == 0);
    CHECK(g_auto_release_calls == 0);
    CHECK(g_trims_calls == 0);
    CHECK(g_lcd_calls == 0);
    /* apply_settings always calls these regardless of the gate. */
    CHECK(g_reload_flags_calls == 1);
    CHECK(g_time_settings_calls == 1);
}

static void test_apply_settings_gate_applies_servo_when_loaded(void)
{
    reset_state();
    g_settings_loaded = true;
    g_settings_get_ok = true;
    g_settings.servo_enabled = true;

    CHECK(app_core_apply_settings() == ESP_OK);
    CHECK(g_head_set_enabled_calls == 1);
    CHECK(g_head_set_enabled_last == true);
    CHECK(g_auto_release_calls == 1);
    CHECK(g_trims_calls == 1);
    CHECK(g_lcd_calls == 1);
    CHECK(g_camera_follow_calls == 1);
    CHECK(g_reload_flags_calls == 1);
    CHECK(g_time_settings_calls == 1);
}

int main(void)
{
    test_init_gate_blocks_servo_when_not_loaded();
    test_init_gate_blocks_servo_when_get_fails();
    test_init_gate_applies_servo_when_loaded();
    test_apply_settings_gate_blocks_servo_when_not_loaded();
    test_apply_settings_gate_applies_servo_when_loaded();

    if (failures) {
        printf("core_gate: %d FAILURES\n", failures);
        return 1;
    }
    printf("core_gate: all assertions passed\n");
    return 0;
}
