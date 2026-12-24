# LinkyTree

A Christmas-tree PCB with **7 addressable RGB LEDs** driven by an **ESP32-C3 SuperMini**. The board runs its own Wi-Fi access point and serves the control page itself !!

Made it for day 10 of [Advent](https://advent.hackclub.com) cuz it could combine day 6 and 7 of Hack Club's [Advent Program](https://advent.hackclub.com)!

![3D image front](./Resources/3D_FRONT.png)

## HARDWARE
### Schematic

![schematic photo](./Resources/SCHEMATIC.png)
yeah looks simple enough , pcb wasn't simple tho 

### PCB

![pcb photo](./Resources/PCB.png)
custom silkscreens woooo 
( i really had to use alot of vias this time )

### 3D view

front:![front3dimage](./Resources/3D_FRONT.png)
back:![back3dimage](./Resources/3D_BACK.png)

### BOM

*ITEM LIST*:
- 1 Radial Polarized Capacitor 100uf ( D5.0mm_P2.00mm )
- 7 0805 Capacitors 0.1uf 
- 7 SK6812MINI E-LED
- 1 Resistor 470ohm (Axial , L 6.3mm ,D 2.5mm , P 7.62mm)
- 1 ESP32C3 Supermini module ( wifi enabled )

*Estimated Cost*:
- 12$ for pcb with 7 0805 capacitors pre-soldered ( jlcpcb ) + 5$ for esp32c3 supermini module and e-leds cost
=> Net cost ~= 17-18$

*Both [bom.csv](./PCB/production/bom.csv) (item list) and [bom_withprice.csv](./PCB/production/bom_withprice.csv) (prices and sources) are attached too, while for the PCB cost, the image below is proof.*

![pcbcost image](./Resources/PCB+7%20pre-soldered%20small%20capacitor%20cost.png)

## SOFTWARE 

| | |
| --- | --- |
| **MCU** | ESP32-C3 SuperMini (`ESP32-C3_SUPERMINI_TH`) |
| **LEDs** | 7 × SK6812MINI-E, `D1`–`D7`: `GPIO0` → 470 Ω (`R1`) → `D1` → … → `D7` |
| **Web UI** | join Wi-Fi `LinkyTree` / `linkytree`, open <http://192.168.4.1/> |
| **Power** | 5 V USB |

![LinkyTree web interface](./Resources/UI.png)

## Flash

Requires PlatformIO (VS Code extension or CLI). The first build downloads the Espressif toolchain.

```powershell
cd Firmware+Build
pio run                  # build firmware + embed web/index.html
pio run -t upload        # flash over USB-C
pio device monitor       # serial log, 115200 baud
```

- Upload fails? Hold **BOOT**, tap **RESET**, release **BOOT**, retry; tap **RESET** when done. Use `--upload-port COM5` if auto-detect picks the wrong port, and close the serial monitor first.
- The UI is `Firmware+Build/web/index.html`; `Firmware+Build/scripts/embed_web.py` embeds it into `Firmware+Build/src/web_ui.h` (PROGMEM) before every build. There is no filesystem upload step.

## Use

1. Power from 5 V USB. The board creates Wi-Fi **`LinkyTree`** with password **`linkytree`**.
2. Join it; pick "Stay connected" / "Use without internet" if asked, and turn off mobile data if the page will not load.
3. Open **<http://192.168.4.1/>** (plain HTTP , the captive portal may open it automatically). `http://linkytree.local/` also works on some systems.
4. Tap **1–7** to toggle `D1`–`D7`, or use **All on**, **All off**, **Colour** and **Brightness**. Changes sync to other open pages within ~1 s and are saved in NVS across power cycles.

## Configuration

Set in the top of [`Firmware+Build/src/main.cpp`](Firmware+Build/src/main.cpp) and rebuild, or override in `Firmware+Build/platformio.ini` → `build_flags` (e.g. `-DLINKYTREE_ENABLE_CAPTIVE_PORTAL=0`).

| Define | Default | Notes |
| --- | --- | --- |
| `LINKYTREE_AP_SSID` | `"LinkyTree"` | access point name |
| `LINKYTREE_AP_PASSWORD` | `"linkytree"` | 8–63 chars = WPA2; `""` = open AP |
| `LINKYTREE_BRIGHTNESS_CAP` | `96` | hard cap (≈158 mA worst case for 7 LEDs; ≈100 mA at default 60) |
| `LINKYTREE_DEFAULT_BRIGHTNESS` / `_COLOR` / `_ALL_ON` | `60` / `0xFFA03CUL` / `1` | used only on a blank NVS |
| `LINKYTREE_ENABLE_CAPTIVE_PORTAL` | `1` | `0` = no DNS redirect / auto-popup |

Also at the top of `Firmware+Build/src/main.cpp`: `LINKYTREE_AP_CHANNEL` (`1`), `LINKYTREE_AP_MAX_CLIENTS` (`4`), `LINKYTREE_LED_PIN` (`0`).

- If red and green are swapped on your LEDs, change `NEO_GRB` to `NEO_RGB` in `Firmware+Build/src/main.cpp` and rebuild.
- Data is 3.3 V logic into 5 V LEDs: keep the data path short; add a 74AHCT1G125 buffer on a future board if it flickers.
- Reset saved state: `pio run -t erase`, then `pio run -t upload`.

## HTTP API

Base `http://192.168.4.1` (same origin, no CORS). `GET /api/state` returns:

```json
{
  "rev": 7,
  "tree": {
    "leds": { "d1": true, "d2": true, "d3": false, "d4": true, "d5": true, "d6": true, "d7": true },
    "brightness": 60,
    "color": "#FFA03C"
  },
  "device": { "name": "LinkyTree", "firmware": "1.0.0", "apSsid": "LinkyTree", "apIp": "192.168.4.1",
              "ledCount": 7, "dataPin": 0, "maxBrightness": 96 }
}
```

- `PATCH /api/state` (or `POST`) takes `{"tree": { …subset… }}`: `leds` (any non-empty subset of `d1`–`d7`), `brightness` (`0`–`96`), `color` (`#RRGGBB`). Needs at least one field.
- `PUT /api/state` replaces the whole `tree` (all three fields and all seven LEDs required).
- Invalid or unknown fields return `400`; bodies over 1024 bytes return `413`. Accepted changes are written to NVS before `200` is sent.
- `tree` keeps the shape of the old Firebase `/tree`; `rev` and `device` are read-only. NVS namespace is `linkytree` (keys `d1`–`d7`, `bright`, `color`).

```bash
curl -s http://192.168.4.1/api/state
curl -s -X PATCH http://192.168.4.1/api/state -H 'Content-Type: application/json' \
  -d '{"tree":{"brightness":84,"color":"#FFD166"}}'
```

## Files

```text
Firmware+Build/          PlatformIO firmware project
  src/main.cpp           SoftAP, DNS/mDNS, HTTP API, NVS, LED driver
  web/index.html         self-contained UI (inline CSS/JS + SVG board)
  src/web_ui.h           generated from web/index.html — do not edit
  scripts/embed_web.py   pre-build embed hook
  platformio.ini         build configuration (env c3supermini)
PCB/                     KiCad project + fabrication outputs
  linkytree.kicad_pro / .kicad_sch / .kicad_pcb
  production/            gerbers.zip, BOMs, positions, netlist
Resources/               schematic, PCB and 3D renders
```

## Troubleshooting & notes

| Symptom | Fix |
| --- | --- |
| Upload cannot connect | USB-C **data** cable; hold **BOOT**, tap **RESET**, release **BOOT**, upload again; close any monitor; `pio device list` |
| Phone says "No internet", page won't load | Stay on the Wi-Fi network, turn off mobile data, open `http://192.168.4.1/` manually (not `https://`) |
| AP not visible | Check serial log at 115200 for the `SoftAP` line; make sure the board has 5 V and is not in download mode (tap **RESET**) |
| Page shows `Offline · retrying…` | Reload; move away from other APs named `LinkyTree`; reset the board |
| LEDs flicker / colours wrong | Lower brightness; shorten data wiring; check joints; try `NEO_RGB` |
| State lost after power cycle | Wait for `Connected · synced` after a change before unplugging; avoid `pio run -t erase` |

- Local-only security: WPA2 protects the link, but anyone with the AP password can control the tree. No internet, accounts, OTA or cloud. Brightness is hard-capped in firmware.
- Status (25 Dec 2026): firmware builds and the UI passed headless-browser tests against a mock API; **not yet tested on a physical board** (flashing, SoftAP, actual LEDs, current, NVS power cycle).
