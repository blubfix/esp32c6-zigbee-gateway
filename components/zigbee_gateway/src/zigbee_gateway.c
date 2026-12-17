// ============================================================
//  zigbee_gateway.c
//
//  Sensor-Erkennung:
//    Device Announce → Match Descriptor (Cluster 0x0402)
//    → Bind Temperatur/Feuchte/Batterie auf unseren Endpoint → einmal lesen
//  Danach kommen Reports von selbst (REPORT_ATTR-Callback).
//
//  Jeder Wert wird unverändert als JSON-Zeile ausgegeben, die
//  Umrechnung macht der Mac bzw. Home Assistant (über mqtt_bridge). Alle printf-Aufrufe laufen im
//  Zigbee-Task (Callbacks + Scheduler), Zeilen mischen sich nicht.
// ============================================================

#include "zigbee_gateway.h"
#include "mqtt_bridge.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_zigbee_core.h"
#include "nvs.h"

static const char *TAG = "zigbee";

#define MY_ENDPOINT         1
#define JOIN_WINDOW_S       180         // Beitrittsfenster, wird dauerhaft erneuert
#define LINK_INTERVAL_MS    30000       // Abstand der "link"-Zeilen (LQI/RSSI je Kind)
#define ATTR_MEASURED_VALUE 0x0000      // MeasuredValue in Temperatur und Feuchte
#define ATTR_BATTERY_VOLTS  0x0020      // 100 mV
#define ATTR_BATTERY_PCT    0x0021      // 0,5 %

static bool networkOpen;

#define MAX_REMEMBERED      32          // bekannte Geräte in NVS, älteste fallen bei Überlauf raus

__attribute__((weak)) void zigbeeGatewayBlink(int count) {}
__attribute__((weak)) void zigbeeGatewayNewDevice(void) {}

// Geräteliste in NVS ("zbgw"/"known"): true, wenn die IEEE-Adresse zum ersten Mal auftaucht.
// Nötig, weil ein Device Announce auch kommt, wenn ein bekannter Sensor nach einem Neustart zurückkehrt.
static bool rememberDevice(const uint8_t ieee[8])
{
    uint8_t known[MAX_REMEMBERED][8];
    size_t size = sizeof(known);
    nvs_handle_t nvs;
    if (nvs_open("zbgw", NVS_READWRITE, &nvs) != ESP_OK) return false;
    if (nvs_get_blob(nvs, "known", known, &size) != ESP_OK) size = 0;
    int count = size / 8;
    for (int i = 0; i < count; i++)
        if (memcmp(known[i], ieee, 8) == 0) { nvs_close(nvs); return false; }
    if (count == MAX_REMEMBERED) memmove(known[0], known[1], --count * 8);
    memcpy(known[count++], ieee, 8);
    nvs_set_blob(nvs, "known", known, count * 8);
    nvs_commit(nvs);
    nvs_close(nvs);
    return true;
}

// ============================================================
//  JSON-Ausgabe
// ============================================================

// IEEE-Adresse MSB zuerst als 16 Hex-Zeichen, leer wenn unbekannt.
static void formatIeee(char *buf, const uint8_t ieee[8])
{
    sprintf(buf, "%02x%02x%02x%02x%02x%02x%02x%02x", ieee[7], ieee[6], ieee[5], ieee[4], ieee[3], ieee[2], ieee[1], ieee[0]);
}

static void formatIeeeByShort(char *buf, uint16_t addr)
{
    uint8_t ieee[8];
    if (esp_zb_ieee_address_by_short(addr, ieee) == ESP_OK) formatIeee(buf, ieee);
    else buf[0] = '\0';
}

// Ganzzahlige Attribute ausgeben; andere Typen (Strings, Arrays) interessieren hier nicht.
static void printAttribute(uint16_t srcAddr, uint16_t cluster, const esp_zb_zcl_attribute_t *attr)
{
    const void *v = attr->data.value;
    if (!v) return;
    long value;
    switch (attr->data.type) {
    case ESP_ZB_ZCL_ATTR_TYPE_U8:
    case ESP_ZB_ZCL_ATTR_TYPE_8BIT_ENUM:
        value = *(const uint8_t *)v;
        break;
    case ESP_ZB_ZCL_ATTR_TYPE_S8:
        value = *(const int8_t *)v;
        break;
    case ESP_ZB_ZCL_ATTR_TYPE_U16:
        value = *(const uint16_t *)v;
        break;
    case ESP_ZB_ZCL_ATTR_TYPE_S16:
        value = *(const int16_t *)v;
        break;
    case ESP_ZB_ZCL_ATTR_TYPE_U32:
        value = *(const uint32_t *)v;
        break;
    case ESP_ZB_ZCL_ATTR_TYPE_S32:
        value = *(const int32_t *)v;
        break;
    default:
        return;
    }
    char ieee[17];
    formatIeeeByShort(ieee, srcAddr);
    printf("{\"ev\":\"attr\",\"ieee\":\"%s\",\"addr\":\"%04x\",\"cluster\":%u,\"attr\":%u,\"value\":%ld}\n", ieee, srcAddr, cluster, attr->id, value);
    mqttBridgeAttribute(ieee, cluster, attr->id, value);
    zigbeeGatewayBlink(1);
}

static void printNetwork(void)
{
    printf("{\"ev\":\"net\",\"ch\":%d,\"pan\":\"%04x\"}\n", esp_zb_get_current_channel(), esp_zb_get_pan_id());
}

// Netz und Funkqualität aller Kinder ausgeben und sich selbst neu einplanen.
// "net" wiederholt sich, weil die App auch später zuschalten kann (Port öffnen setzt den ESP nicht zurück).
static void printLinks(uint8_t unused)
{
    printNetwork();
    esp_zb_nwk_info_iterator_t iterator = ESP_ZB_NWK_INFO_ITERATOR_INIT;
    esp_zb_nwk_neighbor_info_t neighbor;
    while (esp_zb_nwk_get_next_neighbor(&iterator, &neighbor) == ESP_OK) {
        if (neighbor.lqi == 0) continue;   // seit Neustart nichts empfangen, RSSI steht dann auf 127
        char ieee[17];
        formatIeee(ieee, neighbor.ieee_addr);
        printf("{\"ev\":\"link\",\"ieee\":\"%s\",\"addr\":\"%04x\",\"lqi\":%u,\"rssi\":%d,\"age\":%u}\n", ieee, neighbor.short_addr, neighbor.lqi, neighbor.rssi, neighbor.age);
        mqttBridgeLink(ieee, neighbor.lqi, neighbor.rssi);
    }
    esp_zb_scheduler_alarm(printLinks, 0, LINK_INTERVAL_MS);
}

static esp_err_t onZigbeeAction(esp_zb_core_action_callback_id_t id, const void *message)
{
    if (id == ESP_ZB_CORE_REPORT_ATTR_CB_ID) {
        const esp_zb_zcl_report_attr_message_t *report = message;
        printAttribute(report->src_address.u.short_addr, report->cluster, &report->attribute);
    } else if (id == ESP_ZB_CORE_CMD_READ_ATTR_RESP_CB_ID) {
        const esp_zb_zcl_cmd_read_attr_resp_message_t *response = message;
        for (esp_zb_zcl_read_attr_resp_variable_t *var = response->variables; var; var = var->next)
            if (var->status == ESP_ZB_ZCL_STATUS_SUCCESS)
                printAttribute(response->info.src_address.u.short_addr, response->info.cluster, &var->attribute);
    }
    return ESP_OK;
}

// ============================================================
//  Binden und Lesen
// ============================================================

static void onBindDone(esp_zb_zdp_status_t status, void *ctx)
{
    ESP_LOGI(TAG, "bind cluster 0x%04x: %s", (uint16_t)(uintptr_t)ctx, status == ESP_ZB_ZDP_STATUS_SUCCESS ? "ok" : "failed");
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
    esp_zb_zcl_read_attr_cmd_req(&request);
}

// Sensor-Cluster an unseren Endpoint binden (damit Reports zu uns kommen).
static void bindCluster(uint16_t addr, uint8_t endpoint, uint16_t cluster)
{
    esp_zb_zdo_bind_req_param_t bind = {0};
    esp_zb_ieee_address_by_short(addr, bind.src_address);
    bind.src_endp = endpoint;
    bind.cluster_id = cluster;
    bind.dst_addr_mode = ESP_ZB_ZDO_BIND_DST_ADDR_MODE_64_BIT_EXTENDED;
    esp_zb_get_long_address(bind.dst_address_u.addr_long);
    bind.dst_endp = MY_ENDPOINT;
    bind.req_dst_addr = addr;
    esp_zb_zdo_device_bind_req(&bind, onBindDone, (void *)(uintptr_t)cluster);
}

static void onTemperatureMatch(esp_zb_zdp_status_t status, uint16_t addr, uint8_t endpoint, void *ctx)
{
    if (status != ESP_ZB_ZDP_STATUS_SUCCESS) {
        ESP_LOGI(TAG, "0x%04x has no temperature cluster", (uint16_t)(uintptr_t)ctx);
        return;
    }
    ESP_LOGI(TAG, "temperature sensor 0x%04x, endpoint %d", addr, endpoint);
    // ponytail: nimmt an, dass Feuchte und Batterie auf demselben Endpoint liegen (SNZB-02); für andere Sensoren getrennt matchen
    bindCluster(addr, endpoint, ESP_ZB_ZCL_CLUSTER_ID_TEMP_MEASUREMENT);
    bindCluster(addr, endpoint, ESP_ZB_ZCL_CLUSTER_ID_REL_HUMIDITY_MEASUREMENT);
    bindCluster(addr, endpoint, ESP_ZB_ZCL_CLUSTER_ID_POWER_CONFIG);
    uint16_t measured[] = {ATTR_MEASURED_VALUE};
    uint16_t battery[] = {ATTR_BATTERY_VOLTS, ATTR_BATTERY_PCT};
    readAttributes(addr, endpoint, ESP_ZB_ZCL_CLUSTER_ID_TEMP_MEASUREMENT, measured, 1);
    readAttributes(addr, endpoint, ESP_ZB_ZCL_CLUSTER_ID_REL_HUMIDITY_MEASUREMENT, measured, 1);
    readAttributes(addr, endpoint, ESP_ZB_ZCL_CLUSTER_ID_POWER_CONFIG, battery, 2);
}

// ============================================================
//  Stack-Signale
// ============================================================

static void startCommissioning(uint8_t mode)
{
    esp_zb_bdb_start_top_level_commissioning(mode);
}

// Wird vom Zigbee-Stack aufgerufen (Name vorgegeben).
void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal)
{
    uint32_t *signalType = signal->p_app_signal;
    esp_err_t err = signal->esp_err_status;

    switch ((esp_zb_app_signal_type_t)*signalType) {
    case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
        startCommissioning(ESP_ZB_BDB_MODE_INITIALIZATION);
        break;

    case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "stack init failed (%s), retrying", esp_err_to_name(err));
            esp_zb_scheduler_alarm(startCommissioning, ESP_ZB_BDB_MODE_INITIALIZATION, 1000);
        } else if (esp_zb_bdb_is_factory_new()) {
            startCommissioning(ESP_ZB_BDB_MODE_NETWORK_FORMATION);
        } else {  // Netz aus zb_storage wiederhergestellt, Sensoren senden ohne Neuanmeldung weiter
            networkOpen = true;
            esp_zb_bdb_open_network(JOIN_WINDOW_S);
            printLinks(0);
        }
        break;

    case ESP_ZB_BDB_SIGNAL_FORMATION:
        if (err == ESP_OK) {
            printNetwork();
            startCommissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING);  // öffnet das Netz für Beitritte
        } else {
            esp_zb_scheduler_alarm(startCommissioning, ESP_ZB_BDB_MODE_NETWORK_FORMATION, 1000);
        }
        break;

    case ESP_ZB_BDB_SIGNAL_STEERING:
        if (!networkOpen) printLinks(0);
        networkOpen = true;
        break;

    case ESP_ZB_NWK_SIGNAL_PERMIT_JOIN_STATUS: {
        uint8_t seconds = *(uint8_t *)esp_zb_app_signal_get_params(signalType);
        ESP_LOGI(TAG, "permit join: %d s", seconds);
        if (seconds == 0 && networkOpen) esp_zb_bdb_open_network(JOIN_WINDOW_S);  // Netz bleibt dauerhaft offen
        break;
    }

    case ESP_ZB_ZDO_SIGNAL_DEVICE_ANNCE: {
        esp_zb_zdo_signal_device_annce_params_t *announce = esp_zb_app_signal_get_params(signalType);
        char ieee[17];
        formatIeee(ieee, announce->ieee_addr);
        bool isNew = rememberDevice(announce->ieee_addr);
        printf("{\"ev\":\"join\",\"ieee\":\"%s\",\"addr\":\"%04x\",\"new\":%d}\n", ieee, announce->device_short_addr, isNew);
        if (isNew) zigbeeGatewayNewDevice();
        else zigbeeGatewayBlink(3);
        // Hat das Gerät einen Temperatur-Cluster?
        uint16_t clusters[] = {ESP_ZB_ZCL_CLUSTER_ID_TEMP_MEASUREMENT};
        esp_zb_zdo_match_desc_req_param_t request = {
            .dst_nwk_addr     = announce->device_short_addr,
            .addr_of_interest = announce->device_short_addr,
            .profile_id       = ESP_ZB_AF_HA_PROFILE_ID,
            .num_in_clusters  = 1,
            .num_out_clusters = 0,
            .cluster_list     = clusters,
        };
        esp_zb_zdo_match_cluster(&request, onTemperatureMatch, (void *)(uintptr_t)announce->device_short_addr);
        break;
    }

    default:
        ESP_LOGI(TAG, "zdo signal %s (0x%x), %s", esp_zb_zdo_signal_to_string(*signalType), (unsigned)*signalType, esp_err_to_name(err));
        break;
    }
}

// ============================================================
//  Zigbee-Task
// ============================================================

static void zigbeeTask(void *pvParameters)
{
    esp_zb_cfg_t config = {
        .esp_zb_role         = ESP_ZB_DEVICE_TYPE_COORDINATOR,
        .install_code_policy = false,
        .nwk_cfg.zczr_cfg    = {.max_children = 10},
    };
    esp_zb_init(&config);

    // Unser Endpoint: Client-Seite der Sensor-Cluster, damit eingehende Reports angenommen werden.
    esp_zb_cluster_list_t *clusterList = esp_zb_zcl_cluster_list_create();
    esp_zb_basic_cluster_cfg_t basicConfig = {.zcl_version = ESP_ZB_ZCL_BASIC_ZCL_VERSION_DEFAULT_VALUE, .power_source = 0x01};
    esp_zb_identify_cluster_cfg_t identifyConfig = {0};
    esp_zb_temperature_meas_cluster_cfg_t temperatureConfig = {0};
    esp_zb_humidity_meas_cluster_cfg_t humidityConfig = {0};
    esp_zb_power_config_cluster_cfg_t powerConfig = {0};
    esp_zb_cluster_list_add_basic_cluster(clusterList, esp_zb_basic_cluster_create(&basicConfig), ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    esp_zb_cluster_list_add_identify_cluster(clusterList, esp_zb_identify_cluster_create(&identifyConfig), ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    esp_zb_cluster_list_add_temperature_meas_cluster(clusterList, esp_zb_temperature_meas_cluster_create(&temperatureConfig), ESP_ZB_ZCL_CLUSTER_CLIENT_ROLE);
    esp_zb_cluster_list_add_humidity_meas_cluster(clusterList, esp_zb_humidity_meas_cluster_create(&humidityConfig), ESP_ZB_ZCL_CLUSTER_CLIENT_ROLE);
    esp_zb_cluster_list_add_power_config_cluster(clusterList, esp_zb_power_config_cluster_create(&powerConfig), ESP_ZB_ZCL_CLUSTER_CLIENT_ROLE);

    esp_zb_ep_list_t *endpointList = esp_zb_ep_list_create();
    esp_zb_endpoint_config_t endpointConfig = {
        .endpoint           = MY_ENDPOINT,
        .app_profile_id     = ESP_ZB_AF_HA_PROFILE_ID,
        .app_device_id      = ESP_ZB_HA_CONFIGURATION_TOOL_DEVICE_ID,
        .app_device_version = 0,
    };
    esp_zb_ep_list_add_ep(endpointList, clusterList, endpointConfig);
    esp_zb_device_register(endpointList);
    esp_zb_core_action_handler_register(onZigbeeAction);

    esp_zb_set_primary_network_channel_set(ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK);
    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_stack_main_loop();
}

void zigbeeGatewayStart(void)
{
    printf("{\"ev\":\"boot\"}\n");
    esp_zb_platform_config_t platformConfig = {
        .radio_config = {.radio_mode = ZB_RADIO_MODE_NATIVE},
        .host_config  = {.host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE},
    };
    ESP_ERROR_CHECK(esp_zb_platform_config(&platformConfig));
    xTaskCreate(zigbeeTask, "zigbee", 8192, NULL, 5, NULL);   // 8 KB: MQTT-Discovery baut Payloads auf dem Stack
}
