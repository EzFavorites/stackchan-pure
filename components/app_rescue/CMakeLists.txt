idf_component_register(
    SRCS "rescue.c"
    INCLUDE_DIRS "include"
    REQUIRES app_boot app_health app_web app_wifi json esp_http_server esp_app_format
             esp_timer freertos log esp_system
)
