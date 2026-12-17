# mqtt_bridge — WLAN + MQTT, Messwerte mit Home-Assistant-Discovery veröffentlichen
idf_component_register(
    SRCS "src/mqtt_bridge.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES log esp_wifi esp_coex esp_netif esp_event mqtt
)
