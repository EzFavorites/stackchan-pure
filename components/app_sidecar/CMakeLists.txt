idf_component_register(
    SRCS "sidecar.c" "audio_resample.c"
    INCLUDE_DIRS "include"
    REQUIRES app_audio app_avatar app_health app_settings app_wifi bsp_cores3
             esp_http_client json esp_timer esp_hw_support freertos log heap
)
