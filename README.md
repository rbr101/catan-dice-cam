# 🎲📷 catan-dice-cam

An ESP32-CAM-based physical dice reader for Catan: points down at a dice
tray, watches for a roll, and reads the pip count off two dice - no button
press needed. Built to feed [smart-catanv2](https://github.com/rbr101/smart-catanv2)
(a WiFi-connected Catan dice/LED board) over HTTP, so an ordinary physical
roll of two six-sided dice drives that board's TFT display and LED tiles
automatically, but it also works standalone via its own web UI.

---

## ✨ Features

- Reads the pip count (1-6) off **two** physical dice from a single overhead
  camera frame
- **Automatic roll detection** - watches for motion (the dice being thrown)
  followed by stillness (they've landed), then reads on its own; no button
  needed, though a manual "Read dice" button is also available
- Multi-sample voting: takes several captures per read and only trusts a
  result once they agree, automatically retrying a fresh round otherwise
- Adaptive (local-mean) thresholding + a shape filter + morphological
  closing, tuned to hold up against an uneven/textured background rather
  than needing a single fixed brightness cutoff (see
  [How detection works](#-how-detection-works))
- Web UI: live camera view, WiFi setup (self-service access point, no
  hardcoded credentials needed), live detection tuning (no reflash), and a
  configurable **API endpoint** that every completed reading is POSTed to -
  built for [smart-catanv2](https://github.com/rbr101/smart-catanv2)'s
  `/setDice` endpoint, but usable for anything that accepts `dice1`/`dice2`
  query parameters
- Onboard flash LED driven via PWM for consistent, tunable lighting
- All tuning (thresholds, exposure, LED brightness, the API endpoint) is
  persisted to flash, so it survives a power cycle
- Serial commands for calibration without needing the web UI at all

---

## 🧰 Hardware

| Component | Notes |
|---|---|
| AI-Thinker ESP32-CAM board | OV2640 or OV3660 sensor - both auto-detected |
| External FTDI/USB-TTL adapter | Needed for flashing - this board has no onboard USB. 5V, RX/TX **crossed**, `GPIO0` to `GND` during upload only |
| 5V power supply | Via the FTDI adapter for casual use, or a separate 5V supply for permanent mounting |
| A way to mount it looking straight down at the dice-landing area | See [Mounting](#-mounting) |

The onboard white flash LED (GPIO4, shared with the unused SD_D1 pin) is
used for lighting - no extra LED needed.

---

## 💻 Getting Started

### Requirements

- [PlatformIO](https://platformio.org/) (VS Code extension or CLI)
- No credentials file needed - WiFi is set up entirely from the web UI (see
  below), same self-service approach as smart-catanv2.

### Flashing

AI-Thinker ESP32-CAM boards need a manual bootloader dance every time:

1. Connect the FTDI adapter (5V, RX/TX crossed) and bridge `GPIO0` to `GND`.
2. Reset the board (power-cycle or the RESET button, if fitted).
3. Upload:

   ```bash
   pio run -e esp32cam -t upload --upload-port /dev/cu.usbserial-XXXXX
   ```

4. Remove the `GPIO0`-to-`GND` bridge and reset again to boot the new
   firmware normally.

### Updating over WiFi

After one serial flash, later updates can go over WiFi:

1. Copy `ota_secrets.ini.example` to `ota_secrets.ini` (gitignored) and set
   your own password (letters and digits only). Without one, OTA is disabled.
2. Flash once over serial as described above. This also installs the
   partition table with the two app slots OTA needs; saved WiFi and tuning
   settings are kept.
3. From then on, with the board awake and on the same network:

   ```bash
   pio run -e esp32cam_ota -t upload
   ```

In Battery mode, wake the board with the touch button
and keep the web page open so it stays awake. An interrupted upload leaves
the current firmware in place. To change the password, flash over serial.

### First boot - connecting it to WiFi

Just like smart-catanv2, there's no hardcoded network. On boot the board
tries any previously-saved WiFi network; if that fails (or nothing's saved
yet), it opens its own open access point called **`catan-dice-eye`**. Join
it from a phone or laptop, then either follow the captive-portal prompt or
visit `http://192.168.4.1/` directly. From the page that opens, tap
**Setup**, scan, pick your real network, and connect - the board saves it
and drops the setup AP. From then on it's reachable at
`http://catan-dice-eye.local/`.

### Mounting

Point the camera straight down at the spot where dice land, close enough
that each die is a reasonably large part of the frame but with the whole
landing area still in view. Use the **Tuning** panel's live camera view plus
the "blobs found" count in a "Read dice" result to sanity-check the framing
and adjust `adaptiveRadius`/`adaptiveOffset` for your specific distance and
lighting (see [Tuning](#tuning-panel) below) - the defaults were tuned for
one particular rig and will very likely need re-tuning for a different
camera height, tray surface, or lighting setup.

---

## 🌐 Web UI Guide

Everything below lives at `http://catan-dice-eye.local/` (or the setup AP's
`http://192.168.4.1/`).

- **Photo** - the page shows the photo the last reading was based on, whether
  that was an automatic or a manual read.
- **Show live camera** - swaps the photo for the live MJPEG stream. Off by
  default: streaming competes with the camera/WiFi hardware for bandwidth, so
  turn it off again when you're done aiming or tuning.
- **Samples** - how many captures a single "Read dice" press (or an
  auto-detected roll) votes across before returning a result (1-15).
- **Read dice** - triggers a manual read right now, using the current
  Samples count.
- **Auto-detect rolls** - toggles the background motion-watcher (see
  [How detection works](#-how-detection-works)) on/off, e.g. to pause it
  while fiddling with the camera or doing a manual test.
- **Setup** - board settings and WiFi:
  - **API endpoint** - see [Reporting results elsewhere](#-reporting-results-elsewhere).
  - **Auto-detect check interval** - how often the motion-watcher checks the
    camera. Lower notices a roll sooner but loads the camera and WiFi more.
  - **LED brightness** - the onboard flash LED's PWM brightness (0-255). The
    LED is left on continuously (not flashed per-read) so the auto-detect
    watcher and the actual pip reads always see the same lighting; full
    brightness this close to a glossy die can overexpose/wash out the
    contrast, so this is usually turned down rather than left maxed out.
  - **WiFi** - shows current connection status, lets you scan for and connect
    to a network (see [First boot](#first-boot---connecting-it-to-wifi)).
- **Tuning** - live detection/lighting tuning, applied immediately with no
  reflash:
  - **Adaptive offset** - how much darker (or lighter) than its local
    surroundings a pixel must be to count as part of a pip. Lower catches
    fainter pips but is more sensitive to background noise/texture; higher
    is stricter.
  - **Adaptive radius** - the size (in pixels) of the "local surroundings"
    window used above. Must stay comfortably smaller than a single die face,
    or the window bleeds past the die's edge into the background and washes
    out the contrast it's trying to measure.
  - **Min/max pip area** - blobs smaller or larger than this (in pixels) are
    ignored.
  - **Die size** - the width of one die in the camera image, in pixels. Used
    to tell one die from two, so set it again if the camera height changes.
  - **Exposure** - the camera sensor's fixed exposure value (0-1200; exposure
    is deliberately *not* auto/adaptive, so brightness stays consistent
    frame to frame, which the thresholding depends on).

The result of a read (manual or automatic) is shown as e.g. `4 + 6 = 10
(5/5 agreed)`. If the captures disagree too much it shows `Not sure: 4 + 6
(only 12/25 agreed, not sent)`, and if the dice can't be read at all, `No clear
reading (die1: ?, die2: 3, 2 blobs)`. Neither of those is reported to the API
endpoint.

---

## 🔌 HTTP API Reference

All endpoints are plain `GET` requests, returning `application/json` unless
noted.

| Endpoint | Description |
|---|---|
| `GET /read?samples=<1-15>` | Triggers a voted read right now and returns it. Also updates the shared "latest result" state (see `/latest`). |
| `GET /latest` | The most recent completed reading (manual or automatic), with an incrementing `seq` - poll this to pick up automatic reads without triggering one yourself. |
| `GET /photo` | JPEG of the last reading's camera frame; 404 if nothing has been read since boot. |
| `GET /autodetect?enabled=1\|0` | Enable/disable the background roll-detection watcher. |
| `GET /tuning?adaptiveOffset=&adaptiveRadius=&minBlobArea=&maxBlobArea=&dieSize=&exposure=&ledBrightness=&apiEndpoint=` | Get (no args) or set any subset of the tuning values in [Tuning](#tuning-panel) above; persists to flash. |
| `GET /wifi/status` | `{connected, ssid, ip, mac, apActive}` |
| `GET /wifi/scan` | JSON array of `{ssid, rssi, secure}` for nearby networks. |
| `GET /wifi/connect?ssid=&password=` | Join a network; saves it on success. |
| `GET /stream` | MJPEG video stream, served on **port 81** (not 80) so it can't block the other endpoints - the web UI's "Show live camera" toggle points an `<img>` at `http://<host>:81/stream`. |

`/read`'s (and `/latest`'s) JSON response:

```json
{
  "valid": true,
  "die1Valid": true, "die1PipCount": 4,
  "die2Valid": true, "die2PipCount": 6,
  "total": 10,
  "blobsFound": 10,
  "threshold": 30,
  "samples": 5, "agreeingSamples": 5
}
```

---

## 🔗 Reporting results elsewhere

The **API endpoint** setting (Setup panel, or `GET /tuning?apiEndpoint=...`)
is a URL that every *valid* completed reading (manual or automatic) is
GET-requested against, with the actual dice values substituted in. It
defaults to:

```
http://smartcatan.local/setDice?dice1=6&dice2=2
```

matching [smart-catanv2](https://github.com/rbr101/smart-catanv2)'s
`/setDice` endpoint, which takes those two values and drives its own TFT
dice display, LED board, and Home Assistant webhook from them - the same as
pressing its physical roll button. The `dice1=`/`dice2=` values already in
the URL are what get replaced with the real reading before each request (so
e.g. `dice1=6&dice2=2` becomes `dice1=4&dice2=1`); anything else in the URL
(another query parameter, a different host/path entirely) is left as-is, so
this also works for any other endpoint that takes `dice1`/`dice2` query
parameters, not just smart-catanv2's.

---

## 🧠 How detection works

1. **Capture**: a single grayscale QVGA (320×240) frame from the camera,
   with a fixed (non-auto) exposure so brightness stays consistent between
   frames.
2. **Adaptive thresholding**: rather than one global brightness cutoff for
   the whole frame (which falls apart once the region of interest is wide
   enough to include background/table alongside the dice), each pixel is
   compared to the *local* average brightness around it (a fast separable
   box blur at a radius smaller than a single die face) - a pixel counts as
   part of a pip only if it's meaningfully darker (or lighter) than its own
   immediate surroundings.
3. **Morphological closing** (dilate then erode): bridges small gaps within
   a single pip - e.g. a specular highlight on a glossy pip can otherwise
   split it into two separate blobs and get double-counted.
4. **Connected-component labeling** finds each candidate pip blob, then a
   shape filter (area range, aspect ratio, "extent"/fill-ratio) rejects
   anything that isn't round enough to plausibly be a pip - shadows, texture
   noise, and gradient edges tend to fail this. So do pips on the side of a
   die near the edge of the frame, which look flattened from above.
5. **2-cluster split**: all accepted blobs across the whole region of
   interest are split into two spatial clusters (a small fixed-iteration
   k-means, seeded from the two mutually farthest-apart blobs) - one per
   die - so both dice can be read from a single wide frame rather than
   needing a separate crop per die. The leftmost cluster is reported as
   die1, the rightmost as die2.
6. **Plausibility check**: each cluster has to look like one complete die
   face - 1 to 6 pips, spaced as on one face, and point-symmetric around
   their center. Pips visible on the side of a die near the edge of the
   frame are left out. If all pips fit on a single face,
   only one die is in view and the read is rejected instead of being split
   into two dice.
7. **Voting**: a single capture can occasionally misread (a reflection, the
   die still settling, a moment of camera/WiFi contention), so a "read"
   takes several captures and trusts a round in which they all agree. After
   five rounds without one, the most common result only counts if at least
   2/3 of all captures agree on it; otherwise the read is rejected.
8. **Roll detection** (for the automatic mode): a lightweight frame-to-frame
   difference check runs continuously (once a second by default, deliberately
   throttled to avoid destabilizing the camera/WiFi radio the same way an
   unthrottled live stream would) - once it sees a burst of change (the dice
   being thrown) followed by a couple of quiet checks in a row (they've
   settled), it automatically runs a voted read. If the dice still lie exactly
   where they did at the last reported roll (a hand or shadow passed by, or
   the board woke up in Battery mode), it isn't reported again.

All of the pipeline's tunable parameters (adaptive offset/radius, blob area
range, shape thresholds, exposure, LED brightness) are exposed through the
Tuning panel and/or the serial commands below, since the right values depend
entirely on your specific camera height, lighting, and dice size.

---

## 🖥️ Serial Commands

Connect at 115200 baud. Mainly useful for calibration without a browser
handy, or for debugging the raw camera image.

| Command | Description |
|---|---|
| `r` | Trigger a single (unvoted) read and print the result. |
| `t` | Print the current tuning values (ROI, adaptive offset/radius, blob area range). |
| `c` | ASCII-art view of the actual adaptive foreground mask for the last capture - what the pipeline sees as "pip" vs. "background". |
| `g` | Raw grayscale ASCII-art view of the last capture (a 10-level brightness ramp) - useful for checking exposure/framing. |
| `f` | Full-frame grayscale view with the region-of-interest outlined, for checking the crop. |
| `eNNN` | Set exposure (0-1200), e.g. `e50`. |
| `aNNN` | Set the adaptive threshold offset, e.g. `a15`. |
| `dNNN` | Set the adaptive threshold radius, e.g. `d8`. |
| `lNNN` | Set the flash LED brightness (0-255), e.g. `l180`. |

---

## ⚖️ License

No license file yet - treat as all-rights-reserved until one's added.
