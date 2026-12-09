"""Serve the Hand Plank experiment over a local live test page."""

from __future__ import annotations

import argparse
import csv
import hashlib
import math
from collections import Counter
from pathlib import Path
from tempfile import TemporaryDirectory

import numpy as np
from flask import Flask, jsonify, request, send_from_directory

from imu_features import RAW_CHANNELS, feature_names, window_features
from train_model import DEFAULT_CONFIG, ROOT, load_config, load_windows, make_estimator


CLASSES = ("hand_neutral", "hand_flexion")
WINDOW_SECONDS = 1.0
SEED = 42
NEUTRAL_TEST = "P02_S03_trial-02_2026-11-05T09-46-07-092Z"
FLEXION_SPLIT = "P02_S02_trial-02_2026-11-01T10-15-50-680Z"
AUGMENTED = "P01_S01_trial-01_2026-11-30T08-02-00-611Z_pattern_20hz"
ALGORITHMS = ("random_forest", "svm_rbf")
STREAM_FIELDS = ("sensor_uid", "stream_epoch", "mount_site", "body_part", "side",
                 "calibration_id", "calibration_method_version")


def train_experiment(config: dict, use_augmented: bool):
    """Rebuild the latest comparison's training split and estimators."""
    files = sorted((ROOT / "dataset").rglob("*.csv"))
    canonical = [path for path in files if " - Copy" not in path.stem and not path.stem.endswith(")")]
    seen = set()
    with TemporaryDirectory(prefix="planko-hand-") as directory:
        inputs = []
        for path in canonical:
            if path.name.startswith(NEUTRAL_TEST):
                continue
            digest = hashlib.sha256(path.read_bytes()).digest()
            if digest in seen:
                continue
            seen.add(digest)
            with path.open(newline="", encoding="utf-8-sig") as stream:
                reader = csv.DictReader(stream)
                rows = list(reader)
            if not any(row.get("action_label") in CLASSES for row in rows):
                continue
            if path.name.startswith(FLEXION_SPLIT):
                split_file = Path(directory) / path.name
                with split_file.open("w", newline="", encoding="utf-8") as stream:
                    writer = csv.DictWriter(stream, fieldnames=reader.fieldnames)
                    writer.writeheader()
                    writer.writerows(rows[:int(len(rows) * 0.60)])
                inputs.append(split_file)
            else:
                inputs.append(path)
        measured = load_windows(inputs, config, WINDOW_SECONDS)[0]
        measured = [row for row in measured if row["action_label"] in CLASSES]
        augmented = []
        if use_augmented:
            recordings = sorted((ROOT / "datasets" / AUGMENTED).glob("*_pattern_20hz.csv"))
            if len(recordings) != 3:
                raise ValueError("The pattern-augmented dataset must contain its three node CSVs.")
            augmented = load_windows(recordings, config, WINDOW_SECONDS)[0]
    counts = Counter(row["action_label"] for row in measured + augmented)
    if any(counts[label] == 0 for label in CLASSES):
        raise ValueError("Need measured training windows for both Hand Plank classes.")
    columns = feature_names({row["mount_site"] for row in measured}, False,
                            {row["body_part"] for row in measured}, {row["side"] for row in measured})
    x = np.asarray([[row["features"].get(column, 0.0) for column in columns]
                    for row in measured + augmented])
    y = np.asarray([row["action_label"] == "hand_flexion" for row in measured + augmented])
    models = {name: make_estimator(name, SEED).fit(x, y) for name in ALGORITHMS}
    return models, columns, counts


def create_app(use_augmented: bool = True):
    config = load_config(DEFAULT_CONFIG)
    rate = float(config["sampling_hz"])
    max_gap = float(config["prediction"]["gap_reset_seconds"])
    models, columns, counts = train_experiment(config, use_augmented)
    app = Flask(__name__)
    app.config["MAX_CONTENT_LENGTH"] = 96 * 1024

    @app.get("/")
    def index():
        return send_from_directory(ROOT, "hand_model_test.html")

    @app.get("/imu_protocol.js")
    def protocol():
        return send_from_directory(ROOT / "WEB", "imu_protocol.js")

    @app.get("/api/hand-model")
    def metadata():
        return jsonify(classes=CLASSES, algorithms=ALGORITHMS, sampling_hz=rate,
                       window_seconds=WINDOW_SECONDS, gap_reset_seconds=max_gap,
                       training="pattern" if use_augmented else "measured",
                       training_windows=dict(counts), mount_site="lumbar")

    @app.post("/api/hand-model/predict")
    def predict():
        payload = request.get_json(silent=True)
        if not isinstance(payload, dict):
            return jsonify(error="invalid_request"), 400
        rows = payload.get("rows")
        algorithm = payload.get("algorithm")
        if not isinstance(algorithm, str) or algorithm not in models or not isinstance(rows, list):
            return jsonify(error="invalid_request"), 400
        if len(rows) > 2 * rate or any(not isinstance(row, dict) for row in rows):
            return jsonify(error="invalid_samples"), 400
        if len(rows) < 3:
            return jsonify(label="unknown", reason="warming_up")
        anchor = rows[-1]
        if (anchor.get("mount_site"), anchor.get("body_part"), anchor.get("side")) != ("lumbar", "lumbar", "unknown"):
            return jsonify(label="unknown", reason="unsupported_sensor_context")
        if not anchor.get("sensor_uid") or not anchor.get("stream_epoch"):
            return jsonify(error="invalid_samples"), 400
        for row in rows:
            if any(row.get(field) != anchor.get(field) for field in STREAM_FIELDS):
                return jsonify(label="unknown", reason="stream_reset")
            if row.get("valid") is not True or row.get("firmware_status") != "real_ble":
                return jsonify(label="unknown", reason="invalid_sample")
            if type(row.get("seq")) is not int or any(
                type(row.get(field)) not in (int, float) or not math.isfinite(row[field])
                for field in ("device_time_s", *RAW_CHANNELS)
            ):
                return jsonify(error="invalid_samples"), 400
        for before, after in zip(rows, rows[1:]):
            gap = after["device_time_s"] - before["device_time_s"]
            if after["seq"] != before["seq"] + 1 or not 0 < gap <= max_gap:
                return jsonify(label="unknown", reason="stream_reset")
        duration = anchor["device_time_s"] - rows[0]["device_time_s"]
        if duration + 1e-9 < WINDOW_SECONDS:
            return jsonify(label="unknown", reason="warming_up")
        while len(rows) > 3 and anchor["device_time_s"] - rows[0]["device_time_s"] > WINDOW_SECONDS + 1e-9:
            rows = rows[1:]
        duration = anchor["device_time_s"] - rows[0]["device_time_s"]
        if len(rows) < 0.65 * max(3, round(duration * rate)):
            return jsonify(label="unknown", reason="low_sample_rate")
        try:
            features = window_features(rows, "lumbar", rate, False, "lumbar", "unknown")
        except ValueError:
            return jsonify(label="unknown", reason="invalid_window")
        x = [[features.get(column, 0.0) for column in columns]]
        score = float(models[algorithm].predict_proba(x)[0, 1])
        return jsonify(label=CLASSES[int(score >= 0.5)], flexion_score=score,
                       sample_seq=anchor["seq"], device_time_s=anchor["device_time_s"])

    return app


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=8766)
    parser.add_argument("--measured-only", action="store_true")
    args = parser.parse_args()
    try:
        app = create_app(not args.measured_only)
    except ValueError as error:
        parser.error(str(error))
    app.run(host="127.0.0.1", port=args.port, debug=False)


if __name__ == "__main__":
    main()
