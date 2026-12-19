// Tests auf dem Board: pio test -e xiao_esp32c6
// Ohne WLAN und Zigbee-Netz. Die Geräteliste in NVS wird vorher gesichert und danach zurückgeschrieben.

#include <string.h>
#include <unity.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_partition.h"
#include "esp_ota_ops.h"

#include "mqtt_bridge.h"
#include "zigbee_gateway.h"

// ZCL-Datentypen (Zigbee Cluster Library, Tabelle der Attribut-Typen)
#define ZCL_U8          0x20U
#define ZCL_U16         0x21U
#define ZCL_U32         0x23U
#define ZCL_S8          0x28U
#define ZCL_S16         0x29U
#define ZCL_S32         0x2bU
#define ZCL_ENUM8       0x30U
#define ZCL_CHAR_STRING 0x42U

#define DEVICE_LIST_MAX 32U
#define TEST_IEEE       "00124b0012345678"

static uint8_t savedList[DEVICE_LIST_MAX * 8U];
static size_t savedSize;

void setUp(void)
{
}

void tearDown(void)
{
}

static void deviceList(bool restore)
{
    nvs_handle_t nvs;
    TEST_ASSERT_EQUAL(ESP_OK, nvs_open("zbgw", NVS_READWRITE, &nvs));
    if (!restore) {
        savedSize = sizeof(savedList);
        if (nvs_get_blob(nvs, "known", savedList, &savedSize) != ESP_OK) {
            savedSize = 0U;
        }
    } else if (savedSize > 0U) {
        TEST_ASSERT_EQUAL(ESP_OK, nvs_set_blob(nvs, "known", savedList, savedSize));
    } else {
        (void)nvs_erase_key(nvs, "known");
    }
    TEST_ASSERT_EQUAL(ESP_OK, nvs_commit(nvs));
    nvs_close(nvs);
}

static void assertPartition(esp_partition_type_t type, esp_partition_subtype_t subtype, const char *label, uint32_t address, uint32_t size)
{
    const esp_partition_t *p = esp_partition_find_first(type, subtype, label);
    TEST_ASSERT_NOT_NULL_MESSAGE(p, label);
    TEST_ASSERT_EQUAL_HEX32_MESSAGE(address, p->address, label);
    TEST_ASSERT_EQUAL_HEX32_MESSAGE(size, p->size, label);
}

// zb_storage muss an der Adresse des alten factory-Layouts bleiben, sonst verliert ein Update das Zigbee-Netz.
static void test_partition_layout(void)
{
    assertPartition(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, "ota_0", 0x10000U, 0x180000U);
    assertPartition(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, "ota_1", 0x190000U, 0x180000U);
    assertPartition(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, "otadata", 0x315000U, 0x2000U);
    assertPartition(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "zb_storage", 0x310000U, 0x4000U);
    assertPartition(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, "nvs", 0x9000U, 0x6000U);
    const esp_partition_t *running = esp_ota_get_running_partition();
    TEST_ASSERT_TRUE((running->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0) || (running->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1));
}

static void test_decode_value(void)
{
    long v = 0;
    uint8_t u8 = 200U;
    int8_t s8 = -5;
    uint16_t u16 = 0xFFFFU;
    int16_t s16 = -32768;
    uint32_t u32 = 0x7FFFFFFFU;
    uint32_t u32Big = 0x80000000U;
    int32_t s32 = -100000;
    TEST_ASSERT_TRUE(zigbeeGatewayDecodeValue(ZCL_U8, &u8, &v));
    TEST_ASSERT_EQUAL(200, v);
    TEST_ASSERT_TRUE(zigbeeGatewayDecodeValue(ZCL_ENUM8, &u8, &v));
    TEST_ASSERT_EQUAL(200, v);
    TEST_ASSERT_TRUE(zigbeeGatewayDecodeValue(ZCL_S8, &s8, &v));
    TEST_ASSERT_EQUAL(-5, v);
    TEST_ASSERT_TRUE(zigbeeGatewayDecodeValue(ZCL_U16, &u16, &v));
    TEST_ASSERT_EQUAL(65535, v);
    TEST_ASSERT_TRUE(zigbeeGatewayDecodeValue(ZCL_S16, &s16, &v));    // ZCL "ungültig" der Temperatur
    TEST_ASSERT_EQUAL(-32768, v);
    TEST_ASSERT_TRUE(zigbeeGatewayDecodeValue(ZCL_U32, &u32, &v));
    TEST_ASSERT_EQUAL(0x7FFFFFFF, v);
    TEST_ASSERT_FALSE(zigbeeGatewayDecodeValue(ZCL_U32, &u32Big, &v));   // passt nicht in long
    TEST_ASSERT_TRUE(zigbeeGatewayDecodeValue(ZCL_S32, &s32, &v));
    TEST_ASSERT_EQUAL(-100000, v);
    TEST_ASSERT_FALSE(zigbeeGatewayDecodeValue(ZCL_CHAR_STRING, "x", &v));
    TEST_ASSERT_FALSE(zigbeeGatewayDecodeValue(ZCL_U8, NULL, &v));
}

static bool remember(uint8_t id)
{
    uint8_t ieee[8] = {0};
    ieee[0] = id;
    return zigbeeGatewayRememberDevice(ieee);
}

static void test_device_list(void)
{
    nvs_handle_t nvs;
    TEST_ASSERT_EQUAL(ESP_OK, nvs_open("zbgw", NVS_READWRITE, &nvs));
    (void)nvs_erase_key(nvs, "known");
    TEST_ASSERT_EQUAL(ESP_OK, nvs_commit(nvs));
    nvs_close(nvs);

    for (uint8_t i = 0U; i < DEVICE_LIST_MAX; i++) {
        TEST_ASSERT_TRUE_MESSAGE(remember(i), "neues Gerät");
    }
    TEST_ASSERT_FALSE(remember(0U));     // bekannt
    TEST_ASSERT_FALSE(remember(31U));
    TEST_ASSERT_TRUE(remember(32U));     // Liste voll: 0 fällt raus
    TEST_ASSERT_TRUE(remember(0U));      // wieder neu, 1 fällt raus
    TEST_ASSERT_TRUE(remember(1U));
    TEST_ASSERT_FALSE(remember(32U));
}

static int braceDepth(const char *s)
{
    int depth = 0;
    for (; *s != '\0'; s++) {
        if (*s == '{') {
            depth++;
        } else if (*s == '}') {
            depth--;
        } else {
        }
    }
    return depth;
}

static void test_discovery_payloads(void)
{
    char topic[96];
    char payload[768];
    size_t count = mqttBridgeMeasurementCount();
    TEST_ASSERT_GREATER_THAN(0U, count);
    for (size_t i = 0U; i < count; i++) {
        TEST_ASSERT_TRUE(mqttBridgeFormatDiscovery(i, TEST_IEEE, topic, sizeof(topic), payload, sizeof(payload)));
        TEST_ASSERT_EQUAL_STRING_LEN("homeassistant/sensor/zb_" TEST_IEEE "_", topic, strlen("homeassistant/sensor/zb_" TEST_IEEE "_"));
        TEST_ASSERT_EQUAL_CHAR('{', payload[0]);
        TEST_ASSERT_EQUAL_CHAR('}', payload[strlen(payload) - 1U]);
        TEST_ASSERT_EQUAL_MESSAGE(0, braceDepth(payload), payload);
        TEST_ASSERT_NOT_NULL(strstr(payload, "\"uniq_id\":\"zb_" TEST_IEEE "_"));
        TEST_ASSERT_NOT_NULL(strstr(payload, "\"name\":\"Zigbee-Sensor 1234\""));
        TEST_ASSERT_NOT_NULL(strstr(payload, "\"avty_t\":\"zbgw/status\""));
    }
    TEST_ASSERT_FALSE(mqttBridgeFormatDiscovery(count, TEST_IEEE, topic, sizeof(topic), payload, sizeof(payload)));
    TEST_ASSERT_FALSE(mqttBridgeFormatDiscovery(0U, TEST_IEEE, topic, sizeof(topic), payload, 100U));   // abgeschnitten
}

// Hersteller und Modell aus dem Sensor landen in der Discovery, vorher gilt der Platzhalter.
static void test_discovery_manufacturer(void)
{
    char topic[96];
    char payload[768];
    TEST_ASSERT_TRUE(mqttBridgeFormatDiscovery(0U, "00124b00aabbccdd", topic, sizeof(topic), payload, sizeof(payload)));
    TEST_ASSERT_NULL(strstr(payload, "\"mf\""));
    TEST_ASSERT_NOT_NULL(strstr(payload, "\"mdl\":\"Temperatur/Feuchte\""));
    mqttBridgeDeviceInfo("00124b00aabbccdd", "eWeLink", "TH01");
    TEST_ASSERT_TRUE(mqttBridgeFormatDiscovery(0U, "00124b00aabbccdd", topic, sizeof(topic), payload, sizeof(payload)));
    TEST_ASSERT_NOT_NULL(strstr(payload, "\"mf\":\"eWeLink\",\"mdl\":\"TH01\""));
    TEST_ASSERT_EQUAL_MESSAGE(0, braceDepth(payload), payload);
}

void app_main(void)
{
    vTaskDelay(pdMS_TO_TICKS(2000U));   // USB-Konsole nach dem Reset wieder verbinden lassen
    ESP_ERROR_CHECK(nvs_flash_init());
    deviceList(false);

    UNITY_BEGIN();
    RUN_TEST(test_partition_layout);
    RUN_TEST(test_decode_value);
    RUN_TEST(test_device_list);
    RUN_TEST(test_discovery_payloads);
    RUN_TEST(test_discovery_manufacturer);
    deviceList(true);
    UNITY_END();
}
