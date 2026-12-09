#pragma once

#include <NimBLEDevice.h>
#include <Preferences.h>
#include <WiFi.h>
#include <atomic>
#include <cstring>
#include <esp_random.h>
#include <freertos/queue.h>

#if __has_include("../.pio/planko_wifi_static.h")
#include "../.pio/planko_wifi_static.h"
#endif

// BLE Wi-Fi setup for the Gateway.
//
// The setup GATT service runs in two places:
//  * setup mode (no working saved Wi-Fi, BOOT held 2 s, or WIFISETUP), where
//    the Gateway waits for settings before it starts streaming, and
//  * normal mode, next to the BLE central links to the IMU Nodes, so the
//    browser can connect, read the current SSID / MQTT broker, send new ones
//    and disconnect at any time. Saved settings live in NVS, which survives a
//    firmware upload, so this is the way to change them after flashing.
namespace GatewayWifiSetup {

constexpr char ServiceUuid[] = "066a1000-d39c-46f4-8e9d-8ae5030b7601";
constexpr char WriteUuid[] = "066a1001-d39c-46f4-8e9d-8ae5030b7601";
constexpr char StatusUuid[] = "066a1002-d39c-46f4-8e9d-8ae5030b7601";
// Read-only: "<ssid>\0<broker ip>" of the settings in use.
constexpr char InfoUuid[] = "066a1003-d39c-46f4-8e9d-8ae5030b7601";
constexpr char Storage[] = "gateway_wifi";

struct Credentials {
  char ssid[33];
  char password[65];
};

struct Settings {
  Credentials wifi;
  char brokerIp[16];
};

constexpr size_t MaxPayloadSize = 32 + 1 + 64 + 1 + 15;
constexpr char SerialCommand[] = "WIFICONFIG ";

inline void serialStatus(const char *message) {
  Serial.printf("WIFI_CONFIG %s\r\n", message);
}

// Settings currently in use (loaded from NVS or the static profile).
inline Settings &active() {
  static Settings settings = {};
  return settings;
}

// millis() of the last browser connect or write; used to drop idle links.
inline std::atomic<uint32_t> &lastActivity() {
  static std::atomic<uint32_t> value{0};
  return value;
}

inline uint32_t &passkey() {
  static uint32_t value = 0;
  return value;
}

inline void deviceName(char (&name)[24]) {
  snprintf(name, sizeof(name), "PlanKO Setup %04X",
           static_cast<unsigned>(ESP.getEfuseMac() & 0xffff));
}

inline bool decodeSettings(const char *buffer, size_t length, Settings &settings) {
  settings = {};
  auto &credentials = settings.wifi;
  const auto *separator = static_cast<const char *>(std::memchr(buffer, 0, length));
  const size_t ssidLength = separator ? separator - buffer : 0;
  if (!ssidLength || ssidLength >= sizeof(credentials.ssid))
    return false;

  const size_t remaining = length - ssidLength - 1;
  const auto *brokerSeparator = static_cast<const char *>(std::memchr(separator + 1, 0, remaining));
  const size_t passwordLength = brokerSeparator ? brokerSeparator - separator - 1 : remaining;
  if (passwordLength >= sizeof(credentials.password) || (passwordLength && passwordLength < 8))
    return false;
  if (brokerSeparator) {
    const size_t brokerLength = remaining - passwordLength - 1;
    if (!brokerLength || brokerLength >= sizeof(settings.brokerIp) ||
        std::memchr(brokerSeparator + 1, 0, brokerLength))
      return false;
    std::memcpy(settings.brokerIp, brokerSeparator + 1, brokerLength);
    IPAddress address;
    if (!address.fromString(settings.brokerIp) || address == IPAddress(0, 0, 0, 0))
      return false;
  }
  std::memcpy(credentials.ssid, buffer, ssidLength);
  std::memcpy(credentials.password, separator + 1, passwordLength);
  return true;
}

// An empty password for the SSID already in use keeps the saved password, and
// an empty broker keeps the current broker, so only changed fields need typing.
inline void keepUnchangedValues(Settings &next) {
  if (!next.wifi.password[0] && std::strcmp(next.wifi.ssid, active().wifi.ssid) == 0)
    std::memcpy(next.wifi.password, active().wifi.password, sizeof(next.wifi.password));
  if (!next.brokerIp[0])
    std::memcpy(next.brokerIp, active().brokerIp, sizeof(next.brokerIp));
}

struct SetupRequest {
  Settings settings;
  bool fromSerial;
};

inline void setStatus(NimBLECharacteristic *status, const char *message) {
  status->setValue(reinterpret_cast<const uint8_t *>(message), std::strlen(message));
}

inline bool connect(const Credentials &credentials, uint8_t channel = 0) {
  WiFi.disconnect();
  Serial.printf("[WIFI-SETUP] Connecting to SSID \"%s\" (requested channel %u)\n",
                credentials.ssid, static_cast<unsigned>(channel));
  WiFi.begin(credentials.ssid, credentials.password, channel);
  const unsigned long started = millis();
  while (millis() - started < 15000) {
    if (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0)) {
      Serial.printf("[WIFI-SETUP] Got IP %s on channel %d (RSSI %d dBm), elapsed %lu ms\n",
                    WiFi.localIP().toString().c_str(), static_cast<int>(WiFi.channel()),
                    static_cast<int>(WiFi.RSSI()), millis() - started);
      return true;
    }
    delay(100);
  }
  Serial.printf("[WIFI-SETUP] No IP after %lu ms (WiFi.status=%u)\n",
                millis() - started, static_cast<unsigned>(WiFi.status()));
  WiFi.disconnect();
  return false;
}

inline uint8_t logNetworkVisibility(const char *ssid) {
  const int networks = WiFi.scanNetworks(false, true);
  uint8_t channel = 0;
  int strongestRssi = -128;
  for (int i = 0; i < networks; ++i) {
    if (WiFi.SSID(i) != ssid)
      continue;
    const int rssi = WiFi.RSSI(i);
    if (rssi > strongestRssi) {
      strongestRssi = rssi;
      channel = WiFi.channel(i);
    }
    Serial.printf("[WIFI-SETUP] SSID visible on channel %d (RSSI %d dBm, auth=%u)\n",
                  static_cast<int>(WiFi.channel(i)), rssi,
                  static_cast<unsigned>(WiFi.encryptionType(i)));
  }
  if (networks < 0) {
    Serial.printf("[WIFI-SETUP] Diagnostic scan could not run (result=%d)\n", networks);
  } else if (!channel) {
    Serial.printf("[WIFI-SETUP] SSID missing from 2.4 GHz scan (%d networks found)\n", networks);
  }
  WiFi.scanDelete();
  return channel;
}

inline void requestOnRestart() {
#ifdef PLANKO_STATIC_WIFI_SSID
  Serial.println("[WIFI-SETUP] BLE setup is disabled by the local static Wi-Fi profile");
#else
  Preferences preferences;
  if (!preferences.begin(Storage, false) ||
      preferences.putBool("setup_next", true) == 0) {
    Serial.println("[WIFI-SETUP] Could not request setup");
    return;
  }
  preferences.end();
  ESP.restart();
#endif
}

inline bool save(const Settings &settings) {
  Preferences preferences;
  if (!preferences.begin(Storage, false))
    return false;
  const bool saved =
      preferences.putBytes("credentials", &settings, sizeof(settings)) == sizeof(settings);
  preferences.end();
  return saved;
}

class PairingCallbacks : public NimBLEServerCallbacks {
public:
  void onConnect(NimBLEServer *, ble_gap_conn_desc *connection) override {
    lastActivity().store(millis());
    Serial.printf("[WIFI-SETUP] Browser connected over BLE | pairing PIN: %06u\n",
                  static_cast<unsigned>(passkey()));
    NimBLEDevice::startSecurity(connection->conn_handle);
  }

  void onDisconnect(NimBLEServer *) override {
    Serial.println("[WIFI-SETUP] Browser disconnected; BLE setup advertising again");
  }

  void onAuthenticationComplete(ble_gap_conn_desc *connection) override {
    if (connection->sec_state.authenticated) {
      Serial.println("[WIFI-SETUP] BLE pairing authenticated");
      // Windows opens the link at 15-30 ms; every event takes the shared
      // 2.4 GHz radio from Wi-Fi and the Node links. A few small writes do not
      // need that, so ask for 100-150 ms once pairing/discovery is done.
      NimBLEDevice::getServer()->updateConnParams(connection->conn_handle, 80, 120, 0, 400);
      return;
    }
    Serial.println("[WIFI-SETUP] BLE pairing failed; disconnecting to resume advertising");
    NimBLEDevice::getServer()->disconnect(connection->conn_handle);
  }
};

class CredentialWriter : public NimBLECharacteristicCallbacks {
public:
  CredentialWriter(QueueHandle_t requests, NimBLECharacteristic *status)
      : requests(requests), status(status) {}

  void onWrite(NimBLECharacteristic *characteristic,
               ble_gap_conn_desc *connection) override {
    const auto value = characteristic->getValue();
    characteristic->setValue("");
    lastActivity().store(millis());
    if (!value.length() || busy.load())
      return;

    // 0 begins a submission, 1 appends up to 19 bytes, and 2 commits it.
    const uint8_t command = value.data()[0];
    if (command == 0 && value.length() == 1) {
      std::memset(buffer, 0, sizeof(buffer));
      length = 0;
      owner = connection->conn_handle;
      setStatus(status, "ready");
      return;
    }
    if (owner != connection->conn_handle)
      return;
    if (command == 1 && value.length() > 1 && value.length() <= 20 &&
        length + value.length() - 1 <= sizeof(buffer)) {
      std::memcpy(buffer + length, value.data() + 1, value.length() - 1);
      length += value.length() - 1;
      return;
    }

    SetupRequest request = {};
    const bool valid = command == 2 && value.length() == 1 &&
                       decodeSettings(buffer, length, request.settings);
    std::memset(buffer, 0, sizeof(buffer));
    length = 0;
    owner = BLE_HS_CONN_HANDLE_NONE;
    if (!valid) {
      setStatus(status, "invalid");
      return;
    }
    if (!enqueue(request))
      setStatus(status, "retry");
  }

  bool enqueue(const SetupRequest &request) {
    if (busy.exchange(true))
      return false;
    setStatus(status, "working");
    if (xQueueSend(requests, &request, 0) != pdTRUE) {
      busy.store(false);
      return false;
    }
    return true;
  }

  void allowRetry(const char *message) {
    setStatus(status, message);
    busy.store(false);
  }

private:
  QueueHandle_t requests;
  NimBLECharacteristic *status;
  std::atomic<bool> busy{false};
  uint16_t owner = BLE_HS_CONN_HANDLE_NONE;
  char buffer[MaxPayloadSize] = {};
  size_t length = 0;
};

inline int hexDigit(char value) {
  if (value >= '0' && value <= '9')
    return value - '0';
  if (value >= 'a' && value <= 'f')
    return value - 'a' + 10;
  if (value >= 'A' && value <= 'F')
    return value - 'A' + 10;
  return -1;
}

// Handles "WIFICONFIG?" and "WIFICONFIG <hex payload>" from USB serial.
inline void handleSerialConfig(const char *line, size_t length, CredentialWriter &writer) {
  if (std::strcmp(line, "WIFICONFIG?") == 0) {
    serialStatus("ready");
    return;
  }
  constexpr size_t prefixLength = sizeof(SerialCommand) - 1;
  if (length < prefixLength || std::strncmp(line, SerialCommand, prefixLength) != 0)
    return;

  const size_t hexLength = length - prefixLength;
  if (!hexLength || hexLength % 2 || hexLength / 2 > MaxPayloadSize) {
    serialStatus("invalid");
    return;
  }
  char bytes[MaxPayloadSize];
  for (size_t i = 0; i < hexLength / 2; ++i) {
    const int high = hexDigit(line[prefixLength + 2 * i]);
    const int low = hexDigit(line[prefixLength + 2 * i + 1]);
    if (high < 0 || low < 0) {
      serialStatus("invalid");
      return;
    }
    bytes[i] = static_cast<char>((high << 4) | low);
  }
  SetupRequest request = {};
  request.fromSerial = true;
  if (!decodeSettings(bytes, hexLength / 2, request.settings))
    serialStatus("invalid");
  else if (writer.enqueue(request))
    serialStatus("working");
  else
    serialStatus("retry");
}

class SerialSetupInput {
public:
  void poll(CredentialWriter &writer) {
    while (Serial.available()) {
      const int next = Serial.read();
      if (next == '\n') {
        line[length] = '\0';
        if (!overflow)
          handleSerialConfig(line, length, writer);
        std::memset(line, 0, length);
        length = 0;
        overflow = false;
      } else if (next >= 0 && next != '\r') {
        if (length < sizeof(line) - 1)
          line[length++] = static_cast<char>(next);
        else
          overflow = true;
      }
    }
  }

private:
  char line[sizeof(SerialCommand) + MaxPayloadSize * 2] = {};
  size_t length = 0;
  bool overflow = false;
};

struct Service {
  NimBLEServer *server = nullptr;
  NimBLEAdvertising *advertising = nullptr;
  NimBLECharacteristic *status = nullptr;
  NimBLECharacteristic *info = nullptr;
  QueueHandle_t requests = nullptr;
  CredentialWriter *writer = nullptr;
  char name[24] = {};
};

inline Service &service() {
  static Service instance;
  return instance;
}

inline void publishInfo() {
  auto *info = service().info;
  if (!info)
    return;
  uint8_t text[sizeof(Credentials::ssid) + sizeof(Settings::brokerIp)] = {};
  const size_t ssidLength = std::strlen(active().wifi.ssid);
  const size_t brokerLength = std::strlen(active().brokerIp);
  std::memcpy(text, active().wifi.ssid, ssidLength);
  std::memcpy(text + ssidLength + 1, active().brokerIp, brokerLength);
  info->setValue(text, ssidLength + 1 + brokerLength);
}

// Creates the setup GATT service and starts advertising it. NimBLE must
// already be initialized. In normal mode the advertising interval is long so
// it leaves radio time for Wi-Fi and the IMU Node links.
inline bool startService(bool normalMode) {
  auto &svc = service();
  if (svc.server)
    return true;
  deviceName(svc.name);
  passkey() = 100000 + esp_random() % 900000;
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_DISPLAY_ONLY);
  NimBLEDevice::setSecurityAuth(true, true, true);
  NimBLEDevice::setSecurityPasskey(passkey());

  svc.requests = xQueueCreate(1, sizeof(SetupRequest));
  if (!svc.requests)
    return false;
  svc.server = NimBLEDevice::createServer();
  static PairingCallbacks pairing;
  svc.server->setCallbacks(&pairing, false);
  svc.server->advertiseOnDisconnect(true);
  auto *gatt = svc.server->createService(ServiceUuid);
  svc.status = gatt->createCharacteristic(StatusUuid, NIMBLE_PROPERTY::READ, 20);
  setStatus(svc.status, "ready");
  auto *write = gatt->createCharacteristic(
      WriteUuid, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_ENC | NIMBLE_PROPERTY::WRITE_AUTHEN, 20);
  static CredentialWriter callbacks(svc.requests, svc.status);
  svc.writer = &callbacks;
  write->setCallbacks(&callbacks);
  // Added last so status/write keep the handles they had in older firmware:
  // Windows caches the GATT table of a bonded device and keeps using the old
  // handles, so inserting before them sends writes to the wrong attribute.
  svc.info = gatt->createCharacteristic(
      InfoUuid,
      NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::READ_ENC | NIMBLE_PROPERTY::READ_AUTHEN,
      sizeof(Credentials::ssid) + sizeof(Settings::brokerIp));
  publishInfo();
  gatt->start();

  svc.advertising = NimBLEDevice::getAdvertising();
  NimBLEAdvertisementData advertisement;
  advertisement.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
  // Chrome can match the full device name from the primary advertisement.
  advertisement.setName(svc.name);
  svc.advertising->setAdvertisementData(advertisement);
  NimBLEAdvertisementData scanResponse;
  scanResponse.setCompleteServices(NimBLEUUID(ServiceUuid));
  svc.advertising->setScanResponseData(scanResponse);
  svc.advertising->setScanResponse(true);
  if (normalMode) {
    svc.advertising->setMinInterval(1600); // 1.0 s
    svc.advertising->setMaxInterval(2400); // 1.5 s
  }
  if (!svc.advertising->start())
    Serial.println("[WIFI-SETUP] BLE advertising failed; will retry");
  Serial.printf("[WIFI-SETUP] BLE device: %s | pairing PIN: %06u\n", svc.name,
                static_cast<unsigned>(passkey()));
  return true;
}

// Tries new settings; on success saves them and restarts, so the Gateway
// comes back up on the new Wi-Fi with the new MQTT broker. On failure it
// returns to the previous network (normal mode) and lets the browser retry.
inline void applyRequest(const SetupRequest &request, bool normalMode) {
  auto &svc = service();
  Settings next = request.settings;
  keepUnchangedValues(next);
  Serial.printf("[WIFI-SETUP] Received Wi-Fi settings over %s: SSID \"%s\", MQTT broker %s\n",
                request.fromSerial ? "USB" : "BLE", next.wifi.ssid, next.brokerIp);

  const bool sameNetwork = normalMode && WiFi.status() == WL_CONNECTED &&
                           std::strcmp(next.wifi.ssid, active().wifi.ssid) == 0 &&
                           std::strcmp(next.wifi.password, active().wifi.password) == 0;
  const char *failure = nullptr;
  if (!sameNetwork && !connect(next.wifi)) {
    logNetworkVisibility(next.wifi.ssid);
    failure = "wifi_failed";
  } else if (!save(next)) {
    failure = "save_failed";
  }
  if (failure) {
    if (normalMode && !sameNetwork && active().wifi.ssid[0]) {
      Serial.printf("[WIFI-SETUP] Returning to previous SSID \"%s\"\n", active().wifi.ssid);
      WiFi.disconnect();
      WiFi.begin(active().wifi.ssid, active().wifi.password);
    } else if (!normalMode) {
      WiFi.disconnect();
    }
    svc.writer->allowRetry(failure);
    if (request.fromSerial)
      serialStatus(failure);
    return;
  }

  active() = next;
  publishInfo();
  const String response = "ok:" + WiFi.localIP().toString();
  Serial.printf("[WIFI-SETUP] Wi-Fi settings saved, MQTT broker %s; restarting\n", next.brokerIp);
  setStatus(svc.status, response.c_str());
  if (request.fromSerial)
    serialStatus(response.c_str());
  // Give the browser time to read the result before the link drops.
  delay(2500);
  svc.server->advertiseOnDisconnect(false);
  svc.advertising->stop();
  ESP.restart();
}

inline void connectOrProvision(char (&brokerIp)[16]) {
#ifdef PLANKO_STATIC_WIFI_SSID
  const Credentials credentials = {PLANKO_STATIC_WIFI_SSID, PLANKO_STATIC_WIFI_PASSWORD};
  active().wifi = credentials;
  std::memcpy(active().brokerIp, brokerIp, sizeof(brokerIp));
  Serial.println("[WIFI-SETUP] Using local static Wi-Fi profile");
  uint8_t channel = logNetworkVisibility(credentials.ssid);
  if (connect(credentials))
    return;
  while (!connect(credentials, channel))
    channel = logNetworkVisibility(credentials.ssid);
#else
  Settings &settings = active();
  settings = {};
  bool setupRequested = false;
  bool saved = false;
  Preferences preferences;
  if (preferences.begin(Storage, false)) {
    setupRequested = preferences.getBool("setup_next", false);
    if (setupRequested)
      preferences.remove("setup_next");
    const size_t storedSize = preferences.isKey("credentials")
        ? preferences.getBytesLength("credentials") : 0;
    saved = (storedSize == sizeof(settings) || storedSize == sizeof(settings.wifi)) &&
            preferences.getBytes("credentials", &settings, storedSize) == storedSize;
    preferences.end();
  }
  if (!saved)
    settings = {};
  settings.wifi.ssid[sizeof(settings.wifi.ssid) - 1] = 0;
  settings.wifi.password[sizeof(settings.wifi.password) - 1] = 0;
  settings.brokerIp[sizeof(settings.brokerIp) - 1] = 0;
  if (settings.brokerIp[0])
    std::memcpy(brokerIp, settings.brokerIp, sizeof(brokerIp));
  else
    std::memcpy(settings.brokerIp, brokerIp, sizeof(brokerIp));
  const bool haveSaved = saved && settings.wifi.ssid[0];
  if (haveSaved)
    Serial.printf("[WIFI-SETUP] Saved SSID \"%s\", MQTT broker %s\n", settings.wifi.ssid, brokerIp);
  if (!setupRequested && haveSaved && connect(settings.wifi))
    return;

  Serial.println(setupRequested ? "[WIFI-SETUP] Setup mode requested"
                                : "[WIFI-SETUP] No working saved Wi-Fi; waiting for settings over BLE or USB");
  WiFi.setAutoReconnect(false);
  // The C3 coexistence controller requires modem sleep when Wi-Fi is on.
  WiFi.setSleep(true);
  char name[24];
  deviceName(name);
  NimBLEDevice::init(name);
  if (!startService(false)) {
    Serial.println("[WIFI-SETUP] Could not start BLE setup; restarting");
    delay(1000);
    ESP.restart();
  }
  auto &svc = service();

  SerialSetupInput serialInput;
  unsigned long lastAnnouncement = millis();
  unsigned long lastSavedRetry = millis();
  for (;;) {
    serialInput.poll(*svc.writer);
    SetupRequest request;
    if (xQueueReceive(svc.requests, &request, pdMS_TO_TICKS(50)) == pdTRUE) {
      applyRequest(request, false);
      continue;
    }
    // A router that was off at boot: keep retrying the saved network while
    // nobody is configuring the Gateway.
    if (!setupRequested && haveSaved && svc.server->getConnectedCount() == 0 &&
        millis() - lastSavedRetry >= 60000) {
      if (connect(settings.wifi)) {
        WiFi.setAutoReconnect(true);
        return;
      }
      lastSavedRetry = millis();
    }
    if (millis() - lastAnnouncement < 10000)
      continue;
    lastAnnouncement = millis();
    if (!svc.advertising->isAdvertising() && svc.server->getConnectedCount() == 0)
      Serial.printf("[WIFI-SETUP] BLE advertising retry: %s\n", svc.advertising->start() ? "ok" : "failed");
    Serial.printf("[WIFI-SETUP] BLE device: %s | pairing PIN: %06u\n", svc.name,
                  static_cast<unsigned>(passkey()));
  }
#endif
}

// Normal mode: keep the setup service available next to the Node links.
// Call after NimBLEDevice::init().
inline void beginNormalMode() {
#if !defined(PLANKO_STATIC_WIFI_SSID) && !defined(GATEWAY_SETUP_BLE_OFF)
  if (!startService(true))
    Serial.println("[WIFI-SETUP] Could not start BLE setup service");
#endif
}

inline bool browserConnected() {
  return service().server && service().server->getConnectedCount() > 0;
}

// Normal mode: apply settings the browser or USB sent, and drop a browser
// link left open (it costs radio time the IMU stream needs). Call from loop().
inline void poll() {
  auto &svc = service();
  SetupRequest request;
  if (svc.requests && xQueueReceive(svc.requests, &request, 0) == pdTRUE)
    applyRequest(request, true);
  constexpr uint32_t IdleDisconnectMs = 180000;
  if (browserConnected() && millis() - lastActivity().load() > IdleDisconnectMs) {
    Serial.println("[WIFI-SETUP] Browser idle for 3 min; disconnecting BLE setup link");
    for (const uint16_t handle : svc.server->getPeerDevices())
      svc.server->disconnect(handle);
    lastActivity().store(millis());
  }
}

// Normal mode: a "WIFICONFIG..." line read by the Gateway's serial console.
inline void handleSerialLine(const char *line) {
#ifdef PLANKO_STATIC_WIFI_SSID
  (void)line;
  serialStatus("disabled");
#else
  if (!service().writer) {
    serialStatus("retry");
    return;
  }
  handleSerialConfig(line, std::strlen(line), *service().writer);
#endif
}

inline void printPin() {
  if (service().server)
    Serial.printf("[WIFI-SETUP] BLE device: %s | pairing PIN: %06u | SSID \"%s\" | MQTT %s\n",
                  service().name, static_cast<unsigned>(passkey()), active().wifi.ssid,
                  active().brokerIp);
}

} // namespace GatewayWifiSetup
