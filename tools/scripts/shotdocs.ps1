<#
  shotdocs.ps1 - the screenshots of the documentation (docs\screenshots\<app>\<name>.png, 480 x 800 PNG, lossless).

  They need a position: a recorded walk that was moved to a neutral place with shiftnmea.py and put on the card as
  /system/replay/demo.NMEA (it starts with a fix):
      python tools\scripts\shiftnmea.py <raw capture> demo.NMEA <lat> <lon> [altitude offset]
      .\tools\scripts\sdput.ps1 demo.NMEA /system/replay/demo.NMEA
  Four demo trips and five demo places fill the first page of the lists, so none of your own are on the pictures;
  they are deleted from the card again at the end. Look at the pictures before publishing them. Takes ~6 minutes.
#>
param([string]$Replay = "/system/replay/demo.NMEA")
$ErrorActionPreference = "Stop"
. "$PSScriptRoot\NavSerial.ps1"
$here = $PSScriptRoot
$out = Join-Path (Resolve-Path "$here\..\..").Path "docs\screenshots"

function Nav($c, $w = 1) { Open-Nav; try { Invoke-Nav $c $w } finally { Close-Nav } }
function Shot($group, $name, $cmd = "", $settle = 2) {
  New-Item -ItemType Directory -Force "$out\$group" | Out-Null
  & "$here\shot.ps1" -Name "docs_tmp" -Open $cmd -Settle $settle | Out-Null
  Move-Item -Force "$here\shots\docs_tmp.png" "$out\$group\$name.png"
  Write-Host "  $group/$name"
}
function Hide($file, $x, $y, $w, $h, $color) {                      # solid cover: a blurred QR code could still be read
  & magick $file -fill $color -draw "rectangle $x,$y $($x + $w),$($y + $h)" $file
}

# Only trips that were not there before the run are ever deleted: a trip gets its name from the clock, so the newest one
# in the list need not be the one recorded last.
function TripList { [regex]::Matches((Nav "trip list" 2), "(?m)^\[TRIP\] (\d{4}-\S+|TRIP-\S+)  ") | ForEach-Object { $_.Groups[1].Value } }
function TripBase($n) { if ($n -match "^\d{4}-") { "/data/trips/$($n.Substring(0, 4))/$n" } else { "/data/trips/undated/$n" } }

$places = @(); $before = @(TripList)
if ((Nav "trip list" 2) -notmatch "list end \((\d+)\)" -or [int]$Matches[1] -ne $before.Count) { throw "could not read the trip list" }
try {
  [void](Nav "nav stop"); [void](Nav "ble off" 2)                    # Wi-Fi stays on: it sets the clock
  Write-Host "demo trips"
  foreach ($r in @(@(12, 9), @(20, 14), @(6, 12))) {
    [void](Nav "gps replay $Replay $($r[0])" 2); [void](Nav "trip start"); Start-Sleep $r[1]
    [void](Nav "trip stop" 3)
  }
  [void](Nav "gps replay $Replay 3" 58)                             # past the standing start of the walk
  $pos = [regex]::Match((Nav "diag gps"), "\s(-?\d+\.\d+), (-?\d+\.\d+)\s+age")
  if (-not $pos.Success) { throw "no position from the replay" }
  $la = [double]$pos.Groups[1].Value; $lo = [double]$pos.Groups[2].Value
  foreach ($p in @(@(0.0024, 0.0020, "Spring"), @(-0.0022, 0.0035, "Parking"), @(0.0050, -0.0010, "View point"), @(-0.0060, -0.0020, "Picnic"), @(0.0010, 0.0090, "Bridge"))) {
    $m = [regex]::Match((Nav ('place add {0:F7} {1:F7} "{2}"' -f ($la + $p[0]), ($lo + $p[1]), $p[2])), "\[PLACE\] added (\d+)")
    if ($m.Success) { $places += [int]$m.Groups[1].Value }
  }

  Write-Host "on the way"
  Shot "map" "ready" "open Map" 6
  [void](Nav "trip start"); Start-Sleep 25
  Shot "map" "recording" "home;open Map" 5
  Shot "map" "speed" "map speed" 1
  Shot "map" "heading-up" "map map;map up" 4
  Shot "map" "point" ("map north;map place {0:F6} {1:F6}" -f ($la + 0.0012), ($lo - 0.0016)) 5
  Shot "compass" "compass" "open Compass" 2
  Shot "compass" "satellites" "page Compass 1" 2
  Shot "map" "finished" "open Map;map finish" 4

  Write-Host "guidance"
  [void](Nav "gps replay $Replay 1" 4)
  Shot "map" "guidance" "place go $($places[0]);home;open Map" 5
  Shot "map" "arrow" "map arrow" 1
  [void](Nav "nav stop")

  Write-Host "lists"
  Shot "saved" "trips" "page Saved 0" 4
  $demo = @(TripList | Where-Object { $_ -notin $before })
  if (-not $demo) { throw "no demo trip" }
  Shot "saved" "trip" "map trip $(TripBase $demo[0])" 6
  Shot "saved" "places" "page Saved 1" 2
  Shot "saved" "place" "page Map $($places[0])" 5

  Write-Host "Home, starting where the replay is"
  [void](Nav "home"); [void](Nav "open Map" 35)                     # the Map app remembers the position twice a minute
  Open-Nav; Reset-Nav; [void](Wait-NavFor "\[SHELL\] ready" 20); Wait-Nav 15; Close-Nav
  [void](Nav "gps replay $Replay 1" 4)
  Shot "home" "page-1"
  Shot "home" "page-2" "homepage 1" 1

  Write-Host "Connect, Settings"
  [void](Nav "wifi hotspot on" 5)
  Shot "connect" "iphone" "page Connect 0" 3
  Hide "$out\connect\iphone.png" 105 210 270 270 "#c9ced6"                    # the QR code and the password of the hotspot
  Hide "$out\connect\iphone.png" 96 626 270 28 "#182429"
  [void](Nav "wifi hotspot off" 2)
  Shot "settings" "settings" "open Settings"
  $n = @("", "time-zone", "storage", "files", "device", "touch-test")
  foreach ($p in 1, 2, 3, 5) { Shot "settings" $n[$p] "page Settings $p" 2 }
  [void](Nav "wifi off" 3)                                          # this page shows the name of the network
  Shot "settings" $n[4] "page Settings 4" 2
} finally {
  Write-Host "cleaning up"
  [void](Nav "trip stop" 2); [void](Nav "nav stop"); [void](Nav "gps live"); [void](Nav "home")
  $new = @(TripList | Where-Object { $_ -notin $before })
  foreach ($b in ($new | ForEach-Object { TripBase $_ })) { foreach ($e in "gpx", "csv", "json") { [void](Nav "sd rm $b.$e" 1) } }
  foreach ($i in ($places | Sort-Object -Descending)) { [void](Nav "place rm $i") }
  [void](Nav "wifi on" 2)                                           # the setting the device had before
}
Write-Host "done: $out ($($new.Count) demo trips and $($places.Count) demo places deleted)"
