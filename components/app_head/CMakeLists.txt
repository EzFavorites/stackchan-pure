idf_component_register(
    SRCS "app_head.c" "head_planner.c"
    INCLUDE_DIRS "include"
    REQUIRES app_health app_trace bsp_cores3 esp_timer freertos log
)
