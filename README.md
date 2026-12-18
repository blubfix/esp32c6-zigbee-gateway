# Zigbee Gateway with the ESP32-C6

![Case for the XIAO ESP32-C6](titelbild.jpg)

My firmware for getting Sonoff SNZB-02 temperature sensors into Home Assistant without Zigbee2MQTT or ZHA. The ESP32-C6 acts as Zigbee coordinator and sends the readings over Wi-Fi to the MQTT broker. Thanks to MQTT Discovery, the sensors show up on their own.

Written in C with ESP-IDF, built with PlatformIO.

Other devices such as lights or switches are not supported. Up to 16 sensors are reported.

## Hardware

The printable case is on [Printables](https://www.printables.com/model/1963539-xiao-esp32-c6-case-for-home-assistant-zigbee-gatew).

I use a Seeed XIAO ESP32-C6 with an external antenna (`xiao_esp32c6`). The firmware permanently switches to the antenna connector, so do not run it without an antenna. The ESP32-C6-DevKitC-1 (`esp32c6_devkitc`) works as well.

## Preparing Home Assistant

1. Install and start the "Mosquitto broker" add-on.
2. Set up the "MQTT" integration.
3. Under Settings › People › Users, create a user for the gateway, e.g. `zigbee`.

## Flashing

```bash
git clone https://github.com/blubfix/esp32c6-zigbee-gateway.git
cd esp32c6-zigbee-gateway
cp components/mqtt_bridge/include/credentials.h.example components/mqtt_bridge/include/credentials.h
```

Enter the broker address, user and password in `credentials.h`, and the Wi-Fi SSID and password (2.4 GHz only) in `components/mqtt_bridge/include/wifi_credentials.h`. The Wi-Fi file is in the repo with placeholders; to keep your real credentials from being committed by accident:

```bash
git update-index --skip-worktree components/mqtt_bridge/include/wifi_credentials.h
```

Then:

```bash
pio run -e xiao_esp32c6 -t upload
```

After that, a USB power supply is all it needs. Later updates also work over Wi-Fi, see [Firmware update](#firmware-update).

Upgrading from a version without OTA: the partition table has changed, so flash once over USB. The Zigbee network stays at the same flash address, so the sensors do not need to be paired again.

## Pairing sensors

Hold the button on the SNZB-02 for five seconds. A "Zigbee-Sensor" device with temperature, humidity, battery and signal values appears under MQTT in Home Assistant.

As long as the "Anlernen" (pairing) switch on the "Zigbee-Gateway" device in Home Assistant is on (the default), the network stays open and any device in range can join. Turn it off once pairing is done. The state is stored on the broker and survives restarts.

The LED on the XIAO flashes every 10 s while everything is running. One blink means a reading was received, three blinks mean a known sensor is back, five seconds of fast blinking mean a new sensor.

## Gateway in Home Assistant

The gateway appears as its own device "Zigbee-Gateway" with:

- uptime, free memory, Wi-Fi RSSI and the reason for the last restart (e.g. "Absturz" = crash, "Watchdog", "Unterspannung" = brownout)
- firmware version or update status
- the "Anlernen" (pairing) switch, the "Neustart" (restart) button and the "Firmware-URL" text field

## Firmware update

1. Build: `pio run -e xiao_esp32c6`
2. Copy `.pio/build/xiao_esp32c6/firmware.bin` into Home Assistant's `www` folder (e.g. with the File Editor or Samba add-on).
3. Enter in the "Firmware-URL" field: `http://<home-assistant>:8123/local/firmware.bin`

Entering the same URL a second time does nothing, because Home Assistant does not resend unchanged text; append something like `?v=2` in that case. The "Neustart" (restart) button is ignored while an update is running.

The "Firmware" sensor shows "Update läuft" (update running), then the gateway restarts and shows the new version. If the new firmware cannot reach the MQTT broker, the gateway falls back to the previous one on the next reset. `https://` URLs with a public certificate (e.g. GitHub releases) work too.

## Troubleshooting

- Use `pio device monitor` to check that `MQTT connected` appears.
- On `Wi-Fi disconnected`, check SSID and password.
- `MQTT refused, code 5` means the MQTT user or password is wrong.
- Reset the network: `pio run -e xiao_esp32c6 -t erase`, flash again and pair the sensors again.

## MQTT topics

- `zbgw/<ieee>/<value>`: raw values
- `zbgw/status`: `online` or `offline`
- `zbgw/gateway`: diagnostics as JSON, every 60 s
- `zbgw/firmware`, `zbgw/permit_join`: version/update status, pairing `ON`/`OFF`
- `zbgw/cmd/restart`, `zbgw/cmd/permit_join`, `zbgw/cmd/ota`: commands (restart, `ON`/`OFF`, URL)
- `homeassistant/<type>/zb_<ieee>_<value>/config`, `homeassistant/<type>/zbgw_<value>/config`: discovery

## Tests

Unity tests run on the connected board (partition table, device list in NVS, decoding of Zigbee values, discovery payloads):

```bash
pio test -e xiao_esp32c6
```

Afterwards the board runs the test firmware; flash it again with `pio run -e xiao_esp32c6 -t upload` for normal operation.

## MISRA C:2012

The project's own code is checked against MISRA C:2012 (Mandatory and Required) with cppcheck, which ships with PlatformIO:

```bash
misra/check.sh
```

Deviations and limits of the check: [misra/DEVIATIONS.md](misra/DEVIATIONS.md).

## Setup with Claude

If you would like help: [CLAUDE_PROMPT.md](CLAUDE_PROMPT.md) contains a suitable prompt.

## Libraries used

PlatformIO downloads them during the build; they are not part of this repo.

- [ESP-IDF](https://github.com/espressif/esp-idf) 5.4 with FreeRTOS, Wi-Fi and MQTT client: mostly Apache 2.0, some parts under their own licenses (FreeRTOS: MIT)
- [esp-zigbee-lib](https://github.com/espressif/esp-zigbee-sdk) 1.6: Apache 2.0
- [esp-zboss-lib](https://github.com/espressif/esp-zboss-lib) 1.6 (DSR Corporation, Espressif): BSD-like with additional terms, see their LICENSE

## License

[MIT](LICENSE), applies to the code in this repo.
