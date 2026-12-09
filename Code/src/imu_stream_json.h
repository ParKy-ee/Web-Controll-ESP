// Shared by the Gateway firmware and the host-side payload size test
// (test/test_stream_payload.cpp). Keep it free of Arduino-only APIs.
#ifndef IMU_STREAM_JSON_H
#define IMU_STREAM_JSON_H

#include <ArduinoJson.h>
#include <math.h>
#include <stdint.h>

struct DatasetSample {
  uint32_t timestamp;
  uint16_t sequence;
  int16_t rawAx, rawAy, rawAz;
  int16_t rawGx, rawGy, rawGz;
  int16_t pitch, roll, yaw;
  int16_t ax, ay, az;
  uint8_t status;
  bool telemetryValid;
};

// Rounds to the sensor's real resolution so values never carry float noise
// digits. ArduinoJson 7 already prints floats compactly, so this saves only
// ~1% (measured by test/test_stream_payload.cpp). The real size lever is
// MQTT_STREAM_HZ: fewer, larger messages with the same keys.
inline double imuRound(double value, double scale) {
  return round(value * scale) / scale;
}

constexpr double IMU_G = 9.80665;
constexpr double IMU_ACCEL_LSB_PER_G = 8192.0; // MPU-6050 +-4 g
constexpr double IMU_GYRO_LSB_PER_DPS = 65.5;  // MPU-6050 +-500 dps
constexpr double IMU_DEG_TO_RAD = 0.01745329252;

inline double imuAccelMs2(const DatasetSample &s, int axis) {
  const int16_t scaled = axis == 0 ? s.ax : axis == 1 ? s.ay : s.az;
  const int16_t raw = axis == 0 ? s.rawAx : axis == 1 ? s.rawAy : s.rawAz;
  const double v = s.telemetryValid ? scaled / 100.0
                                    : raw / IMU_ACCEL_LSB_PER_G * IMU_G;
  return imuRound(v, 1000.0); // 1 mm/s^2; sensor LSB is ~1.2 mm/s^2
}

inline double imuGyroRads(int16_t raw) {
  // Sensor LSB is ~0.00027 rad/s, so 5 decimals keep full resolution.
  return imuRound(raw / IMU_GYRO_LSB_PER_DPS * IMU_DEG_TO_RAD, 100000.0);
}

// planko-imu-v3: each node carries rows[] instead of samples[] objects. A
// row is one array in IMU_ROW_KEYS order, ~75 bytes instead of ~250: the
// per-sample constants (boot_id, valid, isMock, relative_orientation_valid)
// come from the node, and keys are sent once per message. Subscribers expand
// rows back into the v2 samples[] objects (WEB/imu_protocol.js expandMessage,
// tools/imu_stream.py expand_message), so recorded CSVs are unchanged.
constexpr const char *IMU_ROW_KEYS[] = {"seq", "ts", "pitch", "roll",
                                        "yaw", "ax", "ay",    "az",
                                        "gx",  "gy", "gz",    "cal"};

inline void appendImuRowKeys(JsonArray keys) {
  for (const char *key : IMU_ROW_KEYS)
    keys.add(key);
}

inline void appendImuRow(JsonArray rows, const DatasetSample &sample) {
  JsonArray row = rows.add<JsonArray>();
  row.add(sample.sequence);
  row.add(sample.timestamp);
  row.add(sample.telemetryValid ? sample.pitch / 100.0 : 0.0);
  row.add(sample.telemetryValid ? sample.roll / 100.0 : 0.0);
  row.add(sample.telemetryValid ? sample.yaw / 100.0 : 0.0);
  row.add(imuAccelMs2(sample, 0));
  row.add(imuAccelMs2(sample, 1));
  row.add(imuAccelMs2(sample, 2));
  row.add(imuGyroRads(sample.rawGx));
  row.add(imuGyroRads(sample.rawGy));
  row.add(imuGyroRads(sample.rawGz));
  row.add(sample.status == 1 ? 1 : 0);
}

// One planko-imu-v2 samples[] row (kept for the payload comparison test).
inline void appendImuSampleRow(JsonArray batch, const DatasetSample &sample,
                               uint32_t bootId) {
  JsonObject row = batch.add<JsonObject>();
  row["boot_id"] = bootId;
  row["seq"] = sample.sequence;
  row["ts"] = sample.timestamp;
  row["valid"] = true;
  row["calibrated"] = sample.status == 1;
  row["isMock"] = false;
  row["relative_orientation_valid"] = false;
  row["pitch"] = sample.telemetryValid ? sample.pitch / 100.0 : 0.0;
  row["roll"] = sample.telemetryValid ? sample.roll / 100.0 : 0.0;
  row["yaw"] = sample.telemetryValid ? sample.yaw / 100.0 : 0.0;
  JsonArray accel = row["accel"].to<JsonArray>();
  accel.add(imuAccelMs2(sample, 0));
  accel.add(imuAccelMs2(sample, 1));
  accel.add(imuAccelMs2(sample, 2));
  JsonArray gyro = row["gyro"].to<JsonArray>();
  gyro.add(imuGyroRads(sample.rawGx));
  gyro.add(imuGyroRads(sample.rawGy));
  gyro.add(imuGyroRads(sample.rawGz));
}

#endif // IMU_STREAM_JSON_H
