idf_component_register(
    SRCS "app_sensors.c"
    INCLUDE_DIRS "include"
    REQUIRES app_health bsp_cores3 freertos log
)
