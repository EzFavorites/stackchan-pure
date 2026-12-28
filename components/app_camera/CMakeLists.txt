idf_component_register(
    SRCS "app_camera.c" "camera_frame.c" "camera_pace.c" "camera_follow.c"
    INCLUDE_DIRS "include"
    REQUIRES app_avatar app_head app_health app_settings app_tracker app_trace bsp_cores3 esp_timer log freertos
)
