idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES mqtt_bridge zigbee_gateway nvs_flash esp_driver_gpio
)
