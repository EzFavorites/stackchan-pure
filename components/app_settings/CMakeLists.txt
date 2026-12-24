idf_component_register(
    SRCS "app_settings.c" "settings_ron.c"
    INCLUDE_DIRS "include"
    REQUIRES bsp_cores3 freertos log json
)
