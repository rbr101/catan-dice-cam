#include "ota_update.h"
#include "dice_capture.h"
#include "esp_camera.h"
#include <ArduinoOTA.h>
#include <ESPmDNS.h>

#ifndef OTA_PASSWORD
#define OTA_PASSWORD ""
#endif

static const uint16_t OTA_PORT = 3232;

// True once an authenticated upload has begun and the camera is shut down.
static bool updateStarted = false;

void otaSetup()
{
  if (strlen(OTA_PASSWORD) == 0)
  {
    // The setup AP is open, so never accept firmware without a password.
    Serial.println("[ota] disabled - built without a password (see ota_secrets.ini in the README)");
    return;
  }

  ArduinoOTA.setPort(OTA_PORT);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.setMdnsEnabled(false); // wifi_manager.cpp already runs the mDNS responder

  ArduinoOTA.onStart([]()
                     {
    updateStarted = true;
    Serial.println("[ota] update started");
    // Free the camera's DMA/PSRAM bandwidth and cut the LED's current draw
    // while flash is being written. Not undone here: both the success and
    // the failure path end in a reboot.
    setLedBrightness(0);
    esp_camera_deinit(); });

  ArduinoOTA.onEnd([]()
                   { Serial.println("[ota] update complete - rebooting"); });

  ArduinoOTA.onError([](ota_error_t error)
                     {
    Serial.printf("[ota] error %u\n", error);
    // A wrong password also lands here, before anything was started - only
    // reboot if the camera was actually shut down. The old firmware is
    // still intact, since the upload goes to the other app slot.
    if (updateStarted)
    {
      delay(100);
      ESP.restart();
    } });

  ArduinoOTA.begin();
  MDNS.enableArduino(OTA_PORT, true);
  Serial.println("[ota] ready");
}

void otaLoop()
{
  ArduinoOTA.handle();
}
