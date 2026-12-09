#!/usr/bin/env python3
"""Measure Node -> BLE -> Gateway -> MQTT stream stability and compare runs.

Two different "Hz" numbers matter and the old tools mixed them up:

* message Hz  - how many planko/imu MQTT messages arrive per second. This
  swings whenever Wi-Fi/TCP stalls and then bursts.
* sample Hz   - how many *unique IMU samples* per Node arrive per second,
  counted from the ``samples[]`` batch (by ``seq``). This is the real data
  rate. A good pipeline keeps it at ~20 Hz with ~0% loss even when message
  Hz wobbles, because the Gateway batches the backlog.

Usage (live, read-only subscriber):
    python tools/stability_report.py --host 10.81.195.65 --duration 300 \
        --label after_fix --out results/after_fix.json --record results/after_fix.jsonl

Re-analyse a recording:
    python tools/stability_report.py --replay results/after_fix.jsonl --out x.json

Compare two runs (before vs after):
    python tools/stability_report.py --compare results/before.json results/after.json
"""

from __future__ import annotations

import argparse
import json
import math
import statistics
import sys
import time
from dataclasses import dataclass, field
from typing import Iterable

try:
    from imu_stream import expand_message
except ImportError:  # run from the repo root
    from tools.imu_stream import expand_message

TARGET_HZ = 20.0
STABLE_FLOOR_HZ = 18.0  # a 1-second window below this counts as "unstable"


# --------------------------------------------------------------------------
# Pure analysis (unit tested, no MQTT dependency)
# --------------------------------------------------------------------------
@dataclass
class NodeTrack:
    unique_samples: int = 0
    missing: int = 0
    resets: int = 0
    duplicates: int = 0
    last_seq: int | None = None
    last_boot: int | None = None
    per_window: dict[int, int] = field(default_factory=dict)
    rssi: list[int] = field(default_factory=list)
    disconnects_first: int | None = None
    disconnects_last: int | None = None
    disconnect_reasons: set[int] = field(default_factory=set)
    latency_ms: list[float] = field(default_factory=list)

    def add_sample(self, seq: int, boot: int | None, window: int) -> None:
        if self.last_seq is not None and boot == self.last_boot:
            delta = (seq - self.last_seq) & 0xFFFF
            if delta == 0:
                self.duplicates += 1
                return
            if delta >= 0x8000:  # older than what we have: duplicate/reorder
                self.duplicates += 1
                return
            self.missing += delta - 1
        elif self.last_seq is not None and boot != self.last_boot:
            self.resets += 1
        self.last_seq = seq
        self.last_boot = boot
        self.unique_samples += 1
        self.per_window[window] = self.per_window.get(window, 0) + 1


def _pct(values: list[float], q: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    idx = (len(ordered) - 1) * q
    lo, hi = math.floor(idx), math.ceil(idx)
    if lo == hi:
        return float(ordered[lo])
    return ordered[lo] + (ordered[hi] - ordered[lo]) * (idx - lo)


def _dist(values: list[float]) -> dict:
    if not values:
        return {"n": 0}
    return {
        "n": len(values),
        "mean": round(statistics.fmean(values), 2),
        "std": round(statistics.pstdev(values), 2),
        "min": round(min(values), 2),
        "p5": round(_pct(values, 0.05), 2),
        "p50": round(_pct(values, 0.50), 2),
        "p95": round(_pct(values, 0.95), 2),
        "max": round(max(values), 2),
    }


def analyze(events: Iterable[tuple[float, dict]], label: str = "") -> dict:
    """events: (host_time_seconds, decoded planko/imu JSON) in arrival order."""
    msg_windows: dict[int, int] = {}
    nodes: dict[int, NodeTrack] = {}
    gaps_ms: list[float] = []
    first_t = last_t = None
    mqtt_missing = 0
    last_mqtt_seq = None
    gw_first: dict = {}
    gw_last: dict = {}
    wifi_rssi: list[int] = []

    for t, msg in events:
        if msg.get("type") != "imu_stream" or not isinstance(msg.get("nodes"), list):
            continue
        if first_t is None:
            first_t = t
        else:
            gaps_ms.append((t - last_t) * 1000.0)
        last_t = t
        window = int(t - first_t)
        msg_windows[window] = msg_windows.get(window, 0) + 1

        gw = msg.get("gateway") or {}
        seq = gw.get("mqttSeq")
        if isinstance(seq, int):
            if last_mqtt_seq is not None and seq > last_mqtt_seq:
                mqtt_missing += seq - last_mqtt_seq - 1
            last_mqtt_seq = seq
        if not gw_first:
            gw_first = dict(gw)
        gw_last = dict(gw)
        if isinstance(gw.get("wifiRssi"), int) and gw["wifiRssi"] != 0:
            wifi_rssi.append(gw["wifiRssi"])

        for node in msg["nodes"]:
            if not isinstance(node, dict) or not isinstance(node.get("nodeId"), int):
                continue
            track = nodes.setdefault(node["nodeId"], NodeTrack())
            boot = node.get("boot_id")
            samples = node.get("samples")
            if isinstance(samples, list) and samples:
                for row in samples:
                    if isinstance(row, dict) and isinstance(row.get("seq"), int):
                        track.add_sample(row["seq"], row.get("boot_id", boot), window)
            elif isinstance(node.get("seq"), int) and "samples" not in node:
                # Legacy stream without batches: fall back to the top-level seq.
                track.add_sample(node["seq"], boot, window)
            if isinstance(node.get("rssi"), int) and node["rssi"] != 0:
                track.rssi.append(node["rssi"])
            if isinstance(node.get("disconnects"), int):
                if track.disconnects_first is None:
                    track.disconnects_first = node["disconnects"]
                track.disconnects_last = node["disconnects"]
            reason = node.get("lastDisconnectReason")
            if isinstance(reason, int) and reason:
                track.disconnect_reasons.add(reason)
            if isinstance(node.get("ageMs"), int):
                track.latency_ms.append(float(node["ageMs"]))

    duration = (last_t - first_t) if first_t is not None and last_t is not None else 0.0
    full_windows = list(range(0, max(0, int(duration))))  # drop the partial last second

    def window_series(counter: dict[int, int]) -> list[float]:
        return [float(counter.get(w, 0)) for w in full_windows]

    msg_series = window_series(msg_windows)
    result = {
        "label": label,
        "duration_s": round(duration, 1),
        "messages": sum(msg_windows.values()),
        "message_hz": _dist(msg_series),
        "message_gap_ms": _dist(gaps_ms),
        "message_gaps_over_200ms": sum(1 for g in gaps_ms if g > 200),
        "message_gaps_over_1000ms": sum(1 for g in gaps_ms if g > 1000),
        "mqtt_seq_missing": mqtt_missing,
        "wifi_rssi": _dist([float(v) for v in wifi_rssi]),
        "gateway_counters": {
            k: (gw_last.get(k, 0) - gw_first.get(k, 0)) if isinstance(gw_last.get(k), int) else None
            for k in ("pubFails", "mqttReconnects", "wifiDisconnects")
        },
        "gateway_peaks": {k: gw_last.get(k) for k in ("pubMaxMs", "loopMaxMs") if k in gw_last},
        "nodes": {},
    }
    for node_id, track in sorted(nodes.items()):
        series = window_series(track.per_window)
        expected = track.unique_samples + track.missing
        result["nodes"][str(node_id)] = {
            "sample_hz": _dist(series),
            "unstable_windows_pct": round(
                100.0 * sum(1 for v in series if v < STABLE_FLOOR_HZ) / len(series), 1
            ) if series else None,
            "zero_windows": sum(1 for v in series if v == 0),
            "unique_samples": track.unique_samples,
            "missing_samples": track.missing,
            "loss_pct": round(100.0 * track.missing / expected, 2) if expected else None,
            "node_resets": track.resets,
            "duplicates": track.duplicates,
            "ble_rssi": _dist([float(v) for v in track.rssi]),
            "ble_disconnects": (
                track.disconnects_last - track.disconnects_first
                if track.disconnects_first is not None else None
            ),
            "disconnect_reasons": sorted(f"0x{r:03X}" for r in track.disconnect_reasons),
            "sample_age_ms": _dist(track.latency_ms),
        }
    return result


# --------------------------------------------------------------------------
# Presentation
# --------------------------------------------------------------------------
def _fmt_dist(d: dict, unit: str = "") -> str:
    if not d or d.get("n", 0) == 0:
        return "-"
    return (f"mean {d['mean']}{unit} sd {d['std']} | p5 {d['p5']} p50 {d['p50']} "
            f"p95 {d['p95']} | min {d['min']} max {d['max']}")


def print_report(r: dict) -> None:
    print(f"\n=== {r.get('label') or 'run'}: {r['duration_s']} s, {r['messages']} messages ===")
    print(f"MQTT message Hz : {_fmt_dist(r['message_hz'])}")
    print(f"Message gap ms  : {_fmt_dist(r['message_gap_ms'])}")
    print(f"Gaps >200ms: {r['message_gaps_over_200ms']}  >1s: {r['message_gaps_over_1000ms']}  "
          f"missing mqttSeq: {r['mqtt_seq_missing']}")
    if r["wifi_rssi"].get("n"):
        print(f"Wi-Fi RSSI dBm  : {_fmt_dist(r['wifi_rssi'])}")
    counters = {k: v for k, v in r["gateway_counters"].items() if v is not None}
    if counters or r["gateway_peaks"]:
        print(f"Gateway         : {counters} {r['gateway_peaks']}")
    for node_id, n in r["nodes"].items():
        print(f"-- Node #{node_id}")
        print(f"   sample Hz    : {_fmt_dist(n['sample_hz'])}")
        print(f"   loss {n['loss_pct']}% ({n['missing_samples']} missing of "
              f"{n['unique_samples'] + n['missing_samples']}), windows <{STABLE_FLOOR_HZ:g}Hz: "
              f"{n['unstable_windows_pct']}%, empty windows: {n['zero_windows']}, resets: {n['node_resets']}")
        if n["ble_rssi"].get("n"):
            print(f"   BLE RSSI dBm : {_fmt_dist(n['ble_rssi'])}")
        if n["ble_disconnects"] is not None:
            print(f"   BLE disconnects: {n['ble_disconnects']} reasons: {n['disconnect_reasons']}")
        if n["sample_age_ms"].get("n"):
            print(f"   sample age ms: {_fmt_dist(n['sample_age_ms'])}")


def print_compare(a: dict, b: dict) -> None:
    rows: list[tuple[str, object, object]] = [
        ("duration s", a["duration_s"], b["duration_s"]),
        ("message Hz mean", a["message_hz"].get("mean"), b["message_hz"].get("mean")),
        ("message Hz p5..p95", f"{a['message_hz'].get('p5')}..{a['message_hz'].get('p95')}",
         f"{b['message_hz'].get('p5')}..{b['message_hz'].get('p95')}"),
        ("message gap p95 ms", a["message_gap_ms"].get("p95"), b["message_gap_ms"].get("p95")),
        ("message gaps > 1 s", a["message_gaps_over_1000ms"], b["message_gaps_over_1000ms"]),
    ]
    for node_id in sorted(set(a["nodes"]) | set(b["nodes"]), key=int):
        na, nb = a["nodes"].get(node_id, {}), b["nodes"].get(node_id, {})
        ha, hb = na.get("sample_hz", {}), nb.get("sample_hz", {})
        rows += [
            (f"N{node_id} sample Hz mean", ha.get("mean"), hb.get("mean")),
            (f"N{node_id} sample Hz min..max", f"{ha.get('min')}..{ha.get('max')}",
             f"{hb.get('min')}..{hb.get('max')}"),
            (f"N{node_id} sample Hz sd", ha.get("std"), hb.get("std")),
            (f"N{node_id} windows <18Hz %", na.get("unstable_windows_pct"), nb.get("unstable_windows_pct")),
            (f"N{node_id} loss %", na.get("loss_pct"), nb.get("loss_pct")),
            (f"N{node_id} BLE disconnects", na.get("ble_disconnects"), nb.get("ble_disconnects")),
            (f"N{node_id} BLE RSSI mean", na.get("ble_rssi", {}).get("mean"),
             nb.get("ble_rssi", {}).get("mean")),
        ]
    w = max(len(r[0]) for r in rows)
    print(f"{'metric'.ljust(w)} | {a.get('label') or 'A':>18} | {b.get('label') or 'B':>18}")
    print("-" * (w + 44))
    for name, va, vb in rows:
        print(f"{name.ljust(w)} | {str(va):>18} | {str(vb):>18}")


# --------------------------------------------------------------------------
# I/O
# --------------------------------------------------------------------------
def load_jsonl(path: str) -> list[tuple[float, dict]]:
    events = []
    with open(path, encoding="utf-8") as fh:
        for line in fh:
            line = line.strip()
            if not line:
                continue
            row = json.loads(line)
            events.append((float(row["t"]), expand_message(row["msg"])))
    return events


def capture(host: str, port: int, topic: str, duration: float, gateway: str,
            record: str | None) -> list[tuple[float, dict]]:
    import paho.mqtt.client as mqtt  # imported lazily so analysis/tests need no paho

    events: list[tuple[float, dict]] = []
    selected = {"id": gateway or None}
    rec = open(record, "w", encoding="utf-8") if record else None

    client = mqtt.Client(
        callback_api_version=mqtt.CallbackAPIVersion.VERSION2,
        client_id=f"PlanKO_Stability_{int(time.time())}",
        protocol=mqtt.MQTTv311,
    )

    def on_connect(c, _u, _f, reason_code, _p):
        if reason_code.is_failure:
            print(f"MQTT connect rejected: {reason_code}")
            return
        c.subscribe(topic, qos=0)
        print(f"Subscribed to {topic} on {host}:{port}; measuring {duration:g}s")

    def on_message(_c, _u, message):
        t = time.monotonic()
        try:
            msg = json.loads(message.payload.decode("utf-8"))
            expand_message(msg)
        except (UnicodeDecodeError, json.JSONDecodeError):
            return
        gw_id = (msg.get("gateway") or {}).get("clientId")
        if selected["id"] is None and gw_id:
            selected["id"] = gw_id
        if gw_id != selected["id"]:
            return
        events.append((t, msg))
        if rec:
            rec.write(json.dumps({"t": t, "msg": msg}, separators=(",", ":")) + "\n")

    client.on_connect = on_connect
    client.on_message = on_message
    client.connect(host, port, keepalive=30)
    client.loop_start()
    try:
        deadline = time.monotonic() + duration
        while time.monotonic() < deadline:
            time.sleep(0.2)
    except KeyboardInterrupt:
        pass
    finally:
        client.disconnect()
        client.loop_stop()
        if rec:
            rec.close()
    return events


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--host", default="10.81.195.65")
    p.add_argument("--port", type=int, default=1883)
    p.add_argument("--topic", default="planko/imu")
    p.add_argument("--gateway", default="", help="Gateway clientId (default: first seen)")
    p.add_argument("--duration", type=float, default=120.0)
    p.add_argument("--label", default="")
    p.add_argument("--record", help="save raw messages as JSONL for later replay")
    p.add_argument("--replay", help="analyse a JSONL recording instead of subscribing")
    p.add_argument("--out", help="write the JSON summary here")
    p.add_argument("--compare", nargs=2, metavar=("BEFORE.json", "AFTER.json"))
    args = p.parse_args(argv)

    if args.compare:
        with open(args.compare[0], encoding="utf-8") as fa, open(args.compare[1], encoding="utf-8") as fb:
            print_compare(json.load(fa), json.load(fb))
        return 0

    events = load_jsonl(args.replay) if args.replay else capture(
        args.host, args.port, args.topic, args.duration, args.gateway, args.record)
    if not events:
        print("No planko/imu messages received.")
        return 1
    report = analyze(events, args.label)
    print_report(report)
    if args.out:
        with open(args.out, "w", encoding="utf-8") as fh:
            json.dump(report, fh, indent=2)
        print(f"\nSummary written to {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
