# zigbee_gateway — Netz bilden und offen halten, Sensoren binden, alle Werte als JSON-Zeilen ausgeben
idf_component_register(
    SRCS "src/zigbee_gateway.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES log nvs_flash mqtt_bridge espressif__esp-zigbee-lib
)
