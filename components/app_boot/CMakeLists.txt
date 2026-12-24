idf_component_register(
    SRCS "app_boot.c" "app_panic.c"
    INCLUDE_DIRS "include"
    REQUIRES app_health esp_system esp_timer freertos log hal esp_hw_support
)

# Wrap the IDF panic handler so a crash is latched into RTC memory before
# the default handler resets the chip (see app_panic.c).
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
