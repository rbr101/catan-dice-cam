#pragma once

// Registers the app's own routes: "/" and "/read" on the shared `server`
// from wifi_manager.h, and "/stream" on its own dedicated port-81 server
// (see web_server.cpp for why streaming needs to be separate). Call once
// from setup(), after wifiManagerSetup() (order doesn't actually matter
// for routing, but wifi_manager owns the main WebServer instance).
void webServerSetup();

// Services the dedicated streaming server - call every loop() iteration,
// alongside wifiManagerLoop().
void webServerLoop();

// True while someone is watching the live camera stream - keeps battery mode
// from falling asleep mid-view.
bool webStreamActive();
