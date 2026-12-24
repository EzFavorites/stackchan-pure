idf_component_register(
    SRCS "app_time.c"
    INCLUDE_DIRS "include"
    REQUIRES app_audio app_settings app_health bsp_cores3 esp_timer freertos log lwip
)
