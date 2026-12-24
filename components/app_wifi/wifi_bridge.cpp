#include "app_wifi.h"

#include <esp_err.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <sdkconfig.h>

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>

#include <ssid_manager.h>
#include <wifi_manager.h>

#include <cstdio>
#include <cstring>
#include <string>

static const char *TAG = "app/wifi";
static constexpr EventBits_t WIFI_CONNECTED_BIT = BIT0;

static EventGroupHandle_t s_wifi_events = nullptr;
static char s_ip[16] = "0.0.0.0";
static bool s_connected = false;
static app_wifi_state_cb_t s_state_cb = nullptr;

static void notify_state()
{
    if (s_state_cb) s_state_cb(s_connected, s_ip);
}

extern "C" void app_wifi_set_state_cb(app_wifi_state_cb_t cb)
{
    s_state_cb = cb;
    notify_state();
}

static void set_ip(const std::string &value)
{
    if (value.empty()) {
        snprintf(s_ip, sizeof(s_ip), "%s", "0.0.0.0");
    } else {
        snprintf(s_ip, sizeof(s_ip), "%s", value.c_str());
    }
}

static void on_wifi_event(WifiEvent event, const std::string &data)
{
    switch (event) {
        case WifiEvent::Scanning:
            ESP_LOGI(TAG, "WiFi scanning");
            break;
        case WifiEvent::Connecting:
            ESP_LOGI(TAG, "WiFi connecting to %s", data.c_str());
            break;
        case WifiEvent::Connected:
            s_connected = true;
            set_ip(WifiManager::GetInstance().GetIpAddress());
            ESP_LOGI(TAG, "WiFi connected to %s, IP=%s", data.c_str(), s_ip);
            if (s_wifi_events) {
                xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
            }
            notify_state();
            break;
        case WifiEvent::Disconnected:
            s_connected = false;
            set_ip("");
            ESP_LOGW(TAG, "WiFi disconnected (reason %s)", data.c_str());
            if (s_wifi_events) {
                xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
            }
            notify_state();
            break;
        case WifiEvent::ConfigModeEnter:
            ESP_LOGI(TAG, "WiFi config AP entered");
            break;
        case WifiEvent::ConfigModeExit:
            ESP_LOGI(TAG, "WiFi config AP exited");
            break;
    }
}

extern "C" bool app_wifi_add_credential(const char *ssid, const char *psk)
{
    if (!ssid || ssid[0] == '\0' || strlen(ssid) > 32) {
        return false;
    }
    if (!psk || strlen(psk) > 64) {
        return false;
    }
    SsidManager::GetInstance().AddSsid(ssid, psk);
    return true;
}

extern "C" bool app_wifi_connect_blocking(uint32_t timeout_ms)
{
    if (!s_wifi_events) {
        s_wifi_events = xEventGroupCreate();
    }

    auto &manager = WifiManager::GetInstance();
    WifiManagerConfig config;
    config.ssid_prefix = "StackChan";
    config.language = "en-US";
    /* Upstream defaults back off to a 300 s scan interval after repeated
     * failures. That is up to five minutes of apparent "device lost" after
     * an AP blip; keep the scan window short (the net watchdog also forces
     * an immediate station restart after 8 s offline). */
    config.station_scan_min_interval_seconds = 5;
    config.station_scan_max_interval_seconds = 15;

    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        char hostname[32];
        snprintf(hostname, sizeof(hostname), "stackchan-%02X%02X", mac[4], mac[5]);
        config.station_hostname = hostname;
    }

    if (!manager.Initialize(config)) {
        ESP_LOGE(TAG, "upstream WifiManager::Initialize failed");
        return false;
    }
    manager.SetEventCallback(on_wifi_event);

    /* Existing device config first. SD is imported through the upstream
     * SsidManager, so it is inserted ahead of older NVS entries. */
    app_wifi_load_sd_credentials();

    if (SsidManager::GetInstance().GetSsidList().empty() && CONFIG_APP_WIFI_SSID[0] != '\0') {
        app_wifi_add_credential(CONFIG_APP_WIFI_SSID, CONFIG_APP_WIFI_PASSWORD);
    }

    const auto &ssids = SsidManager::GetInstance().GetSsidList();
    if (ssids.empty()) {
        ESP_LOGW(TAG, "no WiFi credential in NVS wifi namespace or /sd/STACKCHAN.RON");
        return false;
    }
    ESP_LOGI(TAG, "using upstream WiFi manager with %d saved network(s); first ssid='%s'",
             (int)ssids.size(), ssids.front().ssid.c_str());

    manager.StartStation();
    /* Upstream sets listen_interval=10 (~1s beacon wake-up) and IDF defaults
     * to modem sleep; on this AP that makes short HTTP requests intermittently
     * time out. Use the upstream API to keep the station in PERFORMANCE mode
     * (WIFI_PS_NONE) while the local Web UI / audio control channel is active. */
    manager.SetPowerSaveLevel(WifiPowerSaveLevel::PERFORMANCE);
    EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(timeout_ms));
    if (manager.IsConnected()) {
        s_connected = true;
        set_ip(manager.GetIpAddress());
        ESP_LOGI(TAG, "connected, IP=%s", s_ip);
        return true;
    }
    if ((bits & WIFI_CONNECTED_BIT) == 0) {
        ESP_LOGW(TAG, "no IP within %u ms", (unsigned)timeout_ms);
    }
    return false;
}

extern "C" bool app_wifi_connected(void)
{
    return WifiManager::GetInstance().IsConnected();
}

extern "C" const char *app_wifi_ip_string(void)
{
    if (WifiManager::GetInstance().IsConnected()) {
        set_ip(WifiManager::GetInstance().GetIpAddress());
    }
    return s_ip;
}

extern "C" bool app_wifi_link_ok(void)
{
    auto &manager = WifiManager::GetInstance();
    if (!manager.IsInitialized() || !manager.IsConnected()) return false;
    std::string ip = manager.GetIpAddress();
    return !ip.empty() && ip != "0.0.0.0";
}

extern "C" void app_wifi_reconnect_now(void)
{
    auto &manager = WifiManager::GetInstance();
    if (!manager.IsInitialized()) return;
    ESP_LOGW(TAG, "net-watch: restarting WiFi station session (StopStation -> StartStation)");
    manager.StopStation();
    vTaskDelay(pdMS_TO_TICKS(200));
    manager.StartStation();
    manager.SetPowerSaveLevel(WifiPowerSaveLevel::PERFORMANCE);
}
