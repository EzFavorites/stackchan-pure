idf_component_register(
    SRCS "app_audio.c" "audio_queue.c" "audio_priority.c" "assets/assets.c"
    INCLUDE_DIRS "include" "assets"
    REQUIRES app_health app_sensors bsp_cores3 log esp_timer
)
