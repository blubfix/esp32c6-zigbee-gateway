# mqtt_bridge — WLAN + MQTT, Messwerte mit Home-Assistant-Discovery veröffentlichen, Befehle und OTA aus HA
idf_component_register(
    SRCS "src/mqtt_bridge.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES log esp_wifi esp_coex esp_netif esp_event esp_timer esp_app_format app_update esp_https_ota esp_http_client mbedtls mqtt nvs_flash
)
