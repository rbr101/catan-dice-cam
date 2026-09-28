#pragma once
#include <Arduino.h>
#include <WebServer.h>

// Same pattern as smart-catanv2's smart_catan.cpp WiFi setup: try the last
// saved network first, fall back to an open "catan-dice-eye" access point
// with a captive portal if that fails (or nothing's saved yet), and expose
// /wifi/scan + /wifi/connect so the web UI's Setup panel can pick a new
// network without re-flashing.

extern WebServer server;

void wifiManagerSetup();  // call once from setup(), after Serial/camera init
void wifiManagerLoop();   // call every loop() iteration
bool wifiManagerConnected();
