"""Shared planko/imu message helpers.

planko-imu-v3 sends each node's new samples as ``rows`` (arrays in the order
of the message's ``rowKeys``) instead of v2 ``samples`` objects, to keep the
Gateway's MQTT messages small. ``expand_message`` turns rows back into the v2
``samples`` objects so every consumer keeps reading the same keys. Mirrors
``expandMessage`` in WEB/imu_protocol.js.
"""

from __future__ import annotations

DEFAULT_ROW_KEYS = ("seq", "ts", "pitch", "roll", "yaw",
                    "ax", "ay", "az", "gx", "gy", "gz", "cal")


def _row_to_sample(row: list, keys: list, node: dict) -> dict:
    v = dict(zip(keys, row))
    return {
        "boot_id": node.get("boot_id"),
        "seq": v.get("seq"),
        "ts": v.get("ts"),
        "valid": True,
        "calibrated": v.get("cal") == 1,
        "isMock": False,
        "relative_orientation_valid": False,
        "pitch": v.get("pitch"),
        "roll": v.get("roll"),
        "yaw": v.get("yaw"),
        "accel": [v.get("ax"), v.get("ay"), v.get("az")],
        "gyro": [v.get("gx"), v.get("gy"), v.get("gz")],
    }


def expand_message(message: dict) -> dict:
    """Convert v3 ``rows`` to v2 ``samples`` in place; v2 messages pass through."""
    if not isinstance(message, dict) or not isinstance(message.get("nodes"), list):
        return message
    keys = message.get("rowKeys")
    keys = list(keys) if isinstance(keys, list) else list(DEFAULT_ROW_KEYS)
    for node in message["nodes"]:
        if not isinstance(node, dict):
            continue
        rows = node.pop("rows", None)
        if isinstance(rows, list):
            node["samples"] = [_row_to_sample(row, keys, node)
                               for row in rows if isinstance(row, list)]
    return message
