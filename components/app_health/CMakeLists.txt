idf_component_register(
    SRCS "app_health.c"
    INCLUDE_DIRS "include"
    REQUIRES freertos log json esp_timer
)
