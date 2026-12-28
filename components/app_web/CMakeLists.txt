idf_component_register(
    SRCS "app_web.c" "app_web_http.c" "app_web_state.c" "app_web_control.c"
         "app_web_system.c" "app_web_auth.c" "web_asset.c"
    INCLUDE_DIRS "include"
    REQUIRES app_avatar app_boot app_camera app_core app_audio app_head app_health app_ota app_runtime
             app_sensors app_settings bsp_cores3
             esp_http_server esp_timer json log
)
