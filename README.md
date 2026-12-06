# peek-mqtt — Plan B Xteink firmware

Replaces CrossPoint on the Xteink X3 with a single-purpose firmware:

1. Join Wi-Fi.
2. Connect to an MQTT broker.
3. Subscribe to a topic. On every message, partial-refresh the e-ink with the
   text, centered.

Server-side (`peek-assist/xteink/watch_ai.py --mqtt`) publishes the AI's answer
to the broker. Device picks it up and renders. User never touches the Xteink.

Pros vs. the CrossPoint LiveText fork (Plan A):

- No HTTP server lifecycle issues — the device is an MQTT client, not server.
- Works from anywhere: broker is the rendezvous, so AI watcher and Xteink don't
  need to share a LAN.
- ~400 lines total, trivial to build and flash.

Cons:

- Overwrites the Xteink reader entirely. Flash the stock firmware back from
  `peek-assist/xteink/flash_backup_20261205_220829.bin` to restore.

## Build

CI auto-builds on push (see `.github/workflows/build.yml`). To build locally:

```powershell
$env:PEEK_WIFI_SSID  = "GreenNet"
$env:PEEK_WIFI_PASS  = ""
$env:PEEK_MQTT_HOST  = "broker.hivemq.com"
$env:PEEK_MQTT_PORT  = "1883"
$env:PEEK_MQTT_TOPIC = "peek/text/thetank41"
$env:PEEK_MQTT_CLIENT_ID = "xteink-peek-01"
pio run -e peek_mqtt
```

## Flash

```powershell
python -m esptool --chip esp32c3 --port COM7 --baud 460800 write_flash 0x10000 .pio\build\peek_mqtt\firmware.bin
```

## Test

Publish from your PC:

```powershell
pip install paho-mqtt
python -c "import paho.mqtt.publish as p; p.single('peek/text/thetank41', 'Card: 7 of hearts', hostname='broker.hivemq.com')"
```

Xteink should refresh in ~1 s and show the text centered.

## Run the full mentalism pipeline

```powershell
$env:USE_MQTT    = "1"
$env:MQTT_HOST   = "broker.hivemq.com"
$env:MQTT_TOPIC  = "peek/text/thetank41"
python watch_ai.py
```

## Topic hygiene

`broker.hivemq.com` is a public broker — anyone who guesses the topic can read
or publish. The default topic has a unique-ish suffix for low collision risk;
for an actual performance use a random GUID or stand up a private broker
(mosquitto on your laptop, local IP in `PEEK_MQTT_HOST`).
