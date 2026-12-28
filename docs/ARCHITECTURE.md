# Architecture

NAV-1 is a small operating system for one device: a shell that hosts apps, a set of services the apps read from, and a display path tuned for this panel. Everything runs on the ESP32-S3 under FreeRTOS, built with **ESP-IDF 5.5.4** with arduino-esp32 used as a component (Arduino-style `setup()`/`loop()` and libraries, but our own system settings).

```
 ┌───────────────────────────── apps (firmware/src/apps) ─────────────────────────────┐
 │ Map · Saved · Compass · Connect · Settings                                         │
 └───────────────▲──────────────────────────────▲──────────────────────────▲──────────┘
                 │ read state / call services    │ LVGL objects              │ lifecycle
 ┌───────────────┴───────────────┐   ┌──────────┴─────────┐   ┌─────────────┴─────────┐
 │ services (firmware/src/services)│  │ ui + display path  │   │ shell                 │
 │ Location · TripRecorder · Map*  │  │ LVGL 9, transitions│   │ launcher, status bar, │
 │ Places · Navigator · Odometer   │  │ Hebrew UI text     │   │ toasts                │
 │ Wifi · Web · Ble · Ota · Time   │  │ RgbPanel, TouchPort│   │ app host, console     │
 │ Storage · Settings · GpsConfig  │  └──────────▲─────────┘   └───────────────────────┘
 └───────────────▲───────────────┘             │
                 │                      ESP-IDF esp_lcd RGB panel, GDMA, GT911
        GpsLink → GpsParser → SdLog      (hardware: see HARDWARE.md)
```

## Layers

**Shell** (`src/shell`) owns the UI loop on core 1: Home (two pages, swipe between them; `HomeMap` keeps a still map picture for the first), the status bar (time, recording, SD / Bluetooth / hotspot / Wi-Fi icons, GPS state), short messages, the app host and the serial console. An app is a small struct — `create(content)`, `update()` every 250 ms while open, `destroy()` — registered in one table (`Apps.cpp`). An app gets the whole screen and builds it from the parts in `ui/Ui.h` (colours, buttons, rows, panels, dialogs, compass dial), so every screen looks the same. Apps read services and call service functions; they never touch hardware.

**Services** (`src/services`) hold state and do the work that must keep running when no app is open:

| Service | Role |
|---|---|
| `GpsLink`, `GpsParser`, `Location` | UART → NMEA sentences with checksum and link statistics → `GpsData`; `Location::snapshot()` applies the fix rule and is what every app reads |
| `GpsConfig` | Configures the GPS module over UBX at every start (GPS + Galileo, NMEA 4.1), verified and reverted on failure |
| `GpsAssist` | A faster first fix: saves the module's satellite database to the card and sends it back after power-up, with the last position and the time |
| `TripRecorder` | Samples a trip once per second (a point when moved ≥ 3 m or every 10 s), writes GPX / CSV / JSON summary, survives a reset; the trip list is read once in the background and kept in PSRAM |
| `Places` | Up to 50 saved points in PSRAM, mirrored to `/data/places.json` (written in the background ~1 s after a change; a hand-edited file is read at start-up) |
| `Navigator` | Guidance to a point (straight line) or along a recorded trip (nearest point on the route, a look-ahead point 40 m further for the arrow, off-route at 45 m with hysteresis, arrival at 25 m); ETA from the smoothed speed; events for the shell's toasts; resumed after a reset (NVS) |
| `Odometer` | A trip computer (distance, moving time, top speed since its reset), RAM only; read on the console |
| `SdLog` | SD session logging (NMEA + CSV per boot) through a writer task; card access is serialized by one mutex; files replaced safely (write aside, check, rename); recovery of interrupted writes; mounts the card again when it stops taking data |
| `Storage` | Read access to the card for the apps: listing, usage, background delete and statistics, a second long-lived file handle for the map |
| `MapTiles`, `MapRender` | The offline map (below) |
| `WifiService`, `WebService` | Station and access point, mDNS, the web page and its JSON API (status, location, trips, places, navigation), GPX/CSV download, static files and range requests for the phone map. Commands from the phone (add / delete a place, go to, stop) are handed to the UI loop through one slot and answered once it ran them |
| `BleService` | NimBLE GATT service: status, location (1 Hz notify), command / response |
| `Ota` | Firmware update over Wi-Fi with an image check and automatic rollback |
| `Settings`, `TimeService`, `Backlight`, `Assets` | NVS settings mirrored to an editable `settings.json`; clock from GPS or NTP with time zones; PWM brightness and auto-dim; optional icons / wallpaper from the card |

## Display path

The LCD scans two 8-row **bounce buffers** in internal RAM; `RgbPanel` refills each from the current PSRAM framebuffer by CPU copy; there is one strip time (0.41 ms) for it. LVGL never draws into the buffer that is being scanned: it renders into the hidden framebuffer and asks for a switch, which is taken at the refill that wraps to row 0, so a frame is never shown half old, half new. The LCD DMA channel has the highest GDMA priority so memory copies and SPI cannot shift the picture. (Without bounce buffers the firmware can also flip pages itself by retargeting the DMA descriptor chain: `LCD_BOUNCE_LINES 0`.)

**Dancing stripes (fixed in 0.8.0).** esp_lcd (IDF 5.5.4, restart-in-vsync) chooses the strip to refill by counting DMA interrupts and never resets the count. One refill longer than a strip merges two interrupts; from then on it refills the strip that is being shown, and old rows stay visible as moving stripes at the bottom of the portrait picture until the next slip. NAV-1 therefore runs the driver without framebuffers (`no_fb`) and does the refill itself: the strip follows from the position in the frame, a merged interrupt is repaired within that frame, and every refill is checked against the DMA position (`refills` on the console: strips shown with old rows, slips, copy times). The map renderer waits while a refill runs, so it no longer slows the copy. Measured during continuous map drawing: 0 bad strips in ≈ 16 500 per run; without the wait and with few pauses 281 of 16 510. Map drawing plus back-to-back downloads over Wi-Fi: 9 of ≈ 37 700, each repaired within its frame.

**Portrait.** The panel is 800 × 480, the UI is 480 × 800. LVGL renders 16-row strips in *partial* mode into a small internal-RAM buffer; the flush callback rotates each strip into the hidden panel framebuffer (16-row blocks so the source stays in the data cache and the destination is written in whole cache lines). LVGL's sync callback copies the areas the hidden buffer is missing from the shown one. Rotating inside the refill interrupt was measured and rejected — it needs more time than the refill has. Measured costs: an app opens in ≈ 0.4 s, a full-screen frame takes ≈ 0.2 s, and the refill timing stays clean (no refill later than 0.6 ms in repeated runs).

**Memory strategy.** Internal RAM is the scarce resource and is reserved for the radios, DMA buffers and task stacks; everything else (LVGL's heap, framebuffers, tiles, images, the map's working arrays, the web server's transfer buffer, app lists) lives in PSRAM. Of the 512 KB of internal SRAM, 64 KB are the caches, 131 KB code kept in IRAM and 71 KB static data; the heap is 253 KB. Measured on the device (`diag mem`, v0.7.2):

| State | Internal free | Largest block |
|---|---|---|
| Idle after boot (Wi-Fi and Bluetooth off), v0.8.0 | 154 KB | 111 KB |
| Map open | 165 KB | 123 KB |
| Wi-Fi connected | 107 KB | 67 KB |
| Wi-Fi, web page and map tiles served, Map open | 104 KB (lowest 98) | 63 KB |
| Wi-Fi + hotspot, v0.8.0 | 91 KB | 49 KB |
| Wi-Fi + hotspot + Bluetooth, v0.8.0 | 45 KB | 30 KB |
| Wi-Fi + Bluetooth | 61 KB | 30 KB |
| Wi-Fi + Bluetooth + Map + web load + Wi-Fi scan | 58 KB (lowest 51) | 30 KB |

Wi-Fi takes ~60 KB when it connects (driver, the web server task); switched off it gives back all but ~24 KB (kept by the driver, the same on every on/off cycle). Bluetooth takes ~45 KB and keeps it until the next restart (deinit / re-init is not reliable at runtime). The display path takes 46 KB (bounce buffers 25.6 KB, LVGL's render strip 15 KB), the SD writer 15 KB. The ESP-IDF configuration (`idf/sdkconfig.defaults`) uses a 32 KB instruction cache, Wi-Fi and lwIP code in IRAM and the NimBLE host in PSRAM, which keeps the screen refill and the Wi-Fi throughput both healthy. Since 0.7.2 the Wi-Fi driver and lwIP allocate their working memory (packet buffers, sockets) from PSRAM first (`SPIRAM_TRY_ALLOCATE_WIFI_LWIP`), and every `malloc` of 1 KB or more may go to PSRAM (`SPIRAM_MALLOC_ALWAYSINTERNAL` 1024, was 4096); DMA buffers and task stacks still come from internal RAM, which they request explicitly. Under web load with Bluetooth on, the lowest free internal RAM went from 12 KB to 51 KB; downloads from the device stay at ~0.5 MB/s (~0.25 MB/s with Bluetooth on, the radios share the antenna). Note: the Arduino Wi-Fi library sets its own buffer counts at start (dynamic TX buffers, 4 static RX buffers), so the `ESP_WIFI_*_BUFFER_NUM` values in sdkconfig are not the ones in use. Bluetooth refuses to start below 80 KB of free internal RAM instead of crashing.

**Boot.** Ready (UI up, backlight on) ≈ 0.45 s after reset: start-up 45 ms, `setup()` 85 ms, LVGL + touch 240 ms, UI 30 ms, SD mount 10 ms, the rest ≈ 30 ms (`boot phases` line in the boot log). The SD session files are created by the writer task after that (≈ 0.85 s with ~600 sessions in `/GPSLOG`: creating a file searches the whole directory); GPS data in between waits in the writer's buffers. The session number comes from NVS; when the card already has it (another card) the writer scans `/GPSLOG` once and takes the next free number. Before 0.7.3 the boot waited for all of that (1.76 s).

**Tasks.** Core 1: Arduino `loop()` (shell, LVGL, services). Core 0: touch sampling (events queued for LVGL), the SD writer, Wi-Fi / BLE stacks, the web server, and the map renderer while the Map app is open.

## The offline map

`MapTiles` reads a **PMTiles v3** archive (Protomaps basemap, Mapbox Vector Tiles, gzip) from the SD card with random reads: header and root directory once, leaf directories and tiles on demand. Tiles are inflated in 8 KB slices with the ROM inflater.

`MapRender` runs in a low-priority task with a 32 KB PSRAM stack. For a requested centre, zoom and heading it picks the tiles under the (possibly rotated) picture, indexes the layers it needs (earth, land use, land cover, water, buildings, roads) without building feature lists, and draws into a 640 × 960 RGB565 picture (80 px more than the screen on every side, so the view slides with you between renders): polygon fill with an active-edge scanline, thick polylines as quads with round joints, roads in class order with casings. Rendering is double-buffered — the app swaps the finished picture in and only repaints the marker in between. Read, inflated and indexed tiles stay in a **tile cache** (PSRAM, up to 1.5 MB, least recently used out first; it shrinks when less than 768 KB of PSRAM would stay free, as over a dense city), so a pan, or a zoom step between 15 and 17.5 (all drawn from zoom-15 tiles), draws without touching the card. The work is throttled (it waits while a screen strip is refilled, and sleeps a tick per 24000 drawn pixels / 768 features / 8 KB inflated; `map tune` changes both).

**Labels.** After the roads, `MapRender` draws street and place names on top, with a dark halo. Names come from the tiles (`name:he`, else `name`, else `name:en`). `MapFont` holds two small bitmap fonts (13 and 17 px, 4-bit alpha, Hebrew + ASCII, generated by `tools/scripts/mapfont.py` from Rubik) and a minimal bidirectional layout: Hebrew runs right to left, digits and Latin left to right. Street names are rotated along the straightest stretch of the road near its middle (never upside down) and a label is dropped if its box would overlap one already placed or the same name was placed nearby; place names are horizontal and have priority. Names in a script the font does not contain (Arabic) are skipped.

Typical cost with labels (`map` on the console prints the split: clear, tiles, draw, labels): a pan or zoom step at 15–17.5 from the cache ≈ 0.6–0.9 s, a new area at zoom 16 (4–6 tiles from the card, ≈ 135 ms each) ≈ 1.2–2 s, zoom 13–14 (8–12 tiles) ≈ 3–5 s; ≈ 2 MB of PSRAM for the pictures and work arrays plus up to 2 MB of tile cache while the Map app is open, nothing when it is closed. (0.7.2 and earlier read every tile again for every picture: ≈ 2.5 s per pan.) A readable Python prototype of the same algorithm is in `tools/scripts/mvtlib.py` and `maprender.py`.

**Outdoor map.** `/maps/outdoor.pmtiles` (`tools/scripts/outdoor.py`) is a second archive that `MapTiles` looks into first; a tile it does not have comes from the street map. Its tiles are the street map tiles with more in them: the vector layers `contours`, `trails` and `spots`, and a grid of hill shading as an extra protobuf field (33 × 33 bytes at zoom 15, about one per 30 m height sample). `MapRender` draws the shading over the ground colours and buildings (bilinear, with an ordered 4 × 4 dither, because RGB565 has few dark steps), then streams, contour lines as thin anti-aliased lines, roads, trails (dark edge, white, the colour), points with names, and the heights along the index lines in the room that is left. Everything heavy — smoothing, contours, light — is computed on the PC. Switching between the maps empties the tile cache. Measured: 0.4–0.5 s more for a full picture in open country, about the same as the street map in a dense city.

**Navigation overlays.** The route being followed (`setRoute`, blue) is drawn under the recording trip (`setTrack`, green). Saved places and the destination are drop-shaped pins (`setPins`), the name above it with the same fonts and halo as the map labels; they are placed before the street names, so names keep off them. The Map app adds, as LVGL objects, the line from the position to a "go to" destination and the navigation chip.

The Map app keeps the view following the GPS position; in a car the picture is centred a little ahead of the position so it lasts longer before it is rendered again. Heading-up mode renders the picture rotated; dragging the map frees the view.

## Names in the UI (Hebrew)

LVGL's own bidirectional text support is off (it would cost every label). Labels that show a name — places, the destination, toasts — use `nav_he_20` / `nav_he_28` (`ui/FontHe*.c`): only the Hebrew letters, from Rubik, with LVGL's Montserrat of the same size as the fallback font, so Latin text and the symbols look as everywhere else. `UiText::visual()` puts the text into visual order first (Hebrew runs right to left, Latin and digits left to right, brackets mirrored) — the same rule as the map labels. They are generated by `tools/scripts/uifont.py`; the other text sizes, the big digits and the line icons (`ui/FontText.c`, `FontDigits.c`, `FontIcons.c`, `Icons.h`) by `tools/scripts/uiassets.py`.

## Data on the SD card

```
/GPSLOG/Snnnn.NMEA|.CSV       raw GPS of every boot (session files)
/data/trips/<year>/<name>.gpx|.csv|.json   recorded trips
/data/places.json             saved places
/maps/<country>.pmtiles       street map (and optional satellite archive for the phone page)
/maps/outdoor.pmtiles         outdoor map: trails, contour lines, hill shading (optional)
/www/map/                     the offline map page served to phones
/assets/icons, /assets/wallpapers   optional LVGL images (tools/scripts/imgconv.ps1)
/system/gps-orbits.bin        satellite orbits and last position for the next start
/system/settings.json         editable settings; /system/replay/ for GPS replay files
```

## Software updates

Two 3 MB application slots. `/api/update` accepts an upload only while armed (from Settings → This device or the USB console). The image is checked (NAV-1 marker + ESP-IDF image validation) before the slot switch; the new firmware marks itself valid after 20 s of running normally, otherwise the boot loader rolls back. `tools/scripts/ota.ps1` automates it.

## Quality tooling

- `tools/scripts/validate.ps1` — build, flash, boot, UI smoke test (opens every app several times, leak check), on-device self-test (GPS, touch, display, SD, Wi-Fi, BLE, memory), web / API checks, and a drift check against `baseline.json` (boot time, app-open time, frame time, RAM, firmware size). Exit code 1 on any failure.
- The console (`tools/scripts/nav.ps1`, `help` on the device) offers diagnostics, GPS replay of a recorded session (`gps replay`), screenshots of the real display (`shot.ps1`), and test hooks like `open <app>`, `map zoom`, `map trip`.
- The GPS parser has a self-test that runs at every boot.

## Source map

```
firmware/NAV1.ino             wiring only
firmware/config.h             pins and tunables
firmware/config/lv_conf.h     LVGL configuration
firmware/src/Rgb*, Lvgl*, Touch*   display path, LVGL port, touch task
firmware/src/Gps*, SdLog.*    GPS link / parser / CSV, SD logging
firmware/src/shell            launcher, status bar, console
firmware/src/apps             the apps
firmware/src/services         services (table above)
firmware/src/diag             health, self-test, replay, console diagnostics
firmware/src/ui               transitions, navigation widgets (NavUi), Hebrew text (UiText) and the extra fonts
```
