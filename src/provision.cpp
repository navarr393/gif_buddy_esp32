#include "provision.h"

#include <WiFi.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <NimBLEDevice.h>
#include <ArduinoJson.h>

// ---- BLE protocol (keep in sync with the app's lib/ble_setup.dart) -------------
// status   (read, notify): {"state":"connected","ssid":"..","ip":"..","host":"gif-buddy.local",
//                           "error":"","scan":3,"name":"GIF Buddy 3F2A"}
//          "scan" counts finished Wi-Fi scans, so the app knows when to re-read networks.
// networks (read):         [["MyWifi",-52,1],["Guest",-70,0]]   (name, dBm, secured)
// command  (write):        {"cmd":"scan"}  or  {"cmd":"connect","ssid":"..","pass":".."}
#define SVC_UUID      "8f3e0001-5d2a-4c3b-9b1e-6a7c2f4d9e10"
#define STATUS_UUID   "8f3e0002-5d2a-4c3b-9b1e-6a7c2f4d9e10"
#define NETWORKS_UUID "8f3e0003-5d2a-4c3b-9b1e-6a7c2f4d9e10"
#define COMMAND_UUID  "8f3e0004-5d2a-4c3b-9b1e-6a7c2f4d9e10"

static const uint32_t PHONE_CONNECT_TIMEOUT_MS = 20000;

static ProvStatus st = {PROV_UNCONFIGURED, "", "", "", false, 0, false, 0};
static char deviceName[24];
static const char *hostName = "gif-buddy";
static Preferences wifiPrefs;
static char savedSsid[33] = "", savedPass[65] = "";

static NimBLECharacteristic *statusChr = nullptr, *networksChr = nullptr;
static volatile bool statusDirty = true;
static int scanCount = 0;
static bool scanPending = false, scanRunning = false, mdnsStarted = false;

// A connect request from the phone, handed from the BLE task to provLoop()
static portMUX_TYPE cmdMux = portMUX_INITIALIZER_UNLOCKED;
static bool cmdConnect = false, cmdScan = false;
static char cmdSsid[33], cmdPass[65];
static char trySsid[33], tryPass[65];        // the credentials being tried now
static uint32_t tryStartMs = 0;

static volatile uint8_t lastDiscReason = 0;
static volatile bool gotIp = false, lostIp = false;

static void setState(ProvState s, const char *err = "") {
  st.state = s;
  strlcpy(st.error, err, sizeof(st.error));
  st.changedMs = millis();
  statusDirty = true;
  static const char *names[] = {"unconfigured", "connecting", "connected", "failed"};
  Serial.printf("wifi-setup: %s %s%s\n", names[s], st.ssid, *err ? (String(" - ") + err).c_str() : "");
}

static const char *reasonText(uint8_t r) {
  switch (r) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
      return "Network not found";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
      return "Wrong password";
    default:
      return "Couldn't connect";
  }
}

static void startJoin(const char *ssid, const char *pass, bool fromPhone) {
  strlcpy(trySsid, ssid, sizeof(trySsid));
  strlcpy(tryPass, pass, sizeof(tryPass));
  strlcpy(st.ssid, ssid, sizeof(st.ssid));
  st.ip[0] = 0;
  st.fromPhone = fromPhone;
  // Stop whatever the radio is doing (e.g. still retrying an old network) and
  // let its disconnect event pass, so its error isn't blamed on this attempt.
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  for (int i = 0; i < 30 && WiFi.status() == WL_CONNECTED; i++) delay(10);
  delay(150);
  lastDiscReason = 0;
  lostIp = false;
  tryStartMs = millis();
  WiFi.setAutoReconnect(true);
  if (WiFi.begin(trySsid, tryPass) == WL_CONNECT_FAILED) {   // radio still busy: once more
    delay(300);
    WiFi.begin(trySsid, tryPass);
  }
  setState(PROV_CONNECTING);
}

// ---- BLE callbacks (run on the NimBLE task: only set flags here) ---------------

class ServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *, NimBLEConnInfo &info) override {
    st.phoneLinked = true;
    Serial.printf("ble: phone connected %s\n", info.getAddress().toString().c_str());
  }
  void onDisconnect(NimBLEServer *, NimBLEConnInfo &, int reason) override {
    st.phoneLinked = false;
    st.passkey = 0;
    Serial.printf("ble: phone disconnected (reason %d)\n", reason);
    NimBLEDevice::startAdvertising();
  }
  uint32_t onPassKeyDisplay() override {
    uint32_t key = 100000 + esp_random() % 900000;   // always 6 digits
    st.passkey = key;
    Serial.println("ble: pairing - showing code on screen");
    return key;
  }
  void onAuthenticationComplete(NimBLEConnInfo &info) override {
    st.passkey = 0;
    if (!info.isEncrypted() || !info.isAuthenticated()) {
      Serial.println("ble: pairing failed");
      NimBLEDevice::getServer()->disconnect(info.getConnHandle());
      return;
    }
    Serial.println("ble: paired");
  }
};

// Same JSON commands come from the app (BLE) or a USB serial line (for development).
static void handleCommand(const char *json, size_t len) {
    JsonDocument doc;
    if (deserializeJson(doc, json, len)) { Serial.println("wifi-setup: bad command"); return; }
    const char *cmd = doc["cmd"] | "";
    portENTER_CRITICAL(&cmdMux);
    if (!strcmp(cmd, "scan")) {
      cmdScan = true;
    } else if (!strcmp(cmd, "connect")) {
      strlcpy(cmdSsid, doc["ssid"] | "", sizeof(cmdSsid));
      strlcpy(cmdPass, doc["pass"] | "", sizeof(cmdPass));
      cmdConnect = cmdSsid[0] != 0;
    }
    portEXIT_CRITICAL(&cmdMux);
}

class CommandCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic *c, NimBLEConnInfo &) override {
    std::string v = c->getValue();
    handleCommand(v.data(), v.size());
  }
};

static void bleBegin() {
  NimBLEDevice::init(deviceName);
  NimBLEDevice::setPower(3);                              // dBm; plenty for a desk
  NimBLEDevice::setSecurityAuth(true, true, true);         // bond, MITM, secure connections
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_DISPLAY_ONLY);  // we show a code, phone types it

  NimBLEServer *srv = NimBLEDevice::createServer();
  srv->setCallbacks(new ServerCallbacks());
  srv->advertiseOnDisconnect(false);                       // done in onDisconnect

  NimBLEService *svc = srv->createService(SVC_UUID);
  const uint32_t SECURE_READ = NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::READ_ENC | NIMBLE_PROPERTY::READ_AUTHEN;
  statusChr = svc->createCharacteristic(STATUS_UUID, SECURE_READ | NIMBLE_PROPERTY::NOTIFY);
  networksChr = svc->createCharacteristic(NETWORKS_UUID, SECURE_READ, 512);
  NimBLECharacteristic *cmdChr = svc->createCharacteristic(
      COMMAND_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_ENC | NIMBLE_PROPERTY::WRITE_AUTHEN, 256);
  cmdChr->setCallbacks(new CommandCallbacks());
  networksChr->setValue("[]");
  svc->start();

  // Service UUID in the advert (the app filters on it), name in the scan response
  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  NimBLEAdvertisementData advData, scanData;
  advData.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
  advData.addServiceUUID(NimBLEUUID(SVC_UUID));
  scanData.setName(deviceName);
  adv->setAdvertisementData(advData);
  adv->setScanResponseData(scanData);
  adv->setMinInterval(800);                                // 0.5-1 s: light on Wi-Fi coexistence
  adv->setMaxInterval(1600);
  adv->start();
  Serial.printf("ble: advertising as \"%s\"\n", deviceName);
}

static void publishStatus() {
  static const char *names[] = {"unconfigured", "connecting", "connected", "failed"};
  JsonDocument doc;
  doc["state"] = names[st.state];
  doc["ssid"] = st.ssid;
  doc["ip"] = st.ip;
  doc["host"] = String(hostName) + ".local";
  doc["error"] = st.error;
  doc["scan"] = scanCount;
  doc["name"] = deviceName;
  String out;
  serializeJson(doc, out);
  statusChr->setValue(out);
  if (st.phoneLinked) statusChr->notify();
}

// ---- public -----------------------------------------------------------------------

void provBegin(const char *hostname) {
  hostName = hostname;
  uint8_t mac[6];
  WiFi.macAddress(mac);
  snprintf(deviceName, sizeof(deviceName), "GIF Buddy %02X%02X", mac[4], mac[5]);

  WiFi.persistent(false);                 // we keep credentials ourselves
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(hostname);
  WiFi.setAutoReconnect(true);
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
    lastDiscReason = info.wifi_sta_disconnected.reason;
    lostIp = true;
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t) { gotIp = true; }, ARDUINO_EVENT_WIFI_STA_GOT_IP);

  wifiPrefs.begin("wifi", false);
  if (wifiPrefs.isKey("ssid")) {
    wifiPrefs.getString("ssid", savedSsid, sizeof(savedSsid));
    wifiPrefs.getString("pass", savedPass, sizeof(savedPass));
  }

  bleBegin();

  if (savedSsid[0]) startJoin(savedSsid, savedPass, false);
  else              setState(PROV_UNCONFIGURED);
}

void provLoop() {
  // USB serial: a line like {"cmd":"connect","ssid":"..","pass":".."}
  static char line[160];
  static size_t lineLen = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (lineLen && line[0] == '{') handleCommand(line, lineLen);
      lineLen = 0;
    } else if (lineLen < sizeof(line) - 1) {
      line[lineLen++] = c;
    }
  }

  // Phone commands
  bool doScan, doConnect;
  char ssid[33], pass[65];
  portENTER_CRITICAL(&cmdMux);
  doScan = cmdScan;  doConnect = cmdConnect;
  cmdScan = cmdConnect = false;
  if (doConnect) { memcpy(ssid, cmdSsid, sizeof(ssid)); memcpy(pass, cmdPass, sizeof(pass)); }
  portEXIT_CRITICAL(&cmdMux);

  if (doConnect) {
    Serial.printf("wifi-setup: phone sent network \"%s\"\n", ssid);
    startJoin(ssid, pass, true);
  }
  if (doScan) scanPending = true;

  // Wi-Fi scan (async). While trying a network the radio is busy, so scans wait.
  if (scanPending && !scanRunning && st.state != PROV_CONNECTING) {
    if (st.state != PROV_CONNECTED) WiFi.disconnect(false, false);   // stop retrying a dead network
    WiFi.scanNetworks(true);
    scanRunning = true;
    scanPending = false;
  }
  if (scanRunning) {
    int n = WiFi.scanComplete();
    if (n != WIFI_SCAN_RUNNING) {
      scanRunning = false;
      JsonDocument doc;
      JsonArray arr = doc.to<JsonArray>();
      // Strongest first, each name once, hidden networks skipped; stay < 512 bytes
      int order[64], m = 0;
      for (int i = 0; i < n && m < 64; i++) order[m++] = i;
      std::sort(order, order + m, [](int a, int b) { return WiFi.RSSI(a) > WiFi.RSSI(b); });
      size_t bytes = 2;
      for (int k = 0; k < m; k++) {
        String name = WiFi.SSID(order[k]);
        if (name.isEmpty()) continue;
        bool dup = false;
        for (JsonArray e : arr) if (name == e[0].as<const char *>()) { dup = true; break; }
        if (dup) continue;
        bytes += name.length() + 14;
        if (bytes > 500) break;
        JsonArray e = arr.add<JsonArray>();
        e.add(name);
        e.add(WiFi.RSSI(order[k]));
        e.add(WiFi.encryptionType(order[k]) != WIFI_AUTH_OPEN ? 1 : 0);
      }
      String out;
      serializeJson(doc, out);
      networksChr->setValue(out);
      WiFi.scanDelete();
      scanCount++;
      statusDirty = true;
      Serial.printf("wifi-setup: scan found %d networks\n", (int)arr.size());
      // Resume the saved network if we dropped it for the scan
      if (st.state != PROV_CONNECTED && savedSsid[0] && st.state != PROV_CONNECTING) WiFi.begin(savedSsid, savedPass);
    }
  }

  // Connection events
  if (gotIp) {
    gotIp = false;
    lostIp = false;
    strlcpy(st.ip, WiFi.localIP().toString().c_str(), sizeof(st.ip));
    strlcpy(st.ssid, WiFi.SSID().c_str(), sizeof(st.ssid));
    if (st.state == PROV_CONNECTING && st.fromPhone) {
      // It worked: now it's safe to remember it
      strlcpy(savedSsid, trySsid, sizeof(savedSsid));
      strlcpy(savedPass, tryPass, sizeof(savedPass));
      wifiPrefs.putString("ssid", savedSsid);
      wifiPrefs.putString("pass", savedPass);
      Serial.println("wifi-setup: saved new network");
    }
    setState(PROV_CONNECTED);
    Serial.printf("wifi-setup: IP %s, RSSI %d dBm\n", st.ip, WiFi.RSSI());
    if (!mdnsStarted && MDNS.begin(hostName)) {
      MDNS.addService("http", "tcp", 80);
      mdnsStarted = true;
      Serial.printf("mDNS: http://%s.local/\n", hostName);
    }
  }
  if (lostIp) {
    lostIp = false;
    if (st.state == PROV_CONNECTED) {         // dropped: auto-reconnect is on
      st.ip[0] = 0;
      st.fromPhone = false;
      setState(PROV_CONNECTING);
    }
  }

  // Give up on a network the phone sent if it clearly fails or takes too long,
  // then fall back to the saved one.
  if (st.state == PROV_CONNECTING) {
    uint8_t r = lastDiscReason;
    const char *why = reasonText(r);
    bool definite = r && strcmp(why, "Couldn't connect") != 0;
    bool timedOut = millis() - tryStartMs > PHONE_CONNECT_TIMEOUT_MS;
    if (st.fromPhone && (definite || timedOut)) {
      setState(PROV_FAILED, r ? why : "Timed out");
      WiFi.setAutoReconnect(false);             // stop retrying the bad credentials
      WiFi.disconnect(false, false);
      if (savedSsid[0]) {                       // back to the network that worked
        delay(150);
        WiFi.setAutoReconnect(true);
        WiFi.begin(savedSsid, savedPass);
        strlcpy(st.ssid, savedSsid, sizeof(st.ssid));
        st.fromPhone = false;
        tryStartMs = millis();
      }
    } else if (!st.fromPhone && timedOut) {
      setState(PROV_FAILED, r ? why : "Can't reach network");   // keeps retrying in the background
    }
  }

  if (statusDirty && statusChr) {
    statusDirty = false;
    publishStatus();
  }
}

const ProvStatus &provStatus() { return st; }
const char *provDeviceName() { return deviceName; }
