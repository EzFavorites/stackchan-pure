idf_component_register(
    SRCS "app_runtime.c"
    INCLUDE_DIRS "include"
    REQUIRES app_settings bsp_cores3 freertos log
)
