idf_component_register(
    SRCS "app_wake_word.c" "wake_framer.c"
    INCLUDE_DIRS "include"
    REQUIRES app_audio app_avatar app_core app_settings esp-sr esp_timer log freertos
)
