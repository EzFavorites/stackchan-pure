idf_component_register(SRCS "app_mdns.c" INCLUDE_DIRS "include"
    REQUIRES app_core app_head app_settings app_health esp_timer freertos lwip log)
