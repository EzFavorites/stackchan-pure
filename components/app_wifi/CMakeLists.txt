# WiFi station lifecycle: C API + thin C++ bridge to upstream WifiManager.
# C++ is confined to this component because 78/esp-wifi-connect is C++.
idf_component_register(
    SRCS "wifi.c" "wifi_bridge.cpp"
    INCLUDE_DIRS "include"
    REQUIRES bsp_cores3 app_boot 78__esp-wifi-connect
             esp_timer esp_wifi esp_system freertos log
)
