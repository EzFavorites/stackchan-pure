idf_component_register(
    SRCS "audio_debug.c"
    INCLUDE_DIRS "include"
    REQUIRES app_audio app_settings app_wifi bsp_cores3 lwip freertos log
)
