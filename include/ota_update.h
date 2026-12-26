#pragma once

// Firmware updates over WiFi (ArduinoOTA). Call otaSetup() once, after
// wifiManagerSetup(), and otaLoop() once per loop() iteration. Stays
// disabled when the firmware was built without an OTA password - see
// ota_secrets.ini in the README.
void otaSetup();
void otaLoop();
