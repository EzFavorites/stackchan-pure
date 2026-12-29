idf_component_register(
    SRCS "bsp_i2c.c" "bsp_power.c" "bsp_power_vbat.c" "bsp_audio.c" "bsp_servo.c" "bsp_display.c" "bsp_sensors.c" "bsp_sd.c" "bsp_py32.c" "bsp_spi_bus.c" "bsp_rtc.c" "bsp_input.c" "bsp_camera.c"
    INCLUDE_DIRS "include"
    REQUIRES driver esp_codec_dev esp_audio_effects esp_timer log esp_lcd esp_lcd_ili9341 esp_psram
             esp_video esp_driver_cam esp_cam_sensor
             fatfs sdmmc esp_driver_sdspi esp_driver_spi esp_driver_rmt app_trace
)
