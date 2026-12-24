idf_component_register(
    SRCS "app_main.c"
    INCLUDE_DIRS "."
    REQUIRES bsp_cores3 app_boot app_camera app_core app_ota app_time app_audio app_web app_mcp app_head app_avatar
             app_face app_runtime app_sensors app_settings app_health app_mdns app_input
             app_wifi app_console app_rescue app_sidecar app_audio_debug app_wake_word app_esp_now
             app_tracker app_desktop app_desktop_ctrl app_ble app_blufi
             fatfs sdmmc esp_driver_sdspi esp_driver_spi
)
