"""Train experimental neutral-versus-error classifiers for a known plank mode."""

from __future__ import annotations

import argparse
import hashlib
import json
from collections import Counter
from pathlib import Path

import joblib
import numpy as np
from sklearn.metrics import precision_recall_fscore_support, roc_auc_score
from sklearn.model_selection import LeaveOneGroupOut

from imu_features import FEATURE_VERSION, feature_names
from train_model import DEFAULT_CONFIG, ROOT, case_label_index, load_config, load_windows, make_estimator

MODES = {"general": "case", "forearm": "elbow", "hand": "hand"}
ESTIMATORS = {
    "random_forest": ("random_forest", False),
    "svm_rbf": ("svm_rbf", False),
    "random_forest_subject_weighted": ("random_forest", True),
    "svm_rbf_subject_weighted": ("svm_rbf", True),
}
BASELINE = "multiclass_svm"
THRESHOLD = 0.5


def unique_csvs(directory: Path) -> tuple[list[Path], int]:
    files = sorted(directory.rglob("*.csv"))
    files.sort(key=lambda path: (" - Copy" in path.stem or path.stem.endswith(")"), path))
    unique = {}
    for path in files:
        unique.setdefault(hashlib.sha256(path.read_bytes()).digest(), path)
    return list(unique.values()), len(files)


def binary_metrics(truth: np.ndarray, scores: np.ndarray) -> dict:
    predicted = scores >= THRESHOLD
    precision, recall, f1, support = precision_recall_fscore_support(
        truth, predicted, labels=[False, True], zero_division=0,
    )
    return {
        "roc_auc": float(roc_auc_score(truth, scores)) if np.unique(truth).size == 2 else None,
        "correct": int(np.count_nonzero(truth == predicted)),
        "false_positives": int(np.count_nonzero(~truth & predicted)),
        "false_negatives": int(np.count_nonzero(truth & ~predicted)),
        "per_class": {
            name: {
                "precision": float(precision[index]) if np.any(predicted == index) else None,
                "recall": float(recall[index]) if support[index] else None,
                "f1": float(f1[index]) if support[index] else None,
                "support": int(support[index]),
            }
            for index, name in enumerate(("neutral", "error"))
        },
    }


def baseline_scores(model, features, family):
    probabilities = model.predict_proba(features)
    neutral = model.classes_ == f"{family}_neutral"
    error = np.array([label.startswith(f"{family}_") for label in model.classes_]) & ~neutral
    neutral_scores = probabilities[:, neutral].sum(axis=1)
    error_scores = probabilities[:, error].sum(axis=1)
    return error_scores / (neutral_scores + error_scores)


def train_binary(name, features, errors, subjects, seed):
    algorithm, weighted = ESTIMATORS[name]
    model = make_estimator(algorithm, seed)
    if not weighted:
        return model.fit(features, errors)
    class_counts = Counter(errors)
    group_counts = Counter(zip(subjects, errors))
    groups_per_class = Counter(label for _, label in group_counts)
    # Preserve each class's total weight while giving its subjects equal weight.
    weights = [
        class_counts[label] / (groups_per_class[label] * group_counts[subject, label])
        for subject, label in zip(subjects, errors)
    ]
    weight_parameter = "sample_weight" if algorithm == "random_forest" else "svc__sample_weight"
    return model.fit(features, errors, **{weight_parameter: np.asarray(weights)})


def evaluate_mode(x, labels, groups, mode, family, eligible, folds, baselines, seed):
    errors = labels != f"{family}_neutral"
    families = {label for label in labels[eligible]}
    predictions = {name: [] for name in (BASELINE, *ESTIMATORS)}
    tested = []
    fold_details = []
    for (train, test), baseline in zip(folds, baselines):
        train = train[eligible[train]]
        test = test[eligible[test]]
        if not test.size:
            continue
        available = np.unique(errors[train]).size == 2
        fold_details.append({
            "test_subject": str(groups[test[0]]),
            "test_windows": len(test),
            "test_errors": int(errors[test].sum()),
            "scored": available,
        })
        if not available:
            continue
        tested.extend(test.tolist())
        predictions[BASELINE].extend(baseline_scores(baseline, x[test], family).tolist())
        for name in ESTIMATORS:
            model = train_binary(name, x[train], errors[train], groups[train], seed)
            scores = model.predict_proba(x[test])[:, 1]
            predictions[name].extend(scores.tolist())

    truth = errors[np.asarray(tested, dtype=int)]
    full_coverage = bool(tested) and len(tested) == int(eligible.sum()) and np.unique(truth).size == 2
    metrics = {
        name: binary_metrics(truth, np.asarray(scores)) for name, scores in predictions.items()
    } if len(truth) else {}
    counts = {}
    for label in sorted(families):
        matches = eligible & (labels == label)
        counts[label] = {"windows": int(matches.sum()), "subjects": len(set(groups[matches]))}
    can_fit = np.unique(errors[eligible]).size == 2
    best_candidate = None
    improves_baseline = None
    if full_coverage:
        error_f1 = {name: entry["per_class"]["error"]["f1"] for name, entry in metrics.items()}
        best_candidate = max(ESTIMATORS, key=error_f1.__getitem__)
        improves_baseline = error_f1[best_candidate] > error_f1[BASELINE]
    prototype = best_candidate or ("random_forest" if can_fit else None)
    result = {
        "mode": mode,
        "label_counts": counts,
        "windows": int(eligible.sum()),
        "scored_windows": len(truth),
        "scored_errors": int(truth.sum()),
        "complete_subject_evaluation": full_coverage,
        "best_binary_candidate": best_candidate,
        "improves_baseline_error_f1": improves_baseline,
        "bundle_estimator": prototype,
        "folds": fold_details,
        "metrics": metrics,
    }
    if prototype is None:
        return result, None
    model = train_binary(prototype, x[eligible], errors[eligible], groups[eligible], seed)
    return result, {
        "estimator": model, "error_threshold": THRESHOLD,
        "evaluated": full_coverage, "improves_baseline_error_f1": improves_baseline,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dataset", type=Path, default=ROOT / "dataset")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--seed", type=int, default=42)
    args = parser.parse_args()
    if args.output.exists():
        parser.error("--output must be a new directory")
    config = load_config(DEFAULT_CONFIG)
    inputs, file_count = unique_csvs(args.dataset)
    if not inputs:
        parser.error("No recording CSVs found")
    windows, ignored = load_windows(inputs, config, 1.0)
    known_cases = case_label_index(config)
    windows = [row for row in windows if row["action_label"] in known_cases and row["subject_id"]]
    if not windows or len({row["subject_id"] for row in windows}) < 2:
        parser.error("Need labeled plank windows with at least two identified subjects")
    if any(row["features"].get("relative_orientation_valid") == 1 for row in windows):
        parser.error("This experiment requires a raw-only dataset for comparison with the prior model")

    columns = feature_names(
        {row["mount_site"] for row in windows}, False,
        {row["body_part"] for row in windows}, {row["side"] for row in windows},
    )
    x = np.asarray([[row["features"].get(col, 0.0) for col in columns] for row in windows])
    labels = np.asarray([row["action_label"] for row in windows])
    groups = np.asarray([row["subject_id"] for row in windows])
    folds = list(LeaveOneGroupOut().split(x, labels, groups))
    if any(np.unique(labels[train]).size < 2 for train, _ in folds):
        parser.error("Each baseline training fold requires at least two action labels")

    print(f"Loaded {len(windows)} windows from {len(inputs)} unique CSVs", flush=True)
    baselines = [
        make_estimator("svm_rbf", args.seed).fit(x[train], labels[train]) for train, _ in folds
    ]
    report = {
        "evaluation_method": "Leave one subject out; paired comparison on folds with both binary classes in training",
        "baseline": "Original multiclass SVM recipe retrained per fold; within-mode error probability",
        "model_selection": "Highest held-out error F1 among candidates on complete modes; scores are exploratory",
        "window_seconds": 1.0,
        "error_threshold": THRESHOLD,
        "subject_count": len(Counter(groups)),
        "csv_count": file_count,
        "unique_csv_count": len(inputs),
        "ignored_files": ignored,
        "modes": {},
    }
    trained = {}
    for mode, family in MODES.items():
        eligible = np.char.startswith(labels, f"{family}_")
        result, model = evaluate_mode(x, labels, groups, mode, family, eligible, folds, baselines, args.seed)
        report["modes"][mode] = result
        if model is not None:
            trained[mode] = model
        print(f"{mode}: evaluated {result['scored_windows']}/{result['windows']} windows", flush=True)

    args.output.mkdir(parents=True)
    joblib.dump({
        "model_version": "plank-form-binary-v1",
        "feature_version": FEATURE_VERSION,
        "feature_columns": columns,
        "window_seconds": 1.0,
        "sampling_hz": config["sampling_hz"],
        "requires_calibration": False,
        "modes": trained,
        "input_mode": "Selected by the user or supplied by the calling application",
    }, args.output / "model_bundle.joblib")
    (args.output / "evaluation.json").write_text(
        json.dumps(report, indent=2) + "\n", encoding="utf-8",
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
