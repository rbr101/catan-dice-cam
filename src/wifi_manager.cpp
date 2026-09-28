#include "wifi_manager.h"
#include <WiFi.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <ESPmDNS.h>

WebServer server(80);

static Preferences wifiPrefs;
static const char *WIFI_NAMESPACE = "wificonfig";
static String savedSsid;
static String savedPass;

static DNSServer dnsServer;
static bool apModeActive = false;

// Connects to the given network, waiting up to 20s. AP-safe: if a setup AP
// is currently active it stays up (mode stays WIFI_AP_STA, radio isn't
// powered off) so a client connected through it doesn't get dropped mid
// -request - same reasoning as smart-catanv2's lib/WebPage/WebPage.cpp.
static void connectWifi(const char *ssid, const char *pass)
{
  bool apActive = (WiFi.getMode() == WIFI_AP || WiFi.getMode() == WIFI_AP_STA);
  WiFi.mode(apActive ? WIFI_AP_STA : WIFI_STA);
  WiFi.disconnect(false, true);
  delay(100);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);

  Serial.print("Connecting to WiFi: ");
  Serial.println(ssid);
  WiFi.begin(ssid, pass);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000)
  {
    delay(500);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED)
  {
    Serial.println("\nWiFi connected! IP: " + WiFi.localIP().toString());
  }
  else
  {
    Serial.println("\nWiFi connection FAILED.");
  }
}

static void loadWifiConfig()
{
  wifiPrefs.begin(WIFI_NAMESPACE, true);
  savedSsid = wifiPrefs.getString("ssid", "");
  savedPass = wifiPrefs.getString("pass", "");
  wifiPrefs.end();
}

static void saveWifiConfig(const String &ssid, const String &pass)
{
  wifiPrefs.begin(WIFI_NAMESPACE, false);
  wifiPrefs.putString("ssid", ssid);
  wifiPrefs.putString("pass", pass);
  wifiPrefs.end();
  savedSsid = ssid;
  savedPass = pass;
}

static void startApMode()
{
  if (apModeActive)
    return;
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP("catan-dice-eye");
  dnsServer.start(53, "*", WiFi.softAPIP());
  apModeActive = true;
  Serial.print("Setup AP 'catan-dice-eye' started, IP: ");
  Serial.println(WiFi.softAPIP());
}

static void stopApMode()
{
  if (!apModeActive)
    return;
  dnsServer.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  apModeActive = false;
  Serial.println("Setup AP stopped");
}

static void handleWifiStatus()
{
  JsonDocument doc;
  bool connected = (WiFi.status() == WL_CONNECTED);
  doc["connected"] = connected;
  doc["ssid"] = connected ? WiFi.SSID() : "";
  doc["ip"] = connected ? WiFi.localIP().toString() : "";
  doc["mac"] = WiFi.macAddress();
  doc["apActive"] = apModeActive;
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

static void handleWifiScan()
{
  // A plain blocking WiFi.scanNetworks() call can hang indefinitely on
  // ESP32 while a client is actively connected through our own AP (the
  // radio can't service the AP's beacon/data traffic while it's parked on
  // a single channel scanning) - so scan asynchronously instead and poll
  // scanComplete(), with a hard timeout so a client is never left hanging.
  WiFi.scanNetworks(true /* async */, false, false, 200 /* ms per channel, faster than the ~300ms default */);

  int count = WIFI_SCAN_RUNNING;
  unsigned long start = millis();
  while (count == WIFI_SCAN_RUNNING && millis() - start < 6000)
  {
    delay(100);
    count = WiFi.scanComplete();
  }
  if (count < 0)
    count = 0; // timed out or failed - report an empty list rather than hang

  JsonDocument doc;
  JsonArray networks = doc.to<JsonArray>();
  for (int i = 0; i < count; i++)
  {
    JsonObject net = networks.add<JsonObject>();
    net["ssid"] = WiFi.SSID(i);
    net["rssi"] = WiFi.RSSI(i);
    net["secure"] = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
  }
  WiFi.scanDelete();
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

static void handleWifiConnect()
{
  String ssid = server.arg("ssid");
  String password = server.arg("password");
  if (ssid.length() == 0)
  {
    server.send(400, "text/plain", "Missing ssid");
    return;
  }

  bool wasConnected = (WiFi.status() == WL_CONNECTED);
  String previousSsid = savedSsid;
  String previousPass = savedPass;

  startApMode();
  connectWifi(ssid.c_str(), password.c_str());

  JsonDocument doc;
  if (WiFi.status() == WL_CONNECTED)
  {
    saveWifiConfig(ssid, password);
    doc["connected"] = true;
    doc["ip"] = WiFi.localIP().toString();
    String response;
    serializeJson(doc, response);
    server.send(200, "application/json", response);
    delay(1000);
    stopApMode();
    return;
  }

  doc["connected"] = false;
  if (wasConnected && previousSsid != ssid)
  {
    connectWifi(previousSsid.c_str(), previousPass.c_str());
    doc["revertedToPrevious"] = (WiFi.status() == WL_CONNECTED);
  }
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
  if (WiFi.status() == WL_CONNECTED)
    stopApMode();
}

void wifiManagerSetup()
{
  loadWifiConfig();
  if (savedSsid.length() > 0)
    connectWifi(savedSsid.c_str(), savedPass.c_str());

  if (WiFi.status() != WL_CONNECTED)
    startApMode();

  if (MDNS.begin("catan-dice-eye"))
    Serial.println("mDNS responder started - try http://catan-dice-eye.local/");
  else
    Serial.println("mDNS responder failed to start (non-fatal - IP address still works)");

  server.on("/wifi/status", HTTP_GET, handleWifiStatus);
  server.on("/wifi/scan", HTTP_GET, handleWifiScan);
  server.on("/wifi/connect", HTTP_GET, handleWifiConnect);

  // Captive portal: redirect anything unmatched to "/" while the setup AP
  // is active, so joining it pops the "Sign in to network" prompt.
  server.onNotFound([]()
                     {
    if (apModeActive) {
      server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/", true);
      server.send(302, "text/plain", "");
    } else {
      server.send(404, "text/plain", "Not found");
    } });
}

void wifiManagerLoop()
{
  server.handleClient();
  if (apModeActive)
    dnsServer.processNextRequest();
}

bool wifiManagerConnected()
{
  return WiFi.status() == WL_CONNECTED;
}
