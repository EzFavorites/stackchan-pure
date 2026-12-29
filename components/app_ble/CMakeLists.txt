idf_component_register(
    SRCS "app_ble.c"
    INCLUDE_DIRS "include"
    REQUIRES app_audio app_core app_camera app_sensors app_desktop app_wifi bsp_cores3
             bt nvs_flash log freertos esp_coex
)
