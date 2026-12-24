idf_component_register(
    SRCS "console.c"
    INCLUDE_DIRS "include"
    REQUIRES app_audio app_input app_trace freertos hal log esp_system
)
