// ============================================================
//  zigbee_gateway.c
//
//  Sensor-Erkennung:
//    Device Announce → Match Descriptor (Cluster 0x0402)
//    → Bind Temperatur/Feuchte/Batterie auf unseren Endpoint → einmal lesen
//  Danach kommen Reports von selbst (REPORT_ATTR-Callback).
//  Hersteller und Modell: beim Anlernen und, solange unbekannt, bei jedem
//  Messwert aus dem Basic-Cluster lesen und in NVS speichern.
//  Schalter (z. B. IKEA): Ausgangs-Cluster wie On/Off und Level beim Anlernen
//  an uns binden, Tastendrücke kommen über den Roh-Handler als HA-Ereignis.
//  Alles, was das Gateway nicht kennt, geht roh als JSON an MQTT.
//
//  Jeder Wert wird unverändert als JSON-Zeile ausgegeben, die
//  Umrechnung macht Home Assistant (über mqtt_bridge). Alle printf-Aufrufe laufen im
//  Zigbee-Task (Callbacks + Scheduler), Zeilen mischen sich nicht.
// ============================================================


// ESP_LOGx vergleichen LOG_LOCAL_LEVEL mit einem esp_log_level_t, als Enum gesetzt ist das typgleich (MISRA 10.4)
#define LOG_LOCAL_LEVEL ESP_LOG_INFO

#include "zigbee_gateway.h"
#include "mqtt_bridge.h"

// cppcheck-suppress misra-c2012-21.6 ; Abweichung D1 (misra/DEVIATIONS.md): JSON-Zeilen auf der Konsole
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <limits.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_zigbee_core.h"
#include "zboss_api.h"                  // zb_zcl_parsed_hdr_t und zb_buf_* für den Roh-Handler
#include "nvs.h"

static const char *TAG = "zigbee";

#define MY_ENDPOINT         1U
#define JOIN_WINDOW_S       180U        // Beitrittsfenster, wird dauerhaft erneuert
#define LINK_INTERVAL_MS    30000U      // Abstand der "link"-Zeilen (LQI/RSSI je Kind)
#define RETRY_MS            1000U
#define ATTR_MEASURED_VALUE 0x0000U     // MeasuredValue in Temperatur und Feuchte
#define ATTR_BATTERY_VOLTS  0x0020U     // 100 mV
#define ATTR_BATTERY_PCT    0x0021U     // 0,5 %
#define ATTR_MANUFACTURER   0x0004U     // Basic: ManufacturerName
#define ATTR_MODEL          0x0005U     // Basic: ModelIdentifier
#define INFO_LEN            33U         // = INFO_LEN in mqtt_bridge.c
#define ZCL_STRING_INVALID  0xFFU
#define INFO_TRIES          20U         // Leseversuche je Sensor und Start, dann Ruhe bis zum nächsten Start
#define INFO_DONE           0xFFU
#define NO_ADDRESS          0xFFFFU     // Match Descriptor ohne Treffer meldet Erfolg mit 0xffff/255
#define NO_ENDPOINT         0xFFU
#define RAW_MAX_BYTES       48U         // so viele Nutzdaten-Bytes gehen roh an MQTT
#define LEVEL_DOWN          1U          // Level Move/Step: Richtung im ersten Byte
#define ZCL_READ_ATTR_RESP  0x01U       // allgemeine Befehle mit Daten vom Gerät
#define ZCL_REPORT_ATTR     0x0AU
#define DEVICE_LEFT         0x02U       // Device Update: Gerät hat das Netz verlassen

#define IEEE_LEN            8U
#define IEEE_STR_LEN        17U         // 16 Hex-Zeichen + Nullbyte
#define MAX_REMEMBERED      32U         // bekannte Geräte in NVS, älteste fallen bei Überlauf raus
#define MAX_CHILDREN        16U         // = MAX_KNOWN in mqtt_bridge.c

static volatile bool networkUp;         // Netz gebildet oder wiederhergestellt
static volatile bool permitJoin = true; // Schalter "Anlernen" in Home Assistant, ohne MQTT dauerhaft offen

// Cluster, die gebunden und gelesen werden. Nicht const: die Zigbee-API nimmt nicht-konstante Zeiger.
static uint16_t sensorClusters[] = {
    (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_TEMP_MEASUREMENT,
    (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_REL_HUMIDITY_MEASUREMENT,
    (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_POWER_CONFIG,
};
#define SENSOR_CLUSTER_COUNT (sizeof(sensorClusters) / sizeof(sensorClusters[0]))
static uint16_t measuredAttrs[] = {ATTR_MEASURED_VALUE};
static uint16_t batteryAttrs[] = {ATTR_BATTERY_VOLTS, ATTR_BATTERY_PCT};
static uint16_t basicAttrs[] = {ATTR_MANUFACTURER, ATTR_MODEL};
static uint16_t basicCluster[] = {(uint16_t)ESP_ZB_ZCL_CLUSTER_ID_BASIC};

// Ausgangs-Cluster von Schaltern und Fernbedienungen, an uns gebunden kommen ihre Befehle beim Gateway an.
static uint16_t controlClusters[] = {
    (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_ON_OFF,
    (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_LEVEL_CONTROL,
    (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_SCENES,
    (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_WINDOW_COVERING,
    (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_COLOR_CONTROL,
};
#define CONTROL_CLUSTER_COUNT (sizeof(controlClusters) / sizeof(controlClusters[0]))

typedef struct {
    char manufacturer[INFO_LEN];
    char model[INFO_LEN];
} DeviceInfo;

// Sensoren seit dem Start: Leseversuche, INFO_DONE = Hersteller bekannt. Nur der Zigbee-Task greift zu.
static char infoIeee[MAX_CHILDREN][IEEE_STR_LEN];
static uint8_t infoTries[MAX_CHILDREN];
static size_t infoCount;

// Index in infoIeee, neu angelegt wenn nötig. MAX_CHILDREN wenn die Liste voll ist.
static size_t infoSlot(const char *ieee)
{
    size_t slot = MAX_CHILDREN;
    for (size_t i = 0U; (i < infoCount) && (slot == MAX_CHILDREN); i++) {
        if (strcmp(infoIeee[i], ieee) == 0) {
            slot = i;
        }
    }
    if ((slot == MAX_CHILDREN) && (infoCount < MAX_CHILDREN)) {
        slot = infoCount;
        (void)strlcpy(infoIeee[slot], ieee, IEEE_STR_LEN);
        infoTries[slot] = 0U;
        infoCount++;
    }
    return slot;
}

// Board-Hooks, ein Board mit LED überschreibt sie (src/main.c)
__attribute__((weak)) void zigbeeGatewayBlink(int count)
{
    (void)count;
}

__attribute__((weak)) void zigbeeGatewayNewDevice(void)
{
}

// Geräteliste in NVS ("zbgw"/"known"): true, wenn die IEEE-Adresse zum ersten Mal auftaucht.
// Nötig, weil ein Device Announce auch kommt, wenn ein bekannter Sensor nach einem Neustart zurückkehrt.
bool zigbeeGatewayRememberDevice(const uint8_t ieee[IEEE_LEN])
{
    uint8_t known[MAX_REMEMBERED][IEEE_LEN];
    size_t size = sizeof(known);
    nvs_handle_t nvs;
    bool isNew = true;
    esp_err_t err = nvs_open("zbgw", NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open: %s", esp_err_to_name(err));
        isNew = false;   // ohne NVS jedes Gerät als bekannt behandeln
    } else {
        if (nvs_get_blob(nvs, "known", known, &size) != ESP_OK) {
            size = 0U;
        }
        size_t count = size / IEEE_LEN;
        for (size_t i = 0U; (i < count) && isNew; i++) {
            if (memcmp(known[i], ieee, IEEE_LEN) == 0) {
                isNew = false;
            }
        }
        if (isNew) {
            if (count == MAX_REMEMBERED) {
                count--;
                (void)memmove(known[0], known[1], count * IEEE_LEN);
            }
            (void)memcpy(known[count], ieee, IEEE_LEN);
            count++;
            err = nvs_set_blob(nvs, "known", known, count * IEEE_LEN);
            if (err == ESP_OK) {
                err = nvs_commit(nvs);
            }
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "saving device list: %s", esp_err_to_name(err));
            }
        }
        nvs_close(nvs);
    }
    return isNew;
}

// ============================================================
//  JSON-Ausgabe
// ============================================================

// IEEE-Adresse MSB zuerst als 16 Hex-Zeichen.
static void formatIeee(char buf[IEEE_STR_LEN], const uint8_t ieee[IEEE_LEN])
{
    (void)snprintf(buf, IEEE_STR_LEN, "%02x%02x%02x%02x%02x%02x%02x%02x", ieee[7], ieee[6], ieee[5], ieee[4], ieee[3], ieee[2], ieee[1], ieee[0]);
}

// Wie formatIeee, leer wenn die Kurzadresse unbekannt ist.
static void formatIeeeByShort(char buf[IEEE_STR_LEN], uint16_t addr)
{
    uint8_t ieee[IEEE_LEN];
    if (esp_zb_ieee_address_by_short(addr, ieee) == ESP_OK) {
        formatIeee(buf, ieee);
    } else {
        buf[0] = '\0';
    }
}

bool zigbeeGatewayDecodeValue(uint8_t type, const void *data, long *value)
{
    bool isInteger = (data != NULL);
    if (isInteger) {
        switch ((esp_zb_zcl_attr_type_t)type) {
        case ESP_ZB_ZCL_ATTR_TYPE_U8:
        case ESP_ZB_ZCL_ATTR_TYPE_8BIT_ENUM:
            *value = (long)*(const uint8_t *)data;
            break;
        case ESP_ZB_ZCL_ATTR_TYPE_S8:
            *value = *(const int8_t *)data;
            break;
        case ESP_ZB_ZCL_ATTR_TYPE_U16:
            *value = (long)*(const uint16_t *)data;
            break;
        case ESP_ZB_ZCL_ATTR_TYPE_S16:
            *value = *(const int16_t *)data;
            break;
        case ESP_ZB_ZCL_ATTR_TYPE_U32:
        {
            uint32_t raw = *(const uint32_t *)data;
            if (raw > (uint32_t)LONG_MAX) {   // long hat auf dem C6 32 bit
                isInteger = false;
            } else {
                *value = (long)raw;
            }
        }
            break;
        case ESP_ZB_ZCL_ATTR_TYPE_S32:
            *value = *(const int32_t *)data;
            break;
        default:
            isInteger = false;
            break;
        }
    }
    return isInteger;
}

static void readAttributes(uint16_t addr, uint8_t endpoint, uint16_t cluster, uint16_t *attrIds, uint8_t attrCount);

// ============================================================
//  Hersteller und Modell
// ============================================================

// NVS-Schlüssel je Sensor: "i" + die unteren 14 Hex-Stellen der IEEE-Adresse (Schlüssel max. 15 Zeichen).
static void infoKey(char key[16], const char *ieee)
{
    (void)snprintf(key, 16U, "i%s", &ieee[2]);
}

static bool loadInfo(const char *ieee, DeviceInfo *info)
{
    bool found = false;
    nvs_handle_t nvs;
    if (nvs_open("zbgw", NVS_READONLY, &nvs) == ESP_OK) {
        char key[16];
        size_t size = sizeof(*info);
        infoKey(key, ieee);
        found = (nvs_get_blob(nvs, key, info, &size) == ESP_OK) && (size == sizeof(*info));
        nvs_close(nvs);
    }
    return found;
}

static void saveInfo(const char *ieee, const DeviceInfo *info)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("zbgw", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        char key[16];
        infoKey(key, ieee);
        err = nvs_set_blob(nvs, key, info, sizeof(*info));
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "saving device info: %s", esp_err_to_name(err));
    }
}

// ZCL-String (Länge im ersten Byte) als JSON-tauglichen Text übernehmen: nur druckbares ASCII, ohne " und \.
static void copyZclString(char out[INFO_LEN], const esp_zb_zcl_attribute_t *attr)
{
    size_t n = 0U;
    if ((attr->data.type == ESP_ZB_ZCL_ATTR_TYPE_CHAR_STRING) && (attr->data.value != NULL) && (attr->data.size > 0U)) {
        const uint8_t *raw = attr->data.value;
        size_t len = (raw[0] == ZCL_STRING_INVALID) ? 0U : (size_t)raw[0];
        if (len > ((size_t)attr->data.size - 1U)) {
            len = (size_t)attr->data.size - 1U;
        }
        for (size_t i = 1U; (i <= len) && (n < (INFO_LEN - 1U)); i++) {
            uint8_t c = raw[i];
            if ((c >= 0x20U) && (c < 0x7FU) && (c != (uint8_t)'"') && (c != (uint8_t)'\\')) {
                out[n] = (char)c;
                n++;
            }
        }
        while ((n > 0U) && (out[n - 1U] == ' ')) {   // manche Geräte füllen mit Leerzeichen auf
            n--;
        }
    }
    out[n] = '\0';
}

static void onBasicResponse(const esp_zb_zcl_cmd_read_attr_resp_message_t *response)
{
    DeviceInfo info = {0};
    for (const esp_zb_zcl_read_attr_resp_variable_t *var = response->variables; var != NULL; var = var->next) {
        if (var->status != ESP_ZB_ZCL_STATUS_SUCCESS) {
            // Attribut fehlt beim Sensor
        } else if (var->attribute.id == ATTR_MANUFACTURER) {
            copyZclString(info.manufacturer, &var->attribute);
        } else if (var->attribute.id == ATTR_MODEL) {
            copyZclString(info.model, &var->attribute);
        } else {
            // nicht angefragt
        }
    }
    char ieee[IEEE_STR_LEN];
    formatIeeeByShort(ieee, response->info.src_address.u.short_addr);
    if ((ieee[0] != '\0') && ((info.manufacturer[0] != '\0') || (info.model[0] != '\0'))) {
        ESP_LOGI(TAG, "%s: %s %s", ieee, info.manufacturer, info.model);
        saveInfo(ieee, &info);
        mqttBridgeDeviceInfo(ieee, info.manufacturer, info.model);
        size_t slot = infoSlot(ieee);
        if (slot != MAX_CHILDREN) {
            infoTries[slot] = INFO_DONE;
        }
    }
}

// Gespeicherte Angaben melden oder beim Sensor anfragen, bis er antwortet.
// Schlafende Sensoren holen Nachrichten nur kurz nach dem Senden ab, deshalb nach jedem Messwert ein neuer Versuch.
static void checkDeviceInfo(uint16_t addr, uint8_t endpoint, const char *ieee)
{
    size_t slot = infoSlot(ieee);
    if (slot == MAX_CHILDREN) {
        // Liste voll
    } else if (infoTries[slot] == 0U) {
        DeviceInfo info;
        infoTries[slot] = 1U;
        if (loadInfo(ieee, &info)) {
            infoTries[slot] = INFO_DONE;
            mqttBridgeDeviceInfo(ieee, info.manufacturer, info.model);
        } else {
            readAttributes(addr, endpoint, (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_BASIC, basicAttrs, 2U);
        }
    } else if (infoTries[slot] < INFO_TRIES) {
        infoTries[slot]++;
        readAttributes(addr, endpoint, (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_BASIC, basicAttrs, 2U);
    } else {
        // bekannt oder aufgegeben
    }
}

// Ganzzahlige Attribute ausgeben; andere Typen (Strings, Arrays) interessieren hier nicht.
static void printAttribute(uint16_t srcAddr, uint8_t srcEndpoint, uint16_t cluster, const esp_zb_zcl_attribute_t *attr)
{
    long value = 0;
    if (zigbeeGatewayDecodeValue((uint8_t)attr->data.type, attr->data.value, &value)) {
        char ieee[IEEE_STR_LEN];
        formatIeeeByShort(ieee, srcAddr);
        bool isSensor = (cluster == (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_TEMP_MEASUREMENT) || (cluster == (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_REL_HUMIDITY_MEASUREMENT);
        if (isSensor && (ieee[0] != '\0')) {
            checkDeviceInfo(srcAddr, srcEndpoint, ieee);   // vor dem Messwert: die erste Discovery hat dann schon den Hersteller
        }
        (void)printf("{\"ev\":\"attr\",\"ieee\":\"%s\",\"addr\":\"%04x\",\"cluster\":%u,\"attr\":%u,\"value\":%ld}\n", ieee, srcAddr, cluster, attr->id, value);
        if (!mqttBridgeAttribute(ieee, cluster, attr->id, value)) {
            char json[96];
            (void)snprintf(json, sizeof(json), "{\"ep\":%u,\"cluster\":%u,\"attr\":%u,\"value\":%ld}", srcEndpoint, cluster, attr->id, value);
            mqttBridgeRaw(ieee, json);
        }
        zigbeeGatewayBlink(1);
    }
}

static void printNetwork(void)
{
    (void)printf("{\"ev\":\"net\",\"ch\":%u,\"pan\":\"%04x\"}\n", esp_zb_get_current_channel(), esp_zb_get_pan_id());
}

// Netz und Funkqualität aller Kinder ausgeben und sich selbst neu einplanen.
// "net" wiederholt sich, damit man es auch beim späteren Öffnen der Konsole sieht.
static void printLinks(uint8_t unused)
{
    (void)unused;
    printNetwork();
    esp_zb_nwk_info_iterator_t iterator = ESP_ZB_NWK_INFO_ITERATOR_INIT;
    esp_zb_nwk_neighbor_info_t neighbor;
    while (esp_zb_nwk_get_next_neighbor(&iterator, &neighbor) == ESP_OK) {
        if (neighbor.lqi != 0U) {   // 0 = seit Neustart nichts empfangen, RSSI steht dann auf 127
            char ieee[IEEE_STR_LEN];
            formatIeee(ieee, neighbor.ieee_addr);
            (void)printf("{\"ev\":\"link\",\"ieee\":\"%s\",\"addr\":\"%04x\",\"lqi\":%u,\"rssi\":%d,\"age\":%u}\n", ieee, neighbor.short_addr, neighbor.lqi, neighbor.rssi, neighbor.age);
            mqttBridgeLink(ieee, neighbor.lqi, neighbor.rssi);
        }
    }
    esp_zb_scheduler_alarm(&printLinks, 0U, LINK_INTERVAL_MS);
}

// ============================================================
//  Roh-Handler: Befehle von Schaltern und alles Unbekannte
// ============================================================

// Cluster, die der Stack für uns auswertet (Reports, Leseantworten, Anfragen an unseren Endpoint).
static bool ownedCluster(uint16_t cluster)
{
    return (cluster == (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_BASIC) || (cluster == (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_IDENTIFY) ||
           (cluster == (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_POWER_CONFIG) || (cluster == (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_TEMP_MEASUREMENT) ||
           (cluster == (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_REL_HUMIDITY_MEASUREMENT);
}

// Name des Tastendrucks für HA, NULL wenn der Befehl keiner ist.
static const char *actionName(uint16_t cluster, uint8_t cmd, const uint8_t *data, size_t len)
{
    const char *name = NULL;
    bool down = (len > 0U) && (data[0] == LEVEL_DOWN);
    if (cluster == (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_ON_OFF) {
        switch (cmd) {
        case 0x00U:   // Off
        case 0x40U:   // Off with effect
            name = "off";
            break;
        case 0x01U:   // On
        case 0x41U:   // On with recall global scene
        case 0x42U:   // On with timed off (z. B. IKEA-Bewegungsmelder)
            name = "on";
            break;
        case 0x02U:
            name = "toggle";
            break;
        default:
            // anderer Befehl
            break;
        }
    } else if (cluster == (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_LEVEL_CONTROL) {
        switch (cmd) {
        case 0x01U:   // Move
        case 0x05U:   // Move with on/off
            name = down ? "brightness_move_down" : "brightness_move_up";
            break;
        case 0x02U:   // Step
        case 0x06U:   // Step with on/off
            name = down ? "brightness_step_down" : "brightness_step_up";
            break;
        case 0x03U:   // Stop
        case 0x07U:   // Stop with on/off
            name = "brightness_stop";
            break;
        default:
            // anderer Befehl
            break;
        }
    } else {
        // nur roh
    }
    return name;
}

// Wird vom Stack für jeden eingehenden ZCL-Befehl aufgerufen. true: erledigt, der Stack macht nichts mehr damit.
static bool onRawCommand(uint8_t bufid)
{
    const zb_zcl_parsed_hdr_t *header = ZB_BUF_GET_PARAM(bufid, zb_zcl_parsed_hdr_t);
    bool handled = false;
    uint16_t cluster = header->cluster_id;
    bool common = (header->is_common_command != ZB_FALSE);
    // Allgemeine Befehle nur, wenn sie Werte bringen; Anfragen an uns (z. B. Uhrzeit lesen) beantwortet der Stack.
    bool fromDevice = !common || (header->cmd_id == ZCL_READ_ATTR_RESP) || (header->cmd_id == ZCL_REPORT_ATTR);
    if (fromDevice && !ownedCluster(cluster)) {
        const uint8_t *data = zb_buf_begin(bufid);
        size_t len = (size_t)zb_buf_len(bufid);
        uint16_t addr = header->addr_data.common_data.source.u.short_addr;
        char ieee[IEEE_STR_LEN];
        char hex[(2U * RAW_MAX_BYTES) + 1U];
        size_t shown = (len < RAW_MAX_BYTES) ? len : RAW_MAX_BYTES;
        formatIeeeByShort(ieee, addr);
        for (size_t i = 0U; i < shown; i++) {
            (void)snprintf(&hex[2U * i], 3U, "%02x", data[i]);
        }
        hex[2U * shown] = '\0';
        char json[192];
        (void)snprintf(json, sizeof(json), "{\"ep\":%u,\"cluster\":%u,\"cmd\":%u,\"common\":%s,\"data\":\"%s\"}",
                       header->addr_data.common_data.src_endpoint, cluster, header->cmd_id, common ? "true" : "false", hex);
        (void)printf("{\"ev\":\"raw\",\"ieee\":\"%s\",\"addr\":\"%04x\",\"frame\":%s}\n", ieee, addr, json);
        mqttBridgeRaw(ieee, json);
        if (!common) {
            const char *action = actionName(cluster, header->cmd_id, data, len);
            if (action != NULL) {
                mqttBridgeAction(ieee, action);
                zigbeeGatewayBlink(1);
            }
        }
        handled = true;   // kein "Cluster nicht unterstützt" zurück
    }
    return handled;
}

static esp_err_t onZigbeeAction(esp_zb_core_action_callback_id_t id, const void *message)
{
    if (id == ESP_ZB_CORE_REPORT_ATTR_CB_ID) {
        const esp_zb_zcl_report_attr_message_t *report = message;
        printAttribute(report->src_address.u.short_addr, report->src_endpoint, report->cluster, &report->attribute);
    } else if (id == ESP_ZB_CORE_CMD_READ_ATTR_RESP_CB_ID) {
        const esp_zb_zcl_cmd_read_attr_resp_message_t *response = message;
        if (response->info.cluster == (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_BASIC) {
            onBasicResponse(response);
        } else {
            for (const esp_zb_zcl_read_attr_resp_variable_t *var = response->variables; var != NULL; var = var->next) {
                if (var->status == ESP_ZB_ZCL_STATUS_SUCCESS) {
                    printAttribute(response->info.src_address.u.short_addr, response->info.src_endpoint, response->info.cluster, &var->attribute);
                }
            }
        }
    } else {
        // andere Aktionen interessieren hier nicht
    }
    return ESP_OK;
}

// ============================================================
//  Binden und Lesen
// ============================================================

// ctx zeigt auf den Eintrag in sensorClusters
static void onBindDone(esp_zb_zdp_status_t status, void *ctx)
{
    const uint16_t *cluster = ctx;
    if (status == ESP_ZB_ZDP_STATUS_SUCCESS) {
        ESP_LOGI(TAG, "bind cluster 0x%04x: ok", *cluster);
    } else {
        ESP_LOGW(TAG, "bind cluster 0x%04x failed (status 0x%02x), device sends nothing on this cluster until it rejoins", *cluster, (unsigned int)status);
    }
}

static void readAttributes(uint16_t addr, uint8_t endpoint, uint16_t cluster, uint16_t *attrIds, uint8_t attrCount)
{
    esp_zb_zcl_read_attr_cmd_t request = {0};
    request.zcl_basic_cmd.dst_addr_u.addr_short = addr;
    request.zcl_basic_cmd.dst_endpoint = endpoint;
    request.zcl_basic_cmd.src_endpoint = MY_ENDPOINT;
    request.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
    request.clusterID = cluster;
    request.attr_number = attrCount;
    request.attr_field = attrIds;
    (void)esp_zb_zcl_read_attr_cmd_req(&request);   // liefert nur die Sequenznummer
}

// Sensor-Cluster an unseren Endpoint binden (damit Reports zu uns kommen).
static void bindCluster(uint16_t addr, uint8_t endpoint, uint16_t *cluster)
{
    esp_zb_zdo_bind_req_param_t bind = {0};
    if (esp_zb_ieee_address_by_short(addr, bind.src_address) != ESP_OK) {
        ESP_LOGW(TAG, "0x%04x: IEEE address unknown, cannot bind", addr);
    } else {
        bind.src_endp = endpoint;
        bind.cluster_id = *cluster;
        bind.dst_addr_mode = ESP_ZB_ZDO_BIND_DST_ADDR_MODE_64_BIT_EXTENDED;
        esp_zb_get_long_address(bind.dst_address_u.addr_long);
        bind.dst_endp = MY_ENDPOINT;
        bind.req_dst_addr = addr;
        esp_zb_zdo_device_bind_req(&bind, &onBindDone, cluster);
    }
}

static void onTemperatureMatch(esp_zb_zdp_status_t status, uint16_t addr, uint8_t endpoint, void *ctx)
{
    (void)ctx;
    if ((status != ESP_ZB_ZDP_STATUS_SUCCESS) || (addr == NO_ADDRESS) || (endpoint == NO_ENDPOINT)) {
        // sonst gingen Bind und Lesen als Broadcast an alle Geräte
        ESP_LOGI(TAG, "device without temperature cluster (status 0x%02x)", (unsigned int)status);
    } else {
        ESP_LOGI(TAG, "temperature sensor 0x%04x, endpoint %u", addr, endpoint);
        // Feuchte und Batterie werden auf demselben Endpoint erwartet (so beim SNZB-02).
        for (size_t i = 0U; i < SENSOR_CLUSTER_COUNT; i++) {
            bindCluster(addr, endpoint, &sensorClusters[i]);
        }
        readAttributes(addr, endpoint, sensorClusters[0], measuredAttrs, 1U);
        readAttributes(addr, endpoint, sensorClusters[1], measuredAttrs, 1U);
        readAttributes(addr, endpoint, sensorClusters[2], batteryAttrs, 2U);
    }
}

// Jedes Gerät: Hersteller und Modell lesen, solange es nach dem Beitritt wach ist.
static void onBasicMatch(esp_zb_zdp_status_t status, uint16_t addr, uint8_t endpoint, void *ctx)
{
    (void)ctx;
    if ((status == ESP_ZB_ZDP_STATUS_SUCCESS) && (addr != NO_ADDRESS) && (endpoint != NO_ENDPOINT)) {
        readAttributes(addr, endpoint, (uint16_t)ESP_ZB_ZCL_CLUSTER_ID_BASIC, basicAttrs, 2U);
    }
}

// Schalter und Fernbedienungen: ihre Ausgangs-Cluster an uns binden.
// Grenze: Cluster, die das Gerät nicht hat, schlagen beim Binden fehl (nur Warnung im Log).
static void onControlMatch(esp_zb_zdp_status_t status, uint16_t addr, uint8_t endpoint, void *ctx)
{
    (void)ctx;
    if ((status == ESP_ZB_ZDP_STATUS_SUCCESS) && (addr != NO_ADDRESS) && (endpoint != NO_ENDPOINT)) {
        ESP_LOGI(TAG, "switch 0x%04x, endpoint %u", addr, endpoint);
        for (size_t i = 0U; i < CONTROL_CLUSTER_COUNT; i++) {
            bindCluster(addr, endpoint, &controlClusters[i]);
        }
    }
}

static void matchCluster(uint16_t addr, uint8_t inCount, uint8_t outCount, uint16_t *clusters, esp_zb_zdo_match_desc_callback_t callback)
{
    esp_zb_zdo_match_desc_req_param_t request = {
        .dst_nwk_addr     = addr,
        .addr_of_interest = addr,
        .profile_id       = (uint16_t)ESP_ZB_AF_HA_PROFILE_ID,
        .num_in_clusters  = inCount,
        .num_out_clusters = outCount,
        .cluster_list     = clusters,
    };
    esp_err_t err = esp_zb_zdo_match_cluster(&request, callback, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "match descriptor 0x%04x: %s", addr, esp_err_to_name(err));
    }
}

// ============================================================
//  Stack-Signale
// ============================================================

static void startCommissioning(uint8_t mode)
{
    esp_err_t err = esp_zb_bdb_start_top_level_commissioning(mode);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "commissioning mode %u: %s", mode, esp_err_to_name(err));
    }
}

// Netz für Beitritte öffnen oder schließen, je nach permitJoin. Nur im Zigbee-Task oder unter esp_zb_lock.
static void applyPermitJoin(void)
{
    bool open = permitJoin;
    esp_err_t err = open ? esp_zb_bdb_open_network(JOIN_WINDOW_S) : esp_zb_bdb_close_network();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "permit join %s: %s", open ? "on" : "off", esp_err_to_name(err));
    }
}

// Aus dem MQTT-Task (Schalter in Home Assistant).
void zigbeeGatewayPermitJoin(bool open)
{
    permitJoin = open;
    // Steht das Netz noch nicht, übernimmt der Signal-Handler permitJoin
    if (networkUp && esp_zb_lock_acquire(portMAX_DELAY)) {
        applyPermitJoin();
        esp_zb_lock_release();
    }
}

// Gerät einrichten: Hersteller lesen, als Sensor oder Schalter binden.
static void setupDevice(uint16_t addr)
{
    matchCluster(addr, 1U, 0U, basicCluster, &onBasicMatch);                                    // Hersteller lesen
    matchCluster(addr, 1U, 0U, &sensorClusters[0], &onTemperatureMatch);                        // Temperatursensor?
    matchCluster(addr, 0U, (uint8_t)CONTROL_CLUSTER_COUNT, controlClusters, &onControlMatch);   // Schalter?
}

static void onDeviceAnnounce(const esp_zb_zdo_signal_device_annce_params_t *announce)
{
    char ieee[IEEE_STR_LEN];
    formatIeee(ieee, announce->ieee_addr);
    bool isNew = zigbeeGatewayRememberDevice(announce->ieee_addr);
    (void)printf("{\"ev\":\"join\",\"ieee\":\"%s\",\"addr\":\"%04x\",\"new\":%d}\n", ieee, announce->device_short_addr, isNew ? 1 : 0);
    if (isNew) {
        zigbeeGatewayNewDevice();
    } else {
        zigbeeGatewayBlink(3);
    }
    setupDevice(announce->device_short_addr);
}

// Wird vom Zigbee-Stack aufgerufen (Name vorgegeben).
void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal)
{
    uint32_t *signalType = signal->p_app_signal;
    esp_err_t err = signal->esp_err_status;
    esp_zb_app_signal_type_t type = (esp_zb_app_signal_type_t)*signalType;

    switch (type) {
    case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
        startCommissioning((uint8_t)ESP_ZB_BDB_MODE_INITIALIZATION);
        break;

    case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "stack init failed (%s), retrying", esp_err_to_name(err));
            esp_zb_scheduler_alarm(&startCommissioning, (uint8_t)ESP_ZB_BDB_MODE_INITIALIZATION, RETRY_MS);
        } else if (esp_zb_bdb_is_factory_new()) {
            startCommissioning((uint8_t)ESP_ZB_BDB_MODE_NETWORK_FORMATION);
        } else {  // Netz aus zb_storage wiederhergestellt, Sensoren senden ohne Neuanmeldung weiter
            networkUp = true;
            applyPermitJoin();
            printLinks(0U);
        }
        break;

    case ESP_ZB_BDB_SIGNAL_FORMATION:
        if (err == ESP_OK) {
            printNetwork();
            startCommissioning((uint8_t)ESP_ZB_BDB_MODE_NETWORK_STEERING);  // öffnet das Netz für Beitritte
        } else {
            ESP_LOGW(TAG, "network formation failed (%s), retrying", esp_err_to_name(err));
            esp_zb_scheduler_alarm(&startCommissioning, (uint8_t)ESP_ZB_BDB_MODE_NETWORK_FORMATION, RETRY_MS);
        }
        break;

    case ESP_ZB_BDB_SIGNAL_STEERING:   // Steering öffnet das Netz selbst, bei "Anlernen aus" wieder schließen
        if (!networkUp) {
            printLinks(0U);
        }
        networkUp = true;
        if (!permitJoin) {
            applyPermitJoin();
        }
        break;

    case ESP_ZB_NWK_SIGNAL_PERMIT_JOIN_STATUS:
    {
        const uint8_t *seconds = esp_zb_app_signal_get_params(signalType);
        ESP_LOGI(TAG, "permit join: %u s", *seconds);
        if ((*seconds == 0U) && networkUp && permitJoin) {
            applyPermitJoin();   // Fenster erneuern, Netz bleibt offen
        } else {
            mqttBridgePermitJoin(*seconds > 0U);
        }
    }
        break;

    case ESP_ZB_ZDO_SIGNAL_DEVICE_ANNCE:
        onDeviceAnnounce(esp_zb_app_signal_get_params(signalType));
        break;

    case ESP_ZB_ZDO_SIGNAL_DEVICE_UPDATE:   // Beitritt ohne Device Announce (z. B. IKEA-Schalter): trotzdem einrichten
    {
        const esp_zb_zdo_signal_device_update_params_t *update = esp_zb_app_signal_get_params(signalType);
        ESP_LOGI(TAG, "device update 0x%04x, status %u", update->short_addr, update->status);
        if (update->status != DEVICE_LEFT) {
            setupDevice(update->short_addr);
        }
    }
        break;

    default:
        ESP_LOGI(TAG, "zdo signal %s (0x%" PRIx32 "), %s", esp_zb_zdo_signal_to_string(type), *signalType, esp_err_to_name(err));
        break;
    }
}

// ============================================================
//  Zigbee-Task
// ============================================================

static void zigbeeTask(void *pvParameters)
{
    (void)pvParameters;
    esp_zb_cfg_t config = {
        .esp_zb_role         = ESP_ZB_DEVICE_TYPE_COORDINATOR,
        .install_code_policy = false,
        .nwk_cfg.zczr_cfg    = {.max_children = MAX_CHILDREN},
    };
    esp_zb_init(&config);

    // Unser Endpoint: Client-Seite der Sensor-Cluster, damit eingehende Reports angenommen werden.
    const uint8_t server = (uint8_t)ESP_ZB_ZCL_CLUSTER_SERVER_ROLE;
    const uint8_t client = (uint8_t)ESP_ZB_ZCL_CLUSTER_CLIENT_ROLE;
    esp_zb_cluster_list_t *clusterList = esp_zb_zcl_cluster_list_create();
    esp_zb_basic_cluster_cfg_t basicConfig = {.zcl_version = ESP_ZB_ZCL_BASIC_ZCL_VERSION_DEFAULT_VALUE, .power_source = 0x01U};
    esp_zb_identify_cluster_cfg_t identifyConfig = {0};
    esp_zb_temperature_meas_cluster_cfg_t temperatureConfig = {0};
    esp_zb_humidity_meas_cluster_cfg_t humidityConfig = {0};
    esp_zb_power_config_cluster_cfg_t powerConfig = {0};
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_basic_cluster(clusterList, esp_zb_basic_cluster_create(&basicConfig), server));
    esp_zb_basic_cluster_cfg_t basicClientConfig = basicConfig;   // Client-Seite: Antworten auf "Hersteller lesen"
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_basic_cluster(clusterList, esp_zb_basic_cluster_create(&basicClientConfig), client));
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_identify_cluster(clusterList, esp_zb_identify_cluster_create(&identifyConfig), server));
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_temperature_meas_cluster(clusterList, esp_zb_temperature_meas_cluster_create(&temperatureConfig), client));
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_humidity_meas_cluster(clusterList, esp_zb_humidity_meas_cluster_create(&humidityConfig), client));
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_power_config_cluster(clusterList, esp_zb_power_config_cluster_create(&powerConfig), client));

    esp_zb_ep_list_t *endpointList = esp_zb_ep_list_create();
    esp_zb_endpoint_config_t endpointConfig = {
        .endpoint           = MY_ENDPOINT,
        .app_profile_id     = (uint16_t)ESP_ZB_AF_HA_PROFILE_ID,
        .app_device_id      = (uint16_t)ESP_ZB_HA_CONFIGURATION_TOOL_DEVICE_ID,
        .app_device_version = 0U,
    };
    ESP_ERROR_CHECK(esp_zb_ep_list_add_ep(endpointList, clusterList, endpointConfig));
    ESP_ERROR_CHECK(esp_zb_device_register(endpointList));
    esp_zb_core_action_handler_register(&onZigbeeAction);
    esp_zb_raw_command_handler_register(&onRawCommand);

    ESP_ERROR_CHECK(esp_zb_set_primary_network_channel_set(ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK));
    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_stack_main_loop();
}

void zigbeeGatewayStart(void)
{
    (void)printf("{\"ev\":\"boot\"}\n");
    esp_zb_platform_config_t platformConfig = {
        .radio_config = {.radio_mode = ZB_RADIO_MODE_NATIVE},
        .host_config  = {.host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE},
    };
    ESP_ERROR_CHECK(esp_zb_platform_config(&platformConfig));
    // 8 KB: MQTT-Discovery baut Payloads auf dem Stack
    if (xTaskCreate(&zigbeeTask, "zigbee", 8192U, NULL, 5U, NULL) != pdPASS) {
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);   // ohne Zigbee-Task ist das Gateway nutzlos: Neustart
    }
}
