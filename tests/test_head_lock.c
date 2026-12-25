#include "test_head_lock.h"
#include <stdio.h>
#include <string.h>
#include <stdio.h>

void head_fakes_reset(void)
{
    memset(&head_fakes, 0, sizeof(head_fakes));
    head_fakes.initialized = true;    /* bus up, torque live */
    head_fakes.torque_on = true;
    head_fakes.power_set = true;      /* rail raised at boot */
    head_fakes.rail_settled = true;
    head_fakes.rail_enabled = true;
    s_lock = NULL;
    s_task = NULL;
    s_enabled = true;
    s_rail_off = false;
    s_disabled_torque_dropped = false;
    s_sleep_torque_dropped = false;
    s_sleeping = false;
}


/* Host test: app_head_set_enabled() idempotent call must not retain s_lock.
 *
 * Regression for the P0 deadlock found on the real unit: app_core_init
 * calls app_head_set_enabled(false) when app_main already set it false at
 * boot. The old code took s_lock, skipped the state-change block (because
 * s_enabled == enabled) and returned WITHOUT xSemaphoreGive, leaving the
 * head task blocked on s_lock forever -> boot_complete never set -> 45 s
 * WDT reset. The fake mutex blocks (returns 0) while held, so a forgotten
 * Give is caught by an explicit assertion rather than a hang. */
#include "test_head_lock.h"
#include <stdio.h>

head_bsp_fakes_t head_fakes;

esp_err_t bsp_py32_set_servo_power(bool enable)
{
    head_fakes.power_set_calls++;
    head_fakes.power_set = enable;
    return ESP_OK;
}

void bsp_py32_get_servo_power_status(bsp_servo_power_status_t *out)
{
    out->enabled = head_fakes.rail_enabled;
    out->attempts = head_fakes.rail_enabled ? 1u : 0u;
    out->settled = head_fakes.rail_settled;
}

esp_err_t bsp_servo_init(void)
{
    head_fakes.initialized = true;
    return ESP_OK;
}

esp_err_t bsp_servo_set_torque(bool enabled)
{
    head_fakes.torque_calls++;
    head_fakes.torque_on = enabled;
    return ESP_OK;
}

bool bsp_servo_is_initialized(void)
{
    return head_fakes.initialized;
}

esp_err_t bsp_servo_set_pose(float pan_deg, float tilt_deg)
{
    (void)pan_deg;
    (void)tilt_deg;
    head_fakes.pose_calls++;
    return ESP_OK;
}

/* Boot/wake anchor: read encoders torque-off, write the position back, then
 * torque on. The fake records the call so the tests can prove the head task
 * and app_head_set_torque() both go through it. */
esp_err_t bsp_servo_anchor_at_boot(void)
{
    head_fakes.anchor_calls++;
    head_fakes.torque_on = true;
    head_fakes.initialized = true;
    return ESP_OK;
}

esp_err_t bsp_servo_set_pose_timed(float pan_deg, float tilt_deg,
                                   uint16_t move_time_ms, uint16_t moving_speed)
{
    (void)pan_deg;
    (void)tilt_deg;
    (void)move_time_ms;
    (void)moving_speed;
    head_fakes.pose_calls++;
    return ESP_OK;
}

esp_err_t bsp_servo_read_pose(float *pan_deg, float *tilt_deg)
{
    if (pan_deg) *pan_deg = 0.0f;
    if (tilt_deg) *tilt_deg = 0.0f;
    return ESP_OK;
}

esp_err_t bsp_servo_read_status(bsp_servo_status_t *out)
{
    (void)out;
    return ESP_OK;
}

const char *esp_err_to_name(esp_err_t code)
{
    (void)code;
    return "ERR";
}

uint32_t esp_random(void) { return 1u; }
int64_t esp_timer_get_time(void) { return 0; }
void app_health_beat(app_health_channel_t ch) { (void)ch; }

/* Mutex fake: 0 = free, 1 = held. Take blocks (returns 0) while held so a
 * path that returns without Give is caught, not hung. */
static int s_mutex_held;

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    s_mutex_held = 0;
    return (SemaphoreHandle_t)1;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t mutex, uint32_t ticks)
{
    (void)mutex;
    (void)ticks;
    if (s_mutex_held) return 0;
    s_mutex_held = 1;
    return pdPASS;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t mutex)
{
    (void)mutex;
    if (!s_mutex_held) return 0;
    s_mutex_held = 0;
    return pdPASS;
}

static int failures;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                    \
        }                                                                  \
    } while (0)

static void test_idempotent_set_enabled(void)
{
    head_fakes_reset();
    CHECK(app_head_init() == ESP_OK);
    CHECK(s_lock != NULL);

    /* Default enabled=true: idempotent re-enable must release the lock and
     * not touch the servo bus. */
    app_head_set_enabled(true);
    CHECK(s_mutex_held == 0);
    CHECK(head_fakes.torque_calls == 0);

    /* Disable: state change, torque dropped, rail cut. */
    app_head_set_enabled(false);
    CHECK(s_mutex_held == 0);
    CHECK(head_fakes.torque_calls == 1);
    CHECK(head_fakes.torque_on == false);
    CHECK(head_fakes.power_set_calls >= 1);

    /* Idempotent disable again: must release the lock and not repeat. */
    int tc = head_fakes.torque_calls;
    int pc = head_fakes.power_set_calls;
    app_head_set_enabled(false);
    CHECK(s_mutex_held == 0);
    CHECK(head_fakes.torque_calls == tc);
    CHECK(head_fakes.power_set_calls == pc);

    /* Re-enable after the rail is off: state change only. The head task
     * owns the rail-raise / lazy-init / torque-on ordering, so set_enabled
     * must not touch the rail or torque here — only the lock. */
    int tc2 = head_fakes.torque_calls;
    int pc2 = head_fakes.power_set_calls;
    app_head_set_enabled(true);
    CHECK(s_mutex_held == 0);
    CHECK(head_fakes.torque_calls == tc2);
    CHECK(head_fakes.power_set_calls == pc2);

    /* Idempotent re-enable: no deadlock, no side effects. */
    app_head_set_enabled(true);
    CHECK(s_mutex_held == 0);
    CHECK(head_fakes.torque_calls == tc2);
    CHECK(head_fakes.power_set_calls == pc2);
}

static void test_torque_anchor_path(void)
{
    head_fakes_reset();
    CHECK(app_head_init() == ESP_OK);

    /* Torque-on must go through the boot anchor (read encoders torque-off,
     * write back, torque on) and record the call. */
    int ac = head_fakes.anchor_calls;
    CHECK(app_head_set_torque(true) == ESP_OK);
    CHECK(head_fakes.anchor_calls == ac + 1);
    CHECK(head_fakes.torque_on == true);
    CHECK(s_mutex_held == 0);

    /* Torque-off must not anchor; it drops torque directly. */
    int ac2 = head_fakes.anchor_calls;
    int tc = head_fakes.torque_calls;
    CHECK(app_head_set_torque(false) == ESP_OK);
    CHECK(head_fakes.anchor_calls == ac2);
    CHECK(head_fakes.torque_calls == tc + 1);
    CHECK(head_fakes.torque_on == false);
    CHECK(s_mutex_held == 0);
}

int main(void)
{
    test_idempotent_set_enabled();
    test_torque_anchor_path();
    if (failures == 0) {
        printf("head_lock: all assertions passed\n");
        return 0;
    }
    fprintf(stderr, "head_lock: %d assertion(s) failed\n", failures);
    return 1;
}
