idf_component_register(
    SRCS "app_head.c"
    INCLUDE_DIRS "include"
    REQUIRES app_health bsp_cores3 esp_timer freertos log
)
