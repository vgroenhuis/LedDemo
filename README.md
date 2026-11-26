# Turtle: RGB LED demo (ESP32-C5-DevKitC-1, ESP-IDF 6.1)

> This is the firmware side of the CloSer lab demos (https://closer.ram.eemcs.utwente.nl/labdemos/). The server side
> (demo list, heartbeat API, firmware releases) runs on the CloSer server and is not part of this repository: the board
> POSTs a JSON report to `<base_url>/api/heartbeat` once a minute and, when the reply offers another firmware version,
> downloads it from `<base_url>/api/firmware/<id>/<version>.bin`. The `labdemos.cli` commands below are run on that server.
> Secrets (Wi-Fi password, device key) are never in this repository: they live in `local/` (ignored) and in the board's flash.


A web page sets the colour of the on-board WS2812 LED (GPIO27, see `idf.py menuconfig` > Turtle demo).
`components/closer_demo/` is the reusable part for every demo: Wi-Fi, clock, reports to the lab demos page,
over-the-air updates with automatic rollback. A new demo is a new `main/` that calls `closer_demo_start("name")`.

## Build (on the server)
    . ~/esp/idf-env.sh            # ESP-IDF 6.1 (+ the Python 3.12 it needs) in ~/esp
    cd ~/closer-deploy/labdemos/firmware/turtle
    idf.py build

The version is in `VERSION` (reported by the device and compared with the release).

## First flash (USB, once)
    python tools/provision.py     # local/turtle-factory.bin: firmware + Wi-Fi settings + device key
Copy `local/turtle-factory.bin` to the computer the board is plugged into and flash it at 0x0:

    python -m esptool --chip esp32c5 -p <port> write_flash 0x0 turtle-factory.bin

`local/` holds the Wi-Fi password and the device key; it is not in git. Wi-Fi settings and key live in their own
flash partition (NVS, 0x9000): OTA updates never touch them. Change them with `local/turtle-settings.bin` at 0x9000.

## Update over the air
    # edit code, bump VERSION
    idf.py build
    cd ../.. && .venv/bin/python -m labdemos.cli publish turtle firmware/turtle/build/turtle.bin
The device reports every minute; when the server answers with a version other than the one it runs, it downloads
`/labdemos/api/firmware/turtle/<version>.bin` (HTTPS, authenticated with its key), checks the SHA-256 from the manifest,
writes the other app slot and restarts. The new image must then send a report successfully within 2 minutes
(`esp_ota_mark_app_valid_cancel_rollback`), otherwise the bootloader returns to the previous slot and the version
is remembered as failed (shown on the demo page: "update to X failed, rolled back") and not offered again until a
different version is published. A crash loop before confirmation also rolls back.
Roll back by publishing an older build. `unpublish turtle` stops offering updates.

## Not done yet
* Firmware signing (deliberately not done, lab demos are low risk): the integrity check is the SHA-256 from the server over HTTPS, so whoever controls the server controls the devices.
  Next step: signed app images (CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT) with the key kept off the web path.
* Remote testing of a release before it goes out (run it on a spare board, or a simulator, and publish when it passes).

## Fast start-up (since 1.16.0)
The channel of the last connection is saved (only when it changes); after a restart the first attempt joins on that
channel alone (well under a second), and only if that fails it searches all channels (~20 s with Bluetooth on).

## Roaming (components/closer_demo, settings under "CloSer demo reporting" in menuconfig)
The chip joins one access point and stays; with many access points sharing one network name (iotroam) that may
be a poor one. The firmware looks around (a scan for the same SSID) and moves only to an access point that is at
least `CLOSER_ROAM_MARGIN` (10 dB) stronger.
* Once ~10 s after connecting (`CLOSER_ROAM_INITIAL_SCAN`).
* While the signal is below `CLOSER_ROAM_RSSI` (-67 dBm): after 60 s, and if that finds nothing better, after 120, 240 ... up to
  `CLOSER_ROAM_BACKOFF_MAX_S` (600 s). Moving resets the wait.
* Every `CLOSER_ROAM_PERIODIC_S` seconds regardless (default 0 = never).
* Not while the network has a single access point (the last scan found only one; checked again after 30 min or on
  another network).
Since 1.16.0 every scan (roaming and the access point list) visits one channel at a time, 0.4 s apart (~20 s for all
2.4 and 5 GHz channels), listening `CLOSER_ROAM_SCAN_CHANNEL_MS` per channel: traffic is delayed by at most a tenth of a
second now and then, the board stays reachable. No scans during an update.
For time-critical parts call `closer_demo_roaming_hold(true)` ... `closer_demo_roaming_hold(false)` (a scan under way
stops too); or turn roaming off
(`CLOSER_ROAMING`). The page shows `roam_scans`, `roams` and `alt_rssi` (strongest other access point at the last scan).

## LED page
`/ws` (WebSocket) takes "rrggbb,brightness" text frames; the page uses it for every slider step and falls back to
`POST /api/led` if the socket is down. The colour is saved to flash 1.5 s after the last change (a flash write stalls the web server).

## Wi-Fi signal mode (since 1.5.0)
The page switches the LED between a fixed colour and a Wi-Fi signal light (`mode=wifi` / `mode=fixed` over `/ws`,
or `POST /api/led?mode=wifi`; saved in flash). Twice a second the board reads the signal strength of its access point
and pings the router (if the router never answers, the lab demos server; if that doesn't either, signal strength only).
Over the last 20 pings (10 s) it works out lost pings and the mean ping time. Each of the three gives a quality from 1 to 0
(signal -60 to -82 dBm, loss 0 to 20 %, ping 20 to 200 ms; constants at the top of the Wi-Fi section in main.c);
the worst one sets the colour, green - yellow - red.

| LED | meaning |
| --- | --- |
| steady green / yellow / red | connected; quality. A short dark blip: a lost ping |
| blue, breathing | looking for the network |
| cyan, fast blink | joined an access point, getting an address |
| white flicker on the colour | scanning for a stronger access point (roaming) |
| white, fast blink | moving to a stronger access point |
| orange blink | connection lost, reconnecting |
| red flash every 1.5 s | no connection for more than 30 s |
| purple double flash | the network refused the password |

Since 1.6-1.8: the board keeps the last 10 minutes (1 sample a second: signal, loss, ping, quality, phase, access point;
`GET /api/wifi/history`) and pushes the live state twice a second to WebSocket clients that send `stream` on `/ws` (the lab
demos server relays it to the demo page: `"live": "/ws"`, `"wifi_panel": true` in demo.json). Every 30 s, while the LED shows
the signal or someone watches, it scans all networks (`GET /api/wifi/aps`, also pushed on the stream). Pings during any
scan are ignored (the radio is away on other channels). After a lost connection it reports to the server at once.

`GET /api/wifi` gives the live numbers (the page shows them); the reports to the lab demos page include
`ping_ms`, `ping_loss_pct` and `wifi_quality_pct`. `closer_demo_get_status()` now also gives the Wi-Fi phase,
seconds without a connection, the gateway and the access point's BSSID.

## Servo tester (since 1.17.0)

A hobby servo plugs straight onto three neighbouring header pins: GND (brown or black wire), 5V (red) and GPIO 25
(the signal: orange, yellow or white). The board sends 50 pulses a second, 500 to 2500 µs, from the LEDC PWM peripheral
(`TURTLE_SERVO_GPIO` in menuconfig; -1 switches it off). The board's page and the Bluetooth page have a card for it:
off, hold a position (slider, 1000 / middle / 2000 µs) or sweep 1000 <-> 2000 µs, 1.5 s each way. The pulses are off
after every start, so a servo plugged in doesn't move by itself. Commands, on the WebSocket and over Bluetooth:
`servo=<µs>`, `servo=sweep`, `servo=off`; without the WebSocket `POST /api/servo?set=...`. The state is in
`GET /api/led` and the Bluetooth state: `"servo":1500` while holding, else `"servo":"off"|"sweep","servo_us":1500`.
The 5V pin comes from USB: a big servo that stalls can pull it down and reset the board; power such one separately
(with a shared GND).

## SpaceMouse over Bluetooth (since 1.18.0)

A 3Dconnexion SpaceMouse Wireless (Bluetooth Edition) pairs with the board, which then acts as the Bluetooth central
(the HID-over-GATT host, like a laptop) next to its own CloSer service for phones (`main/spacemouse.c`). The board's
page has a SpaceMouse card: state, name, battery, report rate, the six axes as bars (±350 full scale), the buttons, and
the raw reports plus the HID report map (`GET /api/spacemouse?map=1`) to check the decoding.

- Pairing: put the SpaceMouse in Bluetooth pairing mode, press *Pair a SpaceMouse*. The board scans for 30 s (half
  duty, active) and pairs ("Just Works", Secure Connections, bonded) with the first device whose name contains
  "SpaceMouse"; other HID devices it hears are listed to pick by hand. The bond is kept in NVS (NimBLE NVS persist) and
  the address in NVS namespace `spacemouse`.
- Reconnect: while paired but not connected the board scans passively a tenth of the time (30 ms every 320 ms) for the
  paired address (also directed advertising) and connects when it wakes up. *Forget* deletes the bond.
- Decoding (as over USB): report 1 = 12 bytes, six int16 axes x, y, z, rx, ry, rz (or 6 bytes x, y, z with report 2 =
  rx, ry, rz); report 3 = buttons, one bit each. No axis report for 0.6 s = at rest (zeros).
- Commands, on the WebSocket and over Bluetooth: `sm=pair` (again: stop looking), `sm=forget`,
  `sm=connect:aa:bb:cc:dd:ee:ff`; or `POST /api/spacemouse?action=pair|forget|connect&addr=...`. A page that sends
  `spacemouse` on the WebSocket gets the state (`{"sm":1,...}`) on every change, at most 30 times a second.
- Cost: Bluetooth security and the central role take ~16 KB of internal RAM (free heap ~54 KB at start vs ~70 KB in
  1.17.0); NimBLE max connections 4 (3 phones + the SpaceMouse).
- Updates: with Bluetooth busy there was too little RAM left for the download's TLS session (1.18.0/1.18.1 never got
  a request to the server). Since 1.18.2 closer_demo stops Bluetooth (`closer_ble_stop()`) before downloading; it
  stays off after a failed download until the next restart. A board still on 1.18.0/1.18.1 updates after switching
  Bluetooth off on the Wi-Fi settings page.
- 1.18.3: the "host ready" signal was lost in 1.18.2 (closer_ble set `running` only after starting the host task), so
  the board never scanned; the page now shows whether Bluetooth is ready.
- 1.19.1: `TCP_NODELAY` on WebSockets that get pushed updates. With Nagle, the second small write of each frame waited
  for an ACK, and ACKs come late while Bluetooth keeps Wi-Fi in modem sleep: 1-3 frames a second instead of 30.

## PSRAM (since 1.19.0)

PSRAM is used where a board has it (Turtle 1 and Turtle 3: 4 MB); the same image runs without it
(`CONFIG_SPIRAM_IGNORE_NOTFOUND`). `malloc()` of more than 2 KB goes to PSRAM first, internal RAM is the fallback;
mbedTLS, the NimBLE host and Wi-Fi/LWIP buffers allocate through it. Turtle 1 with the SpaceMouse connected: ~58 KB
internal RAM free (was ~49 KB). The stat `psram_free` shows on the lab demos page.

## License

MIT, see [LICENSE](LICENSE). The ESP-IDF framework and the `led_strip` component it downloads are Apache-2.0.
