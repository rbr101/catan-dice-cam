#include "web_server.h"
#include "wifi_manager.h"
#include "web_page.h"
#include "dice_capture.h"
#include "esp_camera.h"
#include "img_converters.h"
#include <ArduinoJson.h>

// The MJPEG stream is one endless response, so it gets its own server and is
// sent a frame at a time from webServerLoop(). A handler that looped until
// the viewer left would block everything else in loop(): the main server,
// roll detection and WiFi updates.
static WebServer streamServer(81);
static WiFiClient streamClient; // the current viewer, if any
static uint32_t lastStreamFrameMs = 0;

// ~4fps, deliberately conservative - the camera and WiFi share this chip, and
// pulling frames much faster caused camera VSYNC sync errors whenever
// something else also needed the radio. A framing/focus check doesn't need to
// be smooth.
static const uint32_t STREAM_INTERVAL_MS = 250;

static void handleIndex()
{
  noteWebActivity();
  server.send_P(200, "text/html", INDEX_HTML);
}

// Starts the stream; streamLoop() sends the frames. One viewer at a time - a
// new one replaces the old.
static void handleStream()
{
  streamClient.stop();
  streamClient = streamServer.client(); // keeps the connection open after this handler returns
  streamClient.print("HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n\r\n");
}

bool webStreamActive()
{
  return streamClient.connected();
}

// Sends the next frame when it's due. The camera stays in grayscale mode
// (best for the pip pipeline); frame2jpg() converts each frame on the fly.
static void streamLoop()
{
  if (millis() - lastStreamFrameMs < STREAM_INTERVAL_MS || !webStreamActive())
    return;
  lastStreamFrameMs = millis();

  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb)
    return;
  uint8_t *jpgBuf = nullptr;
  size_t jpgLen = 0;
  bool ok = frame2jpg(fb, 80, &jpgBuf, &jpgLen);
  esp_camera_fb_return(fb);
  if (!ok)
    return;

  streamClient.printf("--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n", (unsigned)jpgLen);
  size_t sent = streamClient.write(jpgBuf, jpgLen);
  streamClient.print("\r\n");
  free(jpgBuf);

  if (sent != jpgLen)
    streamClient.stop(); // viewer is gone or stalled - drop it rather than block loop() again next frame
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

// The photo behind the last reading, so the page can show what was read
// without needing the live stream.
static void handlePhoto()
{
  uint8_t *jpg = nullptr;
  size_t len = 0;
  if (!encodeLastFrame(&jpg, &len))
  {
    server.send(404, "text/plain", "No photo yet");
    return;
  }
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(len);
  server.send(200, "image/jpeg", "");
  server.client().write(jpg, len);
  free(jpg);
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
    doc["dieSize"] = DieReaderConfig::dieSize;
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
  if (server.hasArg("dieSize"))
  {
    DieReaderConfig::dieSize = (uint8_t)constrain(server.arg("dieSize").toInt(), 10, 200);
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
  doc["dieSize"] = DieReaderConfig::dieSize;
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
  server.on("/photo", HTTP_GET, handlePhoto);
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
  streamLoop();
}
