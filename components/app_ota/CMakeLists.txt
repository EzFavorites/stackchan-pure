idf_component_register(
    SRCS "app_ota.c" "ed25519_core.c" "ed25519_sign.c"
    INCLUDE_DIRS "include"
    REQUIRES app_boot app_update bootloader_support esp_partition esp_system esp_hw_support log heap freertos
)

# TweetNaCl is third-party public-domain code: silence its legacy warnings
# rather than editing the vendored source.
set_source_files_properties("ed25519_core.c" "ed25519_sign.c" PROPERTIES COMPILE_OPTIONS "-Wno-error;-Wno-unused-function;-Wno-unused-variable;-Wno-sign-compare;-Wno-implicit-fallthrough")
