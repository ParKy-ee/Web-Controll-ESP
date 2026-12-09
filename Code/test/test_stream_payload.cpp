// Host test: size of one planko/imu message, old vs compact encoding.
//
// Builds the same planko-imu-v2 structure the Gateway publishes (same keys,
// same nesting) with ArduinoJson, once with the old float encoding and once
// with imu_stream_json.h, then checks that keys are identical and values agree
// within sensor resolution.
//
//   g++ -std=c++17 -O2 -I src -I .pio/libdeps/gateway/ArduinoJson/src
//       test/test_stream_payload.cpp -o test_stream_payload
//   ./test_stream_payload
#include "imu_stream_json.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>

static int failures = 0;
#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      ++failures;                                                              \
      std::printf("FAIL %s:%d: ", __FILE__, __LINE__);                         \
      std::printf(__VA_ARGS__);                                                \
      std::printf("\n");                                                       \
    }                                                                          \
  } while (0)

// Realistic sample: plank pose, small motion, some noise in the low bits.
static DatasetSample makeSample(int node, int k) {
  DatasetSample s = {};
  s.timestamp = 1234567u + 50u * k;
  s.sequence = static_cast<uint16_t>(41000 + k);
  s.rawAx = static_cast<int16_t>(-1203 + 37 * node + 11 * k);
  s.rawAy = static_cast<int16_t>(517 - 13 * k);
  s.rawAz = static_cast<int16_t>(8011 + 7 * node);
  s.rawGx = static_cast<int16_t>(-87 + 3 * k);
  s.rawGy = static_cast<int16_t>(41 - node);
  s.rawGz = static_cast<int16_t>(-12 + 5 * k);
  s.pitch = static_cast<int16_t>(-1234 + 17 * k);
  s.roll = static_cast<int16_t>(567 + 3 * node);
  s.yaw = static_cast<int16_t>(-17890 + k);
  s.ax = static_cast<int16_t>(-144 + 4 * k);
  s.ay = static_cast<int16_t>(62 - k);
  s.az = static_cast<int16_t>(959 + node);
  s.status = 1;
  s.telemetryValid = true;
  return s;
}

// The pre-fix Gateway row: values divided as float, so ArduinoJson prints
// e.g. -12.34f as -12.34000015.
static void appendLegacyRow(JsonArray batch, const DatasetSample &s,
                            uint32_t bootId) {
  JsonObject row = batch.add<JsonObject>();
  row["boot_id"] = bootId;
  row["seq"] = s.sequence;
  row["ts"] = s.timestamp;
  row["valid"] = true;
  row["calibrated"] = s.status == 1;
  row["isMock"] = false;
  row["relative_orientation_valid"] = false;
  row["pitch"] = s.telemetryValid ? s.pitch / 100.0f : 0.0f;
  row["roll"] = s.telemetryValid ? s.roll / 100.0f : 0.0f;
  row["yaw"] = s.telemetryValid ? s.yaw / 100.0f : 0.0f;
  JsonArray a = row["accel"].to<JsonArray>();
  a.add(s.ax / 100.0f);
  a.add(s.ay / 100.0f);
  a.add(s.az / 100.0f);
  JsonArray g = row["gyro"].to<JsonArray>();
  g.add(s.rawGx / 65.5f * 0.01745329252f);
  g.add(s.rawGy / 65.5f * 0.01745329252f);
  g.add(s.rawGz / 65.5f * 0.01745329252f);
}

// One full message with `nodes` nodes and `perNode` samples each, mirroring
// buildImuStream() in src/main.cpp (without the ~1 Hz diagnostics).
static std::string buildMessage(bool compact, int nodes, int perNode) {
  JsonDocument doc;
  doc["type"] = "imu_stream";
  doc["schema"] = "planko-imu-v2";
  doc["units"]["accel"] = "m/s^2";
  doc["units"]["gyro"] = "rad/s";
  doc["units"]["orientation"] = "degrees";
  JsonObject gw = doc["gateway"].to<JsonObject>();
  gw["uptimeMs"] = 1834567u;
  gw["connectedNodes"] = nodes;
  gw["mqttSeq"] = 36123u;
  gw["clientId"] = "PlanKO_GW_5C6E27AC";
  gw["bootId"] = 3141592653u;
  gw["commandTopic"] = "planko/gateway/PlanKO_GW_5C6E27AC/cmd";
  gw["imuSampleHz"] = 20;
  static const char *sites[] = {"upper_back", "lumbar", "wrist"};
  static const char *bodies[] = {"back", "back", "wrist"};
  JsonArray arr = doc["nodes"].to<JsonArray>();
  for (int n = 0; n < nodes; ++n) {
    const uint32_t bootId = 2718281828u + n;
    const DatasetSample last = makeSample(n, perNode - 1);
    JsonObject o = arr.add<JsonObject>();
    o["nodeId"] = n + 1;
    o["battery_received"] = true;
    o["battery_valid"] = true;
    o["battery_percent"] = 81;
    o["battery_mv"] = 4031;
    o["sensor_uid"] = "a0b1c2d3e4f5";
    o["mount_site"] = sites[n % 3];
    o["body_part"] = bodies[n % 3];
    o["side"] = "unknown";
    o["boot_id"] = bootId;
    o["connected"] = true;
    o["seq"] = last.sequence;
    o["ts"] = last.timestamp;
    o["valid"] = true;
    o["calibrated"] = true;
    o["relative_orientation_valid"] = false;
    const float pitch = last.pitch / 100.0f, roll = last.roll / 100.0f,
                yaw = last.yaw / 100.0f;
    if (compact) {
      o["pitch"] = imuRound(pitch, 10.0);
      o["roll"] = imuRound(roll, 10.0);
      o["yaw"] = imuRound(yaw, 10.0);
    } else {
      o["pitch"] = roundf(pitch * 10.0f) / 10.0f;
      o["roll"] = roundf(roll * 10.0f) / 10.0f;
      o["yaw"] = roundf(yaw * 10.0f) / 10.0f;
    }
    o["dropped"] = 12;
    o["isMock"] = false;
    JsonArray acc = o["accel"].to<JsonArray>();
    JsonArray gyr = o["gyro"].to<JsonArray>();
    if (compact) {
      for (int ax = 0; ax < 3; ++ax)
        acc.add(imuAccelMs2(last, ax));
      gyr.add(imuGyroRads(last.rawGx));
      gyr.add(imuGyroRads(last.rawGy));
      gyr.add(imuGyroRads(last.rawGz));
    } else {
      acc.add(last.ax / 100.0f);
      acc.add(last.ay / 100.0f);
      acc.add(last.az / 100.0f);
      gyr.add(last.rawGx / 65.5f * 0.01745329252f);
      gyr.add(last.rawGy / 65.5f * 0.01745329252f);
      gyr.add(last.rawGz / 65.5f * 0.01745329252f);
    }
    JsonArray batch = o["samples"].to<JsonArray>();
    for (int k = 0; k < perNode; ++k) {
      if (compact)
        appendImuSampleRow(batch, makeSample(n, k), bootId);
      else
        appendLegacyRow(batch, makeSample(n, k), bootId);
    }
  }
  std::string out;
  serializeJson(doc, out);
  return out;
}

// planko-imu-v3 as buildImuStream() sends it: same node fields, but new
// samples as rows[] arrays with rowKeys once per message.
static std::string buildMessageV3(int nodes, int perNode) {
  JsonDocument v2;
  deserializeJson(v2, buildMessage(true, nodes, perNode));
  v2["schema"] = "planko-imu-v3";
  appendImuRowKeys(v2["rowKeys"].to<JsonArray>());
  for (int n = 0; n < nodes; ++n) {
    JsonObject o = v2["nodes"][n];
    o.remove("samples");
    JsonArray rows = o["rows"].to<JsonArray>();
    for (int k = 0; k < perNode; ++k)
      appendImuRow(rows, makeSample(n, k));
  }
  std::string out;
  serializeJson(v2, out);
  return out;
}

static void collectKeys(JsonVariantConst v, const std::string &path,
                        std::set<std::string> &keys) {
  if (v.is<JsonObjectConst>()) {
    for (JsonPairConst kv : v.as<JsonObjectConst>()) {
      const std::string p = path + "." + kv.key().c_str();
      keys.insert(p);
      collectKeys(kv.value(), p, keys);
    }
  } else if (v.is<JsonArrayConst>()) {
    for (JsonVariantConst item : v.as<JsonArrayConst>())
      collectKeys(item, path + "[]", keys);
  }
}

// Every numeric leaf must agree within tolerance (sensor resolution).
static void compareValues(JsonVariantConst a, JsonVariantConst b,
                          const std::string &path) {
  if (a.is<JsonObjectConst>()) {
    for (JsonPairConst kv : a.as<JsonObjectConst>())
      compareValues(kv.value(), b[kv.key()], path + "." + kv.key().c_str());
  } else if (a.is<JsonArrayConst>()) {
    JsonArrayConst aa = a.as<JsonArrayConst>(), bb = b.as<JsonArrayConst>();
    CHECK(aa.size() == bb.size(), "%s array size", path.c_str());
    for (size_t i = 0; i < aa.size() && i < bb.size(); ++i)
      compareValues(aa[i], bb[i], path + "[]");
  } else if (a.is<double>() && !a.is<bool>()) {
    // samples[] rows carry exact /100 values; the node-level pitch/roll/yaw
    // are rounded to 0.1 deg, where float vs double rounding of a .x5 value
    // may differ by one step.
    const bool inRow = path.find("samples") != std::string::npos;
    const bool angle = path.find("pitch") != std::string::npos ||
                       path.find("roll") != std::string::npos ||
                       path.find("yaw") != std::string::npos;
    const double tol = path.find("gyro") != std::string::npos ? 1e-5
                       : (!inRow && angle)                     ? 0.11
                                                               : 1e-3;
    CHECK(std::fabs(a.as<double>() - b.as<double>()) <= tol,
          "%s: %.9f vs %.9f", path.c_str(), a.as<double>(), b.as<double>());
  }
}

int main() {
  std::printf("planko/imu message size (3 nodes), same keys, old vs compact\n");
  std::printf("%-34s %9s %9s %8s\n", "case", "old B", "new B", "saved");
  struct Case {
    const char *name;
    int perNode;
    int perSecond; // messages per second at this load
  } cases[] = {
      {"20 Hz steady (1 sample/node)", 1, 20},
      {"20 Hz old max batch (2/node)", 2, 20},
      {"20 Hz catch-up batch (8/node)", 8, 20},
      {"60 Hz steady (3 samples/node)", 3, 20},
      {"60 Hz catch-up batch (12/node)", 12, 20},
  };
  for (const Case &c : cases) {
    const std::string oldMsg = buildMessage(false, 3, c.perNode);
    const std::string newMsg = buildMessage(true, 3, c.perNode);
    const double saved = 100.0 * (1.0 - double(newMsg.size()) / oldMsg.size());
    std::printf("%-34s %9zu %9zu %7.1f%%\n", c.name, oldMsg.size(),
                newMsg.size(), saved);
    CHECK(newMsg.size() < oldMsg.size(), "%s not smaller", c.name);

    JsonDocument a, b;
    CHECK(!deserializeJson(a, oldMsg), "old JSON parses");
    CHECK(!deserializeJson(b, newMsg), "new JSON parses");
    std::set<std::string> ka, kb;
    collectKeys(a.as<JsonVariantConst>(), "", ka);
    collectKeys(b.as<JsonVariantConst>(), "", kb);
    CHECK(ka == kb, "%s: key set differs", c.name);
    compareValues(a.as<JsonVariantConst>(), b.as<JsonVariantConst>(), "");
  }

  // Steady-state bandwidth for 3 nodes at 20 samples/s each. Every message
  // repeats ~500 B of per-node metadata, so sending the same samples in fewer
  // messages (same keys, larger samples[]) is what actually saves bytes.
  std::printf("\nsteady bandwidth, 3 nodes x 20 samples/s (same schema):\n");
  const double oldBps = buildMessage(false, 3, 1).size() * 20.0;
  const struct {
    const char *name;
    int msgPerSec;
    int perNode;
  } rates[] = {{"20 msg/s x 1 sample (current)", 20, 1},
               {"10 msg/s x 2 samples", 10, 2},
               {" 5 msg/s x 4 samples", 5, 4}};
  for (const auto &r : rates) {
    const double bps = buildMessage(true, 3, r.perNode).size() * r.msgPerSec;
    std::printf("  %-32s %6.1f KB/s (%5.1f%% vs old), %2d TCP writes/s\n",
                r.name, bps / 1024.0, 100.0 * (1.0 - bps / oldBps),
                r.msgPerSec);
  }

  // Every published message must fit MQTT_MAX_MESSAGE_BYTES (4500), which is
  // below lwIP's 5760-byte TCP send buffer. publishImuStream() halves the
  // batch (8 -> 4 -> 2 -> 1) until it fits, so check what each step yields
  // for 3 nodes. The 20 Hz steady state (2/node) and the first halved catch-up
  // step (4/node) must fit; the full 8/node batch is what failed on hardware.
  const size_t cap = 4500;
  const size_t tcpSndBuf = 5760;
  const size_t steady = buildMessage(true, 3, 2).size();
  const size_t halved = buildMessage(true, 3, 4).size();
  const size_t full = buildMessage(true, 3, 8).size();
  CHECK(steady <= cap, "20 Hz steady message %zu > cap %zu", steady, cap);
  CHECK(halved <= cap, "4/node catch-up message %zu > cap %zu", halved, cap);
  CHECK(full > cap, "8/node batch %zu unexpectedly fits; cap is moot", full);
  CHECK(cap + 7 + std::strlen("planko/imu") < tcpSndBuf,
        "cap does not leave room in the TCP send buffer");
  std::printf("message cap %zu B (TCP send buffer %zu B): 2/node %zu B ok, "
              "4/node %zu B ok, 8/node %zu B -> halved\n",
              cap, tcpSndBuf, steady, halved, full);

  // Row values must print in short form.
  JsonDocument d;
  appendImuSampleRow(d.to<JsonArray>(), makeSample(0, 0), 1);
  std::string row;
  serializeJson(d, row);
  std::printf("compact row (%zu B): %s\n", row.size(), row.c_str());
  CHECK(row.find("-12.34,") != std::string::npos, "pitch prints short");
  CHECK(row.find("0000") == std::string::npos, "no float noise digits");

  // v3 rows[]: every value equals the v2 samples[] object it replaces.
  std::printf("\nplanko-imu-v3 rows[] vs v2 samples[] (3 nodes):\n");
  for (int perNode : {1, 2, 4, 8}) {
    const std::string v2 = buildMessage(true, 3, perNode);
    const std::string v3 = buildMessageV3(3, perNode);
    std::printf("  %d sample(s)/node: v2 %5zu B, v3 %5zu B (%.1f%% smaller)%s\n",
                perNode, v2.size(), v3.size(),
                100.0 * (1.0 - double(v3.size()) / v2.size()),
                v3.size() <= cap ? "" : "  > cap");
    CHECK(v3.size() < v2.size(), "v3 not smaller for %d/node", perNode);
    JsonDocument a, b;
    deserializeJson(a, v2);
    deserializeJson(b, v3);
    for (int n = 0; n < 3; ++n) {
      JsonArrayConst samples = a["nodes"][n]["samples"];
      JsonArrayConst rows = b["nodes"][n]["rows"];
      CHECK(samples.size() == rows.size(), "row count");
      for (size_t k = 0; k < rows.size(); ++k) {
        JsonObjectConst sv = samples[k];
        JsonArrayConst r = rows[k];
        CHECK(r.size() == 12, "row width");
        CHECK(r[0] == sv["seq"] && r[1] == sv["ts"], "seq/ts");
        const char *angles[] = {"pitch", "roll", "yaw"};
        for (int x = 0; x < 3; ++x) {
          CHECK(r[2 + x].as<double>() == sv[angles[x]].as<double>(), "%s", angles[x]);
          CHECK(r[5 + x].as<double>() == sv["accel"][x].as<double>(), "accel");
          CHECK(r[8 + x].as<double>() == sv["gyro"][x].as<double>(), "gyro");
        }
        CHECK((r[11].as<int>() == 1) == sv["calibrated"].as<bool>(), "cal");
        CHECK(sv["boot_id"] == b["nodes"][n]["boot_id"], "boot_id from node");
      }
    }
  }
  // 8/node (the full catch-up batch) must now fit in one message.
  CHECK(buildMessageV3(3, 8).size() <= cap, "v3 8/node batch over cap");

  std::printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "PASSED",
              failures, failures == 1 ? "" : "s");
  return failures ? 1 : 0;
}
