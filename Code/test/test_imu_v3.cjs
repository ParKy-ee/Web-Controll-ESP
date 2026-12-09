// planko-imu-v3 rows[] must record exactly the same CSV as v2 samples[].
const assert = require('node:assert/strict');
const {MultiNodeRecorder, expandMessage, csv} = require('../WEB/imu_protocol.js');

const rowKeys = ['seq', 'ts', 'pitch', 'roll', 'yaw', 'ax', 'ay', 'az', 'gx', 'gy', 'gz', 'cal'];
const nodesMeta = [
  {nodeId: 1, sensor_uid: 'ac276e5c3112', mount_site: 'upper_back', body_part: 'back'},
  {nodeId: 2, sensor_uid: 'ac276e5c2d6a', mount_site: 'lumbar', body_part: 'back'}
];

function sample(n, k) {
  return {seq: 100 + k, ts: 5000 + n * 777 + k * 50, pitch: -45.52 + k / 100, roll: 15.87,
    yaw: 85.45 - k, accel: [7.32 + n, -7.04, 17.73], gyro: [0.01146, -0.0056 * k, -0.03704],
    calibrated: k % 3 !== 0};
}

// Two samples per node per message, like the 10 msg/s, 20 Hz stream.
function frame(i, v3) {
  const message = {type: 'imu_stream', schema: v3 ? 'planko-imu-v3' : 'planko-imu-v2',
    units: {accel: 'm/s^2', gyro: 'rad/s', orientation: 'degrees'},
    gateway: {clientId: 'gw', bootId: 9, mqttSeq: i, imuSampleHz: 20},
    nodes: nodesMeta.map((meta, n) => {
      const batch = [sample(n, 2 * i), sample(n, 2 * i + 1)];
      const last = batch.at(-1);
      const node = {...meta, side: 'unknown', boot_id: 300 + n, connected: true,
        seq: last.seq, ts: last.ts, valid: true, calibrated: last.calibrated,
        relative_orientation_valid: false, pitch: -45.5, roll: 15.9, yaw: 85.4,
        isMock: false, accel: last.accel, gyro: last.gyro};
      if (v3) {
        node.rows = batch.map(s => [s.seq, s.ts, s.pitch, s.roll, s.yaw, ...s.accel, ...s.gyro,
          s.calibrated ? 1 : 0]);
      } else {
        node.samples = batch.map(s => ({boot_id: node.boot_id, seq: s.seq, ts: s.ts, valid: true,
          calibrated: s.calibrated, isMock: false, relative_orientation_valid: false,
          pitch: s.pitch, roll: s.roll, yaw: s.yaw, accel: s.accel, gyro: s.gyro}));
      }
      return node;
    })};
  if (v3) message.rowKeys = rowKeys;
  return message;
}

function record(v3) {
  const recorder = new MultiNodeRecorder();
  recorder.start('gw', {subject_id: 'P01', session_id: 'S01', trial_id: 't'}, 1000);
  // Same JSON text path as MQTT: serialize, parse, ingest.
  for (let i = 0; i < 20; i++) {
    recorder.ingest(JSON.parse(JSON.stringify(frame(i, v3))), () => 'plank',
      {phase: 'hold', source: 'test', reviewed: false}, 1000 + i * 100);
  }
  return [...recorder.streams.values()].map(s => csv(s.rows));
}

const v2 = record(false);
const v3 = record(true);
assert.equal(v2.length, 2);
assert.equal(v2[0].split('\r\n').length, 41); // header + 40 samples
assert.deepEqual(v3, v2);

// v2 messages pass through unchanged; expansion is idempotent.
const plain = JSON.parse(JSON.stringify(frame(0, false)));
assert.deepEqual(expandMessage(JSON.parse(JSON.stringify(plain))), plain);
const expanded = expandMessage(frame(0, true));
assert.equal(expanded.nodes[0].rows, undefined);
assert.equal(expanded.nodes[0].samples.length, 2);
assert.deepEqual(expandMessage(expanded), expanded);

console.log('planko-imu-v3 expansion records identical CSV: ok');
