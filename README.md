# ESP32 MQTT relay controller

Arduino firmware for an ESP32 that drives a relay board (for example irrigation valves) and is controlled over MQTT and a web page. It is built on [esp-framework](https://github.com/ulijoergens/esp-framework) (the `WebUI` library: Wi-Fi setup with a fallback access point, settings, MQTT, OTA updates, web pages).

## Features

- 1 to 16 relay channels. The channel → GPIO mapping and each channel's polarity (on at HIGH or at LOW) are set on the **Relay setup** web page and kept in the device's settings, so one firmware fits all boards. Templates for common boards: 16 channels, 8 channels, 4 channels (mixed polarity).
- Only GPIOs that can drive a relay are offered (no flash, UART or input-only pins, not GPIO 0).
- Each switch command can carry an **auto-off timer**; the remaining time is shown on the web page and published.
- **Switches page** with live states and timers (Server-Sent Events) and a toggle per channel.
- Settings, Wi-Fi, MQTT broker and firmware updates through the esp-framework web UI.

## MQTT

`<id>` is the device's MQTT id from its settings.

| Topic | Direction | Payload |
|---|---|---|
| `actors/<id>/switch` | to the device | `{"n": <channel>, "v": <0 or 1>, "t": <auto-off seconds, 0 = none>}` |
| `actors/<id>/status` | from the device | `{'c': <channels>, 'l': [{'c': <channel>, 'n': <state>, 't': <seconds left>}, ...]}` |

The device publishes its status only while publishing is enabled, which esp-framework takes from a retained message on `node/<id>-0/config`, for example `{"web":"on","sleep":0,"period":1000,"pactive":1,"setup":"off"}`.

## Building

arduino-cli needs the folder to have the same name as the sketch, so clone it as `ESP32MqttRelayController`:

```sh
git clone https://github.com/ulijoergens/ESP32-RelayController ESP32MqttRelayController
```

Then, with arduino-cli and the ESP32 Arduino core 3.x:

```sh
arduino-cli compile --fqbn esp32:esp32:esp32:PartitionScheme=min_spiffs ESP32MqttRelayController
```

Libraries: esp-framework (as `WebUI`), ArduinoMqtt, ArduinoJson, StreamUtils, ESPAsyncWebServer with AsyncTCP, NTPClient, ESP32Time.

A device without a stored mapping starts with the 8-channel template. Build with `--build-property "compiler.cpp.extra_flags=-DRELAY_BOARD_DEFAULT=\"16ch\""` to start with another one.

After the first flash, update over Wi-Fi with the web UI's firmware page.

## License

Free for **non-commercial** use; **commercial use needs the author's permission**. Code: PolyForm Noncommercial 1.0.0, this README: CC BY-NC-SA 4.0; parts of the sketch come from the ArduinoMqtt example (MIT). See [LICENSE.md](LICENSE.md).
