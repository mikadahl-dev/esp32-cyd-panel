# esp32-cyd-panel

Firmware for a wall-mounted smart-home panel on the ESP32-2432S028R ("Cheap Yellow Display": ILI9341 display, XPT2046 resistive touch). It shows room state, lamps, scenes and server metrics, and sends switching commands to a small HTTP server. Built with PlatformIO, LovyanGFX and ArduinoJson.

The on-screen text is German, and so are the code comments. The identifiers, this README and the protocol description are English.

## Features

Screens (320 x 240, landscape):

- **Overview.** Three columns. Left: "Alle aus" (all off). Middle: the room whose scenes the server reports, with temperature, humidity, number of lamps on and a large round button that cycles through the scenes. Right: buttons to the resource view ("Monitor") and to the climate overview ("Räume"). A status dot and the clock show connection state and server time.
- **Room view.** Opened by a long press on the middle column. Up to 6 lamps in a 2-column grid. A tap toggles a lamp. A long press on a dimmable lamp opens a brightness picker (20/40/60/80/100 %, off, done). A bottom bar switches the whole room on or off and has an "all off" button. Radio-controlled sockets, whose state is only assumed, are marked with "~".
- **Climate overview.** Up to 4 room tiles (display only) with temperature, humidity and a rating (optimal / borderline / outside). The room that owns the door contact also shows the door state.
- **Resource view.** Seven tiles: CPU (load, temperature, sparkline), RAM and swap (sparkline), WAN throughput and DSL sync (sparkline), up to two disks with bars plus NVMe temperature, guest count with the top three by CPU, a second host (CPU, RAM, GPU), and an alert tile. Colours switch to amber at 65 % and red at 85 %.

Behaviour:

- **Touch.** Resistive touch with a stored 4-point calibration. Holding the screen for 3 s during boot recalibrates. A tap is at most 800 ms; a press longer than that is a long press. The first touch on a dimmed screen only wakes it.
- **Dimming.** The backlight dims after 30 s without touch and the display returns to the overview.
- **Door contact.** If the server reports the door open (`d` = 1) and the panel is online, a 2 px red frame blinks around the screen and the backlight stays on.
- **Optimistic feedback.** A switched lamp is drawn with a blue border until the server confirms it. After 7 s without confirmation the true state is shown again with a notice. An error from the server clears all pending states.
- **OTA updates** over Wi-Fi (ArduinoOTA, hostname `smartpanel`).
- **Setup portal.** Without Wi-Fi credentials, or on request, the panel opens its own access point `SmartPanel-Setup` with a small configuration page.
- **Serial console** (115200 baud) for configuration and diagnostics.
- **Remote diagnostics** over HTTP: screenshot as BMP, RAM-resident log, runtime statistics, view switching, touch recalibration.

## Architecture and robustness

The panel is meant to run unattended on a power supply that may be unplugged at any time. The structure follows from that.

```
 Core 0                                   Core 1
 +---------------------------+            +----------------------------------+
 | pollTask (prio 2)         |            | loop()                           |
 |  GET /api/panel long-poll |            |  touch, render, Wi-Fi watchdog,  |
 |  parse -> tmpModel        |  mutex     |  OTA, HTTP diagnostics, serial   |
 |  copy  -> model ----------+----------> |  copy model -> ui (on new seq)   |
 +---------------------------+            |  draw only changed regions       |
 | cmdTask (prio 3)          |  queue(4)  |                                  |
 |  POST /api/panel/call  <--+----------- |  queueCmd()                      |
 +---------------------------+            +----------------------------------+
        task watchdog (45 s) on poll, cmd and loop
```

- **Task split.** `pollTask` and `cmdTask` run on core 0 with separate HTTP connections (`setReuse(false)`), so a switching command never waits for a running long-poll. The UI runs in `loop()` on core 1. The network side writes into a temporary model and swaps it into the shared model under a mutex; the UI copies it when the sequence counter changes.
- **Long-poll.** The panel sends the version of its last model and asks the server to wait up to 20 s (`w=20`). After a failure, and before the first success, it polls with `w=0` for a fast refresh. Failed polls back off from 1 s to 10 s. The online state expires 28 s after the last successful response.
- **Task watchdog.** The ESP32 task watchdog (45 s, panic on timeout) covers `pollTask`, `cmdTask` and `loop()`. The timeout is larger than every HTTP timeout. Long waits (backoff, the BMP stream, OTA progress) reset it explicitly.
- **Self-healing restarts.** The panel restarts itself only when nobody has touched it for 60 s and one of these holds: no successful server response for 10 minutes (counted from boot if there was never one), or the largest free heap block is below 12000 bytes. The setup portal restarts the panel after 10 minutes of inactivity if Wi-Fi credentials exist. A lost Wi-Fi connection is retried every 15 s in addition to the stack's auto-reconnect.
- **No flash writes in operation.** `WiFi.persistent(false)` keeps the Wi-Fi stack from writing credentials. NVS is written only by setup actions: `set ...` over serial, the portal's save form, touch calibration, and the one-shot flags behind `cal`, `portal` and `/recal`. Cutting the power during normal operation cannot corrupt anything.
- **No buffered commands offline.** The UI refuses to queue a command unless the panel is online and the server reports `ok` = 1, and shows a notice instead. A command that waits longer than 4 s in the queue (or finds Wi-Fi down) is dropped, so nothing switches late. Commands are explicit (`on`, `off`, brightness), never toggles, so the single retry after a connection error is safe.
- **Draw only on change.** Every screen region has an FNV-1a hash of the state it displays and is redrawn only when the hash changes. The render pass runs at most every 150 ms. Two reusable 16-bit sprites (152 x 96 and 320 x 40) are allocated at start, before Wi-Fi, to avoid heap fragmentation; tall columns are drawn in 96 px strips. Fonts and icons are anti-aliased VLW bitmaps compiled into flash, so no filesystem is needed.
- **Observability.** `GET /stats` reports heap and its low-water mark, loop load, longest loop and render time, stack reserves, Wi-Fi retries and poll and command counters. `GET /log` returns a 2 KB ring buffer of recent log lines for cases where the serial link is unreliable.

## Panel API contract

The panel talks plain HTTP (no TLS) to the server configured as `url`. A server must implement two endpoints. Anything not listed here is not read by the firmware.

### `GET {url}/api/panel?v=<version>&w=<seconds>`

- `v`: the `v` of the last response the panel parsed, or `-1` if there is none.
- `w`: how long the server may hold the request. The panel sends 20, or 0 for an immediate answer. The firmware comment states that the server accepts at most 25.
- Header `X-Panel-Fw`: firmware version. The poll carries no key.
- The intended behaviour is to answer at once when the state changed and otherwise after `w` seconds.
- Status 200 with a JSON body counts as success. The panel replaces its whole model with every successful response, so each response must be a complete snapshot.
- The panel keeps at most 4 rooms, 6 lamps per room and 6 scenes. Longer lists and strings are cut.

```json
{
  "v": 1042,
  "t": 1764700000,
  "tz": 3600,
  "ok": 1,
  "d": 0,
  "r": [
    {
      "n": "Living", "T": 21.5, "H": 48, "Tq": 0, "Hq": 0, "dr": 0,
      "l": [
        ["light.ceiling", "Ceiling", 1, 60, 0],
        ["switch.socket", "Socket", 0, -1, 1]
      ]
    }
  ],
  "sc": { "r": "Living", "n": ["Off", "Morning", "Evening"], "c": 2 },
  "m": {
    "up": 864000,
    "cpu": [12, 54, 0.8, 8],
    "ram": [37, 11.8, 32, 0.0],
    "disk": [["root", 41, 120, 290], ["data", 63, 1200, 1900]],
    "nvme": 41,
    "net": [1.2, 0.3, 5, 100, 40],
    "sp": { "cpu": [10, 12, 15], "mem": [36, 37, 37], "down": [0, 5, 2] },
    "g": [14, 15, [["guest-a", 3.2], ["guest-b", 1.1]]],
    "h2": ["host2", true, 5, 22, "GPU", 0, 38, 1.2, 8],
    "al": [1, "Disk usage high", "warn"]
  }
}
```

Top level:

| Field | Meaning |
|---|---|
| `v` | Version of this state, echoed back as `v` in the next request. Default -1. |
| `t`, `tz` | Server time (Unix seconds) and offset to UTC in seconds (default 3600). The clock runs locally between responses; `--:--` is shown without `t`. |
| `ok` | `1` if the server's backend is reachable. Anything else disables all controls and shows a notice when one is used. |
| `err` | String, stored but not displayed. |
| `d` | Door contact: 1 open, 0 closed, -1 unknown. |
| `r` | Rooms. |
| `sc` | Scenes of one room: `r` room name (must match an `n` in `r` to be shown), `n` scene names, `c` index of the active scene or -1. |
| `m` | Metrics for the resource view. If absent or empty, the tiles stay greyed out. |

Room (`r[]`): `n` name, `T` temperature and `H` humidity (`null` shows a dash), `Tq` and `Hq` ratings (0 optimal, 1 borderline, 2 outside, 3 no data), `dr` = 1 if the door contact belongs to this room, `l` lamps.

Lamp (`l[]`, positional array): `[id, name, state, brightness, flag]`. State is 1 on, 0 off, -1 unavailable. Brightness is 0 to 100, or -1 if the lamp cannot be dimmed. Flag 1 marks a radio socket whose state is assumed.

Metrics (`m`), all positional arrays. Values below -100 are treated as unknown.

| Field | Content |
|---|---|
| `up` | Uptime in seconds. |
| `cpu` | `[percent, temperature, load, cores]` |
| `ram` | `[percent, used, total, swap]` (shown as G) |
| `disk` | Up to two `[label, percent, used, total]` (shown as G) |
| `nvme` | NVMe temperature |
| `net` | `[down, up, percent, syncDown, syncUp]` (down and up shown as MB/s) |
| `sp` | Sparkline series `cpu`, `mem`, `down`, up to 48 values of 0 to 100 each |
| `g` | `[running, total, [[name, cpu], ...]]`, top three shown |
| `h2` | Second host: `[name, online, cpu, ram, gpuName, gpuUtil, gpuTemp, gpuMem, gpuMemTotal]` |
| `al` | `[count, text, level]`; level `warn` is amber, anything else red |

### `POST {url}/api/panel/call`

Headers: `Content-Type: application/json`, `X-Panel-Key: <key>`. The key is checked only by the server; the panel merely sends it. One of these bodies:

```json
{"id": "light.ceiling", "a": "on", "b": 0}
{"id": "light.ceiling", "a": "bri", "b": 60}
{"room": "Living", "a": "off"}
{"scene": "Evening"}
{"all": 1, "a": "off"}
```

`a` is `on`, `off` or `bri` (brightness steps 20, 40, 60, 80, 100 in `b`). Status 200 means success. For any other status, the panel shows the `error` string from a JSON response body, or "Fehler (HTTP n)". If the server cannot be reached at all, it shows "Server nicht erreichbar". The state change is confirmed only through the next poll response.

## Hardware

- ESP32-2432S028R ("Cheap Yellow Display"), single micro-USB socket variant.
- ILI9341 on HSPI (40 MHz write), landscape orientation.
- XPT2046 touch on its own VSPI bus.
- Pins as configured in `src/lgfx_cyd.h`:

| Function | GPIO |
|---|---|
| Display SCLK / MOSI / MISO | 14 / 13 / 12 |
| Display DC / CS | 2 / 15 |
| Backlight (PWM) | 21 |
| Touch SCLK / MOSI / MISO | 25 / 32 / 39 |
| Touch CS / IRQ | 33 / 36 |
| RGB LED (active low, kept off; blue during setup portal) | 4 / 16 / 17 |

## Build and flash

Tool versions are pinned in `platformio.ini` (platform `espressif32@6.9.0`, LovyanGFX 1.2.0, ArduinoJson 7.2.1). The partition table is `min_spiffs.csv`: two app slots of about 1.9 MB for OTA, no filesystem. The scripts expect PlatformIO and esptool in a Python virtual environment at `.venv/`.

```
.venv/bin/pio run                 # build
./flash.sh [/dev/ttyUSB0]         # flash over USB
.venv/bin/pio run -t upload -e ota   # flash over Wi-Fi
```

- `flash.sh` builds the `cyd` environment and writes bootloader, partition table, `boot_app0.bin` and firmware with esptool. It uses `--no-stub` at 115200 baud, which is slow (about 3 minutes) but works over USB/IP, where the stub flasher lost packets.
- The `ota` environment uploads to `smartpanel.local` with `upload_protocol = espota`. The OTA password is the panel key. `platformio.ini` does not store it; supply it to the OTA upload yourself. If no key is set on the panel, OTA is not password-protected.
- `monitor.py [port] <seconds> [command ...]` prints the serial output for the given time and sends the commands first. It needs pyserial and does not toggle DTR/RTS, so opening it does not reset the board.

### First-time setup

Either use the portal or the serial console.

**Portal.** Without stored Wi-Fi credentials the panel starts the access point `SmartPanel-Setup`. The password is a random 8-digit number shown on the display (and on the serial port). Connect, open `http://192.168.4.1` and enter SSID, Wi-Fi password, server URL and panel key. Empty password and key fields keep the stored values. The form posts to `/save` and the panel restarts. The portal can also be started later with the serial command `portal`, or by holding the top-right button of the overview for 8 s.

**Serial console** (115200 baud, one command per line):

| Command | Effect |
|---|---|
| `set ssid <value>` | Store Wi-Fi name. Also `pass`, `url`, `key`. Applied after `reboot`. |
| `show` | Print version, settings (password and key are not echoed), Wi-Fi state, heap and uptime. |
| `reboot` | Restart. |
| `cal` | Delete the touch calibration and restart; the calibration screen follows. |
| `portal` | Restart into the setup portal. |

Example: `.venv/bin/python monitor.py /dev/ttyUSB0 5 "set url http://server.example:3020" show`

### HTTP diagnostics

Once online, the panel serves these on port 80. Each needs `?k=<panel key>`; without a stored key, or with a wrong one, they answer 403.

| Request | Result |
|---|---|
| `GET /shot?k=<key>` | Screenshot as 24-bit BMP, streamed row by row. |
| `GET /ui?k=<key>&s=mon\|rooms\|room` | Switch the view (any other value selects the overview). Does not switch anything. |
| `GET /stats?k=<key>` | Runtime statistics. |
| `GET /log?k=<key>` | Recent log lines. |
| `GET /recal?k=<key>` | Delete the touch calibration and restart. |

Everything is plain HTTP with the key in the query string, which fits a trusted local network, not the internet.

## Project structure

| Path | Purpose |
|---|---|
| `src/main.cpp` | Application: networking tasks, model parsing, UI, touch, setup portal, serial console, diagnostics. |
| `src/lgfx_cyd.h` | LovyanGFX configuration: display, touch, backlight and pins. |
| `src/fonts_gen.h` | Font and icon bitmaps (VLW) as C arrays, produced by `tools/mkfonts.py`. Not edited by hand. |
| `tools/mkfonts.py` | Renders Inter and JetBrains Mono at the sizes the UI uses, and the icons from SVG path data, into `src/fonts_gen.h`. Needs fontTools, Pillow and svg.path. Run with `.venv/bin/python tools/mkfonts.py`. |
| `fonts/` | Source fonts (`Inter.woff2`, `JetBrainsMono.woff2`) and their licences. |
| `platformio.ini` | Build configuration, environments `cyd` (USB) and `ota`. |
| `flash.sh` | USB flashing with the ROM loader. |
| `monitor.py` | Serial monitor with command injection. |

There is no automated test suite; the firmware is exercised on the device.

## Licences

The code is released under the MIT licence, see `LICENSE`.

The fonts are Inter and JetBrains Mono, each under the SIL Open Font License 1.1: `fonts/Inter-OFL.txt` and `fonts/JetBrainsMono-OFL.txt`. The bitmaps in `src/fonts_gen.h` are derived from them.
