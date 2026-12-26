#include "web_server.h"
#include "wifi_manager.h"
#include "web_page.h"
#include "dice_capture.h"
#include "esp_camera.h"
#include "img_converters.h"
#include <ArduinoJson.h>

// The MJPEG stream blocks its handler for as long as the client stays
// connected (it's one continuous response). The main `server` (port 80,
// from wifi_manager.h) is a synchronous, one-request-at-a-time
// WebServer, so if streaming shared that port, the moment a browser
// opened the stream nothing else - not "/", not "/read", not
// "/wifi/scan" - could be served until the stream closed. Espressif's own
// CameraWebServer example avoids exactly this by giving the stream its
// own server on a separate port; same fix here.
static WebServer streamServer(81);

static void handleIndex()
{
  noteWebActivity();
  server.send_P(200, "text/html", INDEX_HTML);
}

// Standard ESP32-CAM MJPEG stream: blocks inside this handler for as long
// as the client stays connected, sending one JPEG-encoded frame after
// another. The camera itself stays in grayscale mode (best for the pip
// pipeline) - frame2jpg() converts each captured frame on the fly, so
// streaming and detection share the same capture path/settings.
static void handleStream()
{
  WiFiClient client = streamServer.client();
  streamServer.sendContent("HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n\r\n");

  while (client.connected())
  {
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb)
    {
      delay(50);
      continue;
    }

    uint8_t *jpgBuf = nullptr;
    size_t jpgLen = 0;
    bool ok = frame2jpg(fb, 80, &jpgBuf, &jpgLen);
    esp_camera_fb_return(fb);
    if (!ok)
      continue;

    streamServer.sendContent("--frame\r\nContent-Type: image/jpeg\r\nContent-Length: " + String(jpgLen) + "\r\n\r\n");
    client.write(jpgBuf, jpgLen);
    streamServer.sendContent("\r\n");
    free(jpgBuf);

    if (!client.connected())
      break;
    // ~4fps cap, deliberately conservative - this ESP32 shares one radio
    // and camera bus between WiFi and the sensor, and pulling frames much
    // faster than this was enough to cause camera VSYNC sync errors when
    // anything else (a scan, a /read) also needed the radio at the same
    // time. A live framing/focus check doesn't need to be smooth.
    delay(250);
  }
}

static void handleRead()
{
  int samples = readSamples;
  if (server.hasArg("samples"))
  {
    samples = constrain(server.arg("samples").toInt(), 1, 15); // keep it sane - each sample takes a few hundred ms
    if (samples != readSamples)
    {
      readSamples = (uint8_t)samples;
      saveTuningConfig(); // the web UI always passes its current Samples field value, so this is how it persists/survives a refresh
    }
  }

  TwoDiceReading reading = readDiceVoted(samples);
  publishReading(reading);

  JsonDocument doc;
  doc["valid"] = reading.valid;
  doc["die1Valid"] = reading.die1.valid;
  doc["die1PipCount"] = reading.die1.pipCount;
  doc["die2Valid"] = reading.die2.valid;
  doc["die2PipCount"] = reading.die2.pipCount;
  doc["total"] = reading.die1.pipCount + reading.die2.pipCount;
  doc["blobsFound"] = reading.blobsFound;
  doc["threshold"] = reading.threshold;
  doc["samples"] = reading.samples;
  doc["agreeingSamples"] = reading.agreeingSamples;
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// Polled by the web page (see web_page.h) to pick up results from
// automatic roll detection (rollWatchLoop, main.cpp) without needing a
// button press - also reflects the most recent manual read, since
// handleRead() publishes through the same lastAutoReading/autoReadingSeq
// state.
static void handleLatest()
{
  noteWebActivity(); // polled continuously while a page is open - the signal battery mode uses to know someone's still there
  JsonDocument doc;
  doc["seq"] = autoReadingSeq;
  doc["valid"] = lastAutoReading.valid;
  doc["die1Valid"] = lastAutoReading.die1.valid;
  doc["die1PipCount"] = lastAutoReading.die1.pipCount;
  doc["die2Valid"] = lastAutoReading.die2.valid;
  doc["die2PipCount"] = lastAutoReading.die2.pipCount;
  doc["total"] = lastAutoReading.die1.pipCount + lastAutoReading.die2.pipCount;
  doc["blobsFound"] = lastAutoReading.blobsFound;
  doc["threshold"] = lastAutoReading.threshold;
  doc["samples"] = lastAutoReading.samples;
  doc["agreeingSamples"] = lastAutoReading.agreeingSamples;
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

static void handleAutoDetect()
{
  if (server.hasArg("enabled"))
    rollWatchEnabled = server.arg("enabled").toInt() != 0;
  JsonDocument doc;
  doc["enabled"] = rollWatchEnabled;
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// Live tuning from the web UI, in place of the serial-only 'a'/'d'/'e'
// commands - handy since the board is usually somewhere out of reach of a
// serial cable once it's actually mounted over a dice tray. GET with no
// args just reports the current values.
static void handleTuning()
{
  noteWebActivity();
  if (server.hasArg("reset"))
  {
    resetTuningToDefaults();
    JsonDocument doc;
    doc["adaptiveOffset"] = DieReaderConfig::adaptiveOffset;
    doc["adaptiveRadius"] = DieReaderConfig::adaptiveRadius;
    doc["minBlobArea"] = DieReaderConfig::minBlobArea;
    doc["maxBlobArea"] = DieReaderConfig::maxBlobArea;
    doc["ledBrightness"] = ledBrightness;
    doc["apiEndpoint"] = apiEndpoint;
    doc["batteryMode"] = batteryModeEnabled;
    doc["watchIntervalMs"] = watchIntervalMs;
    sensor_t *sensor = esp_camera_sensor_get();
    doc["exposure"] = sensor ? sensor->status.aec_value : 0;
    String response;
    serializeJson(doc, response);
    server.send(200, "application/json", response);
    return;
  }

  bool changed = false;
  if (server.hasArg("adaptiveOffset"))
  {
    DieReaderConfig::adaptiveOffset = (uint8_t)constrain(server.arg("adaptiveOffset").toInt(), 0, 255);
    changed = true;
  }
  if (server.hasArg("adaptiveRadius"))
  {
    DieReaderConfig::adaptiveRadius = (uint8_t)constrain(server.arg("adaptiveRadius").toInt(), 1, 255);
    changed = true;
  }
  if (server.hasArg("minBlobArea"))
  {
    DieReaderConfig::minBlobArea = (uint16_t)constrain(server.arg("minBlobArea").toInt(), 1, 10000);
    changed = true;
  }
  if (server.hasArg("maxBlobArea"))
  {
    DieReaderConfig::maxBlobArea = (uint16_t)constrain(server.arg("maxBlobArea").toInt(), 1, 10000);
    changed = true;
  }
  if (server.hasArg("exposure"))
  {
    sensor_t *sensor = esp_camera_sensor_get();
    if (sensor)
      sensor->set_aec_value(sensor, constrain(server.arg("exposure").toInt(), 0, 1200));
    changed = true;
  }
  if (server.hasArg("ledBrightness"))
  {
    setLedBrightness((uint8_t)constrain(server.arg("ledBrightness").toInt(), 0, 255));
    changed = true;
  }
  if (server.hasArg("apiEndpoint"))
  {
    apiEndpoint = server.arg("apiEndpoint");
    changed = true;
  }
  if (server.hasArg("samples"))
  {
    readSamples = (uint8_t)constrain(server.arg("samples").toInt(), 1, 15);
    changed = true;
  }
  if (server.hasArg("watchIntervalMs"))
  {
    watchIntervalMs = (uint16_t)constrain(server.arg("watchIntervalMs").toInt(), 100, 10000);
    changed = true;
  }
  if (server.hasArg("batteryMode"))
  {
    setBatteryModeEnabled(server.arg("batteryMode").toInt() != 0);
    changed = true;
  }
  if (changed)
    saveTuningConfig(); // persists to flash so it survives a power cycle

  JsonDocument doc;
  doc["adaptiveOffset"] = DieReaderConfig::adaptiveOffset;
  doc["adaptiveRadius"] = DieReaderConfig::adaptiveRadius;
  doc["minBlobArea"] = DieReaderConfig::minBlobArea;
  doc["maxBlobArea"] = DieReaderConfig::maxBlobArea;
  doc["ledBrightness"] = ledBrightness;
  doc["apiEndpoint"] = apiEndpoint;
  doc["batteryMode"] = batteryModeEnabled;
  doc["watchIntervalMs"] = watchIntervalMs;
  doc["samples"] = readSamples;
  sensor_t *sensor = esp_camera_sensor_get();
  doc["exposure"] = sensor ? sensor->status.aec_value : 0;
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

void webServerSetup()
{
  server.on("/", HTTP_GET, handleIndex);
  server.on("/read", HTTP_GET, handleRead);
  server.on("/latest", HTTP_GET, handleLatest);
  server.on("/autodetect", HTTP_GET, handleAutoDetect);
  server.on("/tuning", HTTP_GET, handleTuning);
  streamServer.on("/stream", HTTP_GET, handleStream);

  // Called last (after wifiManagerSetup() has registered its own /wifi/*
  // routes) so every route is in place before the server actually starts
  // listening.
  server.begin();
  streamServer.begin();
}

void webServerLoop()
{
  streamServer.handleClient();
}
