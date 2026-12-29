#pragma once

#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <driver/uart.h>
#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Pin map — copied verbatim from xiaozhi-esp32 CoreS3 board config.   */
/* ------------------------------------------------------------------ */
#define BSP_PIN_MCLK       GPIO_NUM_0
#define BSP_PIN_BCLK       GPIO_NUM_34
#define BSP_PIN_WS         GPIO_NUM_33
#define BSP_PIN_DOUT       GPIO_NUM_13
#define BSP_PIN_DIN        GPIO_NUM_14
#define BSP_PIN_I2C_SCL    GPIO_NUM_11
#define BSP_PIN_I2C_SDA    GPIO_NUM_12
#define BSP_I2C_PORT       I2C_NUM_1

/* 7-bit I2C addresses. AXP2101/AW9523 are on I2C1 alongside the codecs.
 * AW88298 = 0x36 (esp_codec_dev AW88298_CODEC_DEFAULT_ADDR = 0x36<<1),
 * ES7210  = 0x40 (ES7210_CODEC_DEFAULT_ADDR = 0x80).
 * NB: 0x34 is the AXP2101 PMIC — do NOT reuse it for the AW88298. */
#define BSP_AXP2101_ADDR   0x34
#define BSP_AW9523_ADDR    0x58
#define BSP_AW88298_ADDR   0x36
#define BSP_ES7210_ADDR    0x40

/* PY32 co-processor: servo-power gate (pin 0) + 12x WS2812 ring (pin 13). */
#define BSP_PY32_ADDR      0x6F
#define BSP_PY32_SERVO_POWER_PIN 0
#define BSP_PY32_LED_COUNT 12

/* Servo bus (SCSCL, UART1) and LCD (SPI3 / ILI9342), from StackChan HAL. */
#define BSP_SERVO_UART         UART_NUM_1
#define BSP_SERVO_TX_GPIO      GPIO_NUM_6
#define BSP_SERVO_RX_GPIO      GPIO_NUM_7
#define BSP_SERVO_BAUD         1000000
#define BSP_SERVO_YAW_ID       1
#define BSP_SERVO_PITCH_ID     2
/* SCSCL addr 44 "Running time" bounds the goal-write rate (ms) when addr 46
 * "Running speed" is 0 (time control). The head planner passes the move
 * window via head_step_window(); it never computes an SCSCL speed. */

#define BSP_LCD_WIDTH          320
#define BSP_LCD_HEIGHT         240
#define BSP_LCD_SPI_MOSI       GPIO_NUM_37
#define BSP_LCD_SPI_SCLK       GPIO_NUM_36
#define BSP_LCD_SPI_CS         GPIO_NUM_3
#define BSP_LCD_SPI_DC         GPIO_NUM_35

/* Sensors on the same I2C1 bus (addresses from crates/stackchan-firmware). */
#define BSP_BMI270_ADDR_PRIMARY   0x68
#define BSP_BMI270_ADDR_SECONDARY 0x69
#define BSP_SI12T_ADDR_PRIMARY    0x50
#define BSP_SI12T_ADDR_SECONDARY  0x68
#define BSP_LTR553_ADDR           0x23

/* GC0308 camera DVP pins + SCCB (I2C1, same bus as the codecs), copied from
 * xiaozhi-esp32 / m5stack StackChan CoreS3 board config. The CoreS3 camera
 * self-clocks at 20 MHz from an on-board oscillator, so XCLK/RESET/PWDN are
 * not routed to GPIOs and SCCB rides the existing I2C1 bus. */
#define BSP_CAM_PIN_D0    GPIO_NUM_39
#define BSP_CAM_PIN_D1    GPIO_NUM_40
#define BSP_CAM_PIN_D2    GPIO_NUM_41
#define BSP_CAM_PIN_D3    GPIO_NUM_42
#define BSP_CAM_PIN_D4    GPIO_NUM_15
#define BSP_CAM_PIN_D5    GPIO_NUM_16
#define BSP_CAM_PIN_D6    GPIO_NUM_48
#define BSP_CAM_PIN_D7    GPIO_NUM_47
#define BSP_CAM_PIN_VSYNC GPIO_NUM_46
#define BSP_CAM_PIN_HREF  GPIO_NUM_38
#define BSP_CAM_PIN_PCLK  GPIO_NUM_45
#define BSP_CAM_XCLK_FREQ_HZ 20000000u

/* Camera frame contract (QVGA rgb565be, matches Rust /sd/CAPTURE.565). */
#define BSP_CAMERA_WIDTH  320
#define BSP_CAMERA_HEIGHT 240
#define BSP_CAMERA_BYTES  (BSP_CAMERA_WIDTH * BSP_CAMERA_HEIGHT * 2)

#define BSP_AUDIO_SAMPLE_RATE_HZ 24000
#define BSP_AUDIO_DMA_DESC_NUM   6
#define BSP_AUDIO_DMA_FRAME_NUM  240
#define BSP_MIC_SAMPLE_RATE_HZ   16000

/* ------------------------------------------------------------------ */
/* I2C                                                                 */
/* ------------------------------------------------------------------ */
esp_err_t bsp_i2c_init(void);
/// Clear a stuck I2C bus (FSM reset + 9 SCL pulses + STOP) so a slave that
/// is holding SDA/SCL after an interrupted transaction releases the bus.
/// Returns ESP_OK when the bus was reset. Call before retrying a failed
/// transaction (boot-time only: does not take the bus lock).
esp_err_t bsp_i2c_recover_bus(void);
i2c_master_bus_handle_t bsp_i2c_bus(void);

/* ------------------------------------------------------------------ */
/* Power / expander                                                    */
/* ------------------------------------------------------------------ */
esp_err_t bsp_power_init(void);

/// True once bsp_power_init() has completed AXP2101 + AW9523 + AW88298.
/// A caller that hit a failed bring-up can retry bsp_power_init() before
/// a dependent step (SD mount / settings read) without double-adding.
bool bsp_power_ready(void);

/// Pulse AW88298 hardware reset via AW9523 P0_2 (low 10ms / high 50ms).
esp_err_t bsp_audio_reset_amp(void);

/* ------------------------------------------------------------------ */
/* Audio — xiaozhi CoreS3 topology                                     */
/* ------------------------------------------------------------------ */
esp_err_t bsp_audio_init(void);

/// Play a block of 24 kHz mono PCM16 samples. Blocks until written.
esp_err_t bsp_audio_play_pcm16(const int16_t *samples, size_t count);

esp_err_t bsp_audio_set_volume_pct(int percent);
esp_err_t bsp_audio_set_muted(bool muted);
int bsp_audio_volume_pct(void);
bool bsp_audio_muted(void);

/// Open the ES7210 microphone path at 16 kHz mono. Returns ESP_OK when ready.
esp_err_t bsp_audio_mic_open(uint32_t sample_rate_hz);

/// Read mono s16 samples at BSP_MIC_SAMPLE_RATE_HZ (16 kHz). The TDM RX
/// stream runs at the shared 24 kHz clock, so samples are resampled 3:2.
/// `out` receives up to `max_samples` samples; `*out_count` is actual.
esp_err_t bsp_audio_mic_read(int16_t *out, size_t max_samples, size_t *out_count);

/* ------------------------------------------------------------------ */
/* Backlight / Servo / Display                                         */
/* ------------------------------------------------------------------ */
esp_err_t bsp_power_set_backlight(uint8_t brightness);

/// PY32 init: bring up the I2C device/lock and drive the servo power pin
/// (pin 0) LOW as a safe default. It does NOT decide servo power; the
/// upper layer calls bsp_py32_set_servo_power() after reading settings.
esp_err_t bsp_py32_init(void);

/// Drive the PY32 servo power rail (pin 0): true raises it (OUT=1),
/// false lowers it (OUT=0). Read-modify-write so other pins' DIR/PULLUP/
/// OUT bits are untouched. Idempotent; updates s_power for /hardware/status.
esp_err_t bsp_py32_set_servo_power(bool enable);

typedef struct {
    bool enabled;
    uint8_t attempts;
    bool settled;
} bsp_servo_power_status_t;

void bsp_py32_get_servo_power_status(bsp_servo_power_status_t *out);

/// Drive the 12-pixel WS2812 ring through the PY32 fan-out (RGB565 LE).
esp_err_t bsp_py32_set_leds(const uint16_t *rgb565, size_t count);

/// Init UART1 SCSCL bus (1 Mbps, TX=GPIO6, RX=GPIO7). Deliberately does
/// NOT enable torque and does NOT write a pose: the head task must first
/// call `bsp_servo_anchor_at_boot()` (read encoders torque-off, write the
/// read position back as the goal, then torque on) so the servos never
/// dash at power-up.
esp_err_t bsp_servo_init(void);

/// Boot / wake / re-enable anchor: read the live encoders while the bus is
/// de-energised, write that position back as the goal (no motion — the
/// servo ignores goals while torque is off), then enable torque so the
/// servo holds exactly where it already is. Returns ESP_OK once anchored.
esp_err_t bsp_servo_anchor_at_boot(void);

/// Command pan/tilt in degrees (pan ±60, tilt ±30). Uses the calibrated
/// per-degree map from crates/stackchan-firmware/src/head.rs.
/// The caller is responsible for rate limiting (app_head MotionPlanner).
esp_err_t bsp_servo_set_pose(float pan_deg, float tilt_deg);

/// Command pan/tilt with an explicit SCSCL move-time + moving-speed window.
/// `move_time_ms` is the servo's goal-write bound (SCSCL addr 44 "Running
/// time"); `moving_speed` (addr 46 "Running speed") must be 0 for time
/// control — a nonzero speed overrides the time bound entirely. The firmware
/// always sends 0: the head planner passes a proportional `move_time_ms`
/// (t = d / v from head_step_window) so the servo reaches the goal at its
/// own velocity limit instead of a fixed move window.
esp_err_t bsp_servo_set_pose_timed(float pan_deg, float tilt_deg,
                                   uint16_t move_time_ms, uint16_t moving_speed);

/// Per-unit servo trims in degrees (mirrors head.pan_trim_deg /
/// head.tilt_trim_deg from STACKCHAN.RON). Applied on the next pose write
/// and on the inverse mapping of bsp_servo_read_pose().
void bsp_servo_set_trims(float pan_trim_deg, float tilt_trim_deg);

/// Read the live encoder positions (SCSCL register 56) and convert them
/// back into the same commanded-reference-frame degrees. Used to anchor
/// the motion planner at boot / wake / after torque re-enable, and by the
/// 1 Hz stall supervision.
esp_err_t bsp_servo_read_pose(float *pan_deg, float *tilt_deg);

/// Per-servo status snapshot: supply voltage (0.1 V units), temperature
/// (°C), moving flag and SCS fault/error byte (0 = no fault).
typedef struct {
    uint8_t voltage_decivolt;
    uint8_t temp_c;
    bool moving;
    uint8_t fault;
} bsp_servo_axis_status_t;

typedef struct {
    bsp_servo_axis_status_t yaw;
    bsp_servo_axis_status_t pitch;
} bsp_servo_status_t;

/// Read both servos' voltage/temperature/moving/fault registers.
esp_err_t bsp_servo_read_status(bsp_servo_status_t *out);

/// Enable/disable holding torque on both axes (auto-torque-release).
esp_err_t bsp_servo_set_torque(bool enabled);
bool bsp_servo_torque_enabled(void);
bool bsp_servo_is_initialized(void);

/// Init SPI3 + ILI9342(C/E) LCD, AW9523 panel reset and AXP2101 backlight.
esp_err_t bsp_display_init(void);

/// Push one full-frame RGB565 buffer (320x240, row-major, panel-native
/// little-endian uint16 pixels) to the panel.
esp_err_t bsp_display_blit(const uint16_t *frame);

/// Optional re-check consulted inside the display lock before the pixels
/// are pushed (NULL = unconditional). Lets a caller that decides the blit
/// outside the lock (e.g. the camera preview, which polls
/// app_avatar_camera_mode() before fetching a frame) withdraw it when its
/// own mode flips off in the meantime, instead of overwriting the display
/// with a stale frame after the owner has handed the LCD back.
typedef bool (*bsp_display_should_blit_fn)(void);

/// Push one full-frame 320x240 RGB565 buffer whose bytes are already in
/// panel wire (big-endian) order -- the GC0308 RGB565X mmap frame: copied
/// into the band buffer as-is (no pixel conversion, no intermediate
/// buffer). `frame_be` must be 2-byte aligned and at least
/// BSP_LCD_WIDTH * BSP_LCD_HEIGHT * 2 bytes; valid until return.
esp_err_t bsp_display_blit_be(const uint8_t *frame_be,
                              bsp_display_should_blit_fn should_blit);

/// Push only the dirty bands of a 320x240 RGB565 frame. `x0`/`x1` are
/// per-band half-open x-spans (`[x0[i], x1[i])`, 30 bands); a band with
/// `x0[i] >= x1[i]` is skipped. NULL spans push the full frame.
esp_err_t bsp_display_blit_bands(const uint16_t *frame, const uint16_t *x0,
                                 const uint16_t *x1);

/* ------------------------------------------------------------------ */
/* Camera — GC0308 DVP via esp_video (xiaozhi/StackChan CoreS3 path)   */
/* ------------------------------------------------------------------ */
/// Init esp_video DVP+SCCB (GC0308, RGB565_BE 320x240 @ 20 FPS), open the
/// DVP video device, request 3 mmap buffers and start streaming. Idempotent.
esp_err_t bsp_camera_init(void);

/// True once the camera is streaming.
bool bsp_camera_ready(void);

/// Tear down the DVP camera: STREAMOFF, unmap every mmap buffer and close
/// the device node. Safe when never initialised; a failed app_camera init
/// calls this so the fd + PSRAM mappings are not leaked.
void bsp_camera_deinit(void);

/// Dequeue one frame. Returns a pointer into the driver's mmap buffer,
/// valid until `bsp_camera_release()` (zero-copy). Expected format is
/// RGB565 big-endian `BSP_CAMERA_WIDTH x BSP_CAMERA_HEIGHT` (= 153600 B).
esp_err_t bsp_camera_fetch(const uint8_t **data, size_t *len,
                           uint16_t *width, uint16_t *height, uint32_t *pixfmt);

/// Re-queue the buffer returned by `bsp_camera_fetch()`.
esp_err_t bsp_camera_release(void);

/// True while the DVP stream is running (between STREAMON and STREAMOFF).
bool bsp_camera_streaming(void);

/// Stop DVP streaming (V4L2 STREAMOFF). Leaves the device fd and the mmapped
/// buffers open so the stream can be re-armed with `bsp_camera_start_streaming()`.
/// Use this to silence a persistently-failing DVP stream (truncated frames)
/// so its 20 FPS error events + I2C/log load stop dragging the sensor task.
/// Idempotent: a no-op if already stopped.
esp_err_t bsp_camera_stop_streaming(void);

/// Re-arm the stopped DVP stream: re-queue the free buffers and STREAMON.
/// A no-op if already streaming. Use after `bsp_camera_stop_streaming()` to
/// retry capture; re-queue all non-held buffers then STREAMON.
esp_err_t bsp_camera_start_streaming(void);

/// errno from the most recent failed `bsp_camera_start_streaming()` or
/// `bsp_camera_stop_streaming()` call (VIDIOC_STREAMON/STREAMOFF failure).
/// Returns 0 if no failure has been recorded.
int bsp_camera_last_errno(void);


/* ------------------------------------------------------------------ */
/* Sensors                                                             */
/* ------------------------------------------------------------------ */
typedef struct {
    bool imu_valid;
    float accel_g[3];      // x, y, z in g
    float gyro_dps[3];     // x, y, z in deg/s
    bool ambient_valid;
    float ambient_lux;
    bool touch_valid;
    uint8_t touch_left;    // 0..3
    uint8_t touch_centre;  // 0..3
    uint8_t touch_right;   // 0..3
    bool battery_valid;
    uint8_t battery_percent; // 0..100
    bool battery_voltage_valid;
    uint16_t battery_voltage_mv; // AXP2101 VBAT ADC, millivolts
} bsp_sensors_data_t;

esp_err_t bsp_sensors_init(void);
esp_err_t bsp_sensors_init_imu(void);
esp_err_t bsp_sensors_init_aux(void);
bool bsp_sensors_imu_ready(void);
bool bsp_sensors_aux_ready(void);
esp_err_t bsp_sensors_poll_imu(bsp_sensors_data_t *out);
esp_err_t bsp_sensors_poll_ambient(bsp_sensors_data_t *out);
esp_err_t bsp_sensors_poll_touch(bsp_sensors_data_t *out);
esp_err_t bsp_sensors_poll_battery(bsp_sensors_data_t *out);
esp_err_t bsp_power_read_battery_percent(uint8_t *out_percent);
esp_err_t bsp_power_read_usb_present(bool *out_present);
esp_err_t bsp_power_read_battery_voltage_mv(uint16_t *out_mv);

/* ------------------------------------------------------------------ */
/* BM8563 real-time clock (I2C 0x51)                                   */
/* ------------------------------------------------------------------ */
typedef struct {
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t weekday;
    uint8_t hours;
    uint8_t minutes;
    uint8_t seconds;
} bsp_datetime_t;

esp_err_t bsp_rtc_init(void);
esp_err_t bsp_rtc_read(bsp_datetime_t *out);
esp_err_t bsp_rtc_write(const bsp_datetime_t *dt);

/// Set the RTC from a Unix epoch (UTC). The BM8563 stores UTC;
/// timezone is a render-time concern.
esp_err_t bsp_rtc_set_epoch(int64_t epoch_secs);
/* ------------------------------------------------------------------ */
/* Input: AXP2101 power key, FT6336U touch, NEC IR (RMT RX)            */
/* ------------------------------------------------------------------ */
/// Enable AXP2101 press/release edge IRQs (software-timed long press).
esp_err_t bsp_power_enable_button_irqs(void);

/// Read + clear the AXP2101 power-key edge flags (write-1-to-clear).
esp_err_t bsp_power_take_button_edges(bool *press, bool *release);

/// Probe the FT6336U (I2C 0x38) and return its vendor-ID register (0xA8).
esp_err_t bsp_touch_init(uint8_t *out_vendor_id);

/// Read finger count (low nibble of TD_STATUS) + first touch coordinates.
esp_err_t bsp_touch_read(uint8_t *fingers, uint16_t *x, uint16_t *y);

/// Configure RMT RX on GPIO21 (1 us tick, active-low inverted, 64 symbols).
esp_err_t bsp_ir_init(void);

/// Arm one NEC frame capture and block until the RMT RX done callback.
/// Fills `dur_us`/`mark` (mark=1 means IR burst) up to `max_pulses`;
/// returns the pulse count (0 on an empty capture, <0 on driver error).
int bsp_ir_receive(uint32_t *dur_us, uint8_t *mark, int max_pulses);

#ifdef __cplusplus
}
#endif
