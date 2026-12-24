idf_component_register(
    SRCS "app_esp_now.c" "esp_now_proto.c"
    INCLUDE_DIRS "include"
    REQUIRES app_audio app_avatar app_core app_head app_settings app_web
             esp_wifi esp_timer esp_http_server json log freertos
)
