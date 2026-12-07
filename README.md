# Enviro8

Enviro8 is a production-oriented, eight-channel temperature and humidity gateway built around the Seeed Studio XIAO ESP32-C6 and a TCA9548A I²C multiplexer. It supports Sensirion SHT4x, SHT3x, and SHT2x sensors, provides automatic family detection, per-channel calibration, persistent configuration, a browser-based dashboard, and a versioned JSON REST API.

The firmware is designed for installations where several sensors share the same I²C address. Each sensor is isolated on its own TCA9548A channel and polled by a FreeRTOS task. The latest measurements and operational counters remain available from the web interface without blocking on sensor transactions.

![Enviro8 wiring overview](docs/block-diagram.svg)

![Enviro8 reference schematic](docs/schematic.svg)

![Enviro8 prototype board](docs/pcb/pcb.jpg)

![Enviro8 board with humidity and temperature probes](docs/pcb/pcb_and_probe.jpg)

## Hardware

Prototype photos: [PCB assembly](docs/pcb/pcb.jpg) and [board with probes](docs/pcb/pcb_and_probe.jpg). Diagrams: [wiring block diagram](docs/block-diagram.svg) and [reference schematic](docs/schematic.svg).

| Signal | Default GPIO |
|---|---:|
| I²C SDA | D4 / GPIO22 |
| I²C SCL | D5 / GPIO23 |
| BOOT/USER button (active low) | GPIO9 |
| TCA9548A address | `0x70` |

The firmware enables the ESP32-C6 internal I²C pull-ups, but these are too weak to replace external bus pull-ups in a production design. Use one pair on the upstream SDA/SCL bus and one pair on every populated downstream channel. A good default is 4.7 kΩ from SDA to 3.3 V and 4.7 kΩ from SCL to 3.3 V. For long or highly capacitive wiring, 2.2 kΩ may be appropriate. Do not add another pair when a sensor breakout already includes suitable pull-ups. Connect one sensor to each mux channel. SHT4x/SHT3x use address `0x44`; SHT20 uses `0x40`. Do not expose ESP32-C6 pins to 5 V.

The TCA9548A and all sensors are powered directly from the XIAO ESP32-C6 `3V3` pin. Connect the XIAO ground, mux ground, and every sensor ground together. Never connect 5 V directly to the 3.3 V rail or any GPIO. Verify that the total load remains within the XIAO board regulator's available current budget.

> GPIO9 is the XIAO BOOT button and an ESP32-C6 strapping pin. To request a factory reset, press and hold it for ten seconds after the firmware has booted. Holding it while powering or resetting the board can enter the ROM bootloader.

## First boot and network setup

With no stored SSID, the device starts WPA2 access point **Enviro8-Setup**, password **configureme**, at `http://192.168.4.1`. Configure station Wi-Fi and either DHCP or a static IPv4 address, save, and reboot. Holding USER low continuously for 10 seconds erases the application NVS namespace and restarts in setup-AP mode.

Network changes are persisted immediately and applied after reboot. Channel changes apply to subsequent polls. Passwords are write-only in the API and are never returned. For deployment, change the factory AP password and consider adding API authentication/TLS appropriate to the threat model.

## Web interface

The dashboard at `/` shows live channel cards, per-channel sensor type and offsets, Wi-Fi / IPv4 settings, and device actions. Temperature can be displayed in °C, °F, or K. Interactive API documentation is at `/swagger` (also `/api/docs`); the OpenAPI spec is `/api/openapi.json`.

![Enviro8 dashboard and settings](docs/screenshots/home_settings.jpg)

![Enviro8 Swagger API documentation](docs/screenshots/swagger.jpg)

## Sensor behavior

- `Auto` probes SHT4x, then SHT3x, then SHT2x and reports a family because Sensirion measurement protocols generally cannot prove an exact marketing model.
- Explicit models select the corresponding family driver. SHT45/SHT41/SHT40 map to SHT4x; SHT35/SHT31/SHT30 map to SHT3x; SHT20 maps to SHT2x.
- `Other` is retained as configuration but has no generic measurement protocol, so it remains offline until a custom driver is added.
- Each channel is selected exclusively through the TCA9548A. Readings are sampled about every 1.3 seconds and cached under a mutex.
- Reported temperature and humidity are a 10-second moving average. SHT3x/SHT4x noise is about 0.013 °C (1σ), enough to flip a 0.1 °F display every few seconds; the average brings that below 0.002 °C. It restarts after a read error, a detection pass or a change of sensor family.
- SHT4x serial numbers are exposed when the serial command succeeds. Families without a consistently supported serial operation return `null`.

## REST API

Try the endpoints from the onboard Swagger page at `/swagger` or see the screenshot above. All responses are JSON. Temperature is °C, humidity is %RH, offsets use the same units, and `lastReadMs` is monotonic milliseconds since boot.

| Method | Endpoint | Purpose |
|---|---|---|
| GET | `/api/v1/sensors` | all cached readings |
| GET | `/api/v1/sensors/{channel}` | one reading, channel 1–8 |
| GET | `/api/v1/logs` | last 8 KB of the log, kept across software resets, crashes, watchdogs and brownouts (not power loss); routine Wi-Fi driver lines left out |
| GET | `/api/v1/status` | firmware, uptime, mode, Wi-Fi link and disconnects, open connections, free memory |
| GET | `/api/v1/config` | network (without password) and channel config |
| PUT | `/api/v1/config/network` | update Wi-Fi and IPv4 config |
| PUT | `/api/v1/config/channels` | update channel types and offsets |
| POST | `/api/v1/sensors/detect` | request detection on next poll |
| POST | `/api/v1/reboot` | reboot |
| POST | `/api/v1/factory-reset` | erase config and reboot |
| POST | `/api/v1/firmware` | OTA update: raw `.bin` body, `X-OTA-Token` header |
| POST | `/api/v1/wifi/join-strongest-ap` | background scan; moves to the strongest AP if 6 dB or more better (link drops a few seconds) |

Example channel update:

```json
{"channels":[{"channel":1,"type":"SHT45","temperatureOffset":-0.25,"humidityOffset":1.2}]}
```

Example network update:

```json
{"ssid":"Lab","password":"secret","dhcp":false,"ip":"192.168.1.50","gateway":"192.168.1.1","netmask":"255.255.255.0","dns":"8.8.8.8"}
```

### Connection limits

A capture on the office unit showed Node-RED's HTTP request node (default settings) leaving 12–14 connections open on the device at a time over a weak Wi-Fi link, while polls failed. The server now limits connections:

| Open connections | Behavior |
|---|---|
| More than 8 in total | the connection whose last request is oldest is closed (ESP-IDF `lru_purge_enable`), on every endpoint |
| Up to 2 from one device (IP address) | kept and reusable (keep-alive) |
| A 3rd or more from one device | a JSON reply closes that connection (`Connection: close`); HTML pages and error replies are not affected |

`/api/v1/status` reports `openSockets` (all clients), `clientSockets` (the requesting device), `closedReplies`, `freeHeap`, `minFreeHeap` with `minFreeHeapLogTime` (when it was reached, on the log's clock: the number in `W (69335887) ...`), and `previousRun` (the previous run's last `freeHeap`, its `minFreeHeap` and `minFreeHeapLogTime`, kept through every restart except a power-on; `null` otherwise).

The log (`/api/v1/logs`) also follows the free heap every 100 ms: `heap: cycle open` when it falls 32 KB below full (the highest level of the last 10 s), `heap: new low` for each bottom 8 KB below the last one logged (written when it stops falling), `heap: back to full` when it is back within 8 KB of full (a lasting drop of more than 8 KB keeps the cycle open), and `heap: alloc failed` for a failed allocation (size, task, free heap, largest block; more of the same size and task are counted, one line per 10 s).

`resetReason` gives the cause of the last start (`power-on`, `software` for reboot/OTA, `panic` or a `*-watchdog` for a crash, `brownout`, `usb`...).

For the Wi-Fi link it reports `wifiRssi`, `wifiBssid` and `wifiChannel` of the access point in use, `wifiDisconnects` (losses of an established link since boot), `wifiConnectFailures` (failed connect attempts), `wifiRoams` (times join-strongest-ap left the AP to move, even if the reconnect lands on the same one; not counted as disconnects), and `wifiLastDisconnectReason` (ESP-IDF `wifi_err_reason_t`) with `wifiLastDisconnectUptime` (`uptimeSeconds` of the last loss, -1 if none). On each connect the station scans every channel and joins the strongest access point with the SSID, except the join right after a join-strongest-ap move, which targets the chosen access point.

## Build and flash

Install ESP-IDF 5.5 (the firmware is built and tested with 5.5.5), activate its environment, then:

```sh
idf.py set-target esp32c6
idf.py build
idf.py -p COM5 flash monitor
```

The FreeRTOS tick is 1000 Hz (`sdkconfig.defaults`), so sensor waits end within 1 ms of the time asked. A build tree whose `sdkconfig` predates this keeps its old tick rate: delete `sdkconfig` so the defaults are reapplied (the build warns when the tick is not 1000 Hz).

The component manifest requires ESP-IDF 5.5 or later. ESP-IDF 6.x no longer ships the `json` component this firmware uses: building with 6.x needs `espressif/cjson` instead.

### OTA updates

The 4 MB partition table has two 1.94 MB app slots (`ota_0`, `ota_1`) that share one NVS partition, so Wi-Fi, IP and channel settings survive updates. `nvs` and `phy_init` keep the offsets of the older factory-only layout, so the one-time USB flash that switches a unit to OTA keeps its settings too.

Network updates need a token (up to 128 characters) compiled into the firmware. To create or change it, see [docs/ota-token.md](docs/ota-token.md). Put it in the git-ignored `sdkconfig.defaults.local` before the first build (delete `sdkconfig` if it already exists so the defaults are reapplied):

```
CONFIG_ENVIRO8_OTA_TOKEN="choose-a-long-secret"
```

Then upload `build/enviro8.bin` from the debug page (`/debug`) or:

```sh
curl -X POST -H "X-OTA-Token: choose-a-long-secret" --data-binary @build/enviro8.bin http://<device-ip>/api/v1/firmware
```

The device writes the inactive slot, reboots into it, and confirms the new image once Wi-Fi gets an IP. If it crashes or is power-cycled before that, the bootloader returns to the previous image. `GET /api/v1/status` reports `firmwarePartition` and `firmwarePendingVerify`. Both slots read the same `app_config_t` blob, so a layout change needs a schema version and migration, or an update or rollback will reset the settings to defaults.

### Backing up settings

`tools/enviro8_backup.py` saves and restores the settings. Over USB (`backup --port COM5`) it dumps NVS, including the Wi-Fi password, and decodes it to JSON; over HTTP (`backup --ip <ip>`) it uses `/api/v1/config`, without the password. Backups go to the git-ignored `backups/` folder.

## Project structure

- `app_config.*` — defaults, NVS serialization, channel type mapping
- `network.*` — setup AP, DHCP/static station configuration, Wi-Fi link status and disconnect counters
- `sensor_manager.*` — TCA9548A and SHT4x/SHT3x/SHT2x protocols, polling/cache
- `web_server.*` — embedded HTTP server and REST API
- `ota.*` — firmware upload endpoint and rollback confirmation
- `tools/enviro8_backup.py` — settings backup and restore over USB or HTTP
- `www/index.html` — dependency-free responsive UI embedded in firmware
- `www/swagger.html`, `www/openapi.json` — onboard API documentation
- `app_main.c` — lifecycle and 10-second hardware reset gesture
- `docs/pcb/` — prototype board and probe photos
- `docs/screenshots/` — dashboard and Swagger captures

## License

Enviro8 is open-source software released under the [MIT License](LICENSE). You may use, copy, modify, merge, publish, distribute, sublicense, and sell copies of the software subject to the terms of that license.

## Production notes

NVS blob compatibility currently follows the `app_config_t` layout. Add a schema version and migration before changing that layout in shipped products. Static IPv4 strings should be validated more strictly before accepting untrusted clients. Device-specific authentication, secure boot, flash encryption, signed OTA images, HTTPS, and per-device AP credentials are intentionally deployment decisions rather than hard-coded assumptions.
