idf_component_register(
    SRCS "app_core.c"
    INCLUDE_DIRS "include"
    REQUIRES app_audio app_avatar app_sidecar app_boot app_ota app_head app_health app_runtime app_sensors app_settings app_time
             bsp_cores3 bootloader_support esp_app_format esp_timer heap json log
)
