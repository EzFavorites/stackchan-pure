#include "bsp_cores3.h"
#include "hw_trace.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <math.h>
#include <string.h>

/*
 * Feetech SCSCL serial bus servos, ported from StackChan HAL
 * (main/hal/hal_servo.cpp + drivers/FTServo_Arduino/src/SCS.cpp, SCSerial.cpp,
 * SCSCL.cpp) and using the angle calibration already validated on this unit in
 * crates/stackchan-firmware/src/head.rs + crates/scservo/src/lib.rs.
 *
 * UART1 @ 1 Mbaud, half-duplex TTL, TX=GPIO6, RX=GPIO7.
 * ID 1 = pan (yaw), ID 2 = tilt (pitch). Status Return Level = 0 -> no ACK.
 */

#define SCS_INST_WRITE          0x03
#define SCS_INST_READ           0x02
#define SCSCL_GOAL_POSITION_L   42
#define SCSCL_TORQUE_ENABLE     40      /* 0x28 */
#define SCSCL_PRESENT_POSITION_L 56     /* 0x38 */
#define SCSCL_PRESENT_VOLTAGE   62
#define SCSCL_PRESENT_TEMPERATURE 63
#define SCSCL_MOVING            66
/* SCSCL move window for a goal write (20 ms ≈ one head planner tick). */
#define SCS_MOVE_TIME_MS        20
/* SCSCL moving_speed in counts per 20 ms. 0 means MAXIMUM speed — the servo
 * then races to the goal, which sags the rail and can drop the USB-Serial
 * link (the boot log's old full-speed power-up dash). A nonzero value caps
 * the rate, so a goal that is far from the present position (a wrong trim,
 * a stall re-anchor, an SD-less boot) still arrives at a limited speed.
 * 3 counts/20 ms ≈ 150 counts/s ≈ 44 deg/s on the 1023/300 map — well
 * above the idle profile (20 deg/s) but far below max speed. */
#define SCS_MOVE_SPEED          3
#define SCS_READ_TIMEOUT_MS     30

#define SCS_POS_CENTER          512.0f
#define SCS_POS_PER_DEGREE      (1023.0f / 300.0f)
#define SCS_PITCH_TRIM_DEG      49.0f

#define PAN_LIMIT_DEG           60.0f
#define TILT_LIMIT_DEG          30.0f

static SemaphoreHandle_t s_lock;
static bool s_torque_on;
static float s_pan_trim_deg = 0.0f;
static float s_tilt_trim_deg = SCS_PITCH_TRIM_DEG;
/* 1 Hz rate limiter for the read_pose trace (the head loop reads at 50 Hz). */
static uint32_t s_last_pose_log_ms;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

void bsp_servo_set_trims(float pan_trim_deg, float tilt_trim_deg)
{
    if (isfinite(pan_trim_deg)) s_pan_trim_deg = pan_trim_deg;
    if (isfinite(tilt_trim_deg)) s_tilt_trim_deg = tilt_trim_deg;
}

static uint16_t angle_to_raw(float angle_deg, float trim_deg)
{
    float raw = SCS_POS_CENTER + (angle_deg + trim_deg) * SCS_POS_PER_DEGREE;
    if (raw < 0.0f) raw = 0.0f;
    if (raw > 1023.0f) raw = 1023.0f;
    return (uint16_t)lrintf(raw);
}

static float raw_to_angle(uint16_t raw, float trim_deg)
{
    return ((float)raw - SCS_POS_CENTER) / SCS_POS_PER_DEGREE - trim_deg;
}

/* Frame: FF FF ID LEN INST ADDR [DATA...] ~CHECKSUM
 * LEN = 2 + data_len + 1; CHECKSUM = ID + LEN + INST + ADDR + sum(DATA). */
static esp_err_t scs_write(uint8_t id, uint8_t addr, const uint8_t *data, uint8_t len)
{
    uint8_t frame[16];
    if (len > 8) {
        return ESP_ERR_INVALID_ARG;
    }
    frame[0] = 0xFF;
    frame[1] = 0xFF;
    frame[2] = id;
    frame[3] = (uint8_t)(2 + len + 1);
    frame[4] = SCS_INST_WRITE;
    frame[5] = addr;
    uint8_t sum = (uint8_t)(id + frame[3] + frame[4] + addr);
    for (uint8_t i = 0; i < len; ++i) {
        frame[6 + i] = data[i];
        sum = (uint8_t)(sum + data[i]);
    }
    frame[6 + len] = (uint8_t)(~sum);

    uart_flush_input(BSP_SERVO_UART);
    int written = uart_write_bytes(BSP_SERVO_UART, (const char *)frame, 6 + len + 1);
    if (written != 6 + len + 1) {
        return ESP_FAIL;
    }
    return uart_wait_tx_done(BSP_SERVO_UART, pdMS_TO_TICKS(50));
}

static esp_err_t scs_write_pos(uint8_t id, uint16_t pos, uint16_t move_time_ms,
                               uint16_t moving_speed)
{
    /* SCSCL End=1: every 16-bit field (position / move time / speed) is
     * BIG-endian on the wire — same as Rust scservo `write_position`
     * ("16-bit values are big-endian"). Writing little-endian byte-swaps
     * the goal (e.g. 0x025C -> 0x5C02 = 23554, out of the 0..1023 range):
     * the servo silently ignores the goal and never moves, which is
     * exactly the "head tracked commands but actual stayed frozen at its
     * rest position" failure seen in the boot log. */
    uint8_t data[6] = {
        (uint8_t)(pos >> 8), (uint8_t)(pos & 0xFF),
        (uint8_t)(move_time_ms >> 8), (uint8_t)(move_time_ms & 0xFF),
        (uint8_t)(moving_speed >> 8), (uint8_t)(moving_speed & 0xFF),
    };
    return scs_write(id, SCSCL_GOAL_POSITION_L, data, sizeof(data));
}

/* Read `len` bytes from `addr`. Request: FF FF ID 04 02 ADDR LEN ~sum;
 * response: FF FF ID (LEN+2) ERR DATA... ~sum. Broken responses return an
 * error instead of spinning, so a missing/unpowered servo can never wedge
 * the caller (the caller retries on a timer). */
static esp_err_t scs_read_memory(uint8_t id, uint8_t addr, uint8_t *buf,
                                 size_t len, uint8_t *err_byte)
{
    if (buf == NULL || len == 0 || len > 6) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t out[8] = {0xFF, 0xFF, id, 0x04, SCS_INST_READ, addr, (uint8_t)len, 0};
    uint8_t sum = (uint8_t)(id + 0x04 + SCS_INST_READ + addr + (uint8_t)len);
    out[7] = (uint8_t)(~sum);

    /* The SCSCL bus is half-duplex with no ACK on writes: an occasional
     * corrupt frame (turnaround glitch, bus noise) is normal. Retry once
     * before reporting the error so a single glitch does not abort a sync
     * read or spam the log. */
    uint8_t resp[12];
    size_t total = 6 + len;
    esp_err_t last_err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        uart_flush_input(BSP_SERVO_UART);
        if (uart_write_bytes(BSP_SERVO_UART, (const char *)out, sizeof(out)) != (int)sizeof(out)) {
            last_err = ESP_FAIL;
            continue;
        }
        esp_err_t err = uart_wait_tx_done(BSP_SERVO_UART, pdMS_TO_TICKS(SCS_READ_TIMEOUT_MS));
        if (err != ESP_OK) {
            last_err = err;
            continue;
        }
        int got = uart_read_bytes(BSP_SERVO_UART, resp, total, pdMS_TO_TICKS(SCS_READ_TIMEOUT_MS));
        if (got != (int)total) {
            last_err = ESP_ERR_TIMEOUT;
            continue;
        }
        if (resp[0] != 0xFF || resp[1] != 0xFF || resp[2] != id ||
            resp[3] != (uint8_t)(len + 2)) {
            last_err = ESP_ERR_INVALID_RESPONSE;
            continue;
        }
        uint8_t csum = 0;
        for (size_t i = 2; i < total - 1; ++i) {
            csum = (uint8_t)(csum + resp[i]);
        }
        if (resp[total - 1] != (uint8_t)(~csum)) {
            last_err = ESP_ERR_INVALID_CRC;
            continue;
        }
        if (err_byte != NULL) {
            *err_byte = resp[4];
        }
        memcpy(buf, &resp[5], len);
        return ESP_OK;
    }
    return last_err;
}

static uint16_t be16(const uint8_t *b)
{
    return (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
}

esp_err_t bsp_servo_set_torque(bool enabled)
{
    if (s_lock == NULL) {
        HW_LOGW("servo", "set_torque(%s) rejected: bus not initialised",
                enabled ? "on" : "off");
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t v = enabled ? 1 : 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t e1 = scs_write(BSP_SERVO_YAW_ID, SCSCL_TORQUE_ENABLE, &v, 1);
    esp_err_t e2 = scs_write(BSP_SERVO_PITCH_ID, SCSCL_TORQUE_ENABLE, &v, 1);
    if (e1 == ESP_OK && e2 == ESP_OK) {
        s_torque_on = enabled;
    }
    xSemaphoreGive(s_lock);
    HW_LOGI("servo", "set_torque(%s) -> %s/%s",
            enabled ? "on" : "off", esp_err_to_name(e1), esp_err_to_name(e2));
    return (e1 == ESP_OK && e2 == ESP_OK) ? ESP_OK : ESP_FAIL;
}

bool bsp_servo_torque_enabled(void)
{
    return s_torque_on;
}

bool bsp_servo_is_initialized(void)
{
    return s_lock != NULL;
}
/* Forward decl: anchor_at_boot writes the goal via the timed pose path. */
esp_err_t bsp_servo_set_pose_timed(float pan_deg, float tilt_deg,
                                   uint16_t move_time_ms, uint16_t moving_speed);

/* Read the live encoder, write it back as the goal while torque is off,
 * then enable torque. The goal write is accepted on the wire but produces
 * no motion because the servo is de-energised; torque-on then holds the
 * servo at the position it already occupies. This is the boot anchor and
 * also the wake / re-enable re-anchor (same sequencing, no dash). */
esp_err_t bsp_servo_anchor_at_boot(void)
{
    if (s_lock == NULL) {
        HW_LOGW("servo", "anchor_at_boot: bus not initialised");
        return ESP_ERR_INVALID_STATE;
    }
    float pan = 0.0f, tilt = 0.0f;
    esp_err_t re = bsp_servo_read_pose(&pan, &tilt);
    if (re != ESP_OK) {
        HW_LOGW("servo", "anchor_at_boot: read pose failed: %s",
                esp_err_to_name(re));
        return re;
    }
    HW_LOGI("servo", "anchor_at_boot: torque off, encoders pan=%.1f tilt=%.1f",
            pan, tilt);
    esp_err_t we = bsp_servo_set_pose_timed(pan, tilt, SCS_MOVE_TIME_MS,
                                            SCS_MOVE_SPEED);
    if (we != ESP_OK) {
        HW_LOGW("servo", "anchor_at_boot: goal write failed: %s",
                esp_err_to_name(we));
        return we;
    }
    esp_err_t te = bsp_servo_set_torque(true);
    if (te != ESP_OK) {
        HW_LOGW("servo", "anchor_at_boot: torque enable failed: %s",
                esp_err_to_name(te));
        return te;
    }
    HW_LOGI("servo", "anchor_at_boot: torque on, anchored at (%.1f, %.1f)",
            pan, tilt);
    return ESP_OK;
}
esp_err_t bsp_servo_init(void)
{
    if (s_lock != NULL) {
        HW_LOGI("servo", "init: already initialised");
        return ESP_OK;
    }
    uart_config_t cfg = {
        .baud_rate = BSP_SERVO_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_driver_install(BSP_SERVO_UART, 256, 256, 0, NULL, 0);
    if (err != ESP_OK) return err;
    err = uart_param_config(BSP_SERVO_UART, &cfg);
    if (err != ESP_OK) return err;
    err = uart_set_pin(BSP_SERVO_UART, BSP_SERVO_TX_GPIO, BSP_SERVO_RX_GPIO,
                       UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) return err;

    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        HW_LOGW("servo", "init: mutex alloc failed");
        return ESP_ERR_NO_MEM;
    }
    HW_LOGI("servo", "init: SCSCL bus ready (UART1 %d baud, TX=%d RX=%d)",
            BSP_SERVO_BAUD, BSP_SERVO_TX_GPIO, BSP_SERVO_RX_GPIO);
    /* Torque is intentionally NOT enabled here. Boot anchoring is the
     * head task's job (bsp_servo_anchor_at_boot): read the live encoders
     * while the bus is de-energised, write that position back as the goal
     * (no motion), then enable torque. Enabling torque here would let the
     * servo hold an un-anchored angle and dash to the first commanded goal
     * at max speed — the exact power-up twitch / servo whine this change
     * removes (see app_head boot-anchor + grace). */
    return ESP_OK;
}

esp_err_t bsp_servo_read_pose(float *pan_deg, float *tilt_deg)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t ybuf[2] = {0}, pbuf[2] = {0};
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t e1 = scs_read_memory(BSP_SERVO_YAW_ID, SCSCL_PRESENT_POSITION_L, ybuf, 2, NULL);
    esp_err_t e2 = (e1 == ESP_OK)
                       ? scs_read_memory(BSP_SERVO_PITCH_ID, SCSCL_PRESENT_POSITION_L, pbuf, 2, NULL)
                       : e1;
    float pan_trim = s_pan_trim_deg;
    float tilt_trim = s_tilt_trim_deg;
    xSemaphoreGive(s_lock);
    if (e1 != ESP_OK) {
        HW_LOGW("servo", "read_pose: yaw read failed: %s", esp_err_to_name(e1));
        return e1;
    }
    if (e2 != ESP_OK) {
        HW_LOGW("servo", "read_pose: pitch read failed: %s", esp_err_to_name(e2));
        return e2;
    }
    uint16_t yraw = be16(ybuf);
    uint16_t praw = be16(pbuf);
    if (pan_deg != NULL) *pan_deg = raw_to_angle(yraw, pan_trim);
    if (tilt_deg != NULL) *tilt_deg = raw_to_angle(praw, tilt_trim);
    /* Rate-limited (1 Hz) so a 50 Hz head loop does not flood the log. */
    if ((now_ms() - s_last_pose_log_ms) >= 1000u) {
        s_last_pose_log_ms = now_ms();
        HW_LOGI("servo", "read_pose: raw=%u/%u -> pan=%.1f tilt=%.1f", yraw, praw,
                pan_deg != NULL ? *pan_deg : 0.0f,
                tilt_deg != NULL ? *tilt_deg : 0.0f);
    }
    return ESP_OK;
}

static esp_err_t read_axis_status(uint8_t id, bsp_servo_axis_status_t *axis)
{
    uint8_t vt[2] = {0};
    uint8_t moving = 0;
    uint8_t fault = 0;
    esp_err_t err = scs_read_memory(id, SCSCL_PRESENT_VOLTAGE, vt, 2, &fault);
    if (err != ESP_OK) return err;
    err = scs_read_memory(id, SCSCL_MOVING, &moving, 1, NULL);
    if (err != ESP_OK) return err;
    axis->voltage_decivolt = vt[0];
    axis->temp_c = vt[1];
    axis->moving = moving != 0;
    axis->fault = fault;
    return ESP_OK;
}

esp_err_t bsp_servo_read_status(bsp_servo_status_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    if (s_lock == NULL) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t e1 = read_axis_status(BSP_SERVO_YAW_ID, &out->yaw);
    esp_err_t e2 = (e1 == ESP_OK) ? read_axis_status(BSP_SERVO_PITCH_ID, &out->pitch) : e1;
    xSemaphoreGive(s_lock);
    if (e1 != ESP_OK) return e1;
    return e2;
}

esp_err_t bsp_servo_set_pose(float pan_deg, float tilt_deg)
{
    return bsp_servo_set_pose_timed(pan_deg, tilt_deg, SCS_MOVE_TIME_MS,
                                    SCS_MOVE_SPEED);
}

esp_err_t bsp_servo_set_pose_timed(float pan_deg, float tilt_deg,
                                   uint16_t move_time_ms, uint16_t moving_speed)
{
    if (s_lock == NULL) {
        HW_LOGW("servo", "set_pose(%.1f,%.1f) rejected: bus not initialised",
                pan_deg, tilt_deg);
        return ESP_ERR_INVALID_STATE;
    }
    if (!isfinite(pan_deg) || !isfinite(tilt_deg)) {
        HW_LOGW("servo", "set_pose(%.1f,%.1f) rejected: non-finite", pan_deg, tilt_deg);
        return ESP_ERR_INVALID_ARG;
    }
    if (pan_deg < -PAN_LIMIT_DEG) pan_deg = -PAN_LIMIT_DEG;
    if (pan_deg >  PAN_LIMIT_DEG) pan_deg =  PAN_LIMIT_DEG;
    if (tilt_deg < -TILT_LIMIT_DEG) tilt_deg = -TILT_LIMIT_DEG;
    if (tilt_deg >  TILT_LIMIT_DEG) tilt_deg =  TILT_LIMIT_DEG;

    /* 0 in SCSCL means MAXIMUM speed — the full-speed dash. Never let a
     * caller race the servo: clamp it to the bounded SCS_MOVE_SPEED. */
    if (moving_speed == 0) moving_speed = SCS_MOVE_SPEED;

    uint16_t yaw = angle_to_raw(pan_deg, s_pan_trim_deg);
    uint16_t pitch = angle_to_raw(tilt_deg, s_tilt_trim_deg);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t e1 = scs_write_pos(BSP_SERVO_YAW_ID, yaw, move_time_ms, moving_speed);
    esp_err_t e2 = scs_write_pos(BSP_SERVO_PITCH_ID, pitch, move_time_ms, moving_speed);
    xSemaphoreGive(s_lock);

    /* Rate-limited (10 Hz) — the head planner calls this at 50 Hz. */
    if ((now_ms() - s_last_pose_log_ms) >= 100u) {
        s_last_pose_log_ms = now_ms();
        HW_LOGI("servo", "set_pose(pan=%.1f tilt=%.1f t=%u v=%u) -> yaw=%u pitch=%u (%s/%s)",
                pan_deg, tilt_deg, (unsigned)move_time_ms, (unsigned)moving_speed,
                yaw, pitch, esp_err_to_name(e1), esp_err_to_name(e2));
    }
    return (e1 == ESP_OK && e2 == ESP_OK) ? ESP_OK : ESP_FAIL;
}

