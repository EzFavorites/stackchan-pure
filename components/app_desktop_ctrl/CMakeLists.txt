idf_component_register(
    SRCS "desktop_control.c"
         "desktop_permission.c"
         "desktop_render.c"
    INCLUDE_DIRS "include"
    REQUIRES app_ble app_core app_desktop app_avatar app_audio app_sensors bsp_cores3 log freertos
)
