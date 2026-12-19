// ============================================================
//  mqtt_bridge.c
//
//  WLAN läuft dauerhaft parallel zu Zigbee (Koexistenz auf dem
//  C6, beide teilen sich die 2,4-GHz-Antenne im Zeitmultiplex).
//  Discovery wird beim ersten Wert eines Sensors und nach jedem
//  MQTT-(Re)connect gesendet, retained – HA findet die Sensoren
//  also auch nach eigenem Neustart wieder.
// ============================================================

// ESP_LOGx vergleichen LOG_LOCAL_LEVEL mit einem esp_log_level_t, als Enum gesetzt ist das typgleich (MISRA 10.4)
#define LOG_LOCAL_LEVEL ESP_LOG_INFO

#include "mqtt_bridge.h"
#include "credentials.h"        // MQTT_* (git-ignored), leer = in NVS gespeicherte nehmen
#include "wifi_credentials.h"   // WIFI_* (Platzhalter im Repo, lokal ausgenommen), leer = in NVS gespeicherte nehmen

// cppcheck-suppress misra-c2012-21.6 ; Abweichung D1 (misra/DEVIATIONS.md): snprintf für MQTT-Payloads
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <strings.h>
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_coexist.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_https_ota.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "nvs.h"
#include "mqtt_client.h"

static const char *TAG = "mqtt_bridge";

#define STATUS_TOPIC        "zbgw/status"
#define GATEWAY_TOPIC       "zbgw/gateway"
#define FIRMWARE_TOPIC      "zbgw/firmware"
#define PERMIT_JOIN_TOPIC   "zbgw/permit_join"
#define CMD_PREFIX          "zbgw/cmd/"
#define MAX_KNOWN           16U
#define IEEE_STR_LEN        17U             // 16 Hex-Zeichen + Nullbyte
#define INFO_LEN            33U             // Hersteller/Modell: ZCL-String max. 32 Zeichen
#define CMD_MAX_LEN         256U            // längster Befehl: OTA-URL (HA-Textfeld max. 255)
#define STATUS_INTERVAL_US  60000000ULL     // Diagnose alle 60 s
#define OUTBOX_LIMIT        (32U * 1024U)   // Broker weg: höchstens so viel puffern, statt den Heap zu füllen
#define MQTT_QOS            1
#define UPDATE_TOPIC        "zbgw/update"
#define RELEASES_URL        "https://github.com/blubfix/esp32c6-zigbee-gateway/releases"
#define CHECK_INTERVAL_MS   (6U * 3600U * 1000U)    // neue Version auf GitHub suchen
#define VERIFY_TIMEOUT_US   300000000ULL            // neue Firmware ohne MQTT nach 5 min: zurück zur alten
#define VERSION_LEN         32U
#define NOTIFY_CHECK        1U
#define NOTIFY_INSTALL      2U
#ifdef XIAO_EXTERNAL_ANTENNA
#define FIRMWARE_ASSET      "firmware-xiao_esp32c6.bin"
#else
#define FIRMWARE_ASSET      "firmware-esp32c6_devkitc.bin"
#endif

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
static volatile bool connected;
static void (*permitJoinHandler)(bool open);
// Kein Lock nötig: nur der Zigbee-Task schreibt (erst String, dann Zähler), der MQTT-Task liest.
static char knownIeee[MAX_KNOWN][IEEE_STR_LEN];
static char knownManufacturer[MAX_KNOWN][INFO_LEN];
static char knownModel[MAX_KNOWN][INFO_LEN];
static volatile bool knownSensor[MAX_KNOWN];   // Messwert-Entitäten angekündigt
static volatile bool knownAction[MAX_KNOWN];   // Aktions-Entität (Tasten) angekündigt
static volatile size_t knownCount;             // Geräte in der Liste, auch nur mit Hersteller

// Index des Sensors, MAX_KNOWN wenn unbekannt.
static size_t findSensor(const char *ieee)
{
    size_t found = MAX_KNOWN;
    for (size_t i = 0U; (i < knownCount) && (found == MAX_KNOWN); i++) {
        if (strcmp(knownIeee[i], ieee) == 0) {
            found = i;
        }
    }
    return found;
}

// ============================================================
//  Veröffentlichen
// ============================================================

static void publish(const char *topic, const char *payload, bool retain)
{
    if (esp_mqtt_client_enqueue(client, topic, payload, 0, MQTT_QOS, retain ? 1 : 0, true) < 0) {
        ESP_LOGW(TAG, "dropped %s (outbox full)", topic);
    }
}

// snprintf-Ergebnis prüfen: true, wenn der Text vollständig in den Puffer passte.
static bool fits(int len, size_t size)
{
    return (len >= 0) && ((size_t)len < size);
}

size_t mqttBridgeMeasurementCount(void)
{
    return MEASUREMENT_COUNT;
}

bool mqttBridgeFormatDiscovery(size_t index, const char *ieee, char *topic, size_t topicSize, char *payload, size_t payloadSize)
{
    bool ok = false;
    if (index < MEASUREMENT_COUNT) {
        const Measurement *m = &measurements[index];
        char unit[48];
        char deviceClass[48];
        char expire[48];
        char manufacturer[48];
        unit[0] = '\0';
        deviceClass[0] = '\0';
        expire[0] = '\0';
        manufacturer[0] = '\0';
        size_t sensor = findSensor(ieee);
        const char *model = "Temperatur/Feuchte";   // solange der Sensor sein Modell nicht gemeldet hat
        if (sensor != MAX_KNOWN) {
            if (knownManufacturer[sensor][0] != '\0') {
                (void)snprintf(manufacturer, sizeof(manufacturer), ",\"mf\":\"%s\"", knownManufacturer[sensor]);
            }
            if (knownModel[sensor][0] != '\0') {
                model = knownModel[sensor];
            }
        }
        if (m->unit != NULL) {
            (void)snprintf(unit, sizeof(unit), ",\"unit_of_meas\":\"%s\"", m->unit);
        }
        if (m->deviceClass != NULL) {
            (void)snprintf(deviceClass, sizeof(deviceClass), ",\"dev_cla\":\"%s\"", m->deviceClass);
        }
        if (m->expireAfter != 0) {
            (void)snprintf(expire, sizeof(expire), ",\"exp_aft\":%d,\"frc_upd\":true", m->expireAfter);
        }
        // sn = IEEE-Adresse, fest im Sensor
        int len = snprintf(payload, payloadSize,
                           "{\"name\":\"%s\",\"uniq_id\":\"zb_%s_%s\",\"stat_t\":\"zbgw/%s/%s\",\"val_tpl\":\"%s\",\"stat_cla\":\"measurement\",\"avty_t\":\"" STATUS_TOPIC "\""
                           "%s%s%s%s,\"dev\":{\"ids\":[\"zb_%s\"],\"name\":\"Zigbee-Sensor %.4s\"%s,\"mdl\":\"%s\",\"sn\":\"%s\",\"via_device\":\"zbgw\"}}",
                           m->name, ieee, m->key, ieee, m->key, m->valueTemplate,
                           unit, deviceClass, expire, m->diagnostic ? ",\"ent_cat\":\"diagnostic\"" : "",
                           ieee, &ieee[8], manufacturer, model, ieee);
        int topicLen = snprintf(topic, topicSize, "homeassistant/sensor/zb_%s_%s/config", ieee, m->key);
        ok = fits(len, payloadSize) && fits(topicLen, topicSize);
    }
    return ok;
}

static void publishDiscovery(const char *ieee)
{
    char topic[96];
    char payload[768];
    for (size_t i = 0U; i < MEASUREMENT_COUNT; i++) {
        if (mqttBridgeFormatDiscovery(i, ieee, topic, sizeof(topic), payload, sizeof(payload))) {
            publish(topic, payload, true);
        } else {
            ESP_LOGE(TAG, "discovery %s/%s too long", ieee, measurements[i].key);
        }
    }
}

static bool isKnown(const char *ieee)
{
    size_t index = findSensor(ieee);
    return (index != MAX_KNOWN) && knownSensor[index];
}

// Sensor in die Liste aufnehmen. Index, MAX_KNOWN wenn die Liste voll ist.
static size_t addSensor(const char *ieee)
{
    size_t index = MAX_KNOWN;
    if (knownCount >= MAX_KNOWN) {
        ESP_LOGW(TAG, "%s not announced, limit of %u sensors reached", ieee, MAX_KNOWN);
    } else {
        index = knownCount;
        (void)strlcpy(knownIeee[index], ieee, IEEE_STR_LEN);
        knownManufacturer[index][0] = '\0';
        knownModel[index][0] = '\0';
        knownSensor[index] = false;
        knownAction[index] = false;
        knownCount++;
    }
    return index;
}

// Index des Geräts, neu angelegt wenn nötig. MAX_KNOWN wenn die Liste voll ist.
static size_t sensorSlot(const char *ieee)
{
    size_t index = findSensor(ieee);
    if (index == MAX_KNOWN) {
        index = addSensor(ieee);
    }
    return index;
}

// Sensor beim ersten Temperatur- oder Feuchtewert merken und für HA ankündigen.
static void announceOnce(const char *ieee)
{
    size_t index = sensorSlot(ieee);
    if ((index != MAX_KNOWN) && !knownSensor[index]) {
        knownSensor[index] = true;
        publishDiscovery(ieee);
    }
}

// Tasten eines Geräts als Ereignis-Entität. Nicht const: snprintf-Ziel.
static bool formatActionDiscovery(size_t index, char *topic, size_t topicSize, char *payload, size_t payloadSize)
{
    const char *ieee = knownIeee[index];
    char manufacturer[48];
    manufacturer[0] = '\0';
    if (knownManufacturer[index][0] != '\0') {
        (void)snprintf(manufacturer, sizeof(manufacturer), ",\"mf\":\"%s\"", knownManufacturer[index]);
    }
    const char *model = (knownModel[index][0] != '\0') ? knownModel[index] : "Zigbee-Gerät";
    int len = snprintf(payload, payloadSize,
                       "{\"name\":\"Aktion\",\"uniq_id\":\"zb_%s_action\",\"stat_t\":\"zbgw/%s/action\",\"avty_t\":\"" STATUS_TOPIC "\",\"dev_cla\":\"button\","
                       "\"evt_typ\":[\"on\",\"off\",\"toggle\",\"brightness_move_up\",\"brightness_move_down\",\"brightness_step_up\",\"brightness_step_down\",\"brightness_stop\"],"
                       "\"dev\":{\"ids\":[\"zb_%s\"],\"name\":\"Zigbee-Gerät %.4s\"%s,\"mdl\":\"%s\",\"sn\":\"%s\",\"via_device\":\"zbgw\"}}",
                       ieee, ieee, ieee, &ieee[8], manufacturer, model, ieee);
    int topicLen = snprintf(topic, topicSize, "homeassistant/event/zb_%s_action/config", ieee);
    return fits(len, payloadSize) && fits(topicLen, topicSize);
}

static void publishActionDiscovery(size_t index)
{
    char topic[96];
    char payload[768];
    if (formatActionDiscovery(index, topic, sizeof(topic), payload, sizeof(payload))) {
        publish(topic, payload, true);
    } else {
        ESP_LOGE(TAG, "action discovery %s too long", knownIeee[index]);
    }
}

void mqttBridgeDeviceInfo(const char *ieee, const char *manufacturer, const char *model)
{
    size_t index = sensorSlot(ieee);
    if (index != MAX_KNOWN) {
        (void)strlcpy(knownManufacturer[index], manufacturer, INFO_LEN);
        (void)strlcpy(knownModel[index], model, INFO_LEN);
        if ((client != NULL) && knownSensor[index]) {
            publishDiscovery(ieee);   // retained, HA übernimmt Hersteller und Modell
        }
        if ((client != NULL) && knownAction[index]) {
            publishActionDiscovery(index);
        }
    }
}

void mqttBridgeAction(const char *ieee, const char *action)
{
    if ((client != NULL) && (ieee[0] != '\0')) {
        size_t index = sensorSlot(ieee);
        if ((index != MAX_KNOWN) && !knownAction[index]) {
            knownAction[index] = true;
            publishActionDiscovery(index);
        }
        char topic[48];
        char payload[64];
        (void)snprintf(topic, sizeof(topic), "zbgw/%s/action", ieee);
        (void)snprintf(payload, sizeof(payload), "{\"event_type\":\"%s\"}", action);
        publish(topic, payload, false);
    }
}

void mqttBridgeRaw(const char *ieee, const char *json)
{
    if ((client != NULL) && (ieee[0] != '\0')) {
        char topic[48];
        (void)snprintf(topic, sizeof(topic), "zbgw/%s/raw", ieee);
        publish(topic, json, false);
    }
}

static void publishValue(const char *ieee, const char *key, long value)
{
    char topic[64];
    char payload[16];
    (void)snprintf(topic, sizeof(topic), "zbgw/%s/%s", ieee, key);   // ieee 16 + key <= 12 Zeichen, passt immer
    (void)snprintf(payload, sizeof(payload), "%ld", value);
    publish(topic, payload, false);   // nicht retained: kein Broker-Echo nach Neustart
}

bool mqttBridgeAttribute(const char *ieee, uint16_t cluster, uint16_t attr, long value)
{
    bool handled = false;
    if ((client != NULL) && (ieee[0] != '\0')) {
        for (size_t i = 0U; (i < MEASUREMENT_COUNT) && !handled; i++) {
            const Measurement *m = &measurements[i];
            if ((m->cluster != 0U) && (m->cluster == cluster) && (m->attr == attr)) {
                if ((cluster == 0x0402U) || (cluster == 0x0405U)) {   // Temperatur/Feuchte machen ein Gerät zum Sensor
                    announceOnce(ieee);
                }
                handled = isKnown(ieee);   // Batterie anderer Geräte geht roh raus
                if (handled && (value != m->invalid)) {
                    publishValue(ieee, m->key, value);
                }
            }
        }
    }
    return handled;
}

// Nur bekannte Sensoren: sonst bekäme jeder Nachbar (Router, Lampe) Temperatur-Entitäten in HA.
void mqttBridgeLink(const char *ieee, uint8_t lqi, int8_t rssi)
{
    if ((client != NULL) && isKnown(ieee)) {
        publishValue(ieee, "lqi", (long)lqi);
        publishValue(ieee, "rssi", rssi);
    }
}

void mqttBridgePermitJoin(bool open)
{
    if (client != NULL) {
        publish(PERMIT_JOIN_TOPIC, open ? "ON" : "OFF", true);
    }
}

// ============================================================
//  Gateway als eigenes Gerät in Home Assistant
// ============================================================

static void publishGatewayEntity(const char *component, const char *key, const char *fields)
{
    char topic[80];
    char payload[640];
    int topicLen = snprintf(topic, sizeof(topic), "homeassistant/%s/zbgw_%s/config", component, key);
    int len = snprintf(payload, sizeof(payload), "{\"uniq_id\":\"zbgw_%s\",\"avty_t\":\"" STATUS_TOPIC "\",%s,\"dev\":{\"ids\":[\"zbgw\"],\"name\":\"Zigbee-Gateway\",\"mf\":\"blubfix\",\"mdl\":\"ESP32-C6\",\"sw\":\"%s\"}}",
                       key, fields, esp_app_get_description()->version);
    if (fits(len, sizeof(payload)) && fits(topicLen, sizeof(topic))) {
        publish(topic, payload, true);
    } else {
        ESP_LOGE(TAG, "gateway discovery %s too long", key);
    }
}

static void publishGatewayDiscovery(void)
{
    publishGatewayEntity("sensor", "uptime", "\"name\":\"Laufzeit\",\"stat_t\":\"" GATEWAY_TOPIC "\",\"val_tpl\":\"{{ value_json.uptime }}\",\"unit_of_meas\":\"s\",\"dev_cla\":\"duration\",\"ent_cat\":\"diagnostic\"");
    publishGatewayEntity("sensor", "heap", "\"name\":\"Freier Speicher\",\"stat_t\":\"" GATEWAY_TOPIC "\",\"val_tpl\":\"{{ value_json.heap }}\",\"unit_of_meas\":\"B\",\"dev_cla\":\"data_size\",\"stat_cla\":\"measurement\",\"ent_cat\":\"diagnostic\"");
    publishGatewayEntity("sensor", "rssi", "\"name\":\"WLAN-RSSI\",\"stat_t\":\"" GATEWAY_TOPIC "\",\"val_tpl\":\"{{ value_json.rssi }}\",\"unit_of_meas\":\"dBm\",\"dev_cla\":\"signal_strength\",\"stat_cla\":\"measurement\",\"ent_cat\":\"diagnostic\"");
    publishGatewayEntity("sensor", "reset", "\"name\":\"Letzter Neustart\",\"stat_t\":\"" GATEWAY_TOPIC "\",\"val_tpl\":\"{{ value_json.reset }}\",\"ent_cat\":\"diagnostic\"");
    publishGatewayEntity("sensor", "firmware", "\"name\":\"Firmware\",\"stat_t\":\"" FIRMWARE_TOPIC "\",\"ent_cat\":\"diagnostic\"");
    publishGatewayEntity("switch", "permit_join", "\"name\":\"Anlernen\",\"cmd_t\":\"" CMD_PREFIX "permit_join\",\"stat_t\":\"" PERMIT_JOIN_TOPIC "\",\"ret\":true,\"ic\":\"mdi:zigbee\"");
    publishGatewayEntity("button", "restart", "\"name\":\"Neustart\",\"cmd_t\":\"" CMD_PREFIX "restart\",\"dev_cla\":\"restart\",\"ent_cat\":\"config\"");
    publishGatewayEntity("update", "update", "\"name\":\"Firmware-Update\",\"stat_t\":\"" UPDATE_TOPIC "\",\"cmd_t\":\"" CMD_PREFIX "install\",\"pl_inst\":\"install\",\"dev_cla\":\"firmware\"");
    publishGatewayEntity("text", "ota", "\"name\":\"Firmware-URL\",\"cmd_t\":\"" CMD_PREFIX "ota\",\"max\":255,\"ent_cat\":\"config\"");
}

static const char *resetReason(void)
{
    const char *reason;
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:
        reason = "Einschalten";
        break;
    case ESP_RST_SW:
        reason = "Software";
        break;
    case ESP_RST_PANIC:
        reason = "Absturz";
        break;
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
        reason = "Watchdog";
        break;
    case ESP_RST_BROWNOUT:
        reason = "Unterspannung";
        break;
    case ESP_RST_USB:
        reason = "USB";
        break;
    default:
        reason = "Sonstiges";
        break;
    }
    return reason;
}

// esp_timer-Callback, alle STATUS_INTERVAL_US.
static void publishGatewayStatus(void *arg)
{
    (void)arg;
    if (connected) {   // Diagnose nicht in der Outbox aufstauen
        wifi_ap_record_t ap = {0};
        if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
            ap.rssi = 0;
        }
        char payload[128];
        (void)snprintf(payload, sizeof(payload), "{\"uptime\":%" PRId64 ",\"heap\":%" PRIu32 ",\"rssi\":%d,\"reset\":\"%s\"}",
                       esp_timer_get_time() / 1000000, esp_get_free_heap_size(), ap.rssi, resetReason());
        publish(GATEWAY_TOPIC, payload, false);
    }
}

// ============================================================
//  OTA
// ============================================================

static char otaUrl[CMD_MAX_LEN];
static TaskHandle_t otaTask;
static TaskHandle_t checkTask;
static char latestVersion[VERSION_LEN];   // nur der Prüf-Task schreibt, leer = noch kein Release gefunden

// Zustand für die Update-Entität in HA. Ohne bekanntes Release gilt die laufende Version als neueste.
static void publishUpdateState(bool inProgress)
{
    const char *installed = esp_app_get_description()->version;
    const char *latest = (latestVersion[0] != '\0') ? latestVersion : installed;
    char payload[256];
    int len = snprintf(payload, sizeof(payload),
                       "{\"installed_version\":\"%s\",\"latest_version\":\"%s\",\"title\":\"Zigbee-Gateway\",\"release_url\":\"" RELEASES_URL "/tag/%s\",\"in_progress\":%s}",
                       installed, latest, latest, inProgress ? "true" : "false");
    if (fits(len, sizeof(payload))) {
        publish(UPDATE_TOPIC, payload, true);
    }
}

static void otaRun(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "OTA from %s", otaUrl);
    publish(FIRMWARE_TOPIC, "Update läuft", true);
    publishUpdateState(true);
    esp_http_client_config_t http = {
        .url               = otaUrl,
        .crt_bundle_attach = &esp_crt_bundle_attach,  // https mit öffentlichen Zertifikaten (z. B. GitHub-Releases)
        .timeout_ms        = 15000,
        .buffer_size       = 4096,                    // GitHub schickt lange Header
        .buffer_size_tx    = 2048,                    // GitHub leitet auf eine signierte URL mit ~800 Zeichen weiter
        .keep_alive_enable = true,
    };
    esp_https_ota_config_t ota = {.http_config = &http};
    esp_err_t err = esp_https_ota(&ota);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "OTA done, restarting");
        publish(FIRMWARE_TOPIC, "Neustart", true);
        vTaskDelay(pdMS_TO_TICKS(1000U));   // Outbox noch senden lassen
        esp_restart();
    }
    ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(err));
    char status[64];
    (void)snprintf(status, sizeof(status), "Fehler: %s", esp_err_to_name(err));
    publish(FIRMWARE_TOPIC, status, true);
    publishUpdateState(false);
    otaTask = NULL;
    vTaskDelete(NULL);
}

// Grenze: otaTask ohne Lock, MQTT- und Prüf-Task könnten gleichzeitig starten; bei Bedarf Mutex um den Start
static void startOta(const char *url)
{
    if (otaTask != NULL) {
        ESP_LOGW(TAG, "OTA already running");
    } else if ((strncmp(url, "http://", 7U) != 0) && (strncmp(url, "https://", 8U) != 0)) {
        publish(FIRMWARE_TOPIC, "Fehler: URL muss mit http:// oder https:// beginnen", true);
    } else {
        (void)strlcpy(otaUrl, url, sizeof(otaUrl));
        if (xTaskCreate(&otaRun, "ota", 8192U, NULL, 4U, &otaTask) != pdPASS) {
            otaTask = NULL;
            publish(FIRMWARE_TOPIC, "Fehler: kein Speicher", true);
        }
    }
}

// GitHub leitet .../releases/latest auf .../releases/tag/<Version> weiter, die Weiterleitung reicht als Abfrage.
static esp_err_t onReleaseHeader(esp_http_client_event_t *evt)
{
    if ((evt->event_id == HTTP_EVENT_ON_HEADER) && (strcasecmp(evt->header_key, "location") == 0)) {
        const char *tag = strstr(evt->header_value, "/releases/tag/");
        if (tag != NULL) {
            (void)strlcpy(latestVersion, &tag[14], sizeof(latestVersion));
        }
    }
    return ESP_OK;
}

static void checkRelease(void)
{
    esp_http_client_config_t http = {
        .url                   = RELEASES_URL "/latest",
        .crt_bundle_attach     = &esp_crt_bundle_attach,
        .timeout_ms            = 15000,
        .buffer_size           = 4096,
        .disable_auto_redirect = true,
        .event_handler         = &onReleaseHeader,
    };
    esp_http_client_handle_t req = esp_http_client_init(&http);
    if (req != NULL) {
        esp_err_t err = esp_http_client_perform(req);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "latest release: %s", (latestVersion[0] != '\0') ? latestVersion : "-");
        } else {
            ESP_LOGW(TAG, "release check: %s", esp_err_to_name(err));
        }
        (void)esp_http_client_cleanup(req);
    }
}

// Sucht nach dem Verbinden und alle 6 h ein neues Release, installiert es auf Befehl aus HA.
static void checkRun(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t bits = 0U;
        (void)xTaskNotifyWait(0U, UINT32_MAX, &bits, pdMS_TO_TICKS(CHECK_INTERVAL_MS));
        if (connected && (otaTask == NULL)) {
            checkRelease();
            publishUpdateState(false);
            if (((bits & NOTIFY_INSTALL) != 0U) && (latestVersion[0] != '\0')) {
                char url[CMD_MAX_LEN];
                if (fits(snprintf(url, sizeof(url), RELEASES_URL "/download/%s/" FIRMWARE_ASSET, latestVersion), sizeof(url))) {
                    startOta(url);
                }
            }
        }
    }
}

static bool pendingVerify(void)
{
    esp_ota_img_states_t state;
    return (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK) && (state == ESP_OTA_IMG_PENDING_VERIFY);
}

// Erster Start nach einem Update: gültig, sobald MQTT steht.
static void confirmFirmware(void)
{
    if (pendingVerify()) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "new firmware confirmed");
        } else {
            ESP_LOGE(TAG, "confirming firmware: %s", esp_err_to_name(err));
        }
    }
}

// esp_timer-Callback: kommt die neue Firmware nicht bis zum Broker, zurück zur alten.
// Grenze: ist der Broker beim Update 5 min lang aus, fällt sie auch zurück.
static void verifyTimeout(void *arg)
{
    (void)arg;
    if (pendingVerify()) {
        ESP_LOGE(TAG, "no MQTT with new firmware, rolling back");
        (void)esp_ota_mark_app_invalid_rollback_and_reboot();
    }
}

// Zugangsdaten aus dem Build in NVS übernehmen. Leer (Release aus der CI): die gespeicherten nehmen.
static esp_err_t syncSetting(nvs_handle_t nvs, const char *key, const char *built, char *out, size_t size)
{
    esp_err_t err = ESP_OK;
    if (built[0] != '\0') {
        err = nvs_set_str(nvs, key, built);   // NVS schreibt nur, wenn sich der Wert ändert
    }
    if (err == ESP_OK) {
        size_t len = size;
        err = nvs_get_str(nvs, key, out, &len);
    }
    return err;
}

static char mqttUri[128];
static char mqttUser[64];
static char mqttPassword[64];

static void loadMqttSettings(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("zbgw", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = syncSetting(nvs, "mqtt_uri", MQTT_URI, mqttUri, sizeof(mqttUri));
        if (err == ESP_OK) {
            err = syncSetting(nvs, "mqtt_user", MQTT_USER, mqttUser, sizeof(mqttUser));
        }
        if (err == ESP_OK) {
            err = syncSetting(nvs, "mqtt_pass", MQTT_PASSWORD, mqttPassword, sizeof(mqttPassword));
        }
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MQTT settings: %s (einmal mit ausgefüllter credentials.h flashen)", esp_err_to_name(err));
    }
}

// ============================================================
//  Befehle aus Home Assistant
// ============================================================

static bool topicIs(const esp_mqtt_event_t *event, const char *topic)
{
    size_t len = strlen(topic);
    bool match = false;
    if ((event->topic_len >= 0) && ((size_t)event->topic_len == len)) {
        match = (strncmp(event->topic, topic, len) == 0);   // event->topic ist nicht nullterminiert
    }
    return match;
}

static void handleCommand(const esp_mqtt_event_t *event, const char *payload)
{
    if (topicIs(event, CMD_PREFIX "permit_join")) {   // retained: Zustand übersteht Neustarts
        if (permitJoinHandler != NULL) {
            permitJoinHandler(strcmp(payload, "ON") == 0);
        }
    } else if (event->retain) {
        ESP_LOGW(TAG, "ignoring retained command %.*s", event->topic_len, event->topic);   // sonst Neustart-/Update-Schleife
    } else if (topicIs(event, CMD_PREFIX "restart")) {
        if (otaTask != NULL) {
            ESP_LOGW(TAG, "restart ignored, OTA running");   // Neustart würde das Update abbrechen
        } else {
            ESP_LOGW(TAG, "restart requested");
            esp_restart();
        }
    } else if (topicIs(event, CMD_PREFIX "ota")) {
        startOta(payload);
    } else if (topicIs(event, CMD_PREFIX "install")) {
        (void)xTaskNotify(checkTask, NOTIFY_INSTALL, eSetBits);   // vorher neu prüfen, dann laden
    } else {
        ESP_LOGW(TAG, "unknown command %.*s", event->topic_len, event->topic);
    }
}

static void onCommand(const esp_mqtt_event_t *event)
{
    char payload[CMD_MAX_LEN];
    if ((event->current_data_offset != 0) || (event->data_len != event->total_data_len)) {
        ESP_LOGW(TAG, "ignoring fragmented message");   // Befehle sind kurz
    } else if ((event->data_len < 0) || ((size_t)event->data_len >= sizeof(payload))) {
        ESP_LOGW(TAG, "command too long (%d bytes)", event->data_len);
    } else {
        (void)memcpy(payload, event->data, (size_t)event->data_len);
        payload[event->data_len] = '\0';
        handleCommand(event, payload);
    }
}

// ============================================================
//  WLAN und MQTT
// ============================================================

// Verbinden nach STA_START und nach jedem Verbindungsverlust.
static void onWifiEvent(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id == (int32_t)WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *info = data;
        ESP_LOGW(TAG, "Wi-Fi disconnected, reason %u", info->reason);
    }
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_connect: %s", esp_err_to_name(err));
    }
}

static void onMqttConnected(void)
{
    ESP_LOGI(TAG, "MQTT connected");
    connected = true;
    confirmFirmware();
    publish(STATUS_TOPIC, "online", true);
    publish(FIRMWARE_TOPIC, esp_app_get_description()->version, true);
    publishGatewayDiscovery();
    for (size_t i = 0U; i < knownCount; i++) {
        if (knownSensor[i]) {
            publishDiscovery(knownIeee[i]);
        }
        if (knownAction[i]) {
            publishActionDiscovery(i);
        }
    }
    if (esp_mqtt_client_subscribe_single(client, CMD_PREFIX "#", MQTT_QOS) < 0) {
        ESP_LOGE(TAG, "subscribe failed");
    }
    publishGatewayStatus(NULL);
    (void)xTaskNotify(checkTask, NOTIFY_CHECK, eSetBits);
}

static void onMqttEvent(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    const esp_mqtt_event_t *event = data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        onMqttConnected();
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTT disconnected");
        connected = false;
        break;
    case MQTT_EVENT_ERROR:
        if (event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
            ESP_LOGE(TAG, "MQTT refused, code %d (4/5 = Benutzer oder Passwort falsch)", (int)event->error_handle->connect_return_code);
        } else {
            ESP_LOGW(TAG, "MQTT error, type %d, errno %d", (int)event->error_handle->error_type, event->error_handle->esp_transport_sock_errno);
        }
        break;
    case MQTT_EVENT_DATA:
        onCommand(event);
        break;
    default:
        // übrige Ereignisse (Subscribe, Publish-Bestätigungen) brauchen keine Reaktion
        break;
    }
}

void mqttBridgeStart(void (*onPermitJoin)(bool open))
{
    permitJoinHandler = onPermitJoin;

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    if (esp_netif_create_default_wifi_sta() == NULL) {
        ESP_ERROR_CHECK(ESP_FAIL);
    }
    // cppcheck-suppress misra-c2012-10.1 ; Abweichung D2 (misra/DEVIATIONS.md): Makro aus ESP-IDF
    wifi_init_config_t initConfig = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&initConfig));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_START, &onWifiEvent, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &onWifiEvent, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    if (WIFI_SSID[0] != '\0') {   // leer: der WLAN-Treiber nimmt die in NVS gespeicherten Daten
        wifi_config_t wifiConfig = {0};
        (void)strlcpy((char *)wifiConfig.sta.ssid, WIFI_SSID, sizeof(wifiConfig.sta.ssid));
        (void)strlcpy((char *)wifiConfig.sta.password, WIFI_PASSWORD, sizeof(wifiConfig.sta.password));
        wifiConfig.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        wifiConfig.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifiConfig));
    }
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_coex_wifi_i154_enable());    // ohne: mit Zigbee im Image findet connect() keinen AP (reason 201)

    if (pendingVerify()) {
        const esp_timer_create_args_t verifyArgs = {.callback = &verifyTimeout, .name = "ota_verify"};
        esp_timer_handle_t verifyTimer;
        ESP_ERROR_CHECK(esp_timer_create(&verifyArgs, &verifyTimer));
        ESP_ERROR_CHECK(esp_timer_start_once(verifyTimer, VERIFY_TIMEOUT_US));
    }
    if (xTaskCreate(&checkRun, "fw_check", 8192U, NULL, 3U, &checkTask) != pdPASS) {
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    }

    // Verbindet sich selbst, sobald eine IP da ist, und danach bei jedem Abbruch neu.
    loadMqttSettings();
    esp_mqtt_client_config_t mqttConfig = {
        .broker.address.uri                  = mqttUri,
        .credentials.username                = mqttUser,
        .credentials.authentication.password = mqttPassword,
        .session.last_will.topic             = STATUS_TOPIC,
        .session.last_will.msg               = "offline",
        .session.last_will.qos               = MQTT_QOS,
        .session.last_will.retain            = 1,
        .outbox.limit                        = OUTBOX_LIMIT,
    };
    client = esp_mqtt_client_init(&mqttConfig);
    if (client == NULL) {
        ESP_LOGE(TAG, "MQTT client init failed, check MQTT_URI");   // Zigbee und Konsole laufen trotzdem
    } else {
        ESP_ERROR_CHECK(esp_mqtt_client_register_event(client, MQTT_EVENT_ANY, &onMqttEvent, NULL));
        ESP_ERROR_CHECK(esp_mqtt_client_start(client));

        const esp_timer_create_args_t timerArgs = {.callback = &publishGatewayStatus, .name = "gw_status"};
        esp_timer_handle_t timer;
        ESP_ERROR_CHECK(esp_timer_create(&timerArgs, &timer));
        ESP_ERROR_CHECK(esp_timer_start_periodic(timer, STATUS_INTERVAL_US));
    }
}
