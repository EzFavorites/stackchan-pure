idf_component_register(
    SRCS "app_blufi.c"
         "ble_blufi.c"
    INCLUDE_DIRS "include"
    REQUIRES log app_ble app_wifi bt freertos
)
