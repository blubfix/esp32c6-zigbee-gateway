// ============================================================
//  main.c — Zigbee-Gateway
//
//  Board: ESP32-C6-WROOM-1 DevKit, Konsole über UART
//         oder XIAO ESP32-C6 (env xiao_esp32c6): externe Antenne, Status-LED, Konsole über USB-C
//
//  Einstiegspunkt:
//    1. NVS     — PHY-Kalibrierdaten
//    2. MQTT    — WLAN + Broker, Home-Assistant-Discovery
//    3. Zigbee  — Koordinator-Task, gibt alle Messwerte als JSON-Zeilen und per MQTT aus
//
//  Protokoll: README.md
// ============================================================

#include "nvs_flash.h"
#include "esp_err.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "mqtt_bridge.h"
#include "zigbee_gateway.h"

// Einstiegspunkt von ESP-IDF, dort ohne Header deklariert (MISRA 8.4)
void app_main(void);

#ifdef XIAO_EXTERNAL_ANTENNA
// XIAO ESP32-C6: RF-Schalter FM8625H. GPIO3 LOW = Schalter an, GPIO14 HIGH = externe Antenne (U.FL).
// Quelle: forum.seeedstudio.com/t/276374. Ohne diesen Aufruf (oder nach Reset) ist die Chip-Antenne aktiv.
static void selectExternalAntenna(void)
{
    ESP_ERROR_CHECK(gpio_reset_pin(GPIO_NUM_3));
    ESP_ERROR_CHECK(gpio_reset_pin(GPIO_NUM_14));
    ESP_ERROR_CHECK(gpio_set_direction(GPIO_NUM_3, GPIO_MODE_OUTPUT));
    ESP_ERROR_CHECK(gpio_set_direction(GPIO_NUM_14, GPIO_MODE_OUTPUT));
    ESP_ERROR_CHECK(gpio_set_level(GPIO_NUM_3, 0U));
    ESP_ERROR_CHECK(gpio_set_level(GPIO_NUM_14, 1U));
}

// Gelbe User-LED an GPIO15, aktiv LOW.
//   kurzer Blitz alle 10 s = lebt
//   1 Blink  = Messwert empfangen
//   3 Blinks = bekanntes Gerät wieder da
//   5 s schnelles Blinken = neuer Sensor angelernt
#define LED_GPIO        GPIO_NUM_15
#define LED_ON          0U
#define LED_OFF         1U
#define ALIVE_PERIOD_MS 10000U
#define NEW_DEVICE_MS   5000U
#define FAST_BLINK_MS   80U

static volatile bool newDevicePending;

static TaskHandle_t ledTask;

// LED-Fehler sind nicht kritisch, deshalb ohne Prüfung
static void ledSet(uint32_t level)
{
    (void)gpio_set_level(LED_GPIO, level);
}

static void ledFlash(uint32_t onMs)
{
    ledSet(LED_ON);
    vTaskDelay(pdMS_TO_TICKS(onMs));
    ledSet(LED_OFF);
    vTaskDelay(pdMS_TO_TICKS(200U));
}

static void ledLoop(void *arg)
{
    (void)arg;
    for (;;) {
        // Blink-Aufträge zählen auf; Zeitüberlauf ohne Auftrag = Alive-Blitz
        uint32_t count = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ALIVE_PERIOD_MS));
        if (newDevicePending) {
            newDevicePending = false;
            for (uint32_t t = 0U; t < NEW_DEVICE_MS; t += 2U * FAST_BLINK_MS) {
                ledSet(LED_ON);
                vTaskDelay(pdMS_TO_TICKS(FAST_BLINK_MS));
                ledSet(LED_OFF);
                vTaskDelay(pdMS_TO_TICKS(FAST_BLINK_MS));
            }
            (void)ulTaskNotifyTake(pdTRUE, 0U);    // Messwert-Blinks aus dieser Zeit verwerfen
        } else if (count == 0U) {
            ledFlash(30U);
        } else {
            for (uint32_t i = 0U; i < count; i++) {
                ledFlash(150U);
            }
        }
    }
}

void zigbeeGatewayBlink(int count)
{
    if (ledTask != NULL) {
        for (int i = 0; i < count; i++) {
            (void)xTaskNotifyGive(ledTask);
        }
    }
}

void zigbeeGatewayNewDevice(void)
{
    if (ledTask != NULL) {
        newDevicePending = true;
        (void)xTaskNotifyGive(ledTask);
    }
}

static void startStatusLed(void)
{
    ESP_ERROR_CHECK(gpio_reset_pin(LED_GPIO));
    ESP_ERROR_CHECK(gpio_set_direction(LED_GPIO, GPIO_MODE_OUTPUT));
    ledSet(LED_OFF);
    if (xTaskCreate(ledLoop, "led", 2048U, NULL, 2U, &ledTask) != pdPASS) {
        ledTask = NULL;   // ohne LED weiter, Gateway läuft trotzdem
    }
}
#endif

void app_main(void)
{
#ifdef XIAO_EXTERNAL_ANTENNA
    selectExternalAntenna();    // vor WLAN und Zigbee, beide nutzen dieselbe Antenne
    startStatusLed();
#endif
    esp_err_t err = nvs_flash_init();
    if ((err == ESP_ERR_NVS_NO_FREE_PAGES) || (err == ESP_ERR_NVS_NEW_VERSION_FOUND)) {
        // NVS voll oder aus anderer IDF-Version: neu anlegen. Verliert nur die Liste bekannter Sensoren, nicht das Zigbee-Netz (zb_storage).
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    mqttBridgeStart(&zigbeeGatewayPermitJoin);   // vor Zigbee: legt den Default-Event-Loop an
    zigbeeGatewayStart();
}
