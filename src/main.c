// ============================================================
//  main.c — Zigbee-Seriell-Gateway
//
//  Board: ESP32-C6-WROOM-1 DevKit, Konsole über WCH-USB-Seriell (UART0)
//         oder XIAO ESP32-C6 (env xiao_esp32c6): externe Antenne, Status-LED, Konsole über USB-C
//
//  Einstiegspunkt:
//    1. NVS     — PHY-Kalibrierdaten
//    2. MQTT    — WLAN + Broker, Home-Assistant-Discovery
//    3. Zigbee  — Koordinator-Task, gibt alle Messwerte als JSON-Zeilen und per MQTT aus
//
//  Protokoll und Anzeige: README.md, dashboard/dashboard.py
// ============================================================

#include "nvs_flash.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "mqtt_bridge.h"
#include "zigbee_gateway.h"

#ifdef XIAO_EXTERNAL_ANTENNA
// XIAO ESP32-C6: RF-Schalter FM8625H. GPIO3 LOW = Schalter an, GPIO14 HIGH = externe Antenne (U.FL).
// Quelle: forum.seeedstudio.com/t/276374. Ohne diesen Aufruf (oder nach Reset) ist die Chip-Antenne aktiv.
static void selectExternalAntenna(void)
{
    gpio_reset_pin(GPIO_NUM_3);
    gpio_reset_pin(GPIO_NUM_14);
    gpio_set_direction(GPIO_NUM_3, GPIO_MODE_OUTPUT);
    gpio_set_direction(GPIO_NUM_14, GPIO_MODE_OUTPUT);
    gpio_set_level(GPIO_NUM_3, 0);
    gpio_set_level(GPIO_NUM_14, 1);
}

// Gelbe User-LED an GPIO15, aktiv LOW.
//   kurzer Blitz alle 10 s = lebt
//   1 Blink  = Messwert empfangen
//   3 Blinks = bekanntes Gerät wieder da
//   5 s schnelles Blinken = neuer Sensor angelernt
#define LED_GPIO        GPIO_NUM_15
#define ALIVE_PERIOD_MS 10000
#define NEW_DEVICE_MS   5000
#define FAST_BLINK_MS   80

static volatile bool newDevicePending;

static TaskHandle_t ledTask;

static void ledFlash(int onMs)
{
    gpio_set_level(LED_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(onMs));
    gpio_set_level(LED_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(200));
}

static void ledLoop(void *arg)
{
    for (;;) {
        // Blink-Aufträge zählen auf; Zeitüberlauf ohne Auftrag = Alive-Blitz
        uint32_t count = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ALIVE_PERIOD_MS));
        if (newDevicePending) {
            newDevicePending = false;
            for (int t = 0; t < NEW_DEVICE_MS; t += 2 * FAST_BLINK_MS) {
                gpio_set_level(LED_GPIO, 0);
                vTaskDelay(pdMS_TO_TICKS(FAST_BLINK_MS));
                gpio_set_level(LED_GPIO, 1);
                vTaskDelay(pdMS_TO_TICKS(FAST_BLINK_MS));
            }
            ulTaskNotifyTake(pdTRUE, 0);    // Messwert-Blinks aus dieser Zeit verwerfen
            continue;
        }
        if (count == 0) ledFlash(30);
        while (count--) ledFlash(150);
    }
}

void zigbeeGatewayBlink(int count)
{
    if (!ledTask) return;
    while (count-- > 0) xTaskNotifyGive(ledTask);
}

void zigbeeGatewayNewDevice(void)
{
    if (!ledTask) return;
    newDevicePending = true;
    xTaskNotifyGive(ledTask);
}

static void startStatusLed(void)
{
    gpio_reset_pin(LED_GPIO);
    gpio_set_direction(LED_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(LED_GPIO, 1);
    xTaskCreate(ledLoop, "led", 2048, NULL, 2, &ledTask);
}
#endif

void app_main(void)
{
#ifdef XIAO_EXTERNAL_ANTENNA
    selectExternalAntenna();    // vor WLAN und Zigbee, beide nutzen dieselbe Antenne
    startStatusLed();
#endif
    ESP_ERROR_CHECK(nvs_flash_init());
    mqttBridgeStart();      // vor Zigbee: legt den Default-Event-Loop an
    zigbeeGatewayStart();
}
