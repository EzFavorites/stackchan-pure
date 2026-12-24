idf_component_register(
    SRCS "app_mcp.c"
    INCLUDE_DIRS "include"
    REQUIRES app_web app_core app_audio app_camera app_health app_settings bsp_cores3
             esp_http_server json log
)
