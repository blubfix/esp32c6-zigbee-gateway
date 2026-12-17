// ============================================================
//  mqtt_bridge.c
//
//  WLAN läuft dauerhaft parallel zu Zigbee (Koexistenz auf dem
//  C6, beide teilen sich die 2,4-GHz-Antenne im Zeitmultiplex).
//  Discovery wird beim ersten Wert eines Sensors und nach jedem
//  MQTT-(Re)connect gesendet, retained – HA findet die Sensoren
//  also auch nach eigenem Neustart wieder.
// ============================================================

#include "mqtt_bridge.h"
#include "credentials.h"   // WIFI_* / MQTT_* (git-ignored)

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_coexist.h"
#include "mqtt_client.h"

static const char *TAG = "mqtt_bridge";

#define STATUS_TOPIC    "zbgw/status"
#define MAX_KNOWN       16

// Ein veröffentlichter Messwert je Sensor = eine HA-Entität.
typedef struct {
    const char *key;
    const char *name;
    uint16_t    cluster;        // 0 = kommt aus der Funkqualität, nicht aus einem Attribut
    uint16_t    attr;
    long        invalid;        // ZCL-Kennung "ungültig", wird nicht veröffentlicht
    const char *unit;           // NULL = ohne Einheit
    const char *deviceClass;    // NULL = ohne
    const char *valueTemplate;
    bool        diagnostic;
    int         expireAfter;    // s ohne Meldung bis "nicht verfügbar", 0 = nie
} Measurement;

static const Measurement measurements[] = {
    {
        .key           = "temperature",
        .name          = "Temperatur",
        .cluster       = 0x0402,
        .attr          = 0x0000,
        .invalid       = -32768,
        .unit          = "°C",
        .deviceClass   = "temperature",
        .valueTemplate = "{{ (value | float / 100) | round(2) }}",
        .expireAfter   = 7200,
    },
    {
        .key           = "humidity",
        .name          = "Luftfeuchte",
        .cluster       = 0x0405,
        .attr          = 0x0000,
        .invalid       = 0xFFFF,
        .unit          = "%",
        .deviceClass   = "humidity",
        .valueTemplate = "{{ (value | float / 100) | round(2) }}",
        .expireAfter   = 7200,
    },
    {
        .key           = "battery",
        .name          = "Batterie",
        .cluster       = 0x0001,
        .attr          = 0x0021,
        .invalid       = 0xFF,
        .unit          = "%",
        .deviceClass   = "battery",
        .valueTemplate = "{{ (value | float / 2) | round(0) }}",
        .diagnostic    = true,
    },
    {
        .key           = "voltage",
        .name          = "Batteriespannung",
        .cluster       = 0x0001,
        .attr          = 0x0020,
        .invalid       = 0xFF,
        .unit          = "V",
        .deviceClass   = "voltage",
        .valueTemplate = "{{ value | float / 10 }}",
        .diagnostic    = true,
    },
    {
        .key           = "rssi",
        .name          = "RSSI",
        .unit          = "dBm",
        .deviceClass   = "signal_strength",
        .valueTemplate = "{{ value }}",
        .diagnostic    = true,
    },
    {
        .key           = "lqi",
        .name          = "Linkqualität",
        .valueTemplate = "{{ value }}",
        .diagnostic    = true,
    },
};
#define MEASUREMENT_COUNT (sizeof(measurements) / sizeof(measurements[0]))

static esp_mqtt_client_handle_t client;
// ponytail: ohne Lock – Zigbee-Task hängt nur an (erst String, dann Zähler), MQTT-Task liest; reicht für 16 Einträge
static char knownIeee[MAX_KNOWN][17];
static volatile int knownCount;

// ============================================================
//  Veröffentlichen
// ============================================================

static void publish(const char *topic, const char *payload, bool retain)
{
    esp_mqtt_client_enqueue(client, topic, payload, 0, 1, retain, true);
}

static void publishDiscovery(const char *ieee)
{
    char topic[96];
    char payload[768];
    for (int i = 0; i < MEASUREMENT_COUNT; i++) {
        const Measurement *m = &measurements[i];
        int len = snprintf(payload, sizeof(payload), "{\"name\":\"%s\",\"uniq_id\":\"zb_%s_%s\",\"stat_t\":\"zbgw/%s/%s\",\"val_tpl\":\"%s\",\"stat_cla\":\"measurement\",\"avty_t\":\"" STATUS_TOPIC "\"", m->name, ieee, m->key, ieee, m->key, m->valueTemplate);
        if (m->unit) len += snprintf(payload + len, sizeof(payload) - len, ",\"unit_of_meas\":\"%s\"", m->unit);
        if (m->deviceClass) len += snprintf(payload + len, sizeof(payload) - len, ",\"dev_cla\":\"%s\"", m->deviceClass);
        if (m->expireAfter) len += snprintf(payload + len, sizeof(payload) - len, ",\"exp_aft\":%d,\"frc_upd\":true", m->expireAfter);
        if (m->diagnostic) len += snprintf(payload + len, sizeof(payload) - len, ",\"ent_cat\":\"diagnostic\"");
        snprintf(payload + len, sizeof(payload) - len, ",\"dev\":{\"ids\":[\"zb_%s\"],\"name\":\"Zigbee-Sensor %.4s\",\"mdl\":\"Temperatur/Feuchte\",\"sn\":\"%s\"}}", ieee, ieee + 8, ieee);   // sn = IEEE-Adresse, fest im Sensor
        snprintf(topic, sizeof(topic), "homeassistant/sensor/zb_%s_%s/config", ieee, m->key);
        publish(topic, payload, true);
    }
}

// Sensor beim ersten Wert merken und für HA ankündigen.
static void announceOnce(const char *ieee)
{
    for (int i = 0; i < knownCount; i++)
        if (strcmp(knownIeee[i], ieee) == 0) return;
    if (knownCount >= MAX_KNOWN) return;
    strlcpy(knownIeee[knownCount], ieee, sizeof(knownIeee[0]));
    knownCount++;
    publishDiscovery(ieee);
}

static void publishValue(const char *ieee, const char *key, long value)
{
    char topic[64];
    char payload[16];
    snprintf(topic, sizeof(topic), "zbgw/%s/%s", ieee, key);
    snprintf(payload, sizeof(payload), "%ld", value);
    publish(topic, payload, false);   // nicht retained: kein Broker-Echo nach Neustart
}

void mqttBridgeAttribute(const char *ieee, uint16_t cluster, uint16_t attr, long value)
{
    if (!client || !ieee[0]) return;
    for (int i = 0; i < MEASUREMENT_COUNT; i++) {
        const Measurement *m = &measurements[i];
        if (m->cluster != cluster || m->attr != attr || !m->cluster) continue;
        if (value == m->invalid) return;
        announceOnce(ieee);
        publishValue(ieee, m->key, value);
        return;
    }
}

void mqttBridgeLink(const char *ieee, uint8_t lqi, int8_t rssi)
{
    if (!client || !ieee[0]) return;
    announceOnce(ieee);
    publishValue(ieee, "lqi", lqi);
    publishValue(ieee, "rssi", rssi);
}

// ============================================================
//  WLAN und MQTT
// ============================================================

// Verbinden nach STA_START und nach jedem Verbindungsverlust.
static void onWifiEvent(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_STA_DISCONNECTED)
        ESP_LOGW(TAG, "Wi-Fi disconnected, reason %d", ((wifi_event_sta_disconnected_t *)data)->reason);
    esp_wifi_connect();
}

static void onMqttEvent(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == MQTT_EVENT_CONNECTED) {
        ESP_LOGI(TAG, "MQTT connected");
        publish(STATUS_TOPIC, "online", true);
        for (int i = 0; i < knownCount; i++) publishDiscovery(knownIeee[i]);
    } else if (id == MQTT_EVENT_DISCONNECTED) {
        ESP_LOGW(TAG, "MQTT disconnected");
    }
}

void mqttBridgeStart(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t initConfig = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&initConfig));
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_START, onWifiEvent, NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, onWifiEvent, NULL);
    wifi_config_t wifiConfig = {0};
    strlcpy((char *)wifiConfig.sta.ssid, WIFI_SSID, sizeof(wifiConfig.sta.ssid));
    strlcpy((char *)wifiConfig.sta.password, WIFI_PASSWORD, sizeof(wifiConfig.sta.password));
    wifiConfig.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wifiConfig.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wifiConfig);
    esp_wifi_start();
    esp_coex_wifi_i154_enable();    // ohne: mit Zigbee im Image findet connect() keinen AP (reason 201)

    // Verbindet sich selbst, sobald eine IP da ist, und danach bei jedem Abbruch neu.
    esp_mqtt_client_config_t mqttConfig = {
        .broker.address.uri                  = MQTT_URI,
        .credentials.username                = MQTT_USER,
        .credentials.authentication.password = MQTT_PASSWORD,
        .session.last_will.topic             = STATUS_TOPIC,
        .session.last_will.msg               = "offline",
        .session.last_will.qos               = 1,
        .session.last_will.retain            = 1,
    };
    client = esp_mqtt_client_init(&mqttConfig);
    esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, onMqttEvent, NULL);
    esp_mqtt_client_start(client);
}
