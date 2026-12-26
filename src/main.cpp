// Catan dice-eye: reads the pip count off a physical die using an
// AI-Thinker ESP32-CAM (OV3660 or OV2640) pointed down into the roll box.
//
// This first pass focuses purely on the detection pipeline - capture,
// threshold, count pips - and drives it from the Serial monitor so it can
// be tuned against the real camera/lighting before wiring it into the
// rest of the smart-catanv2 board (e.g. reporting the result over WiFi).
//
// Usage: open the serial monitor at 115200 baud, place a die under the
// camera, and send 'r' (+ Enter) to trigger a read. Sends 't' to print
// the current tuning constants, 'c' to print a compact ASCII-art view of
// the last thresholded ROI (handy for checking the crop/threshold by eye
// without pulling images off the board).

#include <Arduino.h>
#include "esp_camera.h"
#include "img_converters.h"
#include "camera_pins.h"
#include "die_reader.h"
#include "dice_capture.h"
#include "wifi_manager.h"
#include "web_server.h"
#include "ota_update.h"
#include <esp_heap_caps.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <esp_sleep.h>

// Capacitive touch button (a plain digital-output module, e.g. TTP223 -
// not the ESP32's native touch-sensing peripheral), used only as the deep
// sleep wake source in Battery mode (see BatteryMode below). Must be an
// RTC-capable GPIO for esp_sleep_enable_ext0_wakeup() to work on it.
#define BATTERY_WAKE_GPIO 14

static uint8_t *lastGrayFrame = nullptr; // ROI-local copy, kept for the 'c'/'g' debug dumps
static uint16_t lastFrameW = 0, lastFrameH = 0;

static uint8_t *lastFullFrame = nullptr; // whole-frame copy, for the 'f' command (checking ROI placement)
static uint16_t lastFullW = 0, lastFullH = 0;

// Flash LED driven via PWM rather than a plain digitalWrite, so its
// brightness is tunable - at full brightness this close to a glossy white
// die, it can overexpose/bloom out exactly the contrast the detection
// pipeline depends on (see the 'l' serial command and the web Tuning
// panel). Channel/timer chosen well away from LEDC_CHANNEL_0/TIMER_0,
// which the camera driver itself uses for XCLK generation (see
// initCamera() below).
// Frequency needs to be well above the camera's row-readout rate, not
// just above human flicker perception - at the original 5kHz (200us
// period), the PWM period was comparable to a single row's readout time,
// so different rows sampled different phases of the LED's on/off cycle
// and showed up as static horizontal stripes across every frame whenever
// the LED was below 100% brightness. 40kHz keeps the period short enough
// that every row integrates over many full PWM cycles instead.
#define LED_PWM_CHANNEL 7
#define LED_PWM_FREQ_HZ 40000
#define LED_PWM_RESOLUTION_BITS 8

uint8_t ledBrightness = 255;

void setLedBrightness(uint8_t value)
{
  ledBrightness = value;
  ledcWrite(LED_PWM_CHANNEL, ledBrightness);
}

// Where a completed reading gets reported to - e.g. smart-catanv2's
// /setDice endpoint (see that project's README), which takes the roll
// result and drives its own TFT dice display + LED board from it. The
// literal "dice1="/"dice2=" values already in this string are what get
// substituted with the actual reading before each request (see
// replaceQueryParam()/postDiceResult() below), so any other query params
// a user adds (e.g. an auth token) survive untouched.
String apiEndpoint = "http://smartcatan.local/setDice?dice1=6&dice2=2";

// Default sample count for a voted read - used both by the web UI's manual
// "Read dice" button (when it doesn't override via /read?samples=) and by
// the automatic roll-detection watcher (rollWatchLoop(), which used to
// have its own separate hardcoded count - now unified with this one, so
// "Samples" on the web page actually controls both paths and survives a
// page refresh).
uint8_t readSamples = 5;

// How often the roll-detection watcher (rollWatchLoop() below) checks the
// camera for motion, in milliseconds (e.g. 1000 = 1fps). This watcher runs
// continuously and unconditionally in the background, so lower values
// notice a roll sooner but add more chronic camera/WiFi radio load; higher
// values are lighter but slower to react.
uint16_t watchIntervalMs = 1000;

// Battery mode: instead of staying awake and watching continuously, the
// board watches for a roll like normal but then deep-sleeps as soon as one
// is detected and reported (or after BatteryMode::IDLE_TIMEOUT_MS with no
// roll), waking again only when the touch button on BATTERY_WAKE_GPIO is
// pressed - see batteryModeLoop() below.
bool batteryModeEnabled = false;

void setBatteryModeEnabled(bool enabled)
{
  batteryModeEnabled = enabled;
  if (enabled)
    rollWatchEnabled = true; // battery mode relies entirely on the roll watcher to catch a roll during its brief awake window
}

// Persists adaptiveOffset/adaptiveRadius/exposure/ledBrightness/
// apiEndpoint/readSamples/watchIntervalMs/batteryModeEnabled across power
// cycles - the values above/in DieReaderConfig (die_reader.cpp) and the
// compiled-in default in initCamera() below are just what a never-tuned
// board starts from; whatever's actually been dialed in via the web UI's
// Tuning panel (or the 'a'/'d'/'e'/'l' serial commands) overrides them on
// every boot after the first save.
static Preferences tuningPrefs;

static void loadTuningConfig()
{
  tuningPrefs.begin("tuning", true); // read-only
  DieReaderConfig::adaptiveOffset = tuningPrefs.getUChar("offset", DieReaderConfig::adaptiveOffset);
  DieReaderConfig::adaptiveRadius = tuningPrefs.getUChar("radius", DieReaderConfig::adaptiveRadius);
  DieReaderConfig::minBlobArea = tuningPrefs.getUShort("minArea", DieReaderConfig::minBlobArea);
  DieReaderConfig::maxBlobArea = tuningPrefs.getUShort("maxArea", DieReaderConfig::maxBlobArea);
  DieReaderConfig::dieSize = tuningPrefs.getUChar("dieSize", DieReaderConfig::dieSize);
  int exposure = tuningPrefs.getInt("exposure", 20);
  // Only records the brightness here - deliberately NOT applied yet (no
  // ledcWrite) via setLedBrightness(). The LED turning on is the visible
  // signal that the board is actually ready to detect, so it's held off
  // until the very end of setup(), once WiFi/the web server are up too -
  // see setLedBrightness(ledBrightness) there.
  ledBrightness = tuningPrefs.getUChar("ledBrightness", ledBrightness);
  apiEndpoint = tuningPrefs.getString("apiEndpoint", apiEndpoint);
  readSamples = tuningPrefs.getUChar("samples", readSamples);
  watchIntervalMs = tuningPrefs.getUShort("watchMs", watchIntervalMs);
  batteryModeEnabled = tuningPrefs.getBool("batteryMode", batteryModeEnabled);
  tuningPrefs.end();

  sensor_t *sensor = esp_camera_sensor_get();
  if (sensor)
    sensor->set_aec_value(sensor, exposure);
}

void saveTuningConfig()
{
  sensor_t *sensor = esp_camera_sensor_get();
  tuningPrefs.begin("tuning", false); // read-write
  tuningPrefs.putUChar("offset", DieReaderConfig::adaptiveOffset);
  tuningPrefs.putUChar("radius", DieReaderConfig::adaptiveRadius);
  tuningPrefs.putUShort("minArea", DieReaderConfig::minBlobArea);
  tuningPrefs.putUShort("maxArea", DieReaderConfig::maxBlobArea);
  tuningPrefs.putUChar("dieSize", DieReaderConfig::dieSize);
  tuningPrefs.putInt("exposure", sensor ? sensor->status.aec_value : 20);
  tuningPrefs.putString("apiEndpoint", apiEndpoint);
  tuningPrefs.putUChar("ledBrightness", ledBrightness);
  tuningPrefs.putUShort("watchMs", watchIntervalMs);
  tuningPrefs.putBool("batteryMode", batteryModeEnabled);
  tuningPrefs.putUChar("samples", readSamples);
  tuningPrefs.end();
}

// Restores the fields in the web UI's Tuning panel to their compiled-in
// defaults and persists that - called from handleTuning()'s
// GET /tuning?reset=1 (web_server.cpp). Leaves the Setup panel's settings
// (API endpoint, check interval, LED) and the main page's alone. NOTE: these
// literals must stay in sync with DieReaderConfig's initializers
// (die_reader.cpp) and the exposure default in loadTuningConfig().
void resetTuningToDefaults()
{
  DieReaderConfig::adaptiveOffset = 20;
  DieReaderConfig::adaptiveRadius = 6;
  DieReaderConfig::minBlobArea = 20;
  DieReaderConfig::maxBlobArea = 500;
  DieReaderConfig::dieSize = 41;
  sensor_t *sensor = esp_camera_sensor_get();
  if (sensor)
    sensor->set_aec_value(sensor, 20);
  saveTuningConfig();
}

static bool initCamera()
{
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  // Lowered from the usual 20MHz - a well-known mitigation for horizontal
  // stripe/noise artifacts on AI-Thinker ESP32-CAM boards, where the
  // ribbon cable between the sensor and the board is often marginal at
  // full speed. If stripes persist even at 10MHz, that points at the
  // cable/connector itself (reseat it) or the power supply rather than
  // anything fixable in software.
  config.xclk_freq_hz = 10000000;

  // Grayscale, straight out of the sensor: no JPEG decode needed, and the
  // die-reading pipeline works directly on these bytes.
  config.pixel_format = PIXFORMAT_GRAYSCALE;
  config.frame_size = FRAMESIZE_QVGA; // 320x240 - plenty of resolution for pip blobs
  config.fb_location = CAMERA_FB_IN_PSRAM;
  config.fb_count = 1;
  config.grab_mode = CAMERA_GRAB_LATEST;

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK)
  {
    Serial.printf("Camera init failed: 0x%x\n", err);
    return false;
  }

  sensor_t *sensor = esp_camera_sensor_get();
  if (sensor)
  {
    // The first frames came back almost entirely saturated white (AEC/AGC
    // apparently isn't compensating enough for this lighting/lens
    // combination), so force fixed, low exposure/gain instead of relying
    // on auto control - a fixed value also keeps frame-to-frame brightness
    // consistent, which is what Otsu thresholding depends on.
    sensor->set_gain_ctrl(sensor, 0);
    sensor->set_exposure_ctrl(sensor, 0);
    sensor->set_agc_gain(sensor, 0);   // 0-30, lowest gain
    sensor->set_aec_value(sensor, 20); // 0-1200, start low; raise via 'e' command if too dark
    sensor->set_brightness(sensor, 0);
    sensor->set_contrast(sensor, 1);
  }
  return true;
}

static void printReading(const TwoDiceReading &r)
{
  Serial.printf("threshold=%u  blobsFound=%u  valid=%s", r.threshold, r.blobsFound, r.valid ? "yes" : "no");
  if (r.die1.valid)
    Serial.printf("  die1=%u", r.die1.pipCount);
  else
    Serial.printf("  die1=?(%u)", r.die1.pipCount);
  if (r.die2.valid)
    Serial.printf("  die2=%u", r.die2.pipCount);
  else
    Serial.printf("  die2=?(%u)", r.die2.pipCount);
  Serial.println();
  for (uint8_t i = 0; i < r.blobsFound && i < MAX_PIP_BLOBS; i++)
  {
    Serial.printf("  blob %u: x=%u y=%u area=%u\n", i, r.blobs[i].x, r.blobs[i].y, r.blobs[i].area);
  }
}

TwoDiceReading captureAndRead()
{
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb)
  {
    Serial.println("Capture failed");
    TwoDiceReading empty = {};
    return empty;
  }

  TwoDiceReading reading = readTwoDiceFromGrayscale(fb->buf, fb->width, fb->height, fb->width);

  // Keep a copy of the whole frame too, so 'f' can show where the ROI
  // rectangle actually falls in the camera's full field of view. On
  // PSRAM, not the small internal heap - that's also shared with the
  // WiFi/TCP stack, and these buffers (76KB+) are sizeable enough to
  // starve it while a web client is connected.
  if (lastFullFrame == nullptr || lastFullW != fb->width || lastFullH != fb->height)
  {
    heap_caps_free(lastFullFrame);
    lastFullFrame = (uint8_t *)heap_caps_malloc((size_t)fb->width * fb->height, MALLOC_CAP_SPIRAM);
    lastFullW = fb->width;
    lastFullH = fb->height;
  }
  if (lastFullFrame)
    memcpy(lastFullFrame, fb->buf, (size_t)fb->width * fb->height);

  // Keep a copy of just the ROI so the 'c' command can render it without
  // holding the camera driver's own framebuffer open.
  using namespace DieReaderConfig;
  if (lastGrayFrame == nullptr || lastFrameW != roiW || lastFrameH != roiH)
  {
    heap_caps_free(lastGrayFrame);
    lastGrayFrame = (uint8_t *)heap_caps_malloc((size_t)roiW * roiH, MALLOC_CAP_SPIRAM);
    lastFrameW = roiW;
    lastFrameH = roiH;
  }
  if (lastGrayFrame)
  {
    for (uint16_t row = 0; row < roiH; row++)
    {
      memcpy(lastGrayFrame + (size_t)row * roiW,
             fb->buf + (size_t)(roiY + row) * fb->width + roiX,
             roiW);
    }
  }

  esp_camera_fb_return(fb);
  return reading;
}

// Reads both dice from several captures and only returns a valid result when
// they agree. A single capture can misread (a reflection, a die still
// settling), so this runs rounds of `samples` captures:
//  - a round where every capture agrees is trusted immediately;
//  - otherwise, after MAX_ROUNDS, the most common result over all captures
//    is trusted only if at least 2/3 of them agree on it.
// Anything less comes back with valid=false, so a guess is never reported to
// apiEndpoint. Votes are on the (die1,die2) pair as a unit: agreement on just
// one die isn't good enough.
//
// The flash LED is left on permanently (see setup()) rather than toggled
// here, so these captures match the roll-watcher's and need no settle delay.
TwoDiceReading readDiceVoted(int samples)
{
  const int MAX_ROUNDS = 5;
  uint8_t votes[67] = {0}; // keyed as die1*10+die2, over all rounds
  uint8_t captures = 0;
  TwoDiceReading last = {};

  for (int round = 0; round < MAX_ROUNDS; round++)
  {
    uint8_t roundKey = 0;
    bool unanimous = true;
    for (int i = 0; i < samples; i++)
    {
      if (captures > 0)
        delay(50); // small gap so each capture is a genuinely fresh frame, not the same one twice
      last = captureAndRead();
      captures++;
      uint8_t key = last.valid ? last.die1.pipCount * 10 + last.die2.pipCount : 0;
      if (key != 0)
        votes[key]++;
      if (i == 0)
        roundKey = key;
      if (key == 0 || key != roundKey)
        unanimous = false;
    }
    if (unanimous)
    {
      last.samples = (uint8_t)samples;
      last.agreeingSamples = (uint8_t)samples;
      return last;
    }
  }

  uint8_t bestKey = 0, bestVotes = 0;
  for (uint8_t key = 11; key <= 66; key++)
  {
    if (votes[key] > bestVotes)
    {
      bestVotes = votes[key];
      bestKey = key;
    }
  }

  TwoDiceReading result = last; // carries over blobs etc. from the last capture, for debugging
  result.samples = captures;
  result.agreeingSamples = bestVotes;
  result.valid = bestVotes * 3 >= captures * 2;
  if (bestVotes > 0)
  {
    result.die1 = {true, (uint8_t)(bestKey / 10)};
    result.die2 = {true, (uint8_t)(bestKey % 10)};
  }
  return result;
}

bool encodeLastFrame(uint8_t **jpg, size_t *len)
{
  return lastFullFrame && fmt2jpg(lastFullFrame, (size_t)lastFullW * lastFullH, lastFullW, lastFullH,
                                  PIXFORMAT_GRAYSCALE, 80, jpg, len);
}

TwoDiceReading lastAutoReading = {};
uint32_t autoReadingSeq = 0;

// The last roll reported to apiEndpoint, to recognize dice that are still
// lying there. In RTC memory so it survives battery mode's deep sleep (not a
// power cycle). A plain struct on purpose: a type with a constructor could
// be re-initialized on every wake.
struct ReportedRoll
{
  uint8_t die1, die2; // 0 = nothing reported yet
  uint8_t blobCount;
  DieBlob blobs[MAX_PIP_BLOBS];
};
RTC_DATA_ATTR static ReportedRoll reportedRoll;
bool rollWatchEnabled = true;

// Replaces the value of a `key=` query parameter in a URL string with a
// new integer, e.g. replaceQueryParam("...?dice1=6&dice2=2", "dice1", 4)
// -> "...?dice1=4&dice2=2". Assumes `key=` is already present (callers
// check that via buildDiceUrl() below before using this).
static String replaceQueryParam(const String &url, const char *key, int value)
{
  String keyEq = String(key) + "=";
  int idx = url.indexOf(keyEq);
  int valueStart = idx + keyEq.length();
  int valueEnd = valueStart;
  while (valueEnd < (int)url.length() && isDigit(url[valueEnd]))
    valueEnd++;
  return url.substring(0, valueStart) + String(value) + url.substring(valueEnd);
}

// Builds the actual request URL from the configured apiEndpoint plus a
// reading:
//  - If the endpoint already has "dice1=" in it (e.g. the default example
//    "http://smartcatan.local/setDice?dice1=6&dice2=2"), the values are
//    substituted in place, leaving everything else (host, path, any other
//    query params) untouched.
//  - Otherwise, a bare host with no path at all (e.g. just
//    "http://smartcatan.local") gets "/setDice" appended, matching
//    smart-catanv2's endpoint - so the setting can be as short as the host
//    and still resolve to a working request. A host that already has its
//    own path (a custom endpoint) is left alone; only the query params get
//    added.
static String buildDiceUrl(const String &endpoint, uint8_t die1, uint8_t die2)
{
  String url = endpoint;

  if (url.indexOf("dice1=") >= 0)
  {
    url = replaceQueryParam(url, "dice1", die1);
    url = replaceQueryParam(url, "dice2", die2);
    return url;
  }

  int schemeEnd = url.indexOf("://");
  int pathStart = url.indexOf('/', schemeEnd >= 0 ? schemeEnd + 3 : 0);
  bool hasPath = pathStart >= 0 && pathStart < (int)url.length() - 1;

  if (!hasPath)
  {
    if (pathStart >= 0) // bare trailing slash, e.g. "http://smartcatan.local/"
      url.remove(url.length() - 1);
    url += "/setDice";
  }

  String sep = url.indexOf('?') >= 0 ? "&" : "?";
  url += sep + "dice1=" + String(die1) + "&dice2=" + String(die2);
  return url;
}

// Reports a completed reading to apiEndpoint (see the web Setup panel) -
// e.g. smart-catanv2's /setDice endpoint, which drives its own TFT dice
// display and LED board from these values. Blocking (a plain GET), but
// capped with a short timeout so an unreachable endpoint can't stall the
// board for long.
static void postDiceResult(uint8_t die1, uint8_t die2)
{
  if (apiEndpoint.length() == 0)
    return;

  String url = buildDiceUrl(apiEndpoint, die1, die2);

  HTTPClient http;
  http.setTimeout(4000);
  if (!http.begin(url))
  {
    Serial.println("[postDiceResult] failed to start request (bad URL?)");
    return;
  }
  int code = http.GET();
  Serial.printf("[postDiceResult] GET %s -> %d\n", url.c_str(), code);
  http.end();
}

void publishReading(const TwoDiceReading &r)
{
  lastAutoReading = r;
  autoReadingSeq++;
  if (!r.valid)
    return;
  reportedRoll.die1 = r.die1.pipCount;
  reportedRoll.die2 = r.die2.pipCount;
  reportedRoll.blobCount = r.blobsFound;
  memcpy(reportedRoll.blobs, r.blobs, sizeof(reportedRoll.blobs));
  postDiceResult(r.die1.pipCount, r.die2.pipCount);
}

// Roll detection: watches consecutive ROI frames for change (the dice being
// picked up/thrown) followed by several quiet checks in a row (they've
// landed and stopped moving), then automatically runs the same voted read a
// manual button press would. Deliberately a plain frame-difference check
// rather than a second copy of the pip pipeline - cheap enough to run a few
// times a second.
namespace RollWatch
{
  enum State { IDLE, MOTION };
  static State state = IDLE;
  static uint8_t *prevRoi = nullptr; // ROI at the previous check
  static size_t roiSize = 0;
  static uint32_t lastCheckMs = 0;
  static uint8_t stillStreak = 0;

  const uint8_t PIXEL_DELTA_THRESHOLD = 25; // per-pixel gray delta to count as "changed"
  const uint8_t REQUIRED_STILL_CHECKS = 2;  // consecutive quiet checks before trusting the dice have settled
  // Motion = more than 1/400th of the ROI changed (165 px at 300x220). White
  // dice on a light tray barely stand out: measured on real frames, one die
  // appearing changes as few as ~290 px, while a still scene changes < 5.
  const uint16_t MOTION_ROI_DIVISOR = 400;

  static bool differs(const uint8_t *a, const uint8_t *b, size_t size)
  {
    uint32_t changed = 0;
    for (size_t i = 0; i < size; i++)
      if (abs((int)a[i] - b[i]) > PIXEL_DELTA_THRESHOLD)
        changed++;
    return changed > size / MOTION_ROI_DIVISOR;
  }

  // Whether these are the already reported dice, still lying in the same
  // place: a hand or shadow passing by, or waking from deep sleep, triggers a
  // read but isn't a new roll. Compares pip positions, which unlike raw
  // pixels don't change with the light.
  static bool alreadyReported(const TwoDiceReading &r)
  {
    if (!r.valid || r.die1.pipCount != reportedRoll.die1 || r.die2.pipCount != reportedRoll.die2)
      return false;
    const int MAX_SHIFT = 3; // pixels
    uint8_t matches = 0;
    for (uint8_t i = 0; i < r.blobsFound; i++)
      for (uint8_t j = 0; j < reportedRoll.blobCount; j++)
        if (abs((int)r.blobs[i].x - reportedRoll.blobs[j].x) <= MAX_SHIFT && abs((int)r.blobs[i].y - reportedRoll.blobs[j].y) <= MAX_SHIFT)
        {
          matches++;
          break;
        }
    return matches >= r.die1.pipCount + r.die2.pipCount; // blobs can also include pips on the side of a die
  }
}

void rollWatchLoop()
{
  using namespace RollWatch;
  if (!rollWatchEnabled)
    return;

  uint32_t now = millis();
  if (now - lastCheckMs < watchIntervalMs)
    return;
  lastCheckMs = now;

  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb)
    return;

  using namespace DieReaderConfig;
  uint16_t rw = roiW, rh = roiH;
  if (roiX + rw > fb->width)
    rw = fb->width - roiX;
  if (roiY + rh > fb->height)
    rh = fb->height - roiY;
  size_t size = (size_t)rw * rh;

  static uint8_t *curRoi = nullptr;
  bool firstFrame = (roiSize != size);
  if (firstFrame)
  {
    heap_caps_free(curRoi);
    heap_caps_free(prevRoi);
    curRoi = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    prevRoi = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    roiSize = (curRoi && prevRoi) ? size : 0; // 0 = retry next time
  }
  if (roiSize == 0)
  {
    esp_camera_fb_return(fb);
    return;
  }

  for (uint16_t row = 0; row < rh; row++)
    memcpy(curRoi + (size_t)row * rw, fb->buf + (size_t)(roiY + row) * fb->width + roiX, rw);
  esp_camera_fb_return(fb);

  bool motionNow = !firstFrame && differs(curRoi, prevRoi, size);
  std::swap(curRoi, prevRoi); // rolling baseline - prevRoi is now this frame
  if (firstFrame)
    return; // nothing to compare against yet

  if (motionNow)
  {
    state = MOTION;
    stillStreak = 0;
    return;
  }

  if (state != MOTION)
    return; // quiet, but nothing was ever thrown - stay idle

  stillStreak++;
  if (stillStreak < REQUIRED_STILL_CHECKS)
    return;

  state = IDLE;
  stillStreak = 0;

  Serial.println("Roll detected settling - auto-reading dice...");
  TwoDiceReading reading = readDiceVoted(readSamples); // same sample count as a manual read, so "Samples" on the web page controls both consistently
  printReading(reading);
  if (alreadyReported(reading))
    Serial.println("Same dice in the same place - not reporting this roll again");
  else
    publishReading(reading);
  // prevRoi deliberately stays the pre-read frame, so dice picked up during
  // the read still register as motion on the next check.
}

// Battery mode: rather than watching continuously forever, go back to deep
// sleep as soon as a roll has been detected and reported, or after
// IDLE_TIMEOUT_MS of watching with no roll at all (an accidental button
// press, or a die that never actually got thrown) - woken again only by
// the touch button on BATTERY_WAKE_GPIO. WiFi/the web server/the roll
// watcher all keep running completely normally in the meantime, so the
// web UI (including turning battery mode back off) stays reachable for
// as long as the board is awake.
namespace BatteryMode
{
  static bool armed = false;          // true once we've recorded a baseline to compare autoReadingSeq against
  static uint32_t awakeStartMs = 0;   // fixed at the start of this awake session, for the minimum-awake guarantee below
  static uint32_t lastActivityMs = 0; // bumped by noteWebActivity() below, so an open web page holds off sleep
  static uint32_t baselineSeq = 0;
  const uint32_t IDLE_TIMEOUT_MS = 60000; // give up and sleep after a minute with no roll AND no web activity
  const uint32_t MIN_AWAKE_MS = 15000;    // stay awake (LED on) at least this long after waking, even if a roll is read+reported sooner
}

// Called from web_server.cpp whenever a request suggests someone actually
// has the web UI open right now (polling /latest, or using the Tuning
// panel) - resets battery mode's idle timer, so the board won't fall
// asleep out from under someone mid-interaction (that would otherwise make
// the page look broken: LED off, camera unreachable, and no way to react
// until the touch button is pressed again).
void noteWebActivity()
{
  BatteryMode::lastActivityMs = millis();
}

void batteryModeLoop()
{
  using namespace BatteryMode;
  if (!batteryModeEnabled)
  {
    armed = false; // re-arm next time battery mode is turned on, using a fresh baseline
    return;
  }

  if (!armed)
  {
    awakeStartMs = millis();
    lastActivityMs = awakeStartMs;
    baselineSeq = autoReadingSeq;
    armed = true;
    return;
  }

  if (millis() - awakeStartMs < MIN_AWAKE_MS)
    return; // always stay awake (LED on) at least this long, regardless of a roll or idle timeout

  bool gotNewReading = (autoReadingSeq != baselineSeq) && lastAutoReading.valid;
  bool idleTimedOut = (millis() - lastActivityMs) > IDLE_TIMEOUT_MS;
  if ((!gotNewReading && !idleTimedOut) || webStreamActive()) // don't cut off someone watching the camera
    return;

  Serial.println(gotNewReading
                      ? "[battery mode] roll detected and reported - going to sleep"
                      : "[battery mode] idle timeout - going to sleep");

  setLedBrightness(0); // "de led weer doven" - RAM-only, doesn't touch the persisted brightness setting
  delay(50);            // let the serial line/LED change actually flush before power-down

  esp_sleep_enable_ext0_wakeup((gpio_num_t)BATTERY_WAKE_GPIO, 1); // wake when the touch button reads HIGH
  esp_deep_sleep_start();                                        // never returns - next wake re-runs setup()
}

// Coarse ASCII-art dump of the last ROI (downsampled) so you can sanity
// check the crop/threshold from just the serial monitor - '#' where the
// pipeline saw a pip pixel, '.' otherwise. Runs the actual adaptive
// foreground mask (see computeForegroundMask() in die_reader.cpp) on the
// last captured ROI, so this matches exactly what the algorithm saw.
static void printAsciiDebug()
{
  if (!lastGrayFrame)
  {
    Serial.println("No frame captured yet - send 'r' first");
    return;
  }
  using namespace DieReaderConfig;
  uint8_t *mask = (uint8_t *)heap_caps_malloc((size_t)lastFrameW * lastFrameH, MALLOC_CAP_SPIRAM);
  if (!mask)
  {
    Serial.println("Out of memory building debug mask");
    return;
  }
  computeForegroundMask(lastGrayFrame, lastFrameW, lastFrameH, mask);
  Serial.printf("(adaptiveRadius=%u adaptiveOffset=%u)\n", adaptiveRadius, adaptiveOffset);
  const int cols = 64, rows = 32;
  for (int r = 0; r < rows; r++)
  {
    int srcY = r * lastFrameH / rows;
    for (int c = 0; c < cols; c++)
    {
      int srcX = c * lastFrameW / cols;
      Serial.print(mask[(size_t)srcY * lastFrameW + srcX] ? '#' : '.');
    }
    Serial.println();
  }
  heap_caps_free(mask);
}

// Raw-brightness ASCII dump (not thresholded) - a 10-level ramp from dark
// to light, so you can tell "ROI is pointed at the wrong spot" apart from
// "ROI is right but the threshold is off" at a glance.
static void printGrayscaleDebug()
{
  if (!lastGrayFrame)
  {
    Serial.println("No frame captured yet - send 'r' first");
    return;
  }
  static const char ramp[] = " .:-=+*#%@";
  const int rampLen = sizeof(ramp) - 1;
  const int cols = 64, rows = 32;
  for (int r = 0; r < rows; r++)
  {
    int srcY = r * lastFrameH / rows;
    for (int c = 0; c < cols; c++)
    {
      int srcX = c * lastFrameW / cols;
      uint8_t v = lastGrayFrame[(size_t)srcY * lastFrameW + srcX];
      Serial.print(ramp[v * rampLen / 256]);
    }
    Serial.println();
  }
}

// Whole-frame grayscale dump with the ROI rectangle overlaid as 'X', so
// you can see at a glance whether the ROI is actually covering the die.
static void printFullFrameDebug()
{
  if (!lastFullFrame)
  {
    Serial.println("No frame captured yet - send 'r' first");
    return;
  }
  using namespace DieReaderConfig;
  static const char ramp[] = " .:-=+*#%@";
  const int rampLen = sizeof(ramp) - 1;
  const int cols = 80, rows = 40;
  for (int r = 0; r < rows; r++)
  {
    int srcY = r * lastFullH / rows;
    for (int c = 0; c < cols; c++)
    {
      int srcX = c * lastFullW / cols;
      bool onRoiEdge =
          ((srcX == roiX || srcX == roiX + roiW - 1) && srcY >= roiY && srcY < roiY + roiH) ||
          ((srcY == roiY || srcY == roiY + roiH - 1) && srcX >= roiX && srcX < roiX + roiW);
      if (onRoiEdge)
      {
        Serial.print('X');
        continue;
      }
      uint8_t v = lastFullFrame[(size_t)srcY * lastFullW + srcX];
      Serial.print(ramp[v * rampLen / 256]);
    }
    Serial.println();
  }
  Serial.printf("(full frame %ux%u, ROI marked with X: x=%u y=%u w=%u h=%u)\n",
                lastFullW, lastFullH, roiX, roiY, roiW, roiH);
}

void setup()
{
  Serial.begin(115200);
  delay(200);
  Serial.println("\nCatan dice-eye starting...");

  if (!initCamera())
  {
    Serial.println("Halting - fix the camera and reset the board.");
    while (true)
      delay(1000);
  }

  // Left on permanently rather than flashed per-read: consistent lighting
  // means the roll-watcher's motion frames and the actual pip-reading
  // frames always match, and reads no longer need a settle delay for the
  // sensor to catch up with a sudden light change. Actually switched on
  // further below, once the board is fully ready.
  ledcSetup(LED_PWM_CHANNEL, LED_PWM_FREQ_HZ, LED_PWM_RESOLUTION_BITS);
  ledcAttachPin(FLASH_LED_GPIO_NUM, LED_PWM_CHANNEL);

  loadTuningConfig(); // overrides the compiled-in defaults with whatever was last saved from the web UI/serial commands

  Serial.println("Camera ready. Commands: 'r' = read dice, 't' = show tuning, 'c' = thresholded ROI view, 'g' = raw grayscale ROI view, 'f' = full frame with ROI outlined, 'eNNN' = set exposure (0-1200, e.g. 'e50'), 'aNNN' = set adaptive threshold offset (e.g. 'a15'), 'dNNN' = set adaptive radius, 'lNNN' = set LED brightness (0-255), 'mNNN' = set min pip area (px), 'xNNN' = set max pip area (px).");

  wifiManagerSetup();
  webServerSetup();
  otaSetup();
  Serial.println("Web UI ready - open http://<ip-or-catan-dice-eye.local>/ (or join the 'catan-dice-eye' AP if not yet connected to WiFi).");

  // Only now - camera, WiFi and the web server are all ready - turn the
  // flash LED on. In Battery mode especially, turning it on any earlier
  // would signal "ready to read" before the board actually is, right
  // after waking on the touch button.
  setLedBrightness(ledBrightness);
}

void loop()
{
  wifiManagerLoop();
  webServerLoop();
  otaLoop();
  rollWatchLoop();
  batteryModeLoop();

  if (Serial.available())
  {
    char c = Serial.read();
    if (c == 'r')
    {
      TwoDiceReading reading = captureAndRead();
      printReading(reading);
    }
    else if (c == 't')
    {
      using namespace DieReaderConfig;
      Serial.printf("roi: x=%u y=%u w=%u h=%u\n", roiX, roiY, roiW, roiH);
      Serial.printf("pipsAreDark=%s  minBlobArea=%u (change with 'mNNN')  maxBlobArea=%u (change with 'xNNN')\n",
                     pipsAreDark ? "true" : "false", minBlobArea, maxBlobArea);
      Serial.printf("adaptiveRadius=%u  adaptiveOffset=%u (change offset with 'aNNN', e.g. 'a15')\n",
                     adaptiveRadius, adaptiveOffset);
      Serial.printf("dieSize=%u\n", dieSize);
      Serial.printf("ledBrightness=%u (change with 'lNNN', e.g. 'l180')\n", ledBrightness);
    }
    else if (c == 'c')
    {
      printAsciiDebug();
    }
    else if (c == 'g')
    {
      printGrayscaleDebug();
    }
    else if (c == 'f')
    {
      printFullFrameDebug();
    }
    else if (c == 'e')
    {
      int value = Serial.parseInt(); // reads the digits typed right after 'e'
      sensor_t *sensor = esp_camera_sensor_get();
      if (sensor)
      {
        sensor->set_aec_value(sensor, value);
        saveTuningConfig();
        Serial.printf("exposure set to %d\n", value);
      }
    }
    else if (c == 'a')
    {
      int value = Serial.parseInt(); // reads the digits typed right after 'a'
      DieReaderConfig::adaptiveOffset = (uint8_t)constrain(value, 0, 255);
      saveTuningConfig();
      Serial.printf("adaptiveOffset set to %u - lower catches fainter pips but risks noise, higher is stricter\n",
                     DieReaderConfig::adaptiveOffset);
    }
    else if (c == 'd')
    {
      int value = Serial.parseInt(); // reads the digits typed right after 'd'
      DieReaderConfig::adaptiveRadius = (uint8_t)constrain(value, 1, 255);
      saveTuningConfig();
      Serial.printf("adaptiveRadius set to %u - must stay smaller than a single die face or the local-mean window bleeds into the background\n",
                     DieReaderConfig::adaptiveRadius);
    }
    else if (c == 'l')
    {
      int value = Serial.parseInt(); // reads the digits typed right after 'l'
      setLedBrightness((uint8_t)constrain(value, 0, 255));
      saveTuningConfig();
      Serial.printf("ledBrightness set to %u\n", ledBrightness);
    }
    else if (c == 'm')
    {
      int value = Serial.parseInt(); // reads the digits typed right after 'm'
      DieReaderConfig::minBlobArea = (uint16_t)constrain(value, 1, 10000);
      saveTuningConfig();
      Serial.printf("minBlobArea set to %u - a candidate pip smaller than this (in pixels) is rejected as noise\n",
                     DieReaderConfig::minBlobArea);
    }
    else if (c == 'x')
    {
      int value = Serial.parseInt(); // reads the digits typed right after 'x'
      DieReaderConfig::maxBlobArea = (uint16_t)constrain(value, 1, 10000);
      saveTuningConfig();
      Serial.printf("maxBlobArea set to %u - a candidate pip larger than this (in pixels) is rejected (too big to be a real pip)\n",
                     DieReaderConfig::maxBlobArea);
    }
  }
}
