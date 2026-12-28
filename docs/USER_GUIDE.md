# User guide

## First start

1. Format a microSD card as **FAT32** and insert it (the slot is on the right side of the case). NAV-1 works without a card, but then it cannot record trips or show the map.
2. Plug in USB-C power (a power bank is fine). The device is ready in about half a second.
3. Take it outside. The very first fix takes a few minutes with a clear view of the sky. After that NAV-1 keeps the satellite orbits on the SD card, so the next start is usually much faster. The status bar shows an amber dot and *Searching* until then, and a green dot and *GPS* afterwards.

The screen is used in portrait. Swipe left / right on Home for its second page; the round button at the top left of a screen goes back.

**Status bar.** Left: the time, and a red dot with *REC* while a trip is being recorded. Right: SD card, Bluetooth, hotspot and Wi-Fi, each only while it is on, then the GPS. White means connected or working, grey means on but nothing is connected yet; an amber card means the SD card is missing or not working.

## Apps

| App | What it does |
|---|---|
| **Map** | Where you are, recording, guidance and finished trips. **+ / −** zoom, the red and white needle switches between north up and your direction of travel up, drag to look around and tap the round target button to come back. The **mountain** button switches between the street map and the outdoor map (green = outdoor). Hold a point to go there or save it. |
| **Saved** | *Trips*: totals, and a card with the drawn route for every trip. *Places*: *Save where I am*, and your places, nearest first. Both open on the map. |
| **Compass** | *Compass*: heading while you are moving (from the GPS course — there is no magnetic sensor, so it needs movement, about 3 km/h); your direction of travel is always up. *Satellites*: how many are used, one bar per satellite (green = used), accuracy, altitude and coordinates. |
| **Connect** | *iPhone*: a QR code that opens the NAV-1 web page, and the switches for the hotspot and Bluetooth. *Wi-Fi*: on / off, the network in use (tap it to forget it), the others (tap one to connect). |
| **Settings** | Brightness, *Dim when not touched*, *Time zone*, *Storage* (what uses the card, browse files, delete old GPS logs) and *This device* (version, the state of every part, *Update*, *Touch test*). |

## Recording a trip

Press **Start trip** on Home or on the map. Recording waits for the GPS, then adds a point whenever you have moved 3 m or every 10 s; the screen does not dim. Tap the speed for a full screen of numbers. **Finish trip** saves it and shows the whole route: *Take me back* leads you back to the start, *Done* returns to the map. Every trip becomes three files in `/data/trips/<year>/`: `.gpx` (open it in any mapping tool), `.csv` and `.json` (summary). A recording survives a restart of the device.

To see a trip again: *Saved → Trips*. On the map it can be walked again, followed backwards, or deleted (the red bin; it asks first).

Raw GPS data of every session is also logged to `/GPSLOG` (one NMEA and one CSV file per start).

## Places and guidance

**Saving places.** *Saved → Places → Save where I am* (needs the GPS) asks for a name — the on-screen keyboard has a Hebrew layout (the עב / ABC button next to the text switches). Or hold any point on the map and choose *Save place*. The phone page can save places too. Up to 50; they live in `/data/places.json` on the card (editable on a PC, read at the next start).

**Take me there.** From a place, a point held on the map, or the phone. The map shows the destination as a red pin with a line to it, and a card on top with an arrow, the distance and the time; tap the card for a full-screen arrow. The distance is a straight line — there is no road routing on the device. On the map the arrow points as on the map; on the full screen it is relative to your direction of travel while you move (straight up = straight on), and north up while you stand still.

**Following a trip.** *Walk it again* or *Take me back* on a trip. The arrow points along the route a little ahead of you and the distance is what is left of it. More than 45 m away the card turns amber and says how far the route is and in which direction; *Continue* hides the message. The route is blue on the map, the trip being recorded is green.

The guidance goes on when you leave the map. If NAV-1 was switched off on the way, it asks at the next start whether to go on.

## Phone link

Join your network in **Connect → Wi-Fi**, or switch on the hotspot in **Connect → iPhone** (it carries the device name; its password is generated on first use and shown there). Then scan the QR code in **Connect → iPhone** — with the hotspot on, the code joins the hotspot first and then opens the page. The page offers:

- live location and status (`/api/location`, `/api/status`),
- your trips with GPX / CSV download,
- your places (*Go* starts the guidance on NAV-1, × deletes) and *Save NAV-1's position* with a name (Hebrew works),
- the navigation in progress, with *Stop*,
- the offline map with your position, the trips and the places on it (needs the map files on the card). A long press on the map offers *Save place* and *Navigate here*; the destination, the line to it and a route being followed are drawn too. After updating NAV-1 copy the new page to the card once: `.\tools\scripts\maps.ps1 -Card G: -PageOnly`.

Anyone on the same network or the hotspot can change places and the navigation from this page, as on the device itself. Firmware updates stay locked until you allow them on the device.

The same address works as `http://nav-1-xxxx.local/` where `xxxx` is the end of the device's MAC address.

Bluetooth LE publishes a GATT service with status and location notifications (any BLE app that can read characteristics can use it); there is no phone app yet.

## Offline map

The map is a single file, `/maps/<name>.pmtiles`, made on a PC:

```powershell
.\tools\scripts\maps.ps1 -Card G:                                   # street map of the default region + the phone page
.\tools\scripts\maps.ps1 -Card G: -Bbox "34.2,29.45,35.95,33.35"    # west,south,east,north of your own region
```

The street map comes from a Protomaps basemap build (OpenStreetMap data, zoom 0–15; Israel is ≈ 185 MB, a small country a few tens of MB). The Map app on the device reads `/maps/israel.pmtiles` — to use another region, name the file accordingly or change `MAP_FILE` in `firmware/src/apps/MapApp.cpp`. Without the file the app says "The map is not on the SD card". The map shows roads, water, parks, buildings and land use, with **street and place names** (Hebrew, and Latin where there is no Hebrew name; names in other scripts are left out). Street names follow the road, place names are horizontal; zoomed out you see only the bigger roads' names.

### Outdoor map

A second file, `/maps/outdoor.pmtiles`, adds what a hike needs: hill shading, contour lines (every 10 m when zoomed in) with their heights, marked trails in their colours, streams, springs, view points, caves, ruins, peaks, waterfalls, drinking water and camp sites. Build the street map first, then:

```powershell
python -m pip install numpy scipy shapely contourpy
python tools\scripts\outdoor.py                                # all of Israel: 357 MB, a few minutes
python tools\scripts\outdoor.py "34.70,30.50,35.05,30.75"      # or one area: west,south,east,north
copy build\maps\outdoor.pmtiles G:\maps\
```

The mountain button on the map turns it on, and NAV-1 remembers the choice. Where the file has nothing, the street map is shown. The outdoor map stays bright without a GPS fix, for planning at home. The phone page keeps the street map.

Trails and points come from OpenStreetMap: one may be missing or out of date, and the markings on the ground decide. The heights (Copernicus, 30 m) are of the surface, so in towns and woods the lines include roofs and trees. Run the script again for fresh data (delete `build\outdoor\osm_*.json` first).

## Customising from the SD card

`/system/settings.json` — created by the device, edit it on a PC; applied at the next start:

```json
{ "device_name": "NAV-1-xxxx", "time_zone": "Israel", "wifi": true, "wifi_hotspot": false,
  "bluetooth": true, "brightness": 100, "dim_after_s": 0 }
```

(Wi-Fi passwords are never stored in this file.) `/data/places.json` holds the saved places (`{"places": [{"name": "Home", "lat": 32.1, "lon": 34.8}, ...]}`) and can be edited the same way; a file NAV-1 cannot read is kept as `places.bad`. Optional images: `/assets/icons/<App name>.bin` replaces the icon of the Connect or Settings tile on Home and `/assets/wallpapers/home.bin` the background (up to 480 × 800, portrait) — convert PNG/JPG with `tools/scripts/imgconv.ps1`. Without them the built-in look is used.

## Updating the firmware

From a PC with the device on the same network: `.\tools\scripts\ota.ps1`. It builds, arms the device over the USB console, uploads the image and watches the restart. The new firmware has to run correctly for 20 s; otherwise the previous version is restored automatically. Without a cable, press **Settings → This device → Update → Allow** on the device and run `ota.ps1 -NoArm -Ip <address>`.

## Good to know

- First fix after power-up: well under a minute in good reception when NAV-1 had a fix not long before; a few minutes the first time, without an SD card, or after days without use. For the best next start, leave it on for a few minutes after a fix. With Wi-Fi connected at power-up it also gets the time at once, which helps the GPS. The orbits and the last position are in `/system/gps-orbits.bin`; deleting the file is safe. Fixes inside buildings and cars are weak; a window seat or the dashboard works better than a bag.
- The screen can dim after a set time (Settings → Dim when not touched); the touch that wakes it is not passed to the app.
- Use a genuine SD card. Fake "high capacity" cards lose data silently — see [HARDWARE.md](HARDWARE.md).
