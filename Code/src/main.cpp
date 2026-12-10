/**
 * ==============================================================================
 * Project: PlanKO - Smart Plank Training System
 * Hardware: ESP32-C3 gateway / classic ESP32 RFP605 gateway sandbox
 *
 * Supports 2 Unified Roles via PlatformIO build flags:
 *   1. ROLE_GATEWAY:
 *      - BLE Central (connects to up to 4 IMU Nodes via BLE GATT)
 *      - Wi-Fi Station + local Dataset HTTP Server on Port 80
 *      - 16-pad Smart Mat Switch Inputs + Debounce + Serial Simulator
 *      - (Optional) MAX30102 Pulse Oximeter
 *      - Broadcasts consolidated IMU + Touch events to Expo App
 *
 *   2. ROLE_NODE:
 *      - BLE Peripheral (Advertises as PlanKO_IMU_1 .. PlanKO_IMU_4)
 *      - Reads MPU-6050 6-DOF IMU over I2C (SDA=8, SCL=9)
 *      - Computes Pitch, Roll, Yaw via Complementary Filter
 *      - Transmits telemetry and raw IMU data in one BLE packet per sample
 * ==============================================================================
 */

#include "common_types.h"
#include <Arduino.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <stdlib.h>

// IMU rate shared by Node and Gateway; normally set in platformio.ini.
#ifndef IMU_SAMPLE_HZ
#define IMU_SAMPLE_HZ 20
#endif
#if IMU_SAMPLE_HZ < 1 || IMU_SAMPLE_HZ > 200
#error "IMU_SAMPLE_HZ must be between 1 and 200"
#endif

#if defined(ROLE_NODE)
// ==============================================================================
// ------------------------------ ROLE: IMU NODE
// --------------------------------
// ==============================================================================
#include "mpu6050_reader.h"
#include <NimBLEDevice.h>

#ifndef NODE_ID
#define NODE_ID 1
#endif

#ifndef ENABLE_NODE1_MAX30102
#define ENABLE_NODE1_MAX30102 1
#endif

#if (NODE_ID == 1) && ENABLE_NODE1_MAX30102
#include <MAX30105.h>
#include <heartRate.h>
MAX30105 max30102;
bool max30102Detected = false;
uint32_t currentRed = 0, currentIr = 0;
float currentBpm = 0.0f, beatAvg = 0.0f;
uint8_t currentSpo2 = 0;
bool currentFinger = false;
const byte RATE_SIZE = 4;
byte rates[RATE_SIZE] = {}, rateSpot = 0;
unsigned long lastBeat = 0, lastBioNotifyTime = 0;
const unsigned long BIO_NOTIFY_INTERVAL_MS = 250;
bool initMax30102() {
  if (!max30102.begin(Wire, I2C_SPEED_STANDARD))
    return false;
  max30102.setup(0x1F, 4, 2, 100, 411, 4096);
  max30102.setPulseAmplitudeGreen(0);
  return true;
}
#endif

#ifndef I2C_SDA_PIN
#define I2C_SDA_PIN 8
#endif

#ifndef I2C_SCL_PIN
#define I2C_SCL_PIN 9
#endif

// ESP32-C3 Super Mini: OUT+ -- 10k -- GPIO4 -- 10k -- OUT-/GND.
#ifndef BATTERY_ADC_PIN
#define BATTERY_ADC_PIN 4
#endif
constexpr unsigned long BATTERY_INTERVAL_MS = 5000;
constexpr uint16_t BATTERY_EMPTY_MV = 3300;
constexpr uint16_t BATTERY_FULL_MV = 4200;
unsigned long lastBatterySampleTime = 0;
bool batteryWasSubscribed = false;

BatteryPacket readNodeBattery() {
  uint32_t totalMv = 0;
  (void)analogReadMilliVolts(BATTERY_ADC_PIN); // Discard first conversion.
  for (uint8_t i = 0; i < 16; ++i)
    totalMv += analogReadMilliVolts(BATTERY_ADC_PIN);
  BatteryPacket packet = {};
  packet.nodeId = NODE_ID;
  packet.millivolts = static_cast<uint16_t>((totalMv * 2 + 8) / 16);
  packet.marker = BATTERY_PACKET_MARKER;
  // Coarse voltage-based estimate for a 1S 4.2V Li-ion/LiPo cell, not a
  // fuel-gauge measurement. Charging/load and regulator dropout affect it.
  if (packet.millivolts < 2500 || packet.millivolts > 4500)
    packet.percent = BATTERY_PERCENT_UNKNOWN;
  else if (packet.millivolts <= BATTERY_EMPTY_MV)
    packet.percent = 0;
  else if (packet.millivolts >= BATTERY_FULL_MV)
    packet.percent = 100;
  else
    packet.percent =
        static_cast<uint8_t>((packet.millivolts - BATTERY_EMPTY_MV) * 100UL /
                             (BATTERY_FULL_MV - BATTERY_EMPTY_MV));
  return packet;
}

// IMU sampling frequency, set for Nodes and Gateway in platformio.ini.
// 20 Hz is the tested default for BLE & Wi-Fi coexistence; 60 Hz matches
// Chen et al. (2022) but must be verified per node (tools/watch_imu_rates.py).
const unsigned long SAMPLE_INTERVAL_US = 1000000UL / IMU_SAMPLE_HZ;

Mpu6050Reader imu;
NimBLEServer *pServer = nullptr;
NimBLECharacteristic *pImuCharacteristic = nullptr;
bool bleConnected = false;
uint16_t bleConnectionHandle = 0xFFFF;
uint16_t packetSequence = 0;
unsigned long lastSampleMicros = 0;
unsigned long lastSerialPrintTime = 0;

#define NODE_LOG(x)                                                            \
  do {                                                                         \
    if (Serial && Serial.availableForWrite() > 32)                             \
      Serial.print(x);                                                         \
  } while (0)
#define NODE_LOGLN(x)                                                          \
  do {                                                                         \
    if (Serial && Serial.availableForWrite() > 32)                             \
      Serial.println(x);                                                       \
  } while (0)
#define NODE_LOGF(...)                                                         \
  do {                                                                         \
    if (Serial && Serial.availableForWrite() > 32)                             \
      Serial.printf(__VA_ARGS__);                                              \
  } while (0)

class ServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *pServer) override {
    bleConnected = true;
    NODE_LOGLN("🔗 [BLE] Gateway Connected!");
  }
  void onConnect(NimBLEServer *pServer, ble_gap_conn_desc *desc) override {
    bleConnected = true;
    bleConnectionHandle = desc->conn_handle;
    NODE_LOGF("🔗 [BLE] Gateway Connected! conn=%u\n", desc->conn_handle);
  }
  void onDisconnect(NimBLEServer *pServer) override {
    bleConnected = false;
    bleConnectionHandle = 0xFFFF;
    NODE_LOGLN("🔌 [BLE] Gateway Disconnected! Restarting Adv...");
    NimBLEDevice::startAdvertising();
  }
  void onDisconnect(NimBLEServer *pServer, ble_gap_conn_desc *desc) override {
    bleConnected = false;
    bleConnectionHandle = 0xFFFF;
    NODE_LOGF("🔌 [BLE] Gateway Disconnected! conn=%u. Restarting Adv...\n",
              desc->conn_handle);
    NimBLEDevice::startAdvertising();
  }
};

class CharacteristicCallbacks : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic *pChar, ble_gap_conn_desc *desc,
                   uint16_t subVal) override {
    NODE_LOGF(
        "🔔 [NODE-BLE] Client %d subscription status changed: subVal = %u\n",
        desc->conn_handle, subVal);
  }
};

void printNodeBanner() {
  NODE_LOGLN(
      "\n****************************************************************");
  NODE_LOGF("🤖 [PlanKO IMU Node #%d] Firmware Started!\n", NODE_ID);
  NODE_LOGF("📡 BLE Advertising Name: PlanKO_IMU_%d\n", NODE_ID);
  NODE_LOGF("🔌 I2C Pins: SDA = GPIO %d, SCL = GPIO %d\n", I2C_SDA_PIN,
            I2C_SCL_PIN);
  NODE_LOGLN("💡 Type 'CAL' in Serial Monitor to re-calibrate IMU sensor");
  NODE_LOGLN(
      "****************************************************************\n");
}

void setup() {
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);
  delay(100);

  printNodeBanner();

  // A brownout here means the 3.3 V rail sagged during a BLE TX burst (weak
  // cell, TP4056 OUT drop, or no bulk capacitor). The Gateway sees it as a
  // disconnect followed by a sequence/boot_id reset.
  const esp_reset_reason_t resetReason = esp_reset_reason();
  NODE_LOGF("[BOOT] Reset reason: %d%s\n", static_cast<int>(resetReason),
            resetReason == ESP_RST_BROWNOUT
                ? " (BROWNOUT - check battery / add 100-470uF on 5V)"
                : "");

  pinMode(BATTERY_ADC_PIN, INPUT);
  analogReadResolution(12);
  analogSetPinAttenuation(BATTERY_ADC_PIN, ADC_11db);

  // 1. Initialize MPU-6050 IMU
  NODE_LOGLN("🔍 [IMU] Initializing MPU-6050...");
  if (!imu.begin(I2C_SDA_PIN, I2C_SCL_PIN)) {
    NODE_LOGLN("❌ [IMU] MPU-6050 not detected. Retrying in background...");
  }

#if (NODE_ID == 1) && ENABLE_NODE1_MAX30102
  // 1.1 Initialize MAX30102 Pulse Oximeter on I2C bus (SDA=8, SCL=9)
  max30102Detected = initMax30102();
#endif

  // 2. Initialize NimBLE Peripheral
  char bleName[20];
  snprintf(bleName, sizeof(bleName), "PlanKO_IMU_%d", NODE_ID);
  NimBLEDevice::init(bleName);
  NimBLEDevice::setPower(ESP_PWR_LVL_P9); // Maximum TX power
  const int mtuResult = NimBLEDevice::setMTU(64);
  NODE_LOGF("📦 [BLE] Preferred ATT MTU 64: %s\n",
            mtuResult == 0 ? "ready" : "failed");

  pServer = NimBLEDevice::createServer();
  pServer->setCallbacks(new ServerCallbacks());

  NimBLEService *pService = pServer->createService(PLANKO_SERVICE_UUID);
  pImuCharacteristic = pService->createCharacteristic(
      PLANKO_CHARACTERISTIC_UUID,
      NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  pImuCharacteristic->setCallbacks(new CharacteristicCallbacks());
  pService->start();
  NODE_LOGF("🔍 [NODE-BLE] pImuChar handle: %d\n",
            pImuCharacteristic->getHandle());

  NimBLEAdvertising *pAdvertising = NimBLEDevice::getAdvertising();
  NimBLEAdvertisementData advData;
  advData.setFlags(0x06); // General Discovery, BR/EDR not supported
  advData.setName(bleName);
  pAdvertising->setAdvertisementData(advData);

  NimBLEAdvertisementData scanResponseData;
  scanResponseData.setCompleteServices(NimBLEUUID(PLANKO_SERVICE_UUID));
  pAdvertising->setScanResponseData(scanResponseData);

  pAdvertising->setMinInterval(32);
  pAdvertising->setMaxInterval(64);
  pAdvertising->start();

  NODE_LOGF("🚀 [BLE] Advertising as '%s' [%s] - Waiting for Gateway...\n",
            bleName, NimBLEDevice::getAddress().toString().c_str());
}

void loop() {
  unsigned long now = millis();

  // Battery telemetry is independent of IMU detection and sequence numbers.
  const bool batterySubscribed = pImuCharacteristic != nullptr &&
                                 pImuCharacteristic->getSubscribedCount() > 0;
  if ((batterySubscribed && !batteryWasSubscribed) ||
      now - lastBatterySampleTime >= BATTERY_INTERVAL_MS) {
    lastBatterySampleTime = now;
    BatteryPacket battery = readNodeBattery();
    if (batterySubscribed)
      pImuCharacteristic->notify(reinterpret_cast<uint8_t *>(&battery),
                                 sizeof(battery));
    if (battery.percent == BATTERY_PERCENT_UNKNOWN) {
      NODE_LOGF("[BATTERY] Node #%d GPIO%d: invalid reading (%u mV)\n", NODE_ID,
                BATTERY_ADC_PIN, static_cast<unsigned>(battery.millivolts));
    } else {
      NODE_LOGF("[BATTERY] Node #%d GPIO%d: %u mV, ~%u%%\n", NODE_ID,
                BATTERY_ADC_PIN, static_cast<unsigned>(battery.millivolts),
                static_cast<unsigned>(battery.percent));
    }
  }
  batteryWasSubscribed = batterySubscribed;

  // Check for Serial commands (e.g. CAL) non-blockingly
  if (Serial.available()) {
    static String rxCmd = "";
    while (Serial.available()) {
      char c = (char)Serial.read();
      if (c == '\n' || c == '\r') {
        rxCmd.trim();
        rxCmd.toUpperCase();
        if (rxCmd == "CAL") {
          imu.calibrate();
        }
        rxCmd = "";
      } else {
        rxCmd += c;
      }
    }
  }

  // Ensure advertising stays active if not connected
  static unsigned long lastAdvCheck = 0;
  if (!bleConnected && (now - lastAdvCheck >= 2000)) {
    lastAdvCheck = now;
    NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
    if (adv && !adv->isAdvertising()) {
      adv->start();
    }
  }

  // Read IMU and send BLE Notification
  // Fixed-period schedule in microseconds: 1000/60 ms is not a whole number of
  // milliseconds, and re-arming from "now" would let loop jitter lower the
  // rate.
  const unsigned long nowMicros = micros();
  if (nowMicros - lastSampleMicros >= SAMPLE_INTERVAL_US) {
    lastSampleMicros = (nowMicros - lastSampleMicros >= 2 * SAMPLE_INTERVAL_US)
                           ? nowMicros
                           : lastSampleMicros + SAMPLE_INTERVAL_US;
    const bool sampleReady =
        imu.isDetected ? imu.update() : (imu.update() && imu.isDetected);
    if (sampleReady && pImuCharacteristic != nullptr &&
        (bleConnected || pImuCharacteristic->getSubscribedCount() > 0)) {
      const uint16_t sequence = ++packetSequence;
      const uint32_t sampleTime = millis();

      const uint16_t peerMtu =
          (pServer != nullptr && bleConnectionHandle != 0xFFFF)
              ? pServer->getPeerMTU(bleConnectionHandle)
              : 0;
      if (peerMtu >= sizeof(CombinedImuPacket) + 3) {
        CombinedImuPacket pkt = {};
        pkt.nodeId = NODE_ID;
        pkt.sequence = sequence;
        pkt.timestamp = sampleTime;
        pkt.pitch = (int16_t)(imu.pitch * 100.0f);
        pkt.roll = (int16_t)(imu.roll * 100.0f);
        pkt.yaw = (int16_t)(imu.yaw * 100.0f);
        pkt.ax = (int16_t)(imu.ax * 100.0f);
        pkt.ay = (int16_t)(imu.ay * 100.0f);
        pkt.az = (int16_t)(imu.az * 100.0f);
        pkt.rawAx = imu.rawAx;
        pkt.rawAy = imu.rawAy;
        pkt.rawAz = imu.rawAz;
        pkt.rawGx = imu.rawGx;
        pkt.rawGy = imu.rawGy;
        pkt.rawGz = imu.rawGz;
        pkt.status = imu.isCalibrated ? 1 : 0;
        pkt.marker = COMBINED_IMU_PACKET_MARKER;
        pImuCharacteristic->notify((uint8_t *)&pkt, sizeof(pkt));
      } else {
        // Retain compatibility with older gateways that negotiate only MTU 23.
        ImuPacket telemetryPkt = {};
        telemetryPkt.nodeId = NODE_ID;
        telemetryPkt.sequence = sequence;
        telemetryPkt.timestamp = sampleTime;
        telemetryPkt.pitch = (int16_t)(imu.pitch * 100.0f);
        telemetryPkt.roll = (int16_t)(imu.roll * 100.0f);
        telemetryPkt.yaw = (int16_t)(imu.yaw * 100.0f);
        telemetryPkt.ax = (int16_t)(imu.ax * 100.0f);
        telemetryPkt.ay = (int16_t)(imu.ay * 100.0f);
        telemetryPkt.az = (int16_t)(imu.az * 100.0f);
        telemetryPkt.status = imu.isCalibrated ? 1 : 0;
        pImuCharacteristic->notify((uint8_t *)&telemetryPkt,
                                   sizeof(telemetryPkt));

        RawImuPacket rawPkt = {};
        rawPkt.nodeId = NODE_ID;
        rawPkt.sequence = sequence;
        rawPkt.timestamp = sampleTime;
        rawPkt.ax = imu.rawAx;
        rawPkt.ay = imu.rawAy;
        rawPkt.az = imu.rawAz;
        rawPkt.gx = imu.rawGx;
        rawPkt.gy = imu.rawGy;
        rawPkt.gz = imu.rawGz;
        rawPkt.marker = RAW_IMU_PACKET_MARKER | (imu.isCalibrated ? 1 : 0);
        pImuCharacteristic->notify((uint8_t *)&rawPkt, sizeof(rawPkt));
      }
    }
  }

#if (NODE_ID == 1) && ENABLE_NODE1_MAX30102
  // Background retry if MAX30102 was not ready at boot
  static unsigned long lastMaxRetryTime = 0;
  if (!max30102Detected && (now - lastMaxRetryTime >= 2000)) {
    lastMaxRetryTime = now;
    max30102Detected = initMax30102();
  }

  // Read MAX30102 sensor and process pulse oximetry
  if (max30102Detected) {
    max30102.check();
    while (max30102.available()) {
      currentRed = max30102.getFIFORed();
      currentIr = max30102.getFIFOIR();
      max30102.nextSample();
    }

    // Direct read fallback if FIFO empty
    if (currentIr == 0) {
      currentIr = max30102.getIR();
      currentRed = max30102.getRed();
    }

    // Finger & Heartbeat detection logic
    bool noRecentBeat = (lastBeat == 0 || (now - lastBeat > 2500));

    // If IR is low or no heartbeat detected recently, decay values to 0
    if (currentIr < 50000 || noRecentBeat) {
      currentBpm = 0.0f;
      currentSpo2 = 0;
      if (now - lastBeat > 3000) {
        currentFinger = false;
        for (byte x = 0; x < RATE_SIZE; x++)
          rates[x] = 0;
        rateSpot = 0;
        beatAvg = 0.0f;
      }
    }

    if (currentIr >= 50000) {
      if (checkForBeat(currentIr)) {
        long delta = now - lastBeat;
        lastBeat = now;
        if (delta > 270 && delta < 2000) { // Valid HR: 30-220 BPM
          float beatsPerMinute = 60.0f / (delta / 1000.0f);
          rates[rateSpot++] = (byte)round(beatsPerMinute);
          rateSpot %= RATE_SIZE;

          int sum = 0;
          byte count = 0;
          for (byte x = 0; x < RATE_SIZE; x++) {
            if (rates[x] > 0) {
              sum += rates[x];
              count++;
            }
          }

          // Require at least 2 consecutive rhythmic beats to confirm a real
          // human finger
          if (count >= 2) {
            beatAvg = (float)sum / count;
            currentBpm = beatAvg;
            currentFinger = true;

            if (currentIr > 0 && currentRed > 0) {
              float ratio = (float)currentRed / (float)currentIr;
              int estimatedSpo2 = (int)(110.0f - 25.0f * ratio);
              if (estimatedSpo2 > 100)
                estimatedSpo2 = 100;
              if (estimatedSpo2 < 85)
                estimatedSpo2 = 85;
              currentSpo2 = (uint8_t)estimatedSpo2;
            }
          }
        }
      }
    }

    // Transmit BioPacket via BLE Notifications at 4Hz (every 250ms)
    if (now - lastBioNotifyTime >= BIO_NOTIFY_INTERVAL_MS) {
      lastBioNotifyTime = now;
      if (pImuCharacteristic != nullptr &&
          (bleConnected || pImuCharacteristic->getSubscribedCount() > 0)) {
        BioPacket bioPkt;
        bioPkt.nodeId = NODE_ID;
        bioPkt.sequence = packetSequence;
        bioPkt.timestamp = now;
        bioPkt.bpm = (uint16_t)round(currentBpm * 10.0f);
        bioPkt.spo2 = currentSpo2;
        bioPkt.finger = currentFinger ? 1 : 0;
        bioPkt.red = currentRed;
        bioPkt.ir = currentIr;
        bioPkt.marker = BIO_PACKET_MARKER;
        pImuCharacteristic->notify((uint8_t *)&bioPkt, sizeof(bioPkt));
      }
    }
  }
#endif

  // Print telemetry to Serial once every 2 seconds
  if (now - lastSerialPrintTime >= 2000) {
    lastSerialPrintTime = now;
    if (Serial && Serial.availableForWrite() > 64) {
      size_t subs =
          pImuCharacteristic ? pImuCharacteristic->getSubscribedCount() : 0;
      uint16_t hdl = pImuCharacteristic ? pImuCharacteristic->getHandle() : 0;
      if (imu.isDetected) {
        Serial.printf("📊 [Node #%d][REAL IMU] Pitch: %5.1f° | Roll: %5.1f° | "
                      "BLE: %s (Subs: %u, hdl: %u) | Seq: %u\n",
                      NODE_ID, imu.pitch, imu.roll,
                      bleConnected ? "CONNECTED" : "ADVERTISING",
                      (unsigned int)subs, (unsigned int)hdl, packetSequence);
      } else {
        Serial.printf("⚠️ [Node #%d] MPU-6050 unavailable; waiting for real "
                      "sensor | BLE: %s\n",
                      NODE_ID, bleConnected ? "CONNECTED" : "ADVERTISING");
      }
#if (NODE_ID == 1) && ENABLE_NODE1_MAX30102
      if (max30102Detected) {
        Serial.printf("❤️ [Node #%d][MAX30102] IR: %u | Red: %u | BPM: %5.1f | "
                      "SpO2: %3u%% | Finger: %s\n",
                      NODE_ID, currentIr, currentRed, currentBpm,
                      (unsigned int)currentSpo2,
                      currentFinger ? "DETECTED" : "NO FINGER");
      } else {
        Serial.printf("⚠️ [Node #%d][MAX30102] Not responding at 0x57 (Check "
                      "SDA=8, SCL=9, 3.3V, GND)\n",
                      NODE_ID);
      }
#endif
    }
  }
}

#elif defined(ROLE_GATEWAY)
// ==============================================================================
// ----------------------------- ROLE: GATEWAY
// ----------------------------------
// ==============================================================================
#include "dataset_page.h"
#include "gateway_wifi_setup.h"
#include "imu_stream_json.h"
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <WebServer.h>
#include <WiFi.h>
#include <atomic>
#include <esp_random.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>

#if defined(RFP605_GATEWAY_INTEGRATION)
#include "rfp605_sensor.h"
#endif

constexpr uint8_t WifiSetupButtonPin = 9; // ESP32-C3 BOOT, active low.

// Node -> BLE -> Gateway -> local Docker Mosquitto -> subscribers.
// Update this destination if the PC's DHCP-assigned Wi-Fi address changes.
char MQTT_BROKER[16] = "192.168.1.192";
const uint16_t MQTT_PORT = 1883;
const char *TOPIC_IMU = "planko/imu";
const char *TOPIC_PAD = "planko/pad";
const char *TOPIC_STATUS = "planko/status";
const char *TOPIC_PRESSURE = "planko/pressure";
const char *TOPIC_BIO = "planko/bio";
char mqttClientId[32] = "PlanKO_Gateway_ESP32";
char mqttCommandTopic[80] = {};
char pendingMqttPadCommand[8] = {};
bool pendingMqttPadEvent = false;

// ==============================================================================
// RFP-602 Thin-Film Pressure Sensor Configuration
// ==============================================================================
#ifndef RFP602_PIN
#define RFP602_PIN 0 // ADC1_CH0 on ESP32-C3
#endif

const int RFP602_PRESS_THRESHOLD =
    300; // ADC threshold (0-4095) for detecting press
int rfp602RawValue = 0;
float rfp602Voltage = 0.0f;
bool rfp602Pressed = false;
bool rfp602LastPressedState = false;
unsigned long lastRfp602SampleTime = 0;
const unsigned long RFP602_SAMPLE_INTERVAL_MS =
    50; // Read ADC at 20Hz (every 50ms)
unsigned long lastRfp602MqttTime = 0;
const unsigned long RFP602_MQTT_INTERVAL_MS =
    250; // 4Hz MQTT stream (every 250ms = 4 packets/sec)

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);

// Wi-Fi TX power after association. Default 8.5 dBm: on the ESP32-C3 Super
// Mini a higher setting silently breaks the transmit path while reception
// still works, so Wi-Fi reports ONLINE (good RSSI) but no TCP packet reaches
// Mosquitto and MQTT never reconnects (broker drops it after 1.5x keepalive).
// Only raise this on a board with a proper antenna, e.g.
// -DGATEWAY_WIFI_TX_POWER=WIFI_POWER_13dBm. If MQTT then fails to reconnect,
// maintainMqttConnection() falls back to 8.5 dBm for the rest of the boot.
#ifndef GATEWAY_WIFI_TX_POWER
#define GATEWAY_WIFI_TX_POWER WIFI_POWER_8_5dBm
#endif

// Link diagnostics published in planko/imu (gateway{} and nodes[]) so a
// subscriber can measure stability without a serial cable.
struct GatewayLinkStats {
  uint32_t pubFails = 0;
  uint32_t mqttConnects = 0;
  uint32_t wifiDisconnects = 0;
  uint32_t pubMaxMs = 0;  // worst publish() duration, previous 5 s window
  uint32_t loopMaxMs = 0; // worst loop() duration, previous 5 s window
  uint32_t pubMaxWindow = 0;
  uint32_t loopMaxWindow = 0;
  uint32_t windowStart = 0;
  uint32_t pubOkWindow = 0; // successful planko/imu publishes this window
  uint32_t pubPerSec10 = 0; // previous window, messages per second x10
  uint32_t backlogMaxWindow = 0; // most samples one Node had waiting
  uint32_t backlogMax = 0;       // previous window (/ IMU_SAMPLE_HZ = lag, s)
};
GatewayLinkStats linkStats;
volatile uint32_t wifiDisconnectCount = 0;
std::atomic<bool> wifiTxBoosted{false};
// Cleared for the rest of the boot if MQTT cannot connect at the higher power.
bool wifiTxBoostAllowed = GATEWAY_WIFI_TX_POWER != WIFI_POWER_8_5dBm;

// Called from loop(): low power while (re)associating, configured power while
// connected. Logs RSSI so the effect is visible on the serial monitor.
void manageWifiTxPower() {
  static bool lowApplied = true; // setup() associates at 8.5 dBm
  const bool connected = WiFi.status() == WL_CONNECTED;
  if (!wifiTxBoostAllowed) {
    if (!lowApplied) {
      WiFi.setTxPower(WIFI_POWER_8_5dBm);
      lowApplied = true;
    }
    return;
  }
  if (connected && !wifiTxBoosted.load()) {
    WiFi.setTxPower(GATEWAY_WIFI_TX_POWER);
    wifiTxBoosted.store(true);
    lowApplied = false;
    Serial.printf("[WIFI] TX power -> %.1f dBm (RSSI %d dBm, channel %d)\n",
                  static_cast<int>(GATEWAY_WIFI_TX_POWER) / 4.0f,
                  static_cast<int>(WiFi.RSSI()),
                  static_cast<int>(WiFi.channel()));
  } else if (!connected && !lowApplied) {
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    lowApplied = true;
  }
}

void noteDuration(uint32_t &windowMax, uint32_t elapsed) {
  if (elapsed > windowMax)
    windowMax = elapsed;
}

void rollLinkStatsWindow(uint32_t now) {
  if (now - linkStats.windowStart < 5000)
    return;
  const uint32_t elapsed = now - linkStats.windowStart;
  linkStats.windowStart = now;
  linkStats.pubPerSec10 = linkStats.pubOkWindow * 10000 / elapsed;
  linkStats.pubOkWindow = 0;
  linkStats.backlogMax = linkStats.backlogMaxWindow;
  linkStats.backlogMaxWindow = 0;
  linkStats.pubMaxMs = linkStats.pubMaxWindow;
  linkStats.loopMaxMs = linkStats.loopMaxWindow;
  linkStats.pubMaxWindow = 0;
  linkStats.loopMaxWindow = 0;
}

// DHCP supplies the local address, route and DNS for the current Wi-Fi network.
// MQTT subscribers identify the Gateway by client ID, not by its local IP.

WebServer webServer(80);
Preferences nodeConfigPreferences;

// 16-Pad GPIO Hardware Configuration (ESP32-C3 Safe Pins)
// Note: L1 is set to -1 because GPIO 0 is used by analog RFP-602 pressure
// sensor
struct PadConfig {
  const char *name;
  int8_t pin;
};

// Direct pad GPIO inputs are disabled so the normal Gateway only handles the 3
// BLE IMU nodes.
const PadConfig PAD_CONFIGS[] = {
    {"L1", -1}, {"L2", -1}, {"L3", -1}, {"L4", -1}, {"L5", -1}, {"L6", -1},
    {"L7", -1}, {"L8", -1}, {"R1", -1}, {"R2", -1}, {"R3", -1}, {"R4", -1},
    {"R5", -1}, {"R6", -1}, {"R7", -1}, {"R8", -1}};

const size_t TOTAL_PADS = sizeof(PAD_CONFIGS) / sizeof(PAD_CONFIGS[0]);

struct PadSensorState {
  const char *sensorId;
  int8_t pin;
  int lastRawState;
  int debouncedState;
  unsigned long lastDebounceTime;
};

PadSensorState sensors[TOTAL_PADS];
const unsigned long DEBOUNCE_DELAY_MS = 40;

// BLE central supports four node slots; this Gateway session uses Nodes 1-3.
const int MAX_NODES = 4;
const uint8_t EXPECTED_NODE_IDS[] = {1, 2, 3};
const size_t EXPECTED_NODE_COUNT =
    sizeof(EXPECTED_NODE_IDS) / sizeof(EXPECTED_NODE_IDS[0]);
NodeTelemetry nodesTelemetry[MAX_NODES];
NimBLEClient *pNodeClients[MAX_NODES] = {nullptr, nullptr, nullptr, nullptr};
struct PendingBleNode {
  NimBLEAddress address;
  bool pending = false;
  bool connecting = false;
  uint32_t retryAfter = 0;
};
PendingBleNode pendingBleNodes[MAX_NODES];
portMUX_TYPE bleConnectMux = portMUX_INITIALIZER_UNLOCKED;
std::atomic<bool> bleScanRestartRequested{false};

// BLE link quality per node. RSSI is polled by the BLE manager task; the
// disconnect reason comes from a GAP listener because NimBLE-Arduino 1.4's
// onDisconnect() callback does not pass it.
volatile int8_t bleRssi[MAX_NODES] = {};
volatile uint32_t bleDisconnects[MAX_NODES] = {};
volatile uint16_t bleLastDisconnectReason[MAX_NODES] = {};
volatile uint32_t bleConnects[MAX_NODES] = {};

// Supervision timeout in 10 ms units. 2.0 s was too short for a body-worn
// node: a few hundred ms of body shadowing plus Wi-Fi coexistence slots
// regularly exceeded it (reason 0x208). 5.0 s rides through those fades.
const uint16_t BLE_SUPERVISION_TIMEOUT = 500;

// Base BLE connection interval in 1.25 ms units for Node 1 (+5 ms per node).
// 60 = 75 ms. See connectBlePeer() for why it is long; 24 restores the old
// 30 ms spacing.
#ifndef GATEWAY_BLE_INTERVAL_UNITS
#define GATEWAY_BLE_INTERVAL_UNITS 60
#endif
#if GATEWAY_BLE_INTERVAL_UNITS < 6 || GATEWAY_BLE_INTERVAL_UNITS > 300
#error "GATEWAY_BLE_INTERVAL_UNITS must be 6..300 (7.5 ms .. 375 ms)"
#endif

const char *bleDisconnectReasonText(uint16_t reason) {
  switch (reason) {
  case 0x208:
    return "supervision timeout: link lost (range/body shadowing/RF/brownout)";
  case 0x213:
    return "node closed the link";
  case 0x216:
    return "gateway closed the link";
  case 0x222:
    return "LL response timeout";
  case 0x23B:
    return "connection parameters rejected";
  case 0x23E:
    return "failed to establish (weak signal while connecting)";
  default:
    return "other";
  }
}

bool isExpectedBleNode(int nodeId) {
  for (size_t i = 0; i < EXPECTED_NODE_COUNT; ++i) {
    if (EXPECTED_NODE_IDS[i] == nodeId)
      return true;
  }
  return false;
}

int connectedExpectedBleNodeCount() {
  int connectedCount = 0;
  for (size_t i = 0; i < EXPECTED_NODE_COUNT; ++i) {
    const int idx = EXPECTED_NODE_IDS[i] - 1;
    if (nodesTelemetry[idx].connected)
      ++connectedCount;
  }
  return connectedCount;
}

const size_t DATASET_HISTORY_CAPACITY = 256;
const size_t DATASET_BATCH_LIMIT = 16;
// DatasetSample lives in imu_stream_json.h (shared with the host test).

struct NodeDatasetHistory {
  DatasetSample samples[DATASET_HISTORY_CAPACITY];
  size_t nextIndex;
  size_t count;
  uint32_t bootId;
};

NodeDatasetHistory datasetHistory[MAX_NODES] = {};
portMUX_TYPE datasetMux = portMUX_INITIALIZER_UNLOCKED;

void appendBatteryJson(JsonObject node, int idx) {
  portENTER_CRITICAL(&datasetMux);
  const bool received = nodesTelemetry[idx].batteryReceived;
  const uint16_t mv = nodesTelemetry[idx].batteryMillivolts;
  const uint8_t percent = nodesTelemetry[idx].batteryPercent;
  const uint32_t receivedAt = nodesTelemetry[idx].lastBatteryReceivedMillis;
  portEXIT_CRITICAL(&datasetMux);
  const bool packetRecent = received && millis() - receivedAt < 15000;
  const bool valid = packetRecent && nodesTelemetry[idx].connected &&
                     percent <= 100 && mv >= 2500 && mv <= 4500;
  node["battery_received"] = packetRecent;
  node["battery_valid"] = valid;
  node["battery_percent"] = nullptr;
  node["battery_mv"] = nullptr;
  if (packetRecent)
    node["battery_mv"] = mv;
  if (valid) {
    node["battery_percent"] = percent;
  }
}
uint16_t mqttPublishedSequence[MAX_NODES] = {};
uint32_t mqttPublishedBootId[MAX_NODES] = {};
bool mqttPublishedCursorValid[MAX_NODES] = {};
char nodeSensorUids[MAX_NODES][20] = {};
uint32_t gatewayBootId = 0;

struct NodeConfig {
  char name[32];
  char mountSite[20];
  char bodyPart[20];
  char side[8];
};

NodeConfig nodeConfigs[MAX_NODES] = {
    {"Node 1 - Upper Back", "upper_back", "back", "unknown"},
    {"Node 2 - Lower Back", "lumbar", "back", "unknown"},
    {"Node 3 - Wrist", "wrist", "wrist", "unknown"},
    {"Node 4", "other", "other", "unknown"}};

unsigned long lastMqttStreamTime = 0;
// planko/imu messages per second, set in platformio.ini. The IMU data rate is
// IMU_SAMPLE_HZ regardless: each message carries every new sample in
// samples[] with unchanged keys. Each message repeats ~500 B of per-node
// metadata, so 10 msg/s carries the same 20 Hz data in ~36% fewer bytes and
// half the TCP writes (test/test_stream_payload.cpp). Use 20 for the old
// one-sample-per-message cadence.
#ifndef MQTT_STREAM_HZ
#define MQTT_STREAM_HZ 10
#endif
#if MQTT_STREAM_HZ < 1 || MQTT_STREAM_HZ > 50
#error "MQTT_STREAM_HZ must be between 1 and 50"
#endif
const unsigned long MQTT_STREAM_INTERVAL_MS = 1000UL / MQTT_STREAM_HZ;
// Samples per node per MQTT message. Only ~1 interval's worth is normally
// queued, but after a Wi-Fi/TCP stall the backlog must drain fast: with the
// old 2-sample limit a 5 s stall took another ~5 s to clear, which is the
// 3-17 Hz swing subscribers saw. 4x one interval (min 8) clears it in about a
// second. publishImuStream() halves the batch on its own if the JSON would
// not fit the MQTT buffer.
const size_t MQTT_SAMPLES_PER_INTERVAL =
    (IMU_SAMPLE_HZ * MQTT_STREAM_INTERVAL_MS + 999) / 1000;
const size_t MQTT_SAMPLE_BATCH_LIMIT =
    4 * MQTT_SAMPLES_PER_INTERVAL > 8 ? 4 * MQTT_SAMPLES_PER_INTERVAL : 8;
// Largest planko/imu payload per message; must stay below lwIP's 5760-byte
// TCP send buffer. 3 nodes x 4 samples is ~4.4 KB (test_stream_payload).
#ifndef MQTT_MAX_MESSAGE_BYTES
#define MQTT_MAX_MESSAGE_BYTES 4500
#endif
// If MQTT reports connected but nothing has been published for this long,
// the TCP session is assumed stuck and restarted.
const uint32_t MQTT_PUBLISH_STALL_MS = 8000;
unsigned long lastMqttReconnectAttempt = 0;
uint32_t lastMqttPublishOkMs = 0;
unsigned long lastBleScanTime = 0;
const unsigned long STALE_TIMEOUT_MS =
    15000; // Force disconnect if no data for 15s (prevents network jitter from
           // dropping BLE)
bool isScanning = false;

// Forward declaration
void sendPadPressEvent(const char *sensorId);
void gatewayMqttCallback(char *topic, byte *payload, unsigned int length);
bool publishImuStream();
void readRfp602Sensor();
void maintainMqttConnection();
void resumeBleScanIfNeeded(bool forceRestart = false);
void handleNodesApi();
void handleNodeConfigApi();
void handleSamplesApi();
void loadNodeConfigs();
void setupDatasetServer();

// BLE Client Callbacks
class GatewayClientCallbacks : public NimBLEClientCallbacks {
public:
  uint8_t nodeId;
  GatewayClientCallbacks(uint8_t id) : nodeId(id) {}

  void onConnect(NimBLEClient *pClient) override {
    const int idx = nodeId - 1;
    String uid = pClient->getPeerAddress().toString().c_str();
    uid.replace(":", "");
    uid.toLowerCase();
    uid.toCharArray(nodeSensorUids[idx], sizeof(nodeSensorUids[idx]));
    portENTER_CRITICAL(&datasetMux);
    nodesTelemetry[idx].batteryReceived = false;
    datasetHistory[idx].nextIndex = 0;
    datasetHistory[idx].count = 0;
    datasetHistory[idx].bootId = esp_random();
    if (datasetHistory[idx].bootId == 0)
      datasetHistory[idx].bootId = 1;
    portEXIT_CRITICAL(&datasetMux);
    Serial.printf("✅ [GATEWAY-BLE] Connected to IMU Node #%d [%s]\n", nodeId,
                  pClient->getPeerAddress().toString().c_str());
    nodesTelemetry[idx].connected = true;
    nodesTelemetry[idx].lastReceivedMillis = millis();
    bleConnects[idx] = bleConnects[idx] + 1;
  }

  void onDisconnect(NimBLEClient *pClient) override {
    const uint16_t reason = bleLastDisconnectReason[nodeId - 1];
    Serial.printf("❌ [GATEWAY-BLE] Disconnected from IMU Node #%d: reason "
                  "0x%03X (%s), last RSSI %d dBm, total disconnects %u\n",
                  nodeId, static_cast<unsigned>(reason),
                  bleDisconnectReasonText(reason),
                  static_cast<int>(bleRssi[nodeId - 1]),
                  static_cast<unsigned>(bleDisconnects[nodeId - 1]));
    bleRssi[nodeId - 1] = 0;
    nodesTelemetry[nodeId - 1].connected = false;
    nodesTelemetry[nodeId - 1].lastReceivedMillis = 0;
    nodesTelemetry[nodeId - 1].lastSequence = 0;

    // The NimBLE host owns callback execution. Scanner/client lifecycle stays
    // in loop(); callbacks never delete objects used by a connection attempt.
    bleScanRestartRequested.store(true);
  }
};

// Runs in the NimBLE host task before the client's own disconnect handling,
// while getConnId() still identifies the link.
ble_gap_event_listener gatewayGapListener;
int onGatewayGapEvent(struct ble_gap_event *event, void *) {
  if (event->type != BLE_GAP_EVENT_DISCONNECT)
    return 0;
  for (int i = 0; i < MAX_NODES; ++i) {
    if (pNodeClients[i] != nullptr &&
        pNodeClients[i]->getConnId() == event->disconnect.conn.conn_handle) {
      bleLastDisconnectReason[i] =
          static_cast<uint16_t>(event->disconnect.reason);
      bleDisconnects[i] = bleDisconnects[i] + 1;
      break;
    }
  }
  return 0;
}

// BLE Notification Callback for receiving ImuPacket from Nodes
void notifyCallback(NimBLERemoteCharacteristic *pRemoteChar, uint8_t *pData,
                    size_t length, bool isNotify) {
  // Handle short battery packets before the legacy 20-byte length guard.
  if (length == sizeof(BatteryPacket) &&
      pData[sizeof(BatteryPacket) - 1] == BATTERY_PACKET_MARKER) {
    BatteryPacket battery;
    memcpy(&battery, pData, sizeof(battery));
    if (battery.nodeId < 1 || battery.nodeId > MAX_NODES ||
        (battery.percent > 100 && battery.percent != BATTERY_PERCENT_UNKNOWN))
      return;
    const int idx = battery.nodeId - 1;
    const bool valid = battery.percent <= 100 && battery.millivolts >= 2500 &&
                       battery.millivolts <= 4500;
    portENTER_CRITICAL(&datasetMux);
    nodesTelemetry[idx].batteryMillivolts = battery.millivolts;
    nodesTelemetry[idx].batteryPercent =
        valid ? battery.percent : BATTERY_PERCENT_UNKNOWN;
    nodesTelemetry[idx].batteryReceived = true;
    nodesTelemetry[idx].lastBatteryReceivedMillis = millis();
    portEXIT_CRITICAL(&datasetMux);
    // Do not update IMU freshness or sequence/loss counters for battery data.
    if (valid)
      Serial.printf("[GW-BATTERY] Node #%u: %u mV, ~%u%%\n",
                    static_cast<unsigned>(battery.nodeId),
                    static_cast<unsigned>(battery.millivolts),
                    static_cast<unsigned>(battery.percent));
    return;
  }
  if (length < sizeof(ImuPacket)) {
    Serial.printf("⚠️ [GW-NOTIFY-LEN] Short packet: %u bytes (expected %u)\n",
                  (unsigned int)length, (unsigned int)sizeof(ImuPacket));
    return;
  }

  // Biomarker notification (MAX30102 on Node 1)
  if (length == sizeof(BioPacket) &&
      (pData[sizeof(BioPacket) - 1] & BIO_PACKET_MARKER_MASK) ==
          BIO_PACKET_MARKER) {
    const BioPacket *bio = (const BioPacket *)pData;
    if (bio->nodeId >= 1 && bio->nodeId <= MAX_NODES) {
      int idx = bio->nodeId - 1;
      nodesTelemetry[idx].bpm = bio->bpm / 10.0f;
      nodesTelemetry[idx].spo2 = bio->spo2;
      nodesTelemetry[idx].finger = (bio->finger != 0);
      nodesTelemetry[idx].rawRed = bio->red;
      nodesTelemetry[idx].rawIr = bio->ir;
      nodesTelemetry[idx].lastReceivedMillis = millis();

      static unsigned long lastBioLog = 0;
      if (millis() - lastBioLog >= 1000) {
        lastBioLog = millis();
        Serial.printf("📥 [GW-BIO] Node #%d | IR: %lu | Red: %lu | BPM: %.1f | "
                      "SpO2: %u%% | Finger: %s\n",
                      bio->nodeId, (unsigned long)bio->ir,
                      (unsigned long)bio->red, nodesTelemetry[idx].bpm,
                      nodesTelemetry[idx].spo2,
                      nodesTelemetry[idx].finger ? "YES" : "NO");
      }
    }
    return;
  }

  // New nodes send telemetry and raw IMU axes together in one 33-byte
  // notification. The link negotiates ATT MTU 64 before enabling this format.
  if (length == sizeof(CombinedImuPacket) &&
      pData[sizeof(CombinedImuPacket) - 1] == COMBINED_IMU_PACKET_MARKER) {
    const CombinedImuPacket *pkt =
        reinterpret_cast<const CombinedImuPacket *>(pData);
    if (pkt->nodeId < 1 || pkt->nodeId > MAX_NODES)
      return;

    const int idx = pkt->nodeId - 1;
    NodeTelemetry &telemetry = nodesTelemetry[idx];
    const unsigned long receivedAt = millis();
    const bool sequenceWrapped =
        telemetry.lastSequence > 60000 && pkt->sequence < 100;
    if (sequenceWrapped) {
      portENTER_CRITICAL(&datasetMux);
      datasetHistory[idx].nextIndex = 0;
      datasetHistory[idx].count = 0;
      datasetHistory[idx].bootId = esp_random();
      if (datasetHistory[idx].bootId == 0)
        datasetHistory[idx].bootId = 1;
      portEXIT_CRITICAL(&datasetMux);
      telemetry.lastSequence = 0;
    }

    if (telemetry.lastSequence == 0) {
      Serial.printf(
          "🎉 [GW-RECV] First combined packet from Node #%d! Seq: %u\n",
          pkt->nodeId, static_cast<unsigned>(pkt->sequence));
    } else {
      const uint16_t sequenceDelta =
          static_cast<uint16_t>(pkt->sequence - telemetry.lastSequence);
      if (sequenceDelta > 1 && sequenceDelta < 0x8000) {
        const uint16_t dropped = sequenceDelta - 1;
        telemetry.totalDropped += dropped;
        static unsigned long lastGapLogTime[MAX_NODES] = {0, 0, 0, 0};
        if (receivedAt - lastGapLogTime[idx] >= 1000) {
          lastGapLogTime[idx] = receivedAt;
          Serial.printf(
              "⚠️ [GATEWAY-BLE] Node #%d missed %u combined samples; total=%u\n",
              pkt->nodeId, static_cast<unsigned>(dropped),
              static_cast<unsigned>(telemetry.totalDropped));
        }
      }
    }

    telemetry.lastSequence = pkt->sequence;
    telemetry.lastTimestamp = pkt->timestamp;
    telemetry.pitch = pkt->pitch / 100.0f;
    telemetry.roll = pkt->roll / 100.0f;
    telemetry.yaw = pkt->yaw / 100.0f;
    telemetry.ax = pkt->ax / 100.0f;
    telemetry.ay = pkt->ay / 100.0f;
    telemetry.az = pkt->az / 100.0f;
    telemetry.gx = (pkt->rawGx / 65.5f) * 0.01745329252f;
    telemetry.gy = (pkt->rawGy / 65.5f) * 0.01745329252f;
    telemetry.gz = (pkt->rawGz / 65.5f) * 0.01745329252f;
    telemetry.status = pkt->status;
    telemetry.lastReceivedMillis = receivedAt;
    telemetry.lastRawReceivedMillis = receivedAt;

    DatasetSample sample = {};
    sample.timestamp = pkt->timestamp;
    sample.sequence = pkt->sequence;
    sample.rawAx = pkt->rawAx;
    sample.rawAy = pkt->rawAy;
    sample.rawAz = pkt->rawAz;
    sample.rawGx = pkt->rawGx;
    sample.rawGy = pkt->rawGy;
    sample.rawGz = pkt->rawGz;
    sample.pitch = pkt->pitch;
    sample.roll = pkt->roll;
    sample.yaw = pkt->yaw;
    sample.ax = pkt->ax;
    sample.ay = pkt->ay;
    sample.az = pkt->az;
    sample.status = pkt->status;
    sample.telemetryValid = true;
    portENTER_CRITICAL(&datasetMux);
    NodeDatasetHistory &history = datasetHistory[idx];
    history.samples[history.nextIndex] = sample;
    history.nextIndex = (history.nextIndex + 1) % DATASET_HISTORY_CAPACITY;
    if (history.count < DATASET_HISTORY_CAPACITY)
      ++history.count;
    portEXIT_CRITICAL(&datasetMux);

    static unsigned long lastCombinedLogTime[MAX_NODES] = {0, 0, 0, 0};
    if (receivedAt - lastCombinedLogTime[idx] >= 1000) {
      lastCombinedLogTime[idx] = receivedAt;
      Serial.printf("📥 [GW-RECV] Node #%d [COMBINED] | Seq: %5u | "
                    "P: %5.1f R: %5.1f Y: %5.1f | Drops: %u\n",
                    pkt->nodeId, static_cast<unsigned>(pkt->sequence),
                    telemetry.pitch, telemetry.roll, telemetry.yaw,
                    static_cast<unsigned>(telemetry.totalDropped));
    }
    return;
  }

  // Raw six-axis notification used only by the local Dataset recorder.
  if (length == sizeof(RawImuPacket) &&
      (pData[sizeof(RawImuPacket) - 1] & RAW_IMU_PACKET_MARKER_MASK) ==
          RAW_IMU_PACKET_MARKER) {
    const RawImuPacket *raw = (const RawImuPacket *)pData;
    if (raw->nodeId < 1 || raw->nodeId > MAX_NODES)
      return;
    const int idx = raw->nodeId - 1;
    DatasetSample sample = {};
    sample.timestamp = raw->timestamp;
    sample.sequence = raw->sequence;
    sample.rawAx = raw->ax;
    sample.rawAy = raw->ay;
    sample.rawAz = raw->az;
    sample.rawGx = raw->gx;
    sample.rawGy = raw->gy;
    sample.rawGz = raw->gz;
    sample.status = raw->marker & 1;
    nodesTelemetry[idx].lastRawReceivedMillis = millis();
    nodesTelemetry[idx].gx = (raw->gx / 65.5f) * 0.01745329252f;
    nodesTelemetry[idx].gy = (raw->gy / 65.5f) * 0.01745329252f;
    nodesTelemetry[idx].gz = (raw->gz / 65.5f) * 0.01745329252f;
    if (nodesTelemetry[idx].lastSequence == raw->sequence) {
      sample.telemetryValid = true;
      sample.pitch = (int16_t)roundf(nodesTelemetry[idx].pitch * 100.0f);
      sample.roll = (int16_t)roundf(nodesTelemetry[idx].roll * 100.0f);
      sample.yaw = (int16_t)roundf(nodesTelemetry[idx].yaw * 100.0f);
      sample.ax = (int16_t)roundf(nodesTelemetry[idx].ax * 100.0f);
      sample.ay = (int16_t)roundf(nodesTelemetry[idx].ay * 100.0f);
      sample.az = (int16_t)roundf(nodesTelemetry[idx].az * 100.0f);
    }
    portENTER_CRITICAL(&datasetMux);
    NodeDatasetHistory &history = datasetHistory[idx];
    history.samples[history.nextIndex] = sample;
    history.nextIndex = (history.nextIndex + 1) % DATASET_HISTORY_CAPACITY;
    if (history.count < DATASET_HISTORY_CAPACITY)
      ++history.count;
    portEXIT_CRITICAL(&datasetMux);
    return;
  }

  if (length != sizeof(ImuPacket)) {
    Serial.printf(
        "⚠️ [GW-NOTIFY-LEN] Unexpected packet: %u bytes (expected %u)\n",
        (unsigned int)length, (unsigned int)sizeof(ImuPacket));
    return;
  }

  const ImuPacket *pkt = (const ImuPacket *)pData;
  if (pkt->nodeId < 1 || pkt->nodeId > MAX_NODES)
    return;

  int idx = pkt->nodeId - 1;
  NodeTelemetry &telemetry = nodesTelemetry[idx];

  const bool sequenceWrapped =
      telemetry.lastSequence > 60000 && pkt->sequence < 100;
  if (sequenceWrapped) {
    portENTER_CRITICAL(&datasetMux);
    datasetHistory[idx].nextIndex = 0;
    datasetHistory[idx].count = 0;
    datasetHistory[idx].bootId = esp_random();
    if (datasetHistory[idx].bootId == 0)
      datasetHistory[idx].bootId = 1;
    portEXIT_CRITICAL(&datasetMux);
    telemetry.lastSequence = 0;
  }

  if (telemetry.lastSequence == 0) {
    Serial.printf("🎉 [GW-RECV] First packet from Node #%d received! Seq: %u\n",
                  pkt->nodeId, pkt->sequence);
  }

  // Check packet drop sequence
  if (telemetry.lastSequence != 0) {
    const uint16_t sequenceDelta =
        static_cast<uint16_t>(pkt->sequence - telemetry.lastSequence);
    if (sequenceDelta > 1 && sequenceDelta < 0x8000) {
      const uint16_t dropped = sequenceDelta - 1;
      telemetry.totalDropped += dropped;
      Serial.printf(
          "⚠️ [GATEWAY-BLE] Node #%d Dropped %u packets (Seq: %u -> %u)\n",
          pkt->nodeId, dropped, telemetry.lastSequence, pkt->sequence);
    }
  }
  telemetry.lastSequence = pkt->sequence;
  telemetry.lastTimestamp = pkt->timestamp;
  telemetry.pitch = pkt->pitch / 100.0f;
  telemetry.roll = pkt->roll / 100.0f;
  telemetry.yaw = pkt->yaw / 100.0f;
  telemetry.ax = pkt->ax / 100.0f;
  telemetry.ay = pkt->ay / 100.0f;
  telemetry.az = pkt->az / 100.0f;
  telemetry.status = pkt->status;
  telemetry.lastReceivedMillis = millis();

  // Log live telemetry from node (rate-limited to 1s per node)
  static unsigned long lastNodeLogTime[MAX_NODES] = {0, 0, 0, 0};
  if (millis() - lastNodeLogTime[idx] >= 1000) {
    lastNodeLogTime[idx] = millis();
    Serial.printf("📥 [GW-RECV] Node #%d%s | Seq: %5u | Pitch: %5.1f° | Roll: "
                  "%5.1f° | Yaw: %5.1f° | Drops: %u\n",
                  pkt->nodeId, (pkt->status == 2) ? " [MOCK]" : " [REAL]",
                  pkt->sequence, telemetry.pitch, telemetry.roll, telemetry.yaw,
                  static_cast<unsigned>(telemetry.totalDropped));
  }
}

// Advertised Device Callback
class AdvertisedDeviceCallbacks : public NimBLEAdvertisedDeviceCallbacks {
  void onResult(NimBLEAdvertisedDevice *advertisedDevice) override {
    int id = 0;
    std::string name = advertisedDevice->getName();
    if (name.rfind("PlanKO_IMU_", 0) == 0 && name.length() == 12) {
      id = name[11] - '0';
    }

    // Only the configured Nodes participate in this Gateway session.
    if (isExpectedBleNode(id)) {
      int idx = id - 1;
      // If node is already connected, ignore advertisement
      if (nodesTelemetry[idx].connected) {
        return;
      }

      // Copy only the address. Advertised objects belong to the scanner and
      // can disappear on clearResults(); no shared heap pointer crosses tasks.
      const NimBLEAddress address = advertisedDevice->getAddress();
      bool queued = false;
      const uint32_t now = millis();
      portENTER_CRITICAL(&bleConnectMux);
      PendingBleNode &pending = pendingBleNodes[idx];
      if (!pending.pending && !pending.connecting &&
          (pending.retryAfter == 0 ||
           static_cast<int32_t>(now - pending.retryAfter) >= 0)) {
        pending.address = address;
        pending.pending = true;
        queued = true;
      }
      portEXIT_CRITICAL(&bleConnectMux);
      if (queued) {
        Serial.printf("🔎 [GATEWAY-BLE] Found Node #%d ('%s') [%s] RSSI: %d\n",
                      id, name.c_str(), address.toString().c_str(),
                      advertisedDevice->getRSSI());
      }
    }
  }
};

void resumeBleScanIfNeeded(bool forceRestart) {
  const int connectedCount = connectedExpectedBleNodeCount();
  const bool missingExpectedNode =
      connectedCount < static_cast<int>(EXPECTED_NODE_COUNT);
  static int lastExpectedConnectedCount = -1;

  NimBLEScan *pScan = NimBLEDevice::getScan();
  if (!pScan)
    return;

  if (missingExpectedNode) {
    uint16_t desiredWindow = (connectedCount == 0) ? 120 : 32;
    // Restart scan if:
    // 1. Scanner is not currently running
    // 2. forceRestart requested (e.g. immediately on disconnect)
    // 3. Expected connected count changed (adjust 75%/20% scan duty cycle).
    // Keep a healthy scan running instead of interrupting discovery every 3 s.
    bool shouldRestart = forceRestart || !pScan->isScanning() ||
                         (connectedCount != lastExpectedConnectedCount);

    if (shouldRestart) {
      lastExpectedConnectedCount = connectedCount;

      if (pScan->isScanning()) {
        pScan->stop();
      }
      pScan->clearResults();
      pScan->setInterval(160);         // 100ms
      pScan->setWindow(desiredWindow); // 75ms (no nodes) or 20ms (coexistence)
      pScan->setActiveScan(false); // Passive scan: immediate ADV_IND reception
                                   // without RF collision
      if (!pScan->start(0, nullptr, false))
        Serial.printf("[GATEWAY-BLE] Scan start failed (connected %d/%u); will retry\n",
                      connectedCount, static_cast<unsigned>(EXPECTED_NODE_COUNT));
    }
  } else {
    // All expected Nodes are connected. Stop scanning so the Gateway radio can
    // focus on the active BLE links and Wi-Fi; restart if an expected Node
    // drops.
    if (pScan->isScanning()) {
      pScan->stop();
      pScan->clearResults();
    }
    lastExpectedConnectedCount = connectedCount;
  }
}

bool connectBlePeer(int idx, const NimBLEAddress &peerAddr) {
  const int id = idx + 1;
  // Each Node owns one client for its lifetime. Reusing another Node's client
  // leaves stale aliases in pNodeClients and routes callbacks to the wrong ID.
  NimBLEClient *pClient = pNodeClients[idx];
  if (pClient == nullptr) {
    pClient = NimBLEDevice::createClient();
    if (pClient == nullptr) {
      Serial.printf("❌ [GATEWAY-BLE] Could not create client for Node #%d\n",
                    id);
      return false;
    }
    pClient->setClientCallbacks(new GatewayClientCallbacks(id), true);
    pNodeClients[idx] = pClient;
  }
  if (pClient->isConnected())
    return nodesTelemetry[idx].connected;
  // Give each BLE link a distinct connection interval (so the three links do
  // not keep colliding) and disable slave latency.
  //
  // The C3 has one 2.4 GHz radio shared by BLE and Wi-Fi. With 30-45 ms
  // intervals the three links needed ~87 connection events/s and Wi-Fi was
  // starved: measured gateway ping 14-1623 ms (avg 444 ms) and a single MQTT
  // publish blocking 5.5 s with 3 nodes connected, vs 2 ms with none. Longer
  // intervals carry 1-2 queued notifications per event at 20 Hz (node buffers
  // hold ~12) and cut events to ~40/s, returning airtime to Wi-Fi.
  // BLE units are 1.25 ms: Nodes 1-4 use 75, 80, 85 and 90 ms by default.
  // Supervision timeout is BLE_SUPERVISION_TIMEOUT (5.0 s).
  const uint16_t connectionInterval =
      static_cast<uint16_t>(GATEWAY_BLE_INTERVAL_UNITS + (4 * (id - 1)));
  pClient->setConnectionParams(connectionInterval, connectionInterval, 0,
                               BLE_SUPERVISION_TIMEOUT);
  Serial.printf("[GATEWAY-BLE] Node #%d requested interval: %u ms, latency 0, "
                "supervision %u ms\n",
                id, static_cast<unsigned>(connectionInterval * 5U / 4U),
                static_cast<unsigned>(BLE_SUPERVISION_TIMEOUT * 10U));
  // connect() blocks only the BLE manager task now, not MQTT publishing.
  pClient->setConnectTimeout(5);

  if (!pClient->connect(peerAddr, true)) {
    Serial.printf("❌ [GATEWAY-BLE] Failed to connect to Node #%d (NimBLE "
                  "error=%d; will retry)\n",
                  id, pClient->getLastError());
    return false;
  }

  NimBLERemoteService *pRemoteService =
      pClient->getService(PLANKO_SERVICE_UUID);
  if (pRemoteService == nullptr) {
    Serial.printf("❌ [GATEWAY-BLE] Failed to find service on Node #%d\n", id);
    pClient->disconnect();
    return false;
  }

  NimBLERemoteCharacteristic *pRemoteChar =
      pRemoteService->getCharacteristic(PLANKO_CHARACTERISTIC_UUID);
  if (pRemoteChar == nullptr || !pRemoteChar->canNotify()) {
    Serial.printf(
        "❌ [GATEWAY-BLE] Failed to find notify characteristic on Node #%d\n",
        id);
    pClient->disconnect();
    return false;
  }

  // Check CCCD descriptor
  NimBLERemoteDescriptor *pDesc =
      pRemoteChar->getDescriptor(NimBLEUUID((uint16_t)0x2902));
  Serial.printf("🔍 [GATEWAY-BLE] Node #%d Char handle: %d, CCCD handle: %d, "
                "canNotify: %d\n",
                id, pRemoteChar->getHandle(), pDesc ? pDesc->getHandle() : 0,
                pRemoteChar->canNotify());

  // Subscribe with response = false (standard non-blocking write to CCCD)
  bool subOk = pRemoteChar->subscribe(true, notifyCallback, false);
  Serial.printf("🔍 [GATEWAY-BLE] Node #%d subscribe returned: %s\n", id,
                subOk ? "TRUE" : "FALSE");

  if (!subOk || !pClient->isConnected()) {
    Serial.printf(
        "❌ [GATEWAY-BLE] Failed to subscribe to Node #%d notifications\n", id);
    pClient->disconnect();
    return false;
  }

  Serial.printf("🎉 [GATEWAY-BLE] Successfully subscribed to Node #%d "
                "telemetry! ATT MTU=%u\n",
                id, static_cast<unsigned>(pClient->getMTU()));
  nodesTelemetry[idx].connected = true;
  nodesTelemetry[idx].lastReceivedMillis = millis();
  nodesTelemetry[idx].lastSequence = 0;
  return true;
}

void connectToNode(int idx) {
  NimBLEAddress peerAddr;
  portENTER_CRITICAL(&bleConnectMux);
  PendingBleNode &pending = pendingBleNodes[idx];
  if (!pending.pending || pending.connecting) {
    portEXIT_CRITICAL(&bleConnectMux);
    return;
  }
  peerAddr = pending.address;
  pending.pending = false;
  pending.connecting = true;
  portEXIT_CRITICAL(&bleConnectMux);

  Serial.printf("⏳ [GATEWAY-BLE] Connecting to Node #%d [%s]...\n", idx + 1,
                peerAddr.toString().c_str());
  NimBLEScan *pScan = NimBLEDevice::getScan();
  if (pScan && pScan->isScanning())
    pScan->stop();

  GatewayWifiSetup::maintainAdvertising(false);
  const bool connected = connectBlePeer(idx, peerAddr);
  const uint32_t retryAfter = connected ? 0 : millis() + 3000;
  portENTER_CRITICAL(&bleConnectMux);
  pending.connecting = false;
  pending.retryAfter = retryAfter;
  portEXIT_CRITICAL(&bleConnectMux);
  // Keep weaker/unavailable Nodes from monopolizing retries; the next loop can
  // connect a different pending Node during this Node's cooldown.
  resumeBleScanIfNeeded(true);
  GatewayWifiSetup::maintainAdvertising(true);
}

uint32_t mqttConnectFailures = 0;
uint32_t mqttWifiResets = 0;
void recoverFromMqttConnectFailure();

void maintainMqttConnection() {
  if (WiFi.status() != WL_CONNECTED) {
    return;
  }
  if (!mqttClient.connected()) {
    unsigned long now = millis();
    // 2 s retry: BLE keeps filling the 256-sample ring (12.8 s per node)
    // meanwhile, so a quick reconnect means the backlog is still there to
    // flush instead of being overwritten.
    if (now - lastMqttReconnectAttempt > 2000) {
      lastMqttReconnectAttempt = now;
      Serial.printf("[MQTT] Connecting to %s:%u... ", MQTT_BROKER, MQTT_PORT);
      IPAddress brokerAddress;
      if (WiFi.hostByName(MQTT_BROKER, brokerAddress) != 1) {
        Serial.println("DNS lookup failed; checking DHCP network settings");
        Serial.printf("[WIFI] IP=%s Gateway=%s DNS1=%s DNS2=%s\n",
                      WiFi.localIP().toString().c_str(),
                      WiFi.gatewayIP().toString().c_str(),
                      WiFi.dnsIP(0).toString().c_str(),
                      WiFi.dnsIP(1).toString().c_str());
        recoverFromMqttConnectFailure();
        lastMqttReconnectAttempt = millis();
        return;
      }
      mqttClient.setServer(brokerAddress, MQTT_PORT);
      // Connect with Last Will and Testament on planko/status (non-retained)
      if (mqttClient.connect(mqttClientId, TOPIC_STATUS, 0, false, "offline")) {
        Serial.println("CONNECTED! 🎉");
        // Disable Nagle. Each planko/imu message is a few TCP segments; with
        // Nagle the last segment waits for the broker's ACK, and with Wi-Fi
        // modem sleep (required for BLE coexistence) that ACK can wait for
        // the next beacon (~100-300 ms). That alone caps and bunches the
        // stream far below 20 Hz.
        wifiClient.setNoDelay(true);
        ++linkStats.mqttConnects;
        mqttConnectFailures = 0;
        lastMqttPublishOkMs = millis();
        mqttClient.publish(TOPIC_STATUS, "online", false);
        if (mqttClient.subscribe(mqttCommandTopic, 0)) {
          Serial.printf("📡 [MQTT] Ready! Publishing '%s', '%s', '%s'; "
                        "listening on '%s'\n",
                        TOPIC_IMU, TOPIC_PAD, TOPIC_PRESSURE, mqttCommandTopic);
        } else {
          Serial.printf("⚠️ [MQTT] Subscribe failed for '%s'\n",
                        mqttCommandTopic);
        }
      } else {
        Serial.printf("failed, rc=%d (will retry in 2s)\n", mqttClient.state());
        recoverFromMqttConnectFailure();
      }
      lastMqttReconnectAttempt = millis();
    }
  }
}

// Wi-Fi can look connected (RX fine, RSSI fine) while the transmit path is
// dead, so a stuck MQTT reconnect must repair Wi-Fi itself instead of
// retrying forever.
void recoverFromMqttConnectFailure() {
  ++mqttConnectFailures;
  if (mqttConnectFailures == 2 && wifiTxBoostAllowed) {
    wifiTxBoostAllowed = false;
    wifiTxBoosted.store(false);
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    Serial.println("⚠️ [WIFI] MQTT unreachable at boosted TX power; using "
                   "8.5 dBm for the rest of this boot");
  }
  if (mqttConnectFailures >= 5) {
    mqttConnectFailures = 0;
    ++mqttWifiResets;
    Serial.printf("⚠️ [WIFI] MQTT unreachable for 5 attempts while Wi-Fi "
                  "reports connected (RSSI %d dBm); resetting Wi-Fi link "
                  "(reset #%u)\n",
                  static_cast<int>(WiFi.RSSI()),
                  static_cast<unsigned>(mqttWifiResets));
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    WiFi.disconnect(false, false);
    WiFi.reconnect();
  }
}

bool isKnownPad(const char *sensorId) {
  if (sensorId == nullptr || sensorId[0] == '\0')
    return false;
  for (size_t i = 0; i < TOTAL_PADS; ++i) {
    if (strcmp(PAD_CONFIGS[i].name, sensorId) == 0)
      return true;
  }
  return false;
}

void gatewayMqttCallback(char *topic, byte *payload, unsigned int length) {
  if (topic == nullptr || strcmp(topic, mqttCommandTopic) != 0 ||
      payload == nullptr || length == 0)
    return;
  JsonDocument command;
  if (deserializeJson(command, payload, length)) {
    Serial.println("[MQTT] Ignored malformed Gateway command");
    return;
  }

  const char *targetGateway = command["gatewayId"] | "";
  if (strcmp(targetGateway, mqttClientId) != 0)
    return;

  const char *cmd = command["cmd"] | "";
  if (strcmp(cmd, "pad") == 0) {
    const char *pad = command["pad"] | "";
    if (isKnownPad(pad)) {
      snprintf(pendingMqttPadCommand, sizeof(pendingMqttPadCommand), "%s", pad);
      pendingMqttPadEvent = true;
    } else {
      Serial.printf("[MQTT] Ignored unknown pad command: '%s'\n", pad);
    }
  }
}

void sendPadPressEvent(const char *sensorId) {
  char jsonBuffer[128];
  snprintf(jsonBuffer, sizeof(jsonBuffer),
           "{\"sensorId\":\"%s\",\"value\":1,\"gatewayId\":\"%s\"}", sensorId,
           mqttClientId);
  if (mqttClient.connected()) {
    mqttClient.publish(TOPIC_PAD, jsonBuffer);
  }
  Serial.printf("⚡ [PAD EVENT] %s (Published to %s)\n", sensorId, TOPIC_PAD);
}

// Cursor positions to commit once a planko/imu message is accepted by TCP.
struct StreamCursor {
  bool advance[MAX_NODES];
  uint16_t sequence[MAX_NODES];
  uint32_t bootId[MAX_NODES];
  size_t remaining[MAX_NODES]; // samples still queued after this message
};

// Fills doc with one planko-imu-v3 message carrying up to batchLimit new
// samples per node. Returns the number of connected nodes.
int buildImuStream(JsonDocument &doc, size_t batchLimit, uint32_t mqttSeq,
                   bool includeDiagnostics, StreamCursor &cursorOut) {
  int connectedCount = 0;
  for (int i = 0; i < MAX_NODES; i++) {
    if (nodesTelemetry[i].connected)
      connectedCount++;
  }

  const unsigned long now = millis();
  doc["type"] = "imu_stream";
  doc["schema"] = "planko-imu-v3";
  appendImuRowKeys(doc["rowKeys"].to<JsonArray>());
  doc["units"]["accel"] = "m/s^2";
  doc["units"]["gyro"] = "rad/s";
  doc["units"]["orientation"] = "degrees";

  JsonObject gw = doc["gateway"].to<JsonObject>();
  gw["uptimeMs"] = now;
  gw["connectedNodes"] = connectedCount;
  gw["mqttSeq"] = mqttSeq;
  gw["clientId"] = mqttClientId;
  gw["bootId"] = gatewayBootId;
  gw["commandTopic"] = mqttCommandTopic;
  gw["imuSampleHz"] = IMU_SAMPLE_HZ;
  gw["streamHz"] = MQTT_STREAM_HZ;
  if (includeDiagnostics) {
    // Stability diagnostics, ~1 Hz only (tools/stability_report.py).
    gw["wifiRssi"] = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0;
    gw["wifiDisconnects"] = wifiDisconnectCount;
    gw["mqttReconnects"] =
        linkStats.mqttConnects > 0 ? linkStats.mqttConnects - 1 : 0;
    gw["pubFails"] = linkStats.pubFails;
    gw["pubMaxMs"] = linkStats.pubMaxMs;
    gw["loopMaxMs"] = linkStats.loopMaxMs;
    gw["batchLimit"] = batchLimit;
  }

  JsonArray nodes = doc["nodes"].to<JsonArray>();
  for (int i = 0; i < MAX_NODES; i++) {
    const bool nodeConnected =
        nodesTelemetry[i].connected &&
        (nodesTelemetry[i].lastReceivedMillis == 0 ||
         (now - nodesTelemetry[i].lastReceivedMillis) < STALE_TIMEOUT_MS);
    DatasetSample latestSample = {};
    DatasetSample newSamples[MQTT_SAMPLE_BATCH_LIMIT] = {};
    size_t newSampleCount = 0;
    size_t pendingCount = 0;
    uint32_t nodeBootId = 0;
    bool hasSample = false;
    cursorOut.advance[i] = false;

    portENTER_CRITICAL(&datasetMux);
    const NodeDatasetHistory &history = datasetHistory[i];
    if (history.count > 0) {
      const size_t oldest =
          (history.nextIndex + DATASET_HISTORY_CAPACITY - history.count) %
          DATASET_HISTORY_CAPACITY;
      latestSample =
          history.samples[(history.nextIndex + DATASET_HISTORY_CAPACITY - 1) %
                          DATASET_HISTORY_CAPACITY];
      nodeBootId = history.bootId;
      hasSample = true;

      const bool sameCursorEpoch =
          mqttPublishedCursorValid[i] && mqttPublishedBootId[i] == nodeBootId;
      uint16_t cursor =
          sameCursorEpoch
              ? mqttPublishedSequence[i]
              : static_cast<uint16_t>(history.samples[oldest].sequence - 1);

      for (size_t j = 0; j < history.count; ++j) {
        const DatasetSample &candidate =
            history.samples[(oldest + j) % DATASET_HISTORY_CAPACITY];
        const uint16_t delta =
            static_cast<uint16_t>(candidate.sequence - cursor);
        if (delta == 0 || delta >= 0x8000)
          continue;
        ++pendingCount;
        if (newSampleCount < batchLimit) {
          newSamples[newSampleCount++] = candidate;
          cursor = candidate.sequence;
        }
      }
      if (newSampleCount > 0) {
        cursorOut.advance[i] = true;
        cursorOut.sequence[i] = cursor;
        cursorOut.bootId[i] = nodeBootId;
      }
    }
    portEXIT_CRITICAL(&datasetMux);
    cursorOut.remaining[i] = pendingCount - newSampleCount;

    // Flush buffered samples even after a BLE disconnect. Keep connected nodes
    // in the stream for live status; disconnected nodes appear only while a
    // batch is waiting to be published.
    if (!nodeConnected && newSampleCount == 0)
      continue;

    JsonObject n = nodes.add<JsonObject>();
    n["nodeId"] = i + 1;
    // Battery changes slowly and training does not use it: send it with the
    // ~1 Hz diagnostics only (subscribers keep the last value in between).
    if (includeDiagnostics)
      appendBatteryJson(n, i);
    n["sensor_uid"] = nodeSensorUids[i];
    n["mount_site"] = nodeConfigs[i].mountSite;
    n["body_part"] = nodeConfigs[i].bodyPart;
    n["side"] = nodeConfigs[i].side;
    n["boot_id"] = nodeBootId;
    n["connected"] = nodeConnected;
    n["seq"] =
        hasSample ? latestSample.sequence : nodesTelemetry[i].lastSequence;
    n["ts"] =
        hasSample ? latestSample.timestamp : nodesTelemetry[i].lastTimestamp;
    n["valid"] =
        hasSample && now - nodesTelemetry[i].lastRawReceivedMillis < 1000;
    n["calibrated"] = hasSample && latestSample.status == 1;
    // IMU bias calibration is not a relative-orientation calibration profile.
    n["relative_orientation_valid"] = false;
    n["pitch"] = imuRound(nodesTelemetry[i].pitch, 10.0);
    n["roll"] = imuRound(nodesTelemetry[i].roll, 10.0);
    n["yaw"] = imuRound(nodesTelemetry[i].yaw, 10.0);
    n["dropped"] = nodesTelemetry[i].totalDropped;
    n["isMock"] = (nodesTelemetry[i].status == 2);
    if (includeDiagnostics) {
      // Link diagnostics (additive keys, ~1 Hz to keep messages small).
      n["rssi"] = bleRssi[i];
      n["disconnects"] = bleDisconnects[i];
      n["lastDisconnectReason"] = bleLastDisconnectReason[i];
      n["backlog"] = pendingCount - newSampleCount;
      // lastReceivedMillis is written by the BLE host task and can be newer
      // than `now`; unsigned subtraction would then wrap to ~4.29e9.
      const uint32_t received = nodesTelemetry[i].lastReceivedMillis;
      const int32_t age = static_cast<int32_t>(now - received);
      n["ageMs"] = received > 0 && age > 0 ? age : 0;
    }

    JsonArray acc = n["accel"].to<JsonArray>();
    if (hasSample) {
      acc.add(imuAccelMs2(latestSample, 0));
      acc.add(imuAccelMs2(latestSample, 1));
      acc.add(imuAccelMs2(latestSample, 2));
      JsonArray gyro = n["gyro"].to<JsonArray>();
      gyro.add(imuGyroRads(latestSample.rawGx));
      gyro.add(imuGyroRads(latestSample.rawGy));
      gyro.add(imuGyroRads(latestSample.rawGz));
    } else {
      acc.add(imuRound(nodesTelemetry[i].ax, 1000.0));
      acc.add(imuRound(nodesTelemetry[i].ay, 1000.0));
      acc.add(imuRound(nodesTelemetry[i].az, 1000.0));
    }

    JsonArray batch = n["rows"].to<JsonArray>();
    for (size_t j = 0; j < newSampleCount; ++j)
      appendImuRow(batch, newSamples[j]);
  }
  return connectedCount;
}

// Drops a TCP connection whose MQTT byte stream can no longer be trusted
// (a publish wrote only part of a packet) and reconnects on the next loop.
// Unsent samples stay in the per-node ring buffers, so nothing is skipped.
void restartMqttSession(const char *why) {
  Serial.printf("⚠️ [MQTT] Restarting session: %s\n", why);
  wifiClient.stop(); // no DISCONNECT packet: the stream is already broken
  lastMqttReconnectAttempt = millis() - 2001; // retry immediately
}

// Returns true when a message was published and samples are still queued, so
// loop() can send the next batch right away instead of waiting a full tick.
bool publishImuStream() {
  if (!mqttClient.connected())
    return false;

  static uint32_t mqttSequence = 0;
  // Each message must fit lwIP's TCP send buffer (5760 B in this core). A
  // larger write has to wait for broker ACKs mid-packet; with Wi-Fi modem
  // sleep and BLE coexistence that wait can exceed WiFiClient's retry limit,
  // leaving half an MQTT packet on the wire (measured: 7482 B catch-up
  // message failed, broker then dropped the corrupted stream). Backlog is
  // drained with several capped messages instead of one big one.
  // PubSubClient also needs fixed header (<=5) + topic length (2) + topic.
  const size_t bufferPayload =
      mqttClient.getBufferSize() - 7 - strlen(TOPIC_IMU);
  const size_t maxPayload = bufferPayload < MQTT_MAX_MESSAGE_BYTES
                                ? bufferPayload
                                : MQTT_MAX_MESSAGE_BYTES;
  static uint32_t lastDiagnosticsMs = 0;
  const bool includeDiagnostics = millis() - lastDiagnosticsMs >= 1000;
  JsonDocument doc;
  StreamCursor cursor = {};
  int connectedCount = 0;
  size_t payloadLen = 0;
  size_t batchLimit = MQTT_SAMPLE_BATCH_LIMIT;
  for (;;) {
    doc.clear();
    connectedCount = buildImuStream(doc, batchLimit, mqttSequence,
                                    includeDiagnostics, cursor);
    payloadLen = measureJson(doc);
    if (payloadLen <= maxPayload || batchLimit == 1)
      break;
    batchLimit /= 2; // Too big for one TCP send buffer: split the backlog.
  }
  ++mqttSequence;

  String output;
  output.reserve(payloadLen + 1);
  serializeJson(doc, output);
  // A failed heap allocation leaves the String short; publishing it would
  // send truncated JSON and silently advance the cursors.
  const bool serializedOk = output.length() == payloadLen;
  bool pubOk = false;
  bool writeFailed = false;
  if (serializedOk && payloadLen <= maxPayload) {
    const uint32_t publishStart = millis();
    pubOk = mqttClient.publish(TOPIC_IMU, output.c_str());
    noteDuration(linkStats.pubMaxWindow, millis() - publishStart);
    writeFailed = !pubOk;
  }
  if (pubOk) {
    lastMqttPublishOkMs = millis();
    ++linkStats.pubOkWindow;
    if (includeDiagnostics)
      lastDiagnosticsMs = millis();
    bool backlogRemaining = false;
    for (int i = 0; i < MAX_NODES; ++i) {
      if (!cursor.advance[i])
        continue;
      mqttPublishedSequence[i] = cursor.sequence[i];
      mqttPublishedBootId[i] = cursor.bootId[i];
      mqttPublishedCursorValid[i] = true;
      noteDuration(linkStats.backlogMaxWindow, cursor.remaining[i]);
      if (cursor.remaining[i] > 0)
        backlogRemaining = true;
    }
    return backlogRemaining;
  }

  // Cursors stay put: the same samples are retried on the next attempt.
  ++linkStats.pubFails;
  if (!serializedOk) {
    Serial.printf("⚠️ [MQTT] JSON serialization incomplete (%u of %u bytes, "
                  "heap %u, largest block %u); retrying\n",
                  static_cast<unsigned>(output.length()),
                  static_cast<unsigned>(payloadLen),
                  static_cast<unsigned>(ESP.getFreeHeap()),
                  static_cast<unsigned>(ESP.getMaxAllocHeap()));
  }
  if (writeFailed)
    restartMqttSession("publish wrote a partial packet");
  static unsigned long lastPubFailLog = 0;
  if (millis() - lastPubFailLog > 3000) {
    lastPubFailLog = millis();
    Serial.printf(
        "⚠️ [MQTT] Publish to '%s' failed: rc=%d payload=%u bytes buffer=%u "
        "bytes connectedNodes=%d fails=%u\n",
        TOPIC_IMU, mqttClient.state(), static_cast<unsigned>(payloadLen),
        static_cast<unsigned>(mqttClient.getBufferSize()), connectedCount,
        static_cast<unsigned>(linkStats.pubFails));
  }
  return false;
}

void readRfp602Sensor() {
  // Normal Gateway runs 3 BLE IMU nodes only (no RFP sensor polling).
  return;
}

#if defined(RFP605_GATEWAY_INTEGRATION)
void publishRfp605Stream() {
  if (!mqttClient.connected())
    return;
  Rfp605Sample samples[16] = {};
  const size_t count = rfp605ReadQueuedSamples(samples, 16);
  if (count == 0)
    return;

  JsonDocument doc;
  doc["type"] = "rfp605_stream";
  doc["schema"] = "planko-rfp605-v1";
  doc["gatewayId"] = mqttClientId;
  doc["boot_id"] = gatewayBootId;
  doc["scan_interval_ms"] = 50;
  doc["sample_count"] = count;
  doc["queue_dropped_samples"] = rfp605DroppedSamples();
  JsonArray records = doc["samples"].to<JsonArray>();
  for (size_t i = 0; i < count; ++i) {
    const Rfp605Sample &sample = samples[i];
    JsonObject row = records.add<JsonObject>();
    char sensorId[16];
    snprintf(sensorId, sizeof(sensorId), "RFP605_C%02u",
             static_cast<unsigned>(sample.channel));
    row["id"] = sensorId;
    row["channel"] = sample.channel;
    row["seq"] = sample.sequence;
    row["sample_ms"] = sample.sampleMs;
    row["baseline_raw"] = sample.baselineRaw;
    row["press_delta_raw"] = sample.pressDeltaRaw;
    row["deviation_raw"] = sample.deviationRaw;
    row["pressure_raw"] = sample.pressureRaw;
    row["voltage_mV"] = sample.voltageMv;
    row["pressed"] = sample.pressed;
    row["event"] = sample.pressed ? "pressed" : "released";
  }

  String output;
  serializeJson(doc, output);
  if (!mqttClient.publish(TOPIC_PRESSURE, output.c_str())) {
    static unsigned long lastPublishError = 0;
    const unsigned long now = millis();
    if (now - lastPublishError >= 3000) {
      lastPublishError = now;
      Serial.printf("[MQTT] RFP605 publish to '%s' failed (rc=%d)\n",
                    TOPIC_PRESSURE, mqttClient.state());
    }
  }
}

void logRfp605StateChanges() {
  static uint16_t previousMask = 0;
  const uint16_t currentMask = rfp605PressedMask();
  const uint16_t changedMask = currentMask ^ previousMask;
  if (changedMask == 0)
    return;

  for (uint8_t channel = 0; channel < 16; ++channel) {
    const uint16_t bit = static_cast<uint16_t>(1U << channel);
    if ((changedMask & bit) == 0)
      continue;

    Serial.printf("[RFP605] %s C%u | pressed mask=0x%04X\n",
                  (currentMask & bit) ? "PRESSED" : "RELEASED",
                  static_cast<unsigned>(channel),
                  static_cast<unsigned>(currentMask));
  }
  previousMask = currentMask;
}
#endif

void publishBioTelemetry() {
  static unsigned long lastPublish = 0;
  const unsigned long now = millis();
  if (!mqttClient.connected() || !nodesTelemetry[0].connected ||
      now - lastPublish < 250)
    return;
  lastPublish = now;
  JsonDocument doc;
  doc["nodeId"] = 1;
  doc["bpm"] = nodesTelemetry[0].bpm;
  doc["spo2"] = nodesTelemetry[0].spo2;
  doc["finger"] = nodesTelemetry[0].finger;
  doc["red"] = nodesTelemetry[0].rawRed;
  doc["ir"] = nodesTelemetry[0].rawIr;
  String output;
  serializeJson(doc, output);
  mqttClient.publish(TOPIC_BIO, output.c_str());
}

void handlePadInputs() {
  unsigned long now = millis();
  for (size_t i = 0; i < TOTAL_PADS; i++) {
    if (sensors[i].pin < 0)
      continue;

    int rawReading = digitalRead(sensors[i].pin);
    if (rawReading != sensors[i].lastRawState) {
      sensors[i].lastDebounceTime = now;
    }

    if ((now - sensors[i].lastDebounceTime) > DEBOUNCE_DELAY_MS) {
      if (rawReading != sensors[i].debouncedState) {
        sensors[i].debouncedState = rawReading;
        if (sensors[i].debouncedState == LOW) {
          sendPadPressEvent(sensors[i].sensorId);
        }
      }
    }
    sensors[i].lastRawState = rawReading;
  }
}

void handleSerialSimulator() {
  if (!Serial.available())
    return;
  String input = Serial.readStringUntil('\n');
  input.trim();
  input.toUpperCase();
  if (input.length() == 0)
    return;

  if (input == "HELP") {
    Serial.println("\n--- [PlanKO Gateway Simulator] ---");
    Serial.println("Type 'L1' - 'L8' or 'R1' - 'R8' to trigger pad event");
    Serial.println("Type 'RFP' or 'PRESSURE' to read RFP-602 sensor");
    Serial.println("Type 'STATUS' to see connected BLE nodes & stats");
    Serial.println("Type 'WIFIPIN' to show BLE Wi-Fi setup info (no PIN required)");
    Serial.println("Type 'WIFISETUP' to restart into BLE Wi-Fi setup");
    return;
  }

  if (input == "WIFISETUP") {
    GatewayWifiSetup::requestOnRestart();
    return;
  }
  if (input == "WIFICONFIG?" || input.startsWith(GatewayWifiSetup::SerialCommand)) {
    GatewayWifiSetup::handleSerialLine(input.c_str());
    return;
  }
  if (input == "WIFIPIN") {
    GatewayWifiSetup::printPin();
    return;
  }

  if (input == "RFP" || input == "PRESSURE") {
#if defined(RFP605_GATEWAY_INTEGRATION)
    Serial.printf("[RFP605] Active mask=0x%04X | Pressed mask=0x%04X\n",
                  static_cast<unsigned>(RFP605_ACTIVE_MASK),
                  static_cast<unsigned>(rfp605PressedMask()));
#else
    Serial.printf("🎯 [RFP-602] Raw ADC: %d | Voltage: %.2fV | State: %s\n",
                  rfp602RawValue, rfp602Voltage,
                  rfp602Pressed ? "PRESSED" : "IDLE");
#endif
    return;
  }

  if (input == "STATUS") {
    Serial.println("\n--- [Gateway Telemetry Status] ---");
    for (int i = 0; i < MAX_NODES; i++) {
      Serial.printf(
          "  Node #%d: %s | Seq: %u | Dropped: %u | P:%.1f R:%.1f Y:%.1f\n",
          i + 1, nodesTelemetry[i].connected ? "CONNECTED" : "OFFLINE",
          nodesTelemetry[i].lastSequence,
          static_cast<unsigned>(nodesTelemetry[i].totalDropped),
          nodesTelemetry[i].pitch, nodesTelemetry[i].roll,
          nodesTelemetry[i].yaw);
    }
    Serial.printf("  MQTT: %s | Gateway IP: %s\n\n",
                  mqttClient.connected() ? "CONNECTED" : "DISCONNECTED",
                  WiFi.localIP().toString().c_str());
    return;
  }

  for (size_t i = 0; i < TOTAL_PADS; i++) {
    if (input == PAD_CONFIGS[i].name) {
      Serial.printf("🎮 [SIMULATOR] Triggered: %s\n", input.c_str());
      sendPadPressEvent(PAD_CONFIGS[i].name);
      return;
    }
  }
}

bool isAllowedConfigValue(const String &value, const char *const allowed[],
                          size_t count) {
  for (size_t i = 0; i < count; ++i) {
    if (value == allowed[i])
      return true;
  }
  return false;
}

void loadNodeConfigs() {
  static const char *const sites[] = {"upper_back", "lumbar", "wrist"};
  static const char *const bodyParts[] = {"back", "wrist"};
  static const char *const sides[] = {"unknown", "left", "right"};
  // Create the namespace on first boot; read-only open reports NOT_FOUND on
  // fresh boards. Keep the compiled defaults if NVS itself is unavailable.
  if (!nodeConfigPreferences.begin("node_cfg", false)) {
    Serial.println("[NODES] NVS unavailable; using default mounting settings");
    return;
  }
  for (int i = 0; i < MAX_NODES; ++i) {
    char key[16];
    snprintf(key, sizeof(key), "name%d", i + 1);
    String name =
        nodeConfigPreferences.isKey(key)
            ? nodeConfigPreferences.getString(key, nodeConfigs[i].name)
            : String(nodeConfigs[i].name);
    if (name.length() > 0)
      name.toCharArray(nodeConfigs[i].name, sizeof(nodeConfigs[i].name));

    snprintf(key, sizeof(key), "site%d", i + 1);
    String site =
        nodeConfigPreferences.isKey(key)
            ? nodeConfigPreferences.getString(key, nodeConfigs[i].mountSite)
            : String(nodeConfigs[i].mountSite);
    if (isAllowedConfigValue(site, sites, sizeof(sites) / sizeof(sites[0])))
      site.toCharArray(nodeConfigs[i].mountSite,
                       sizeof(nodeConfigs[i].mountSite));

    snprintf(key, sizeof(key), "body%d", i + 1);
    String body =
        nodeConfigPreferences.isKey(key)
            ? nodeConfigPreferences.getString(key, nodeConfigs[i].bodyPart)
            : String(nodeConfigs[i].bodyPart);
    if (isAllowedConfigValue(body, bodyParts,
                             sizeof(bodyParts) / sizeof(bodyParts[0])))
      body.toCharArray(nodeConfigs[i].bodyPart,
                       sizeof(nodeConfigs[i].bodyPart));

    snprintf(key, sizeof(key), "side%d", i + 1);
    String side =
        nodeConfigPreferences.isKey(key)
            ? nodeConfigPreferences.getString(key, nodeConfigs[i].side)
            : String(nodeConfigs[i].side);
    if (isAllowedConfigValue(side, sides, sizeof(sides) / sizeof(sides[0])))
      side.toCharArray(nodeConfigs[i].side, sizeof(nodeConfigs[i].side));
  }
  nodeConfigPreferences.end();
}

void handleNodesApi() {
  JsonDocument doc;
  doc["ip"] = WiFi.localIP().toString();
  doc["uptime_ms"] = millis();
  doc["mqtt"] = mqttClient.connected();
  JsonArray list = doc["nodes"].to<JsonArray>();
  int connectedCount = 0;
  for (int i = 0; i < MAX_NODES; ++i) {
    const uint32_t lastReceived = nodesTelemetry[i].lastReceivedMillis;
    const bool hasData =
        lastReceived > 0 && millis() - lastReceived < STALE_TIMEOUT_MS;
    uint32_t bootId;
    portENTER_CRITICAL(&datasetMux);
    bootId = datasetHistory[i].bootId;
    portEXIT_CRITICAL(&datasetMux);
    if (nodesTelemetry[i].connected)
      ++connectedCount;
    JsonObject node = list.add<JsonObject>();
    node["nodeId"] = i + 1;
    appendBatteryJson(node, i);
    node["name"] = nodeConfigs[i].name;
    node["mount_site"] = nodeConfigs[i].mountSite;
    node["body_part"] = nodeConfigs[i].bodyPart;
    node["side"] = nodeConfigs[i].side;
    node["sensor_uid"] = nodeSensorUids[i];
    node["connected"] = nodesTelemetry[i].connected;
    node["hasData"] = hasData;
    node["latest_seq"] = nodesTelemetry[i].lastSequence;
    node["total_dropped"] = nodesTelemetry[i].totalDropped;
    node["boot_id"] = bootId;
  }
  doc["connectedNodes"] = connectedCount;
  String output;
  serializeJson(doc, output);
  webServer.send(200, "application/json", output);
}

void handleNodeConfigApi() {
  static const char *const sites[] = {"upper_back", "lumbar", "wrist"};
  static const char *const bodyParts[] = {"back", "wrist"};
  static const char *const sides[] = {"unknown", "left", "right"};
  if (!webServer.hasArg("node_id")) {
    webServer.send(400, "application/json",
                   "{\"message\":\"node_id is required\"}");
    return;
  }
  const int nodeId = webServer.arg("node_id").toInt();
  if (nodeId < 1 || nodeId > MAX_NODES) {
    webServer.send(400, "application/json",
                   "{\"message\":\"node_id must be 1..4\"}");
    return;
  }
  const String name = webServer.arg("name");
  const String site = webServer.arg("mount_site");
  const String body = webServer.arg("body_part");
  const String side = webServer.arg("side");
  if (name.length() == 0 || name.length() >= sizeof(nodeConfigs[0].name) ||
      !isAllowedConfigValue(site, sites, sizeof(sites) / sizeof(sites[0])) ||
      !isAllowedConfigValue(body, bodyParts,
                            sizeof(bodyParts) / sizeof(bodyParts[0])) ||
      !isAllowedConfigValue(side, sides, sizeof(sides) / sizeof(sides[0]))) {
    webServer.send(400, "application/json",
                   "{\"message\":\"invalid node configuration\"}");
    return;
  }

  char nameKey[16], siteKey[16], bodyKey[16], sideKey[16];
  snprintf(nameKey, sizeof(nameKey), "name%d", nodeId);
  snprintf(siteKey, sizeof(siteKey), "site%d", nodeId);
  snprintf(bodyKey, sizeof(bodyKey), "body%d", nodeId);
  snprintf(sideKey, sizeof(sideKey), "side%d", nodeId);
  nodeConfigPreferences.begin("node_cfg", false);
  const size_t savedName = nodeConfigPreferences.putString(nameKey, name);
  const size_t savedSite = nodeConfigPreferences.putString(siteKey, site);
  const size_t savedBody = nodeConfigPreferences.putString(bodyKey, body);
  const size_t savedSide = nodeConfigPreferences.putString(sideKey, side);
  nodeConfigPreferences.end();
  if (savedName == 0 || savedSite == 0 || savedBody == 0 || savedSide == 0) {
    webServer.send(500, "application/json",
                   "{\"message\":\"could not save node configuration\"}");
    return;
  }

  name.toCharArray(nodeConfigs[nodeId - 1].name,
                   sizeof(nodeConfigs[nodeId - 1].name));
  site.toCharArray(nodeConfigs[nodeId - 1].mountSite,
                   sizeof(nodeConfigs[nodeId - 1].mountSite));
  body.toCharArray(nodeConfigs[nodeId - 1].bodyPart,
                   sizeof(nodeConfigs[nodeId - 1].bodyPart));
  side.toCharArray(nodeConfigs[nodeId - 1].side,
                   sizeof(nodeConfigs[nodeId - 1].side));
  webServer.send(200, "application/json", "{\"ok\":true}");
}

bool isSequenceAfter(uint16_t sequence, uint16_t afterSequence) {
  return static_cast<int16_t>(sequence - afterSequence) > 0;
}

void handleSamplesApi() {
  static DatasetSample snapshot[MAX_NODES][DATASET_BATCH_LIMIT];
  static size_t snapshotCount[MAX_NODES] = {};
  static uint32_t snapshotBootId[MAX_NODES] = {};
  static bool snapshotOverflow[MAX_NODES] = {};

  portENTER_CRITICAL(&datasetMux);
  for (int i = 0; i < MAX_NODES; ++i) {
    const NodeDatasetHistory &history = datasetHistory[i];
    snapshotCount[i] = history.count < DATASET_BATCH_LIMIT
                           ? history.count
                           : DATASET_BATCH_LIMIT;
    snapshotOverflow[i] = history.count > DATASET_BATCH_LIMIT;
    snapshotBootId[i] = history.bootId;
    const size_t oldest =
        (history.nextIndex + DATASET_HISTORY_CAPACITY - snapshotCount[i]) %
        DATASET_HISTORY_CAPACITY;
    for (size_t j = 0; j < snapshotCount[i]; ++j) {
      snapshot[i][j] = history.samples[(oldest + j) % DATASET_HISTORY_CAPACITY];
    }
  }
  portEXIT_CRITICAL(&datasetMux);

  JsonDocument doc;
  doc["gateway_boot_id"] = gatewayBootId;
  doc["units"]["accel"] = "m/s^2";
  doc["units"]["gyro"] = "rad/s";
  JsonArray nodes = doc["nodes"].to<JsonArray>();
  const uint32_t now = millis();
  for (int i = 0; i < MAX_NODES; ++i) {
    char bootKey[32], sequenceKey[32];
    snprintf(bootKey, sizeof(bootKey), "n%d_boot_id", i + 1);
    snprintf(sequenceKey, sizeof(sequenceKey), "n%d_after_seq", i + 1);
    const bool hasCursor =
        webServer.hasArg(bootKey) && webServer.hasArg(sequenceKey) &&
        static_cast<uint32_t>(strtoul(webServer.arg(bootKey).c_str(), nullptr,
                                      10)) == snapshotBootId[i];
    const uint16_t afterSequence =
        hasCursor ? static_cast<uint16_t>(strtoul(
                        webServer.arg(sequenceKey).c_str(), nullptr, 10))
                  : 0;

    bool dropped = !hasCursor && snapshotOverflow[i];
    if (hasCursor && snapshotCount[i] > 0) {
      const uint16_t expected = static_cast<uint16_t>(afterSequence + 1);
      bool expectedStillBuffered = false;
      for (size_t j = 0; j < snapshotCount[i]; ++j) {
        if (snapshot[i][j].sequence == expected)
          expectedStillBuffered = true;
      }
      dropped = isSequenceAfter(snapshot[i][snapshotCount[i] - 1].sequence,
                                afterSequence) &&
                !expectedStillBuffered;
    }

    JsonObject node = nodes.add<JsonObject>();
    const uint32_t lastReceived = nodesTelemetry[i].lastReceivedMillis;
    node["nodeId"] = i + 1;
    node["name"] = nodeConfigs[i].name;
    node["mount_site"] = nodeConfigs[i].mountSite;
    node["body_part"] = nodeConfigs[i].bodyPart;
    node["side"] = nodeConfigs[i].side;
    node["sensor_uid"] = nodeSensorUids[i];
    node["connected"] = nodesTelemetry[i].connected;
    node["hasData"] = lastReceived > 0 && now - lastReceived < STALE_TIMEOUT_MS;
    node["boot_id"] = snapshotBootId[i];
    node["latest_seq"] =
        snapshotCount[i] ? snapshot[i][snapshotCount[i] - 1].sequence : 0;
    node["total_dropped"] = nodesTelemetry[i].totalDropped;
    node["dropped"] = dropped;
    JsonArray samples = node["samples"].to<JsonArray>();
    for (size_t j = 0; j < snapshotCount[i]; ++j) {
      const DatasetSample &source = snapshot[i][j];
      if (hasCursor && !isSequenceAfter(source.sequence, afterSequence))
        continue;
      JsonObject sample = samples.add<JsonObject>();
      sample["sample_ms"] = source.timestamp;
      sample["sensor_uid"] = nodeSensorUids[i];
      sample["mount_site"] = nodeConfigs[i].mountSite;
      sample["body_part"] = nodeConfigs[i].bodyPart;
      sample["side"] = nodeConfigs[i].side;
      sample["boot_id"] = snapshotBootId[i];
      sample["accel_unit"] = "m/s^2";
      sample["gyro_unit"] = "rad/s";
      sample["relative_orientation_valid"] = false;
      sample["seq"] = source.sequence;
      sample["raw_ax"] = source.rawAx;
      sample["raw_ay"] = source.rawAy;
      sample["raw_az"] = source.rawAz;
      sample["raw_gx"] = source.rawGx;
      sample["raw_gy"] = source.rawGy;
      sample["raw_gz"] = source.rawGz;
      const float rawAxG = source.rawAx / 8192.0f;
      const float rawAyG = source.rawAy / 8192.0f;
      const float rawAzG = source.rawAz / 8192.0f;
      const float accelX =
          source.telemetryValid ? source.ax / 100.0f : rawAxG * 9.80665f;
      const float accelY =
          source.telemetryValid ? source.ay / 100.0f : rawAyG * 9.80665f;
      const float accelZ =
          source.telemetryValid ? source.az / 100.0f : rawAzG * 9.80665f;
      sample["ax"] = accelX;
      sample["ay"] = accelY;
      sample["az"] = accelZ;
      sample["gx"] = (source.rawGx / 65.5f) * 0.01745329252f;
      sample["gy"] = (source.rawGy / 65.5f) * 0.01745329252f;
      sample["gz"] = (source.rawGz / 65.5f) * 0.01745329252f;
      const float accelNormG =
          sqrtf(accelX * accelX + accelY * accelY + accelZ * accelZ) / 9.80665f;
      const float gxDps = source.rawGx / 65.5f;
      const float gyDps = source.rawGy / 65.5f;
      const float gzDps = source.rawGz / 65.5f;
      const float gyroNormDps =
          sqrtf(gxDps * gxDps + gyDps * gyDps + gzDps * gzDps);
      sample["accel_norm_g"] = accelNormG;
      sample["gyro_norm_dps"] = gyroNormDps;
      sample["steady"] =
          accelNormG >= 0.90f && accelNormG <= 1.10f && gyroNormDps <= 10.0f;
      sample["roll_deg"] = source.roll / 100.0f;
      sample["pitch_deg"] = source.pitch / 100.0f;
      sample["yaw_deg"] = source.yaw / 100.0f;
      sample["angle_valid"] = source.telemetryValid;
      sample["calibrated"] = source.status == 1;
      sample["valid"] = true;
      sample["status"] =
          source.status == 1 ? "real_calibrated" : "real_uncalibrated";
    }
  }
  String output;
  serializeJson(doc, output);
  webServer.send(200, "application/json", output);
}

void setupDatasetServer() {
  webServer.on("/", HTTP_GET, []() {
    webServer.send_P(200, "text/html; charset=utf-8", DATASET_PAGE);
  });
  webServer.on("/api/nodes", HTTP_GET, handleNodesApi);
  webServer.on("/api/node-config", HTTP_POST, handleNodeConfigApi);
  webServer.on("/samples", HTTP_GET, handleSamplesApi);
  webServer.onNotFound([]() {
    webServer.send(404, "application/json", "{\"error\":\"not_found\"}");
  });
  webServer.begin();
  Serial.printf("🌐 [DATASET] Web recorder at http://%s/\n",
                WiFi.localIP().toString().c_str());
}

// ==============================================================================
// BLE manager task
// ------------------------------------------------------------------------------
// Owns the scanner and every NimBLEClient connect/disconnect. Previously this
// ran inside loop(), so a connect() (up to 5 s timeout + GATT discovery) or a
// scan restart froze MQTT publishing for that whole time; subscribers saw it
// as the stream dropping to a few Hz. Notifications themselves arrive in the
// NimBLE host task and are unaffected by either task.
// ==============================================================================
TaskHandle_t bleManagerTaskHandle = nullptr;

void bleManagerTask(void *) {
  int nextBleNode = 0;
  uint32_t lastScanWatchdog = 0;
  uint32_t lastRssiPoll = 0;
  for (;;) {
    if (bleScanRestartRequested.exchange(false))
      resumeBleScanIfNeeded(true);

    // One pending connection per pass, round-robin across nodes.
    for (int offset = 0; offset < MAX_NODES; offset++) {
      const int i = (nextBleNode + offset) % MAX_NODES;
      portENTER_CRITICAL(&bleConnectMux);
      const bool pending = pendingBleNodes[i].pending;
      portEXIT_CRITICAL(&bleConnectMux);
      if (pending) {
        connectToNode(i);
        nextBleNode = (i + 1) % MAX_NODES;
        break;
      }
    }

    // Detect stale BLE nodes (no data for STALE_TIMEOUT_MS) and disconnect.
    const uint32_t now = millis();
    for (int i = 0; i < MAX_NODES; i++) {
      if (!nodesTelemetry[i].connected ||
          nodesTelemetry[i].lastReceivedMillis == 0)
        continue;
      const uint32_t elapsed = now - nodesTelemetry[i].lastReceivedMillis;
      if (elapsed > STALE_TIMEOUT_MS && elapsed < 60000UL) {
        Serial.printf("⚠️ [GATEWAY-BLE] Node #%d timeout (no data for %lums). "
                      "Disconnecting...\n",
                      i + 1, static_cast<unsigned long>(elapsed));
        nodesTelemetry[i].connected = false;
        nodesTelemetry[i].lastReceivedMillis = 0;
        nodesTelemetry[i].lastSequence = 0;
        if (pNodeClients[i] != nullptr && pNodeClients[i]->isConnected())
          pNodeClients[i]->disconnect();
        resumeBleScanIfNeeded();
      }
    }

    if (now - lastScanWatchdog >= 1000) {
      lastScanWatchdog = now;
      resumeBleScanIfNeeded();
      GatewayWifiSetup::maintainAdvertising(true);
    }

    // Poll link RSSI ("dB") so weak links are visible before they drop.
    if (now - lastRssiPoll >= 1000) {
      lastRssiPoll = now;
      for (int i = 0; i < MAX_NODES; ++i) {
        if (pNodeClients[i] != nullptr && pNodeClients[i]->isConnected() &&
            nodesTelemetry[i].connected) {
          const int rssi = pNodeClients[i]->getRssi();
          if (rssi < 0 && rssi > -128)
            bleRssi[i] = static_cast<int8_t>(rssi);
        }
      }
    }

    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

void setup() {
  Serial.begin(115200);
#if !defined(RFP605_GATEWAY_INTEGRATION)
  // HWCDC decrements an unsigned retry counter if the host stops reading.
  Serial.setTxTimeoutMs(1);
  pinMode(WifiSetupButtonPin, INPUT_PULLUP);
#endif
  // Give USB CDC time to attach
  for (int i = 0; i < 20 && !Serial; i++) {
    delay(100);
  }
  delay(500);

  Serial.println(
      "\n****************************************************************");
  Serial.println("🌐 [PlanKO GATEWAY] Firmware Initializing...");
  Serial.println(
      "****************************************************************");

  gatewayBootId = esp_random();
  if (gatewayBootId == 0)
    gatewayBootId = 1;
  loadNodeConfigs();

#if defined(RFP605_GATEWAY_INTEGRATION)
  // Leave all connected sensors released during the baseline calibration.
  rfp605Begin();
  Serial.printf("[RFP605] CD74HC4067 ready: ADC GPIO %d, active mask 0x%04X\n",
                RFP605_ADC_PIN, static_cast<unsigned>(RFP605_ACTIVE_MASK));
#else
  Serial.println("📡 [GATEWAY] Running in 3-Node IMU-only mode (RFP disabled)");
#endif

  // Initialize Pads
  for (size_t i = 0; i < TOTAL_PADS; i++) {
    sensors[i].sensorId = PAD_CONFIGS[i].name;
    sensors[i].pin = PAD_CONFIGS[i].pin;
    sensors[i].lastRawState = HIGH;
    sensors[i].debouncedState = HIGH;
    sensors[i].lastDebounceTime = 0;
    if (sensors[i].pin >= 0) {
      pinMode(sensors[i].pin, INPUT_PULLUP);
    }
  }

  // Connect to Wi-Fi
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);
  WiFi.setAutoReconnect(true);

  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
    switch (event) {
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
      Serial.println("\n📡 [WIFI] Associated with Wi-Fi AP!");
      break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      Serial.printf("\n🎉 [WIFI] Connected! IP: %s\n",
                    WiFi.localIP().toString().c_str());
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
      Serial.printf("\n⚠️ [WIFI] Disconnected (Reason: %d)\n",
                    info.wifi_sta_disconnected.reason);
      wifiDisconnectCount = wifiDisconnectCount + 1;
      // Re-associate at the low power the board is known to join with;
      // loop() raises it again once an IP is assigned.
      wifiTxBoosted.store(false);
      // Wi-Fi callbacks can run before NimBLE initialization. Defer BLE work
      // to the BLE manager task instead of touching the scanner here.
      bleScanRestartRequested.store(true);
      break;
    }
    default:
      break;
    }
  });

  WiFi.setTxPower(
      WIFI_POWER_8_5dBm); // Use reduced TX power during association.
  Serial.println(
      "🌐 [WIFI] DHCP enabled: requesting IP, gateway and DNS from Wi-Fi AP");
  GatewayWifiSetup::connectOrProvision(MQTT_BROKER);

  Serial.printf("🎉 Wi-Fi Connected! IP: %s\n",
                WiFi.localIP().toString().c_str());
  Serial.printf(
      "[WIFI] Gateway: %s | Subnet: %s | DNS1: %s | DNS2: %s\n",
      WiFi.gatewayIP().toString().c_str(), WiFi.subnetMask().toString().c_str(),
      WiFi.dnsIP(0).toString().c_str(), WiFi.dnsIP(1).toString().c_str());
  setupDatasetServer();

  // Initialize MQTT Client
  snprintf(mqttClientId, sizeof(mqttClientId), "PlanKO_GW_%08X",
           static_cast<unsigned>(ESP.getEfuseMac() & 0xFFFFFFFFULL));
  snprintf(mqttCommandTopic, sizeof(mqttCommandTopic), "planko/gateway/%s/cmd",
           mqttClientId);
  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  mqttClient.setCallback(gatewayMqttCallback);
  // 16 KB: at 60 Hz / 10 msg/s a catch-up batch for 3 nodes is ~9.5 KB.
  if (!mqttClient.setBufferSize(16384)) {
    Serial.printf(
        "[MQTT] Failed to allocate 16384-byte buffer; using %u bytes\n",
        static_cast<unsigned>(mqttClient.getBufferSize()));
  }
  mqttClient.setKeepAlive(30);
  mqttClient.setSocketTimeout(3);
#if defined(RFP605_GATEWAY_INTEGRATION)
  rfp605Start();
#endif
  Serial.printf("🔌 MQTT Broker: %s:%u (ClientID: %s)\n", MQTT_BROKER,
                MQTT_PORT, mqttClientId);
  maintainMqttConnection();
  Serial.printf("💾 [MEMORY] Free Heap: %u bytes\n",
                static_cast<unsigned>(ESP.getFreeHeap()));

  Serial.println("👉 [INIT] Step 1: Enabling modem sleep for coexistence...");
  Serial.flush();
  WiFi.setSleep(true);
  esp_wifi_set_ps(WIFI_PS_MIN_MODEM);

  Serial.println("👉 [INIT] Step 2: Initializing NimBLEDevice...");
  Serial.flush();
  // One name in setup and normal mode so the browser finds the same device.
  char bleName[24];
  GatewayWifiSetup::deviceName(bleName);
  NimBLEDevice::init(bleName);
  // The nodes already transmit at +9 dBm, but the central's packets must
  // reach the node too (it opens every connection event). The gateway was
  // left at the controller default; match the nodes.
  NimBLEDevice::setPower(ESP_PWR_LVL_P9);
  ble_gap_event_listener_register(&gatewayGapListener, onGatewayGapEvent,
                                  nullptr);
  const int mtuResult = NimBLEDevice::setMTU(64);
  Serial.printf("[BLE] Preferred ATT MTU 64: %s\n",
                mtuResult == 0 ? "ready" : "failed");

  // Keep BLE Wi-Fi setup reachable while streaming, so the SSID and MQTT
  // broker can be changed at any time (saved values survive a firmware upload).
  // Must run before scanning or any connection: NimBLE can only register
  // GATT services while the host has no GAP activity (else it asserts).
  GatewayWifiSetup::beginNormalMode();

  Serial.println("👉 [INIT] Step 3: Configuring BLE Scan...");
  Serial.flush();
  NimBLEScan *pScan = NimBLEDevice::getScan();
  pScan->setAdvertisedDeviceCallbacks(new AdvertisedDeviceCallbacks(),
                                      true); // wantDuplicates = true
  pScan->setActiveScan(
      false); // Passive scan: immediate ADV_IND reception without RF contention
  pScan->setDuplicateFilter(false);
  pScan->setMaxResults(0);
  pScan->setInterval(160); // 100ms interval
  pScan->setWindow(120);   // 75ms window (75% duty cycle)

  Serial.println("👉 [INIT] Step 4: Starting BLE Continuous Scan...");
  Serial.flush();
  pScan->start(0, nullptr, false);
  isScanning = true;
  xTaskCreate(bleManagerTask, "ble_mgr", 6144, nullptr, 1,
              &bleManagerTaskHandle);
  Serial.printf("🎉 [INIT] Setup completed! Scanner active, MQTT %s.\n",
                mqttClient.connected() ? "connected" : "waiting for broker");
  Serial.flush();
}

void loop() {
  const uint32_t loopStart = millis();
#if !defined(RFP605_GATEWAY_INTEGRATION)
  static bool setupButtonPressed = false;
  static uint32_t setupButtonSince = 0;
  const bool setupButtonDown = digitalRead(WifiSetupButtonPin) == LOW;
  if (setupButtonDown && !setupButtonPressed)
    setupButtonSince = loopStart;
  if (!setupButtonDown && setupButtonPressed && loopStart - setupButtonSince >= 2000) {
    // Restart after release so GPIO9 is high when the boot straps are read.
    GatewayWifiSetup::requestOnRestart();
  }
  setupButtonPressed = setupButtonDown;
#endif
  GatewayWifiSetup::poll();
  rollLinkStatsWindow(loopStart);
  manageWifiTxPower();
  maintainMqttConnection();
  if (mqttClient.connected()) {
    mqttClient.loop();
  }
  if (pendingMqttPadEvent) {
    pendingMqttPadEvent = false;
    sendPadPressEvent(pendingMqttPadCommand);
  }
  webServer.handleClient();
#if defined(RFP605_GATEWAY_INTEGRATION)
  publishRfp605Stream();
  logRfp605StateChanges();
#endif
  handlePadInputs();
  handleSerialSimulator();

  unsigned long now = millis();

  // Regular cadence (MQTT_STREAM_HZ) without catch-up bursts after blocking
  // work. While samples are still queued after a capped message, send the
  // next one on the following pass (at most every 20 ms) so a backlog drains
  // as several TCP-buffer-sized messages instead of one oversized one.
  static bool streamBacklog = false;
  static uint32_t lastStreamPublish = 0;
  const unsigned long publishNow = millis();
  const bool tickDue =
      publishNow - lastMqttStreamTime >= MQTT_STREAM_INTERVAL_MS;
  if (tickDue) {
    lastMqttStreamTime +=
        ((publishNow - lastMqttStreamTime) / MQTT_STREAM_INTERVAL_MS) *
        MQTT_STREAM_INTERVAL_MS;
  }
  if (tickDue || (streamBacklog && publishNow - lastStreamPublish >= 20)) {
    lastStreamPublish = publishNow;
    streamBacklog = publishImuStream();
  }

  // Publish watchdog: PubSubClient can report "connected" for a whole
  // keepalive period after the TCP path has stalled.
  if (mqttClient.connected() && lastMqttPublishOkMs != 0 &&
      millis() - lastMqttPublishOkMs > MQTT_PUBLISH_STALL_MS) {
    lastMqttPublishOkMs = millis();
    restartMqttSession("no successful publish for 8 s");
  }

  // Periodic MQTT Publish of Node 1 biometric telemetry (4Hz)
  publishBioTelemetry();

  // 🌟 Periodic Gateway Heartbeat to Serial every 2 seconds
  static unsigned long lastGatewayHeartbeat = 0;
  if (now - lastGatewayHeartbeat >= 2000) {
    lastGatewayHeartbeat = now;
    const int connectedCount = connectedExpectedBleNodeCount();
    char nodesSummary[96] = "";
    for (size_t expectedIndex = 0; expectedIndex < EXPECTED_NODE_COUNT;
         ++expectedIndex) {
      const int i = EXPECTED_NODE_IDS[expectedIndex] - 1;
      if (nodesTelemetry[i].connected) {
        char tmp[20];
        snprintf(tmp, sizeof(tmp), "#%d(%ddBm) ", i + 1,
                 static_cast<int>(bleRssi[i]));
        strcat(nodesSummary, tmp);
      }
    }
    if (connectedCount == 0)
      strcpy(nodesSummary, "None");

#if defined(RFP605_GATEWAY_INTEGRATION)
    Serial.printf("🌐 [GATEWAY] Wi-Fi: %s (%s) | MQTT: %s | BLE: %d/%u [%s] | "
                  "RFP605 pressed mask: 0x%04X | Heap: %uB | Uptime: %lus\n",
                  (WiFi.status() == WL_CONNECTED) ? "ONLINE" : "OFFLINE",
                  (WiFi.status() == WL_CONNECTED)
                      ? WiFi.localIP().toString().c_str()
                      : "No IP",
                  mqttClient.connected() ? "CONNECTED" : "DISCONNECTED",
                  connectedCount, static_cast<unsigned>(EXPECTED_NODE_COUNT),
                  nodesSummary, static_cast<unsigned>(rfp605PressedMask()),
                  static_cast<unsigned>(ESP.getFreeHeap()), now / 1000);
#else
    Serial.printf(
        "🌐 [GATEWAY] Wi-Fi: %s (%s, %d dBm) | MQTT: %s | BLE: %d/%u [%s] | "
        "pub %u.%u/s backlog %u pubFails %u pubMax %ums loopMax %ums | setupBLE %s | "
        "Heap: %uB | Uptime: %lus\n",
        (WiFi.status() == WL_CONNECTED) ? "ONLINE" : "OFFLINE",
        (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString().c_str()
                                        : "No IP",
        (WiFi.status() == WL_CONNECTED) ? static_cast<int>(WiFi.RSSI()) : 0,
        mqttClient.connected() ? "CONNECTED" : "DISCONNECTED", connectedCount,
        static_cast<unsigned>(EXPECTED_NODE_COUNT), nodesSummary,
        static_cast<unsigned>(linkStats.pubPerSec10 / 10),
        static_cast<unsigned>(linkStats.pubPerSec10 % 10),
        static_cast<unsigned>(linkStats.backlogMax),
        static_cast<unsigned>(linkStats.pubFails),
        static_cast<unsigned>(linkStats.pubMaxMs),
        static_cast<unsigned>(linkStats.loopMaxMs),
        GatewayWifiSetup::browserConnected() ? "connected" : "idle",
        static_cast<unsigned>(ESP.getFreeHeap()), now / 1000);
#endif
  }
  noteDuration(linkStats.loopMaxWindow, millis() - loopStart);
}

#else
#error                                                                         \
    "Please select an environment: 'gateway' or 'imu_node_1'..'imu_node_4' in platformio.ini"
#endif
