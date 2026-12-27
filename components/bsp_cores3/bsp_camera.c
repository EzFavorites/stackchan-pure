#include "bsp_cores3.h"

#include <errno.h>
#include <esp_cam_ctlr_dvp.h>
#include <esp_log.h>
#include <esp_video_device.h>
#include <esp_video_init.h>
#include <esp_video_ioctl.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include "hw_trace.h"

/*
 * GC0308 DVP camera over espressif/esp_video — the same path xiaozhi-esp32
 * and m5stack/StackChan use on CoreS3. The sensor is configured at build time
 * for RGB565 big-endian 320x240 @ 20 FPS (CONFIG_CAMERA_GC0308_DVP_RGB565_BE_
 * 320X240_20FPS), so the V4L2 frame bytes already match the /sd/CAPTURE.565
 * (rgb565be) contract — zero conversion for capture; the preview path
 * byte-swaps into the panel's native uint16 order in app_camera.
 *
 * SCCB rides the existing I2C1 bus; the sensor self-clocks at 20 MHz from an
 * on-board oscillator so XCLK/RESET/PWDN are not GPIO-routed (xiaozhi pins:
 * CAMERA_PIN_XCLK/RESET/PWDN = GPIO_NUM_NC, SIOD/SIOC share the I2C bus).
 *
 * The DVP stream itself stays at this fixed 20 FPS; app_camera paces the
 * frame consumers (preview blit / tracker / cascade / perception) to 15 FPS
 * in software (camera_pace.h) so the readout + panel + tracker load is
 * capped while the driver queue keeps cycling at sensor rate. The sensor
 * has no fps set_para, so this is the only load cap available.
 */

#define TAG "bsp/camera"

/* GC0308 AEC / exposure lift. The factory GC0308 register table sets the
 * AEC gain low (~0x48), which on this sensor gives a dark/grey preview.
 * After STREAMON, set page 0 then the AEC gain register to a tunable value
 * so the preview brightness is normal. Failures are WARN-only: they must
 * never break the DVP stream, and no other sensor register is touched. */
#define GC0308_SCCB_ADDR        0x21
#define GC0308_REG_PAGE         0xfe
#define GC0308_PAGE_0           0x00
#define GC0308_REG_AEC_GAIN     0xd3
#define GC0308_AEC_GAIN_DEFAULT 0xC0

/* 3 in-flight buffers: the camera task holds a fetched frame across the
 * blit + tracker + cascade work (~ms); a third free buffer lets the DVP
 * keep filling while one is held (2 was the tight minimum). DVP buffers
 * land in PSRAM (DVP_MEM_CAPS), +150 KiB. */
#define CAM_BUFFER_COUNT 3

static int s_fd = -1;
static void *s_buf[CAM_BUFFER_COUNT];
static uint32_t s_buf_len[CAM_BUFFER_COUNT];
static int s_held = -1;
static bool s_streaming;
static uint16_t s_width;
static uint16_t s_height;
static uint32_t s_pixfmt;
static int s_last_errno;    /* errno of the most recent start/stop failure */

bool bsp_camera_ready(void)
{
    return s_fd >= 0;
}

/* Raise the GC0308 AEC gain after a successful STREAMON so the preview is
 * not dark/grey. Writes are additive (page 0 then the gain register) and
 * each step is traced; a failure only logs and returns — it never changes
 * the streaming state. */
static void gc0308_aec_brighten(void)
{
    esp_err_t err = ESP_FAIL;
    i2c_master_dev_handle_t dev = NULL;
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = GC0308_SCCB_ADDR,
        .scl_speed_hz = 100000,
    };
    err = i2c_master_bus_add_device(bsp_i2c_bus(), &cfg, &dev);
    if (err != ESP_OK) {
        HW_LOGW("camera", "GC0308 AEC: add device 0x%02x failed: %s",
                GC0308_SCCB_ADDR, esp_err_to_name(err));
        return;
    }
    uint8_t w0[2] = {GC0308_REG_PAGE, GC0308_PAGE_0};
    uint8_t w1[2] = {GC0308_REG_AEC_GAIN, GC0308_AEC_GAIN_DEFAULT};
    err = i2c_master_transmit(dev, w0, sizeof(w0), pdMS_TO_TICKS(100));
    if (err == ESP_OK) {
        HW_LOGI("camera", "GC0308 AEC: page 0 (0xfe=0x00)");
        err = i2c_master_transmit(dev, w1, sizeof(w1), pdMS_TO_TICKS(100));
        if (err == ESP_OK) {
            HW_LOGI("camera", "GC0308 AEC: gain 0x%02x=%02x",
                    GC0308_REG_AEC_GAIN, GC0308_AEC_GAIN_DEFAULT);
        } else {
            HW_LOGW("camera", "GC0308 AEC: gain write 0x%02x failed: %s",
                    GC0308_REG_AEC_GAIN, esp_err_to_name(err));
        }
    } else {
        HW_LOGW("camera", "GC0308 AEC: page write 0x%02x failed: %s",
                GC0308_REG_PAGE, esp_err_to_name(err));
    }
    i2c_master_bus_rm_device(dev);
}

static void cleanup_partial(int fd)
{
    if (fd >= 0) {
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        (void)ioctl(fd, VIDIOC_STREAMOFF, &type);
    }
    for (int i = 0; i < CAM_BUFFER_COUNT; ++i) {
        if (s_buf[i] != NULL && s_buf_len[i] > 0) {
            munmap(s_buf[i], s_buf_len[i]);
        }
        s_buf[i] = NULL;
        s_buf_len[i] = 0;
    }
    s_held = -1;
    if (fd >= 0) {
        close(fd);
    }
    s_fd = -1;
}

/* Tear down the DVP camera: STREAMOFF, unmap every mmap buffer and close
 * the device node. Safe to call when never initialised (s_fd < 0). Used by
 * app_camera when it cannot start its task, so a failed camera init does
 * not leak the fd + ~150 KiB of PSRAM mappings. */
void bsp_camera_deinit(void)
{
    if (s_fd < 0) {
        return;
    }
    ESP_LOGI(TAG, "camera deinit");
    cleanup_partial(s_fd);
}

esp_err_t bsp_camera_init(void)
{
    if (s_fd >= 0) {
        return ESP_OK;
    }
    i2c_master_bus_handle_t i2c = bsp_i2c_bus();
    if (i2c == NULL) {
        ESP_LOGW(TAG, "I2C bus not ready; camera unavailable");
        return ESP_ERR_INVALID_STATE;
    }

    esp_cam_ctlr_dvp_pin_config_t dvp_pin = {
        .data_width = CAM_CTLR_DATA_WIDTH_8,
        .data_io = {
            [0] = BSP_CAM_PIN_D0,
            [1] = BSP_CAM_PIN_D1,
            [2] = BSP_CAM_PIN_D2,
            [3] = BSP_CAM_PIN_D3,
            [4] = BSP_CAM_PIN_D4,
            [5] = BSP_CAM_PIN_D5,
            [6] = BSP_CAM_PIN_D6,
            [7] = BSP_CAM_PIN_D7,
        },
        .vsync_io = BSP_CAM_PIN_VSYNC,
        .de_io = BSP_CAM_PIN_HREF,
        .pclk_io = BSP_CAM_PIN_PCLK,
        .xclk_io = GPIO_NUM_NC,
    };
    esp_video_init_sccb_config_t sccb = {
        .init_sccb = false,
        .i2c_handle = i2c,
        .freq = 100000,
    };
    esp_video_init_dvp_config_t dvp = {
        .sccb_config = sccb,
        .reset_pin = GPIO_NUM_NC,
        .pwdn_pin = GPIO_NUM_NC,
        .dvp_pin = dvp_pin,
        .xclk_freq = BSP_CAM_XCLK_FREQ_HZ,
    };
    esp_video_init_config_t vcfg = {
        .dvp = &dvp,
    };

    esp_err_t err = esp_video_init(&vcfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_video_init failed: %s", esp_err_to_name(err));
        return err;
    }

    int fd = open(ESP_VIDEO_DVP_DEVICE_NAME, O_RDWR);
    if (fd < 0) {
        ESP_LOGW(TAG, "open %s failed: errno=%d", ESP_VIDEO_DVP_DEVICE_NAME, errno);
        return ESP_FAIL;
    }

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_G_FMT, &fmt) != 0) {
        ESP_LOGW(TAG, "VIDIOC_G_FMT failed: errno=%d", errno);
        cleanup_partial(fd);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "sensor default: %ux%u pixfmt=0x%08x",
             (unsigned)fmt.fmt.pix.width, (unsigned)fmt.fmt.pix.height,
             (unsigned)fmt.fmt.pix.pixelformat);

    /* Request the RGB565 big-endian QVGA format the board config selects
     * by default (GC0308 format index 5). If the driver refuses, keep the
     * sensor default and let the caller check pixfmt. */
    struct v4l2_format set;
    memset(&set, 0, sizeof(set));
    set.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    set.fmt.pix.width = BSP_CAMERA_WIDTH;
    set.fmt.pix.height = BSP_CAMERA_HEIGHT;
    set.fmt.pix.pixelformat = V4L2_PIX_FMT_RGB565X;
    if (ioctl(fd, VIDIOC_S_FMT, &set) == 0) {
        fmt = set;
    } else {
        ESP_LOGW(TAG, "VIDIOC_S_FMT rgb565be failed (errno=%d); using sensor default",
                 errno);
    }
    /* Bound DQBUF so a stalled sensor cannot block the camera task forever;
     * `bsp_camera_fetch` returns an error and the caller retries/logs. */
    struct timeval dq_timeout = { .tv_sec = 1, .tv_usec = 0 };
    if (ioctl(fd, VIDIOC_S_DQBUF_TIMEOUT, &dq_timeout) != 0) {
        ESP_LOGW(TAG, "VIDIOC_S_DQBUF_TIMEOUT failed: errno=%d", errno);
    }

    s_width = (uint16_t)fmt.fmt.pix.width;
    s_height = (uint16_t)fmt.fmt.pix.height;
    s_pixfmt = fmt.fmt.pix.pixelformat;

    if (s_width != BSP_CAMERA_WIDTH || s_height != BSP_CAMERA_HEIGHT ||
        s_pixfmt != V4L2_PIX_FMT_RGB565X) {
        ESP_LOGW(TAG, "unexpected camera format %ux%u pixfmt=0x%08x (want %ux%u RGB565_BE)",
                 (unsigned)s_width, (unsigned)s_height, (unsigned)s_pixfmt,
                 (unsigned)BSP_CAMERA_WIDTH, (unsigned)BSP_CAMERA_HEIGHT);
        cleanup_partial(fd);
        return ESP_ERR_NOT_SUPPORTED;
    }

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = CAM_BUFFER_COUNT;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_REQBUFS, &req) != 0 || req.count < 1) {
        ESP_LOGW(TAG, "VIDIOC_REQBUFS failed");
        cleanup_partial(fd);
        return ESP_FAIL;
    }
    if (req.count > CAM_BUFFER_COUNT) {
        req.count = CAM_BUFFER_COUNT;
    }

    for (uint32_t i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(fd, VIDIOC_QUERYBUF, &buf) != 0) {
            ESP_LOGW(TAG, "VIDIOC_QUERYBUF %u failed", (unsigned)i);
            cleanup_partial(fd);
            return ESP_FAIL;
        }
        void *start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                           fd, buf.m.offset);
        if (start == MAP_FAILED) {
            ESP_LOGW(TAG, "mmap %u failed: errno=%d", (unsigned)i, errno);
            cleanup_partial(fd);
            return ESP_FAIL;
        }
        s_buf[i] = start;
        s_buf_len[i] = buf.length;
        if (ioctl(fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGW(TAG, "VIDIOC_QBUF %u failed", (unsigned)i);
            cleanup_partial(fd);
            return ESP_FAIL;
        }
    }

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGW(TAG, "VIDIOC_STREAMON failed: errno=%d", errno);
        cleanup_partial(fd);
        return ESP_FAIL;
    }

    s_fd = fd;
    s_streaming = true;
    ESP_LOGI(TAG, "GC0308 DVP streaming %ux%u pixfmt=0x%08x (%u buffers)",
             (unsigned)s_width, (unsigned)s_height, (unsigned)s_pixfmt,
             (unsigned)req.count);
    /* Lift the AEC gain for a normal-brightness preview. WARN-only: a
     * failed SCCB write never breaks the stream (no other config touched). */
    gc0308_aec_brighten();
    return ESP_OK;
}

esp_err_t bsp_camera_fetch(const uint8_t **data, size_t *len,
                           uint16_t *width, uint16_t *height, uint32_t *pixfmt)
{
    if (s_fd < 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_streaming) {
        /* DVP stream stopped (consumer off or backoff): no DQBUF block. */
        return ESP_ERR_INVALID_STATE;
    }
    if (data == NULL || len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    for (;;) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        int64_t wait_us = esp_timer_get_time();
        if (ioctl(s_fd, VIDIOC_DQBUF, &buf) != 0) {
            wait_us = esp_timer_get_time() - wait_us;
            /* One 1 s DQBUF deadline = one empty 2-3 frame pipeline: the
             * frame the sensor was filling was still held by the caller. */
            /* Rate-limit: a persistently-broken DVP stream otherwise spams
             * this once per DQBUF block (~1 s) and drags the sensor task. */
            static int64_t s_last_dqbuf_warn_us;
            int64_t now_us = esp_timer_get_time();
            if (now_us - s_last_dqbuf_warn_us >= 2000000) {
                s_last_dqbuf_warn_us = now_us;
                HW_LOGW("camera", "DQBUF wait %lus (frames held?)",
                        (unsigned long)wait_us);
            }
            return ESP_FAIL;
        }
        if (buf.index >= CAM_BUFFER_COUNT || s_buf[buf.index] == NULL) {
            /* Dequeued an unknown / unmapped buffer: re-queue it so it is
             * not permanently lost from the stream (otherwise the sensor
             * pipeline starves and every later DQBUF times out). */
            (void)ioctl(s_fd, VIDIOC_QBUF, &buf);
            return ESP_FAIL;
        }
        bool done = (buf.flags & V4L2_BUF_FLAG_DONE) != 0;
        bool error = (buf.flags & V4L2_BUF_FLAG_ERROR) != 0;
        if (!done || error) {
            /* Skip malformed frames but always re-queue the buffer. */
            (void)ioctl(s_fd, VIDIOC_QBUF, &buf);
            continue;
        }
        uint32_t n = buf.bytesused != 0 ? buf.bytesused : s_buf_len[buf.index];
        if (n > s_buf_len[buf.index]) {
            n = s_buf_len[buf.index];
        }
        s_held = (int)buf.index;
        *data = (const uint8_t *)s_buf[buf.index];
        *len = n;
        if (width != NULL) *width = s_width;
        if (height != NULL) *height = s_height;
        if (pixfmt != NULL) *pixfmt = s_pixfmt;
        return ESP_OK;
    }
}

esp_err_t bsp_camera_release(void)
{
    if (s_fd < 0 || s_held < 0) {
        return ESP_ERR_INVALID_STATE;
    }
    struct v4l2_buffer buf;
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = (uint32_t)s_held;
    s_held = -1;
    return ioctl(s_fd, VIDIOC_QBUF, &buf) == 0 ? ESP_OK : ESP_FAIL;
}

bool bsp_camera_streaming(void)
{
    return s_streaming;
}

/* errno of the most recent start/stop failure, so the caller (app_camera's
 * restart backoff log) can tell QBUF from STREAMON from an alloc failure. */
int bsp_camera_last_errno(void)
{
    return s_last_errno;
}


esp_err_t bsp_camera_stop_streaming(void)
{
    s_last_errno = 0;
    if (s_fd < 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_streaming) {
        return ESP_OK; /* already stopped */
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_fd, VIDIOC_STREAMOFF, &type) != 0) {
        s_last_errno = errno;
        ESP_LOGW(TAG, "VIDIOC_STREAMOFF failed: errno=%d", errno);
        return ESP_FAIL;
    }
    /* STREAMOFF resets the DVP worker: dvp_stop_capturing + gpio_intr
     * disable. The 20 FPS `RX:` error events and DQBUF blocks stop until
     * the stream is re-armed. */
    s_streaming = false;
    HW_LOGI("camera", "DVP stream stopped");
    return ESP_OK;
}

esp_err_t bsp_camera_start_streaming(void)
{
    s_last_errno = 0;
    if (s_fd < 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_streaming) {
        return ESP_OK; /* already streaming */
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    /* The V4L2 layer reset the buffer queues on STREAMOFF, so re-queue
     * every non-held buffer before STREAMON (init's own order: QBUF the
     * whole ring, then STREAMON). */
    for (int i = 0; i < CAM_BUFFER_COUNT; ++i) {
        if (i == s_held) {
            continue; /* caller still owns this one; it QBUFs on release */
        }
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = type;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = (uint32_t)i;
        if (ioctl(s_fd, VIDIOC_QBUF, &buf) != 0) {
            s_last_errno = errno;
            ESP_LOGW(TAG, "re-QBUF %d failed: errno=%d", i, errno);
            return ESP_FAIL;
        }
    }
    if (ioctl(s_fd, VIDIOC_STREAMON, &type) != 0) {
        s_last_errno = errno;
        ESP_LOGW(TAG, "re-STREAMON failed: errno=%d", errno);
        return ESP_FAIL;
    }
    s_streaming = true;
    HW_LOGI("camera", "DVP stream started");
    return ESP_OK;
}
