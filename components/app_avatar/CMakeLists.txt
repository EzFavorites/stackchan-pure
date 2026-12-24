idf_component_register(
    SRCS "app_avatar.c" "avatar_task.c" "led_ring.c"
    INCLUDE_DIRS "include"
    REQUIRES app_audio app_ble app_face app_head app_runtime app_sensors app_settings app_health bsp_cores3 esp_timer freertos log heap
)
