#!/usr/bin/env python3
"""Guided Nuvo stereo calibration and durable bundle activation."""

from __future__ import annotations

import argparse
import array
import base64
from contextlib import contextmanager
import glob
import hashlib
import json
import math
import mmap
import os
from pathlib import Path
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import time
from typing import Callable, Iterator
import uuid
import sys
if (Path(__file__).parent.parent / 'nuvo_calibration_store.py').is_file():
    sys.path.insert(0,str(Path(__file__).parent.parent))
from nuvo_calibration_store import (sha256,fsync_directory,atomic_json,atomic_bytes,
    ensure_shared_dir,exclusive_lock,try_lock,verify_factory_signature,validate_bundle,
    provisioning_status,restart_depth_service,CalibrationStore as _SharedCalibrationStore)

SCHEMA = 1
REQUIRED_ASSETS = ("front_left.yaml", "front_right.yaml", "validation.json")
MAX_PROFILE_RATE_HZ = 240.0
PROFILE_ID = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$")
IDENTITY_VALUE = re.compile(r"^[A-Za-z0-9/][A-Za-z0-9._:/@+-]{0,255}$")
SESSION_ID = re.compile(r"^[a-f0-9]{32}$")
CAPTURE_ID = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$")
CHARUCO_DICTIONARIES = {
    "DICT_4X4_50", "DICT_4X4_100", "DICT_5X5_50", "DICT_5X5_100",
    "DICT_5X5_250", "DICT_6X6_100", "DICT_6X6_250",
}
# The supported printed target uses the post-4.6 pattern and row-major corner
# coordinates. Older even-row targets are different and must not be guessed.
CHARUCO_LAYOUT = "opencv-4.6"
MAX_SESSION_CAPTURES = 400
MAX_SESSION_BYTES = 512 * 1024 * 1024
MAX_SESSION_STORE_BYTES = 2 * 1024 * 1024 * 1024
MAX_RETAINED_SESSIONS = 16
SESSION_RETENTION_SECONDS = 7 * 24 * 60 * 60
IDLE_SESSION_SECONDS = 24 * 60 * 60
BUSY_SESSION_STATES = {"capturing", "solving", "activating"}
CORNER_BOX_WIDTH_FRACTION = 0.18
CORNER_BOX_HEIGHT_FRACTION = 0.19
CORNER_TARGET_CORNERS = 8
RAW_MONO_PRODUCT_MASK = (1 << 6) | (1 << 7)


def _capture_budget(configuration: dict) -> int:
    profile = configuration["profile"]
    pixels = profile["image_width"] * profile["image_height"]
    # PNG's deflate overhead plus filter rows, metadata, and analysis JSON.
    return 2 * (pixels + pixels // 100 + profile["image_height"] + 65536) + 65536


def _session_base_budget(configuration: dict) -> int:
    # Two current RGB JPEG previews, configuration, status and solved bundle.
    profile = configuration["profile"]
    return 6 * profile["image_width"] * profile["image_height"] + 512 * 1024




















class CalibrationStore(_SharedCalibrationStore):
    def recover_before_start(self):
        journal_recovered = bool(super().recover_before_start())
        sessions_recovered = False
        sessions_dir = self.root / "calibration-sessions"
        if sessions_dir.is_dir():
            for directory in sessions_dir.glob("*"):
                if SESSION_ID.fullmatch(directory.name) and directory.is_dir():
                    try:
                        with try_lock(directory / ".operation.lock") as acquired:
                            if acquired:
                                before = _session_status(directory).get("state")
                                if before in BUSY_SESSION_STATES:
                                    _recover_session(directory)
                                    sessions_recovered = True
                    except FileNotFoundError:
                        pass
        return journal_recovered or sessions_recovered


def matrix_yaml(name: str, matrix) -> dict:
    import numpy as np
    value = np.asarray(matrix)
    return {"rows": int(value.shape[0]), "cols": int(value.shape[1]),
            "data": [float(x) for x in value.reshape(-1)]}


def load_matrix_plan(path: Path) -> dict:
    """Load and strictly validate a reproducible multi-profile calibration plan."""
    plan = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(plan, dict) or plan.get("schema_version") != SCHEMA:
        raise ValueError("unsupported calibration matrix schema")
    for key in ("unit_id", "left_camera_id", "right_camera_id"):
        if not isinstance(plan.get(key), str) or not plan[key].strip():
            raise ValueError(f"calibration matrix requires {key}")
    if plan["left_camera_id"] == plan["right_camera_id"]:
        raise ValueError("calibration matrix camera identities must differ")
    target = plan.get("target")
    if not isinstance(target, dict) or target.get("type") != "chessboard":
        raise ValueError("calibration matrix requires a chessboard target")
    for key in ("columns", "rows"):
        if not isinstance(target.get(key), int) or isinstance(target.get(key), bool) or target[key] < 3:
            raise ValueError(f"chessboard {key} must be an integer of at least 3")
    if (not isinstance(target.get("square_m"), (int, float)) or
            isinstance(target.get("square_m"), bool) or target["square_m"] <= 0):
        raise ValueError("chessboard square_m must be positive")
    profiles = plan.get("profiles")
    if not isinstance(profiles, list) or not profiles:
        raise ValueError("calibration matrix requires at least one profile")
    identifiers: set[str] = set()
    for profile in profiles:
        if not isinstance(profile, dict):
            raise ValueError("each calibration matrix profile must be an object")
        for key in ("profile_id", "sensor_mode", "left", "right"):
            if not isinstance(profile.get(key), str) or not profile[key].strip():
                raise ValueError(f"calibration profile requires {key}")
        if profile["profile_id"] in identifiers:
            raise ValueError(f"duplicate calibration profile: {profile['profile_id']}")
        if not PROFILE_ID.fullmatch(profile["profile_id"]):
            raise ValueError(f"profile {profile['profile_id']} has an unsafe identifier")
        identifiers.add(profile["profile_id"])
        for key in ("width", "height"):
            if not isinstance(profile.get(key), int) or isinstance(profile.get(key), bool) or profile[key] <= 0:
                raise ValueError(f"calibration profile {key} must be a positive integer")
        rates = profile.get("frame_rates_hz")
        if (not isinstance(rates, list) or not rates or
                any(not isinstance(rate, (int, float)) or isinstance(rate, bool)
                    or rate <= 0 or rate > MAX_PROFILE_RATE_HZ for rate in rates)):
            raise ValueError(f"profile {profile['profile_id']} has an invalid frame-rate set")
        if len(set(float(rate) for rate in rates)) != len(rates):
            raise ValueError(f"profile {profile['profile_id']} repeats a frame rate")
        minimum = profile.get("minimum_pairs", plan.get("minimum_pairs", 20))
        if not isinstance(minimum, int) or isinstance(minimum, bool) or minimum < 10:
            raise ValueError(f"profile {profile['profile_id']} minimum_pairs must be at least 10")
        for key, fallback in (("maximum_rms_px", .5),
                              ("maximum_epipolar_p95_px", .5)):
            threshold = profile.get(key, plan.get(key, fallback))
            if (not isinstance(threshold, (int, float)) or isinstance(threshold, bool)
                    or threshold <= 0 or threshold > 10):
                raise ValueError(f"profile {profile['profile_id']} has an invalid {key}")
    return plan


def capture_pair_key(path: str) -> str:
    stem = Path(path).stem.lower()
    stem = re.sub(r"(^|[_-])(front[_-]?)?(left|right|l|r)(?=[_-]|$)", r"\1", stem)
    return stem.strip("_-")


def solve(args: argparse.Namespace) -> Path:
    import cv2
    import numpy as np
    import yaml
    frame_rates = list(getattr(args, "frame_rates_hz", []))
    if (not frame_rates or
            any(rate <= 0 or rate > MAX_PROFILE_RATE_HZ for rate in frame_rates) or
            len(set(float(rate) for rate in frame_rates)) != len(frame_rates)):
        raise ValueError("frame-rates-hz must contain unique positive rates up to 240 Hz")
    left_paths, right_paths = sorted(glob.glob(args.left)), sorted(glob.glob(args.right))
    if len(left_paths) != len(right_paths) or len(left_paths) < args.minimum_pairs:
        raise ValueError("left/right calibration sets must have equal counts above the minimum")
    board = (args.columns, args.rows)
    object_points = np.zeros((args.rows * args.columns, 3), np.float32)
    object_points[:, :2] = np.mgrid[0:args.columns, 0:args.rows].T.reshape(-1, 2) * args.square_m
    objects, left_points, right_points = [], [], []
    image_size = None
    for left_path, right_path in zip(left_paths, right_paths):
        if capture_pair_key(left_path) != capture_pair_key(right_path):
            raise ValueError(
                f"left/right capture indices do not match: {Path(left_path).name} / "
                f"{Path(right_path).name}")
        left = cv2.imread(left_path, cv2.IMREAD_GRAYSCALE); right = cv2.imread(right_path, cv2.IMREAD_GRAYSCALE)
        if left is None or right is None or left.shape != right.shape:
            continue
        pair_size = (left.shape[1], left.shape[0])
        if image_size is not None and pair_size != image_size:
            raise ValueError("calibration capture set mixes image dimensions")
        image_size = pair_size
        ok_left, corners_left = cv2.findChessboardCornersSB(left, board)
        ok_right, corners_right = cv2.findChessboardCornersSB(right, board)
        if ok_left and ok_right:
            objects.append(object_points.copy()); left_points.append(corners_left); right_points.append(corners_right)
    if len(objects) < args.minimum_pairs or image_size is None:
        raise ValueError("not enough synchronized pairs contain a detectable target")
    expected_width = getattr(args, "expected_width", None)
    expected_height = getattr(args, "expected_height", None)
    if (expected_width is None) != (expected_height is None):
        raise ValueError("expected calibration width and height must be supplied together")
    if expected_width is not None and image_size != (expected_width, expected_height):
        raise ValueError(
            f"captured calibration size {image_size[0]}x{image_size[1]} does not match "
            f"declared profile {expected_width}x{expected_height}")
    left_rms, kl, dl, _, _ = cv2.calibrateCamera(objects, left_points, image_size, None, None)
    right_rms, kr, dr, _, _ = cv2.calibrateCamera(objects, right_points, image_size, None, None)
    stereo_rms, kl, dl, kr, dr, rotation, translation, _, _ = cv2.stereoCalibrate(
        objects, left_points, right_points, kl, dl, kr, dr, image_size,
        flags=cv2.CALIB_FIX_INTRINSIC,
        criteria=(cv2.TERM_CRITERIA_EPS + cv2.TERM_CRITERIA_MAX_ITER, 200, 1e-8))
    rl, rr, pl, pr, q, roi_l, roi_r = cv2.stereoRectify(
        kl, dl, kr, dr, image_size, rotation, translation, flags=cv2.CALIB_ZERO_DISPARITY, alpha=0)
    baseline = float(np.linalg.norm(translation))
    vertical_errors = []
    for lp, rp in zip(left_points, right_points):
        l = cv2.undistortPoints(lp, kl, dl, R=rl, P=pl)
        r = cv2.undistortPoints(rp, kr, dr, R=rr, P=pr)
        vertical_errors.extend(np.abs(l[:,0,1] - r[:,0,1]))
    p95 = float(np.percentile(vertical_errors, 95))
    passed = stereo_rms <= args.maximum_rms and p95 <= args.maximum_epipolar_p95
    authority = "user_validated" if passed else "provisional_recalibration_required"
    output = Path(args.output); output.mkdir(parents=True, exist_ok=False)
    common = {"calibration_status": authority, "baseline_m": baseline,
              "image_width": image_size[0], "image_height": image_size[1],
              "distortion_model":"plumb_bob"}
    for name, camera_name, k, d, r, p in (
        ("front_left.yaml", "front_left", kl, dl, rl, pl),
        ("front_right.yaml", "front_right", kr, dr, rr, pr)):
        document = {**common, "camera_name":camera_name,
                    "camera_matrix":matrix_yaml("K", k),
                    "distortion_coefficients":matrix_yaml("D", d.reshape(1,-1)),
                    "rectification_matrix":matrix_yaml("R", r),
                    "projection_matrix":matrix_yaml("P", p)}
        with (output/name).open("x", encoding="utf-8") as target: yaml.safe_dump(document,target,sort_keys=False)
    validation = {"schema_version":1, "status":"pass" if passed else "fail",
                  "accepted_pairs":len(objects), "left_rms_px":left_rms,
                  "right_rms_px":right_rms, "stereo_rms_px":stereo_rms,
                  "rectified_vertical_error_p95_px":p95,
                  "thresholds":{"maximum_rms_px":args.maximum_rms,
                                "maximum_epipolar_p95_px":args.maximum_epipolar_p95}}
    atomic_json(output/"validation.json", validation)
    assets = {name:sha256(output/name) for name in REQUIRED_ASSETS}
    manifest = {"schema_version":SCHEMA, "unit_id":args.unit_id,
                "left_camera_id":args.left_camera_id, "right_camera_id":args.right_camera_id,
                "preset_id":args.preset_id, "authority":authority, "assets":assets,
                "profile":{"sensor_mode":getattr(args, "sensor_mode", "unspecified"),
                           "image_width":image_size[0], "image_height":image_size[1],
                           "frame_rates_hz":sorted(float(rate) for rate in frame_rates)},
                "provenance":{"solver":"opencv", "opencv_version":cv2.__version__,
                              "created_unix_ns":time.time_ns(), "target":"chessboard",
                              "square_m":args.square_m}}
    identity = hashlib.sha256(json.dumps(manifest,sort_keys=True,separators=(",",":")).encode()).hexdigest()
    manifest["bundle_id"] = identity; atomic_json(output/"manifest.json", manifest)
    if not passed: raise RuntimeError(f"calibration did not meet thresholds; evidence saved at {output}")
    return output


def solve_matrix(args: argparse.Namespace) -> Path:
    plan_path = Path(args.plan).resolve()
    plan = load_matrix_plan(plan_path)
    output_root = Path(args.output_root)
    output_root.mkdir(parents=True, exist_ok=False)
    target = plan["target"]
    base = plan_path.parent
    results = []
    for profile in plan["profiles"]:
        output = output_root / profile["profile_id"]
        left = Path(profile["left"])
        right = Path(profile["right"])
        options = argparse.Namespace(
            left=str(left if left.is_absolute() else base / left),
            right=str(right if right.is_absolute() else base / right),
            columns=target["columns"], rows=target["rows"],
            square_m=float(target["square_m"]),
            minimum_pairs=int(profile.get("minimum_pairs", plan.get("minimum_pairs", 20))),
            maximum_rms=float(profile.get("maximum_rms_px", plan.get("maximum_rms_px", .5))),
            maximum_epipolar_p95=float(profile.get(
                "maximum_epipolar_p95_px", plan.get("maximum_epipolar_p95_px", .5))),
            unit_id=plan["unit_id"], left_camera_id=plan["left_camera_id"],
            right_camera_id=plan["right_camera_id"],
            preset_id=profile["profile_id"], output=str(output),
            sensor_mode=profile["sensor_mode"],
            expected_width=profile["width"], expected_height=profile["height"],
            frame_rates_hz=profile["frame_rates_hz"],
        )
        result = {"profile_id": profile["profile_id"],
                  "sensor_mode": profile["sensor_mode"],
                  "width": profile["width"], "height": profile["height"],
                  "frame_rates_hz": profile["frame_rates_hz"],
                  "bundle": profile["profile_id"]}
        try:
            solve(options)
            manifest = json.loads((output / "manifest.json").read_text(encoding="utf-8"))
            validation = json.loads((output / "validation.json").read_text(encoding="utf-8"))
            result.update(status="pass", bundle_id=manifest["bundle_id"], validation=validation)
        except Exception as error:
            result.update(status="fail", error=str(error))
            validation_path = output / "validation.json"
            if validation_path.is_file():
                result["validation"] = json.loads(validation_path.read_text(encoding="utf-8"))
        results.append(result)
    index = {"schema_version": SCHEMA, "operation": "calibration_profile_matrix",
             "unit_id": plan["unit_id"], "left_camera_id": plan["left_camera_id"],
             "right_camera_id": plan["right_camera_id"],
             "created_unix_ns": time.time_ns(),
             "status": "pass" if all(item["status"] == "pass" for item in results) else "fail",
             "profiles": results}
    index_path = output_root / "calibration-matrix.json"
    atomic_json(index_path, index)
    if index["status"] != "pass":
        raise RuntimeError(f"one or more calibration profiles failed; evidence saved at {index_path}")
    return index_path


def _finite_number(value: object, name: str, minimum: float,
                   maximum: float) -> float:
    if (not isinstance(value, (int, float)) or isinstance(value, bool) or
            not math.isfinite(float(value)) or not minimum <= float(value) <= maximum):
        raise ValueError(f"{name} must be between {minimum} and {maximum}")
    return float(value)


def validate_web_configuration(value: object) -> dict:
    """Validate the complete, versioned browser-calibration contract."""
    if not isinstance(value, dict) or value.get("schema_version") != SCHEMA:
        raise ValueError("unsupported calibration session schema")
    expected = {"schema_version", "identity", "profile", "target", "thresholds"}
    if set(value) != expected:
        raise ValueError("calibration session fields are incomplete or unknown")
    identity = value.get("identity")
    if not isinstance(identity, dict) or set(identity) != {
            "unit_id", "left_camera_id", "right_camera_id"}:
        raise ValueError("calibration identity fields are incomplete or unknown")
    for key in ("unit_id", "left_camera_id", "right_camera_id"):
        if (not isinstance(identity.get(key), str) or
                not IDENTITY_VALUE.fullmatch(identity[key])):
            raise ValueError(f"calibration {key} is unsafe")
    if identity["left_camera_id"] == identity["right_camera_id"]:
        raise ValueError("logical camera identities must differ")

    profile = value.get("profile")
    if not isinstance(profile, dict) or set(profile) != {
            "preset_id", "sensor_mode", "image_width", "image_height",
            "frame_rates_hz", "baseline_m"}:
        raise ValueError("calibration profile fields are incomplete or unknown")
    if not isinstance(profile.get("preset_id"), str) or not PROFILE_ID.fullmatch(profile["preset_id"]):
        raise ValueError("calibration preset_id is unsafe")
    if (not isinstance(profile.get("sensor_mode"), str) or
            not PROFILE_ID.fullmatch(profile["sensor_mode"])):
        raise ValueError("calibration sensor_mode is unsafe")
    for key in ("image_width", "image_height"):
        if (not isinstance(profile.get(key), int) or isinstance(profile[key], bool) or
                not 64 <= profile[key] <= 8192):
            raise ValueError(f"profile {key} is out of range")
    rates = profile.get("frame_rates_hz")
    if (not isinstance(rates, list) or not rates or len(rates) > 16 or
            any(not isinstance(rate, (int, float)) or isinstance(rate, bool) or
                not 0 < float(rate) <= MAX_PROFILE_RATE_HZ for rate in rates) or
            len(set(float(rate) for rate in rates)) != len(rates)):
        raise ValueError("profile frame_rates_hz is invalid")
    _finite_number(profile.get("baseline_m"), "profile baseline_m", .01, 2.0)

    target = value.get("target")
    target_fields = {"type", "squares_x", "squares_y", "square_m", "marker_m", "dictionary"}
    if (not isinstance(target, dict) or
            set(target) not in (target_fields, target_fields | {"layout_version"})):
        raise ValueError("calibration target fields are incomplete or unknown")
    if target.get("type") != "charuco":
        raise ValueError("browser calibration requires a ChArUco target")
    for key in ("squares_x", "squares_y"):
        if (not isinstance(target.get(key), int) or isinstance(target[key], bool) or
                not 4 <= target[key] <= 30):
            raise ValueError(f"target {key} is out of range")
    square_m = _finite_number(target.get("square_m"), "target square_m", .001, .5)
    marker_m = _finite_number(target.get("marker_m"), "target marker_m", .0005, .49)
    if marker_m >= square_m:
        raise ValueError("target marker_m must be smaller than square_m")
    if target.get("dictionary") not in CHARUCO_DICTIONARIES:
        raise ValueError("unsupported ChArUco dictionary")
    if target.get("layout_version", CHARUCO_LAYOUT) != CHARUCO_LAYOUT:
        raise ValueError("unsupported ChArUco layout_version; use the OpenCV 4.6+ printed target")

    thresholds = value.get("thresholds")
    if not isinstance(thresholds, dict) or set(thresholds) != {
            "minimum_pairs", "minimum_shared_corners", "maximum_rms_px",
            "maximum_epipolar_p95_px", "baseline_tolerance_m",
            "minimum_coverage"}:
        raise ValueError("calibration threshold fields are incomplete or unknown")
    if (not isinstance(thresholds.get("minimum_pairs"), int) or
            isinstance(thresholds["minimum_pairs"], bool) or
            not 12 <= thresholds["minimum_pairs"] <= 200):
        raise ValueError("minimum_pairs must be in 12..200")
    maximum_corners = (target["squares_x"] - 1) * (target["squares_y"] - 1)
    if (not isinstance(thresholds.get("minimum_shared_corners"), int) or
            isinstance(thresholds["minimum_shared_corners"], bool) or
            not 6 <= thresholds["minimum_shared_corners"] <= maximum_corners):
        raise ValueError("minimum_shared_corners is incompatible with the target")
    _finite_number(thresholds.get("maximum_rms_px"), "maximum_rms_px", .05, 5.0)
    _finite_number(thresholds.get("maximum_epipolar_p95_px"),
                   "maximum_epipolar_p95_px", .05, 5.0)
    _finite_number(thresholds.get("baseline_tolerance_m"),
                   "baseline_tolerance_m", .0001, .1)
    _finite_number(thresholds.get("minimum_coverage"), "minimum_coverage", .1, 1.0)
    configuration = json.loads(json.dumps(value))
    configuration["target"]["layout_version"] = CHARUCO_LAYOUT
    return configuration


def _session_path(state_root: Path, session_id: str) -> Path:
    if not SESSION_ID.fullmatch(session_id):
        raise ValueError("unsafe calibration session identifier")
    return state_root / "calibration-sessions" / session_id


def _session_status(directory: Path) -> dict:
    path = directory / "status.json"
    if not path.is_file():
        raise ValueError("calibration session does not exist")
    status = json.loads(path.read_text(encoding="utf-8"))
    config_path = directory / "configuration.json"
    if config_path.is_file() and ("target" not in status or "thresholds" not in status):
        try:
            configuration = json.loads(config_path.read_text(encoding="utf-8"))
            if "target" not in status and isinstance(configuration.get("target"), dict):
                status["target"] = configuration["target"]
            if "thresholds" not in status and isinstance(configuration.get("thresholds"), dict):
                status["thresholds"] = configuration["thresholds"]
        except (OSError, ValueError):
            pass
    if isinstance(status.get("captures"), list):
        coverage = status.get("coverage")
        if not isinstance(coverage, dict) or "corner_box" not in coverage:
            status["coverage"] = _coverage(status["captures"])
    return status


def _save_session(directory: Path, status: dict) -> None:
    status["updated_unix_ns"] = time.time_ns()
    atomic_json(directory / "status.json", status)


def _remove_capture(directory: Path, capture_id: str) -> None:
    if not CAPTURE_ID.fullmatch(capture_id):
        return
    for suffix in ("-left.png", "-right.png", ".json", ".complete.json",
                   ".reservation", "-analysis.json"):
        (directory / "captures" / f"{capture_id}{suffix}").unlink(missing_ok=True)


def _recover_session(directory: Path) -> dict:
    status = _session_status(directory)
    if status.get("state") not in BUSY_SESSION_STATES:
        return status
    operation = status["state"]
    if operation == "capturing":
        _remove_capture(directory, status.get("pending_capture", ""))
    # The caller owns the session lock. A live operation cannot be mistaken for
    # an interrupted one, including during a long solve or service restart.
    status.pop("pending_capture", None)
    status["state"] = ("passed" if operation == "activating" and
                       (status.get("validation") or {}).get("status") == "pass"
                       else "failed")
    status["active"] = False
    status["last_error"] = {"operation": operation, "interrupted": True,
                            "message": f"Interrupted calibration {operation}; retry the operation."}
    status["message"] = status["last_error"]["message"]
    _save_session(directory, status)
    return status


@contextmanager
def _session_operation(state_root: Path, session_id: str) -> Iterator[Path]:
    directory = _session_path(state_root, session_id)
    if not directory.is_dir() or directory.is_symlink():
        raise ValueError("calibration session does not exist")
    # Do not recreate a lock after cleanup deleted its session. Old sessions
    # created before operation locks are upgraded under the global quota lock.
    lock_path = directory / ".operation.lock"
    if not lock_path.exists():
        with exclusive_lock(state_root / ".calibration-sessions.lock"):
            if not directory.is_dir():
                raise ValueError("calibration session does not exist")
            lock_path.touch(mode=0o600, exist_ok=True)
    descriptor = os.open(lock_path, os.O_RDWR)
    try:
        import fcntl
        fcntl.flock(descriptor, fcntl.LOCK_EX)
        if not directory.is_dir():
            raise ValueError("calibration session was removed by retention cleanup")
        _recover_session(directory)
        yield directory
    finally:
        os.close(descriptor)


def _session_charge(directory: Path) -> int:
    actual = sum(path.stat().st_size for path in directory.rglob("*")
                 if path.is_file() and not path.is_symlink())
    try:
        status = _session_status(directory)
        configuration = json.loads((directory / "configuration.json").read_text())
        reserved = status.get("storage_reserved_bytes", 0) + _session_base_budget(configuration)
    except (OSError, ValueError, KeyError):
        reserved = actual
    return max(actual, reserved)


def _cleanup_sessions_locked(state_root: Path, *, needed_bytes: int = 0,
                             need_slot: bool = False) -> list[str]:
    root = state_root / "calibration-sessions"
    # Creation holds the quota lock until its staging directory is renamed.
    # Therefore any staging directory found by another owner is interrupted.
    for staging in root.glob(".session-staging-*"):
        if staging.is_dir() and not staging.is_symlink():
            shutil.rmtree(staging)
    directories = [path for path in root.glob("*") if path.is_dir() and
                   not path.is_symlink() and SESSION_ID.fullmatch(path.name)]
    now = time.time_ns()
    removed = []
    def age(path):
        try:
            value = _session_status(path)
            return value.get("updated_unix_ns", value.get("created_unix_ns", 0))
        except (OSError, ValueError):
            return 0
    for directory in sorted(directories, key=age):
        try:
            with try_lock(directory / ".operation.lock", create=True) as acquired:
                if not acquired:
                    continue
                if not (directory / "status.json").is_file() or not (directory / "configuration.json").is_file():
                    shutil.rmtree(directory)
                    directories.remove(directory)
                    removed.append(directory.name)
                    continue
                status = _recover_session(directory)
                active = state_root / "calibrations/user/active"
                factory = state_root / "calibrations/factory/active/manifest.json"
                selected = active.is_symlink() and os.readlink(active) == status.get("bundle_id") and not factory.is_file()
                if status.get("state") == "active" and not selected:
                    status.update(state="passed", active=False)
                    _save_session(directory, status)
                if status.get("active") or status.get("state") == "active":
                    continue
                updated = status.get("updated_unix_ns", status.get("created_unix_ns", now))
                seconds = (now - updated) / 1e9
                terminal = status.get("state") in {"passed", "failed"}
                expired = seconds >= (SESSION_RETENTION_SECONDS if terminal else IDLE_SESSION_SECONDS)
                capacity_needed = (len(directories) + int(need_slot) > MAX_RETAINED_SESSIONS or
                                   sum(_session_charge(path) for path in directories) + needed_bytes >
                                   MAX_SESSION_STORE_BYTES)
                if expired or (terminal and capacity_needed):
                    shutil.rmtree(directory)
                    directories.remove(directory)
                    removed.append(directory.name)
        except FileNotFoundError:
            continue
    fsync_directory(root) if root.is_dir() else None
    return removed


def cleanup_web_sessions(state_root: Path) -> list[str]:
    with exclusive_lock(state_root / ".calibration-sessions.lock"):
        return _cleanup_sessions_locked(state_root)


def create_web_session(state_root: Path, configuration: object) -> dict:
    configuration = validate_web_configuration(configuration)
    base_budget = _session_base_budget(configuration)
    if base_budget + configuration["thresholds"]["minimum_pairs"] * _capture_budget(configuration) > MAX_SESSION_BYTES:
        raise ValueError("profile minimum_pairs exceeds the calibration session storage quota")
    session_id = uuid.uuid4().hex
    directory = _session_path(state_root, session_id)
    status = {
        "schema_version": SCHEMA, "session_id": session_id,
        "state": "collecting", "accepted_pairs": 0, "rejected_pairs": 0,
        "required_pairs": configuration["thresholds"]["minimum_pairs"],
        "target": configuration["target"],
        "thresholds": configuration["thresholds"],
        "coverage": _coverage([]),
        "captures": [], "validation": None, "bundle_id": None,
        "active": False, "created_unix_ns": time.time_ns(),
        "capture_attempts": 0, "attempted_capture_ids": [], "storage_reserved_bytes": 0,
        "limits": {"maximum_capture_attempts": MAX_SESSION_CAPTURES,
                   "maximum_session_bytes": MAX_SESSION_BYTES},
        "message": "Position the measured ChArUco target and capture varied poses.",
    }
    with exclusive_lock(state_root / ".calibration-sessions.lock"):
        _cleanup_sessions_locked(state_root, needed_bytes=base_budget, need_slot=True)
        retained = [path for path in (state_root / "calibration-sessions").glob("*")
                    if path.is_dir() and SESSION_ID.fullmatch(path.name)]
        if len(retained) >= MAX_RETAINED_SESSIONS:
            raise ValueError("calibration retained session limit reached; finish or allow idle sessions to expire")
        if sum(_session_charge(path) for path in retained) + base_budget > MAX_SESSION_STORE_BYTES:
            raise ValueError("calibration session store storage quota reached")
        ensure_shared_dir(directory.parent, mode=0o750, group="nuvo-video")
        staging = Path(tempfile.mkdtemp(prefix=".session-staging-", dir=directory.parent))
        try:
            os.chmod(staging, 0o750)
            (staging / "captures").mkdir(mode=0o770)
            # mkdir applies the agent's 0027 umask. Restore group write so the
            # unprivileged camera daemon can publish the reserved raw pair.
            os.chmod(staging / "captures", 0o770)
            (staging / ".operation.lock").touch(mode=0o600)
            atomic_json(staging / "configuration.json", configuration)
            _save_session(staging, status)
            fsync_directory(staging)
            os.replace(staging, directory)
            fsync_directory(directory.parent)
        finally:
            if staging.exists():
                shutil.rmtree(staging)
    return status


def read_web_status(state_root: Path, session_id: str) -> dict:
    directory = _session_path(state_root, session_id)
    status = _session_status(directory)
    try:
        with try_lock(directory / ".operation.lock") as acquired:
            if acquired:
                status = _recover_session(directory)
    except FileNotFoundError:
        pass
    active = state_root / "calibrations" / "user" / "active"
    factory = state_root / "calibrations" / "factory" / "active" / "manifest.json"
    selected = (active.is_symlink() and os.readlink(active) == status.get("bundle_id")
                and not factory.is_file())
    if status.get("state") == "active" and not selected:
        status["state"] = "passed"
        status["message"] = "Calibration passed and is available to activate."
    status["active"] = status.get("state") == "active" and selected
    return status


def _opencv_aruco():
    """Check bindings lazily: recovery and activation do not need OpenCV."""
    import cv2
    version = re.match(r"^(\d+)\.(\d+)", cv2.__version__)
    aruco = getattr(cv2, "aruco", None)
    required = ("getPredefinedDictionary", "CORNER_REFINE_NONE")
    missing = [name for name in required if not hasattr(aruco, name)]
    if not (callable(getattr(aruco, "CharucoBoard_create", None)) or
            callable(getattr(aruco, "CharucoBoard", None))):
        missing.append("CharucoBoard constructor")
    if not (callable(getattr(aruco, "DetectorParameters_create", None)) or
            callable(getattr(aruco, "DetectorParameters", None))):
        missing.append("DetectorParameters constructor")
    modern = all(callable(getattr(aruco, name, None))
                 for name in ("CharucoDetector", "CharucoParameters"))
    legacy = all(callable(getattr(aruco, name, None))
                 for name in ("detectMarkers", "interpolateCornersCharuco"))
    if not modern and not legacy:
        missing.append("ChArUco detection API")
    if (version is None or tuple(map(int, version.groups())) < (4, 6) or missing):
        detail = "; missing " + ", ".join(missing) if missing else ""
        raise RuntimeError(
            f"ChArUco calibration requires OpenCV >= 4.6 with aruco support "
            f"(found {cv2.__version__}{detail}); install python3-opencv >= 4.6 "
            "or an equivalent OpenCV contrib build")
    return aruco


def _charuco_board_corners(board):
    import numpy as np
    getter = getattr(board, "getChessboardCorners", None)
    corners = getter() if callable(getter) else getattr(board, "chessboardCorners", None)
    if corners is None:
        raise RuntimeError("OpenCV ChArUco binding lacks board corner coordinates")
    return np.asarray(corners, np.float32)


def _charuco_board(configuration: dict):
    import numpy as np
    aruco = _opencv_aruco()
    target = configuration["target"]
    if target.get("layout_version", CHARUCO_LAYOUT) != CHARUCO_LAYOUT:
        raise ValueError("unsupported ChArUco layout_version; use the OpenCV 4.6+ printed target")
    dictionary_id = getattr(aruco, target["dictionary"], None)
    if dictionary_id is None:
        raise RuntimeError(f"OpenCV aruco binding lacks dictionary {target['dictionary']}")
    dictionary = aruco.getPredefinedDictionary(dictionary_id)
    width, height = target["squares_x"], target["squares_y"]
    square, marker = float(target["square_m"]), float(target["marker_m"])
    factory = getattr(aruco, "CharucoBoard_create", None)
    if callable(factory):
        board = factory(width, height, square, marker, dictionary)
    else:
        board = aruco.CharucoBoard((width, height), square, marker, dictionary)
    if callable(getattr(board, "setLegacyPattern", None)):
        board.setLegacyPattern(False)
    # Verify both ID coordinates and marker placement, including even-row boards.
    # A distribution may backport APIs without preserving the target layout.
    corners = _charuco_board_corners(board)
    expected_corners = np.asarray([(x * square, y * square, 0.)
                                   for y in range(1, height)
                                   for x in range(1, width)], np.float32)
    points_getter, ids_getter = getattr(board, "getObjPoints", None), getattr(board, "getIds", None)
    points = points_getter() if callable(points_getter) else getattr(board, "objPoints", None)
    identifiers = ids_getter() if callable(ids_getter) else getattr(board, "ids", None)
    offset = (square - marker) / 2
    expected_points = []
    for y in range(height):
        for x in range(width):
            if y % 2 == x % 2:
                continue
            left, top = x * square + offset, y * square + offset
            expected_points.append([(left, top, 0.), (left + marker, top, 0.),
                                    (left + marker, top + marker, 0.), (left, top + marker, 0.)])
    expected_points = np.asarray(expected_points, np.float32)
    points = np.asarray(points, np.float32) if points is not None else np.empty(0)
    identifiers = np.asarray(identifiers).reshape(-1) if identifiers is not None else np.empty(0)
    if (corners.shape != expected_corners.shape or points.shape != expected_points.shape or
            not np.allclose(corners, expected_corners, rtol=1e-5, atol=square * 1e-6) or
            not np.allclose(points, expected_points, rtol=1e-5, atol=square * 1e-6) or
            not np.array_equal(identifiers, np.arange(len(expected_points)))):
        raise RuntimeError("OpenCV ChArUco board layout is incompatible with the OpenCV 4.6+ target")
    return board


def _draw_charuco_board(board, size: tuple[int, int], *, margin_size: int = 0,
                        border_bits: int = 1):
    draw = getattr(board, "generateImage", None)
    if not callable(draw):
        draw = getattr(board, "draw", None)
    if not callable(draw):
        raise RuntimeError("OpenCV ChArUco binding lacks target image generation")
    return draw(size, marginSize=margin_size, borderBits=border_bits)


def _detect_charuco(image, board) -> tuple:
    aruco = _opencv_aruco()
    factory = getattr(aruco, "DetectorParameters_create", None)
    detector_parameters = factory() if callable(factory) else aruco.DetectorParameters()
    # ChArUco interpolation performs its own sub-pixel refinement. Refining the
    # marker corners first can move them inconsistently when no intrinsics are
    # available during capture-time analysis.
    detector_parameters.cornerRefinementMethod = aruco.CORNER_REFINE_NONE
    if (callable(getattr(aruco, "CharucoDetector", None)) and
            callable(getattr(aruco, "CharucoParameters", None))):
        detector = aruco.CharucoDetector(board, aruco.CharucoParameters(), detector_parameters)
        corners, identifiers, marker_corners, marker_identifiers = detector.detectBoard(image)
    else:
        marker_corners, marker_identifiers, _ = aruco.detectMarkers(
            image, board.getDictionary() if callable(getattr(board, "getDictionary", None))
            else board.dictionary, parameters=detector_parameters)
        corners, identifiers = None, None
        if marker_identifiers is not None and len(marker_identifiers):
            _, corners, identifiers = aruco.interpolateCornersCharuco(
                marker_corners, marker_identifiers, image, board, minMarkers=2)
    if corners is None or identifiers is None:
        corners = None
        identifiers = None
    return corners, identifiers, marker_corners, marker_identifiers


def _common_charuco(left_corners, left_ids, right_corners, right_ids, board):
    import numpy as np
    if left_corners is None or right_corners is None:
        return None
    left_lookup = {int(identifier): left_corners[index]
                   for index, identifier in enumerate(left_ids.reshape(-1))}
    right_lookup = {int(identifier): right_corners[index]
                    for index, identifier in enumerate(right_ids.reshape(-1))}
    identifiers = sorted(set(left_lookup).intersection(right_lookup))
    if not identifiers:
        return None
    board_points = _charuco_board_corners(board)
    objects = np.asarray([board_points[index] for index in identifiers], np.float32)
    left = np.asarray([left_lookup[index] for index in identifiers], np.float32).reshape(-1, 1, 2)
    right = np.asarray([right_lookup[index] for index in identifiers], np.float32).reshape(-1, 1, 2)
    return objects, left, right, identifiers


def _corner_counts(points, width: int, height: int) -> list[int]:
    if width <= 0 or height <= 0:
        return [0, 0, 0, 0]
    x_left = width * CORNER_BOX_WIDTH_FRACTION
    x_right = width * (1.0 - CORNER_BOX_WIDTH_FRACTION)
    y_top = height * CORNER_BOX_HEIGHT_FRACTION
    y_bottom = height * (1.0 - CORNER_BOX_HEIGHT_FRACTION)
    tl = tr = bl = br = 0
    for px, py in points:
        fx, fy = float(px), float(py)
        if fx <= x_left and fy <= y_top:
            tl += 1
        if fx >= x_right and fy <= y_top:
            tr += 1
        if fx <= x_left and fy >= y_bottom:
            bl += 1
        if fx >= x_right and fy >= y_bottom:
            br += 1
    return [tl, tr, bl, br]


def _capture_metrics(image, corners) -> dict:
    import cv2
    import numpy as np
    height, width = image.shape[:2]
    points = corners.reshape(-1, 2)
    x, y, w, h = cv2.boundingRect(points.astype(np.float32))
    padding = max(2, int(min(width, height) * .01))
    x0, y0 = max(0, x - padding), max(0, y - padding)
    x1, y1 = min(width, x + w + padding), min(height, y + h + padding)
    region = image[y0:y1, x0:x1]
    hull_area = float(cv2.contourArea(cv2.convexHull(points.astype(np.float32))))
    area_fraction = hull_area / float(width * height)
    center = np.mean(points, axis=0)
    rectangle = cv2.minAreaRect(points.astype(np.float32))
    clipped = float(np.mean((region <= 3) | (region >= 252))) if region.size else 1.0
    half_w, half_h = width * 0.5, height * 0.5
    max_radius = max(math.hypot((float(px) - half_w) / half_w,
                                (float(py) - half_h) / half_h) / math.sqrt(2.0)
                     for px, py in points) if len(points) else 0.0
    outer_boxes = sorted({
        min(2, max(0, int(py * 3 / height))) * 3 + min(2, max(0, int(px * 3 / width)))
        for px, py in points
    } - {4})
    return {
        "sharpness": float(cv2.Laplacian(region, cv2.CV_64F).var()) if region.size else 0.0,
        "mean_luma": float(np.mean(region)) if region.size else 0.0,
        "clipped_fraction": clipped,
        "board_area_fraction": area_fraction,
        "center_x": float(center[0] / width), "center_y": float(center[1] / height),
        "angle_deg": float(rectangle[2]),
        "max_radius_fraction": round(float(max_radius), 4),
        "outer_boxes": outer_boxes,
        "corner_counts": _corner_counts(points, width, height),
    }


def _coverage(captures: list[dict]) -> dict:
    accepted = [item for item in captures if item.get("accepted")]
    cell_counts = [0] * 9
    band_counts = {"near": 0, "mid": 0, "far": 0}
    outer_left = set()
    outer_right = set()
    corner_counts_left = [0, 0, 0, 0]
    corner_counts_right = [0, 0, 0, 0]
    max_radius_left = 0.0
    max_radius_right = 0.0
    for item in accepted:
        quality = item.get("quality") if isinstance(item.get("quality"), dict) else {}
        metric = quality.get("left")
        if not isinstance(metric, dict):
            continue
        cx, cy = metric.get("center_x"), metric.get("center_y")
        if isinstance(cx, (int, float)) and isinstance(cy, (int, float)) and math.isfinite(cx) and math.isfinite(cy):
            col = max(0, min(2, math.floor(cx * 3)))
            row = max(0, min(2, math.floor(cy * 3)))
            cell_counts[row * 3 + col] += 1
        area = metric.get("board_area_fraction")
        if isinstance(area, (int, float)) and math.isfinite(area):
            band = "near" if area >= .22 else "mid" if area >= .07 else "far"
            band_counts[band] += 1
        outer_left.update(metric.get("outer_boxes", ()))
        max_radius_left = max(max_radius_left, float(metric.get("max_radius_fraction", 0.0)))
        left_corners = metric.get("corner_counts")
        if isinstance(left_corners, list) and len(left_corners) == 4:
            for index in range(4):
                corner_counts_left[index] += int(left_corners[index])
        right_metric = quality.get("right")
        if isinstance(right_metric, dict):
            outer_right.update(right_metric.get("outer_boxes", ()))
            max_radius_right = max(max_radius_right, float(right_metric.get("max_radius_fraction", 0.0)))
            right_corners = right_metric.get("corner_counts")
            if isinstance(right_corners, list) and len(right_corners) == 4:
                for index in range(4):
                    corner_counts_right[index] += int(right_corners[index])
    occupied_cell_indices = [index for index, count in enumerate(cell_counts) if count > 0]
    bands = sorted(name for name, count in band_counts.items() if count > 0)
    cell_score = len(occupied_cell_indices) / 9.0
    distance_score = len(bands) / 3.0
    score = .75 * cell_score + .25 * distance_score
    return {
        "score": round(score, 4),
        "occupied_cells": len(occupied_cell_indices),
        "occupied_cell_indices": occupied_cell_indices,
        "cell_counts": cell_counts,
        "total_cells": 9,
        "size_bands": bands,
        "size_band_counts": band_counts,
        "outer_boxes_left": sorted(outer_left),
        "outer_boxes_right": sorted(outer_right),
        "corner_counts_left": corner_counts_left,
        "corner_counts_right": corner_counts_right,
        "corner_box": {
            "width_fraction": CORNER_BOX_WIDTH_FRACTION,
            "height_fraction": CORNER_BOX_HEIGHT_FRACTION,
            "target_corners": CORNER_TARGET_CORNERS,
        },
        "max_radius_left": round(max_radius_left, 4),
        "max_radius_right": round(max_radius_right, 4),
    }


def _is_duplicate_pose(existing: list[dict], metric: dict) -> bool:
    for item in existing:
        if not item.get("accepted"):
            continue
        previous = item["quality"]["left"]
        center_distance = math.hypot(metric["center_x"] - previous["center_x"],
                                     metric["center_y"] - previous["center_y"])
        scale_distance = abs(math.sqrt(metric["board_area_fraction"]) -
                             math.sqrt(previous["board_area_fraction"]))
        angle_distance = abs(metric["angle_deg"] - previous["angle_deg"])
        angle_distance = min(angle_distance, abs(angle_distance - 90.0))
        if center_distance < .045 and scale_distance < .025 and angle_distance < 5.0:
            return True
    return False


def _validate_capture_commit(directory: Path, session_id: str,
                             capture_id: str, configuration: dict) -> dict:
    captures = directory / "captures"
    manifest = json.loads((captures / f"{capture_id}.complete.json").read_text())
    if (manifest.get("schema_version") != 1 or manifest.get("state") != "complete" or
            manifest.get("session_id") != session_id or manifest.get("capture_id") != capture_id):
        raise ValueError("calibration capture commit identity is invalid")
    frame = manifest.get("frame")
    if not isinstance(frame, dict):
        raise ValueError("calibration capture has no coherent frame identity")
    for key in ("device_uuid", "run_uuid"):
        try:
            parsed = uuid.UUID(frame[key])
            if parsed.int == 0 or str(parsed) != frame[key]:
                raise ValueError()
        except (ValueError, KeyError, TypeError, AttributeError) as error:
            raise ValueError(f"calibration capture {key} is invalid") from error
    for key in ("capture_epoch", "capture_sequence", "capture_timestamp_ns"):
        if not isinstance(frame.get(key), int) or isinstance(frame[key], bool) or frame[key] <= 0:
            raise ValueError(f"calibration capture {key} is invalid")
    assets = manifest.get("assets")
    if not isinstance(assets, dict) or set(assets) != {"left", "right", "metadata"}:
        raise ValueError("calibration capture commit assets are incomplete")
    profile = configuration["profile"]
    maximum_image_bytes = (profile["image_width"] * profile["image_height"] * 101 // 100 +
                           profile["image_height"] + 65536)
    for side, suffix in (("left", "-left.png"), ("right", "-right.png"),
                         ("metadata", ".json")):
        asset = assets[side]
        path = captures / f"{capture_id}{suffix}"
        if (not isinstance(asset, dict) or asset.get("name") != path.name or path.is_symlink() or
                not path.is_file() or asset.get("bytes") != path.stat().st_size or
                path.stat().st_size > (maximum_image_bytes if side != "metadata" else 16384) or
                sha256(path) != asset.get("sha256") or asset.get("frame") != frame):
            raise ValueError(f"calibration capture {side} asset integrity is invalid")
        if side != "metadata":
            with path.open("rb") as source:
                header = source.read(24)
            if (len(header) != 24 or header[:8] != b"\x89PNG\r\n\x1a\n" or
                    header[12:16] != b"IHDR" or
                    int.from_bytes(header[16:20], "big") != profile["image_width"] or
                    int.from_bytes(header[20:24], "big") != profile["image_height"] or
                    asset.get("width") != profile["image_width"] or
                    asset.get("height") != profile["image_height"]):
                raise ValueError("calibration capture PNG dimensions disagree with the profile")
    metadata = json.loads((captures / f"{capture_id}.json").read_text())
    if (metadata.get("schema_version") != 1 or metadata.get("frame") != frame or
            metadata.get("left_camera_id") != configuration["identity"]["left_camera_id"] or
            metadata.get("right_camera_id") != configuration["identity"]["right_camera_id"]):
        raise ValueError("calibration capture metadata disagrees with the committed pair")
    return metadata


def analyze_web_capture(state_root: Path, session_id: str, capture_id: str,
                        wait_seconds: float = 8.0,
                        request_root: Path | None = None) -> dict:
    if not CAPTURE_ID.fullmatch(capture_id):
        raise ValueError("unsafe calibration capture identifier")
    _finite_number(wait_seconds, "capture wait_seconds", 0, 30)
    with _session_operation(state_root, session_id) as directory:
        status = _session_status(directory)
        if any(item["capture_id"] == capture_id for item in status["captures"]):
            return status  # Retry of an already completed analysis is idempotent.
        if status["state"] not in {"collecting", "ready", "failed"}:
            raise ValueError("calibration session is not accepting captures")
        configuration = json.loads((directory / "configuration.json").read_text())
        with exclusive_lock(state_root / ".calibration-sessions.lock"):
            attempted = status.setdefault("attempted_capture_ids",
                                          [item["capture_id"] for item in status["captures"]])
            if capture_id in attempted:
                raise ValueError("calibration capture identifier was already attempted; use a new identifier")
            attempts = status.setdefault("capture_attempts", len(attempted))
            budget = _capture_budget(configuration)
            charge = _session_charge(directory)
            if attempts >= MAX_SESSION_CAPTURES:
                raise ValueError("calibration session capture attempt limit reached")
            if charge + budget > MAX_SESSION_BYTES:
                raise ValueError("calibration session storage quota reached")
            _cleanup_sessions_locked(state_root, needed_bytes=budget)
            retained = [path for path in (state_root / "calibration-sessions").glob("*")
                        if path.is_dir() and SESSION_ID.fullmatch(path.name)]
            if sum(_session_charge(path) for path in retained) + budget > MAX_SESSION_STORE_BYTES:
                raise ValueError("calibration session store storage quota reached")
            attempted.append(capture_id)
            status["capture_attempts"] = attempts + 1
            # Keep the reservation charge even on cancellation: the daemon may
            # already be writing. No late publication can bypass the quota.
            status["storage_reserved_bytes"] = status.get("storage_reserved_bytes", 0) + budget
            status["state"] = "capturing"
            status["pending_capture"] = capture_id
            status["message"] = "Waiting for a committed synchronized camera pair."
            _save_session(directory, status)
        try:
            return _analyze_web_capture(state_root, session_id, capture_id, wait_seconds, request_root)
        except Exception as error:
            _remove_capture(directory, capture_id)
            status = _session_status(directory)
            status.pop("pending_capture", None)
            status["state"] = "failed"
            status["last_error"] = {"operation": "capture", "message": str(error), "interrupted": False}
            status["message"] = f"Capture failed: {error}. Retry with a new capture."
            _save_session(directory, status)
            raise
        finally:
            (directory / "captures" / f"{capture_id}.reservation").unlink(missing_ok=True)
            if request_root is not None:
                request_path = request_root / f"{session_id}--{capture_id}.request"
                request_path.unlink(missing_ok=True)
                request_path.with_name(request_path.name + ".error").unlink(missing_ok=True)


def _analyze_web_capture(state_root: Path, session_id: str, capture_id: str,
                        wait_seconds: float = 8.0,
                        request_root: Path | None = None) -> dict:
    import cv2
    if not CAPTURE_ID.fullmatch(capture_id):
        raise ValueError("unsafe calibration capture identifier")
    directory = _session_path(state_root, session_id)
    configuration = json.loads((directory / "configuration.json").read_text(encoding="utf-8"))
    status = _session_status(directory)
    captures = directory / "captures"
    left_path, right_path = captures / f"{capture_id}-left.png", captures / f"{capture_id}-right.png"
    request_path = None
    error_path = None
    if request_root is not None:
        ensure_shared_dir(request_root, stop_at=request_root.parent, mode=0o750, group="nuvo-video")
        request_path = request_root / f"{session_id}--{capture_id}.request"
        error_path = request_path.with_name(request_path.name + ".error")
        profile = configuration["profile"]
        maximum_image_bytes = (profile["image_width"] * profile["image_height"] * 101 // 100 +
                               profile["image_height"] + 65536)
        reservation = (f"{uuid.uuid4().hex} {profile['image_width']} {profile['image_height']} "
                       f"{maximum_image_bytes}\n").encode("ascii")
        atomic_bytes(captures / f"{capture_id}.reservation", reservation)
        atomic_bytes(request_path, reservation)
    committed = captures / f"{capture_id}.complete.json"
    deadline = time.monotonic() + wait_seconds
    while time.monotonic() < deadline and not committed.is_file():
        if error_path is not None and error_path.is_file():
            message = error_path.read_text(encoding="utf-8").strip()
            error_path.unlink(missing_ok=True)
            raise RuntimeError(message or "camera daemon rejected the calibration capture")
        time.sleep(.025)
    if not committed.is_file():
        raise RuntimeError("camera daemon did not commit the calibration capture pair")
    camera_metadata = _validate_capture_commit(directory, session_id, capture_id, configuration)
    left = cv2.imread(str(left_path), cv2.IMREAD_GRAYSCALE)
    right = cv2.imread(str(right_path), cv2.IMREAD_GRAYSCALE)
    if left is None or right is None or left.shape != right.shape:
        raise RuntimeError("captured calibration pair is unreadable or mismatched")
    expected = (configuration["profile"]["image_height"],
                configuration["profile"]["image_width"])
    if left.shape != expected:
        raise ValueError(
            f"captured image is {left.shape[1]}x{left.shape[0]}, expected "
            f"{expected[1]}x{expected[0]}")
    board = _charuco_board(configuration)
    lc, li, lm, lmi = _detect_charuco(left, board)
    rc, ri, rm, rmi = _detect_charuco(right, board)
    common = _common_charuco(lc, li, rc, ri, board)
    common_count = 0 if common is None else len(common[3])
    left_metric = _capture_metrics(left, lc) if lc is not None else None
    right_metric = _capture_metrics(right, rc) if rc is not None else None
    reasons: list[str] = []
    if common_count < configuration["thresholds"]["minimum_shared_corners"]:
        reasons.append("not enough ChArUco corners are visible in both cameras")
    if left_metric is not None and right_metric is not None:
        for side, metric in (("left", left_metric), ("right", right_metric)):
            if metric["sharpness"] < 40.0:
                reasons.append(f"{side} target is blurred")
            if metric["clipped_fraction"] > .08 or not 15.0 <= metric["mean_luma"] <= 240.0:
                reasons.append(f"{side} target exposure is unsuitable")
            if not .012 <= metric["board_area_fraction"] <= .82:
                reasons.append(f"{side} target size is unsuitable")
        if _is_duplicate_pose(status["captures"], left_metric):
            reasons.append("pose is too similar to an accepted capture")
    elif not reasons:
        reasons.append("ChArUco target was not detected in both cameras")
    accepted = not reasons
    entry = {
        "capture_id": capture_id, "accepted": accepted,
        "common_corners": common_count, "reasons": reasons,
        "quality": {"left": left_metric, "right": right_metric},
        "captured_unix_ns": time.time_ns(),
    }
    entry["camera"] = camera_metadata
    atomic_json(captures / f"{capture_id}-analysis.json", entry)
    for side, image, corners, identifiers, markers, marker_ids in (
            ("left", left, lc, li, lm, lmi), ("right", right, rc, ri, rm, rmi)):
        annotated = cv2.cvtColor(image, cv2.COLOR_GRAY2BGR)
        if markers is not None and marker_ids is not None:
            cv2.aruco.drawDetectedMarkers(annotated, markers, marker_ids)
        if corners is not None and identifiers is not None:
            cv2.aruco.drawDetectedCornersCharuco(annotated, corners, identifiers)
        colour = (40, 190, 80) if accepted else (40, 70, 230)
        label = ("ACCEPTED" if accepted else "RETAKE") + f" | shared corners {common_count}"
        cv2.putText(annotated, label, (16, 30), cv2.FONT_HERSHEY_SIMPLEX,
                    .68, colour, 2, cv2.LINE_AA)
        destination = directory / f"preview-{side}.jpg"
        encoded, preview = cv2.imencode(".jpg", annotated, [cv2.IMWRITE_JPEG_QUALITY, 88])
        if not encoded or len(preview) > 3 * annotated.shape[0] * annotated.shape[1] + 65536:
            raise RuntimeError("could not write calibration preview")
        atomic_bytes(destination, preview.tobytes())
    status["captures"].append(entry)
    status["accepted_pairs"] = sum(item["accepted"] for item in status["captures"])
    status["rejected_pairs"] = len(status["captures"]) - status["accepted_pairs"]
    status["coverage"] = _coverage(status["captures"])
    enough = status["accepted_pairs"] >= status["required_pairs"]
    covered = status["coverage"]["score"] >= configuration["thresholds"]["minimum_coverage"]
    status["state"] = "ready" if enough and covered else "collecting"
    status["message"] = ("Capture set is ready to solve." if status["state"] == "ready"
                         else (reasons[0] if reasons else
                               "Accepted. Move the target to a new position, distance, and tilt."))
    status.pop("pending_capture", None)
    status.pop("last_error", None)
    _save_session(directory, status)
    return status


def _calibrate_camera(objects, points, image_size, flags=0):
    import cv2
    result = cv2.calibrateCameraExtended(
        objects, points, image_size, None, None,
        # Initialize each camera with a compact model. The joint fit below
        # selects additional lens terms only with a physical sensor-domain audit.
        flags=flags,
        criteria=(cv2.TERM_CRITERIA_EPS + cv2.TERM_CRITERIA_MAX_ITER, 200, 1e-9))
    distortion = result[2]
    if flags & cv2.CALIB_RATIONAL_MODEL:
        distortion = distortion.reshape(1, -1)[:, :8]
    return result[0], result[1], distortion, result[3], result[4], result[5], result[7].reshape(-1)


def _rectified_vertical_errors(left_points, right_points, kl, dl, kr, dr, rl, rr, pl, pr):
    import cv2
    import numpy as np
    values = []
    per_view = []
    for left, right in zip(left_points, right_points):
        # OpenCV's default five inverse iterations are insufficient for some
        # wide lenses. Evaluate the same geometry with a converged inverse.
        criteria = (cv2.TERM_CRITERIA_EPS + cv2.TERM_CRITERIA_MAX_ITER, 300, 1e-12)
        l = cv2.undistortPointsIter(left.astype(np.float64), kl, dl, rl, pl, criteria)
        r = cv2.undistortPointsIter(right.astype(np.float64), kr, dr, rr, pr, criteria)
        error = np.abs(l[:, 0, 1] - r[:, 0, 1])
        if not np.isfinite(error).all():
            raise ValueError("rectification produced non-finite validation coordinates")
        values.extend(error.tolist())
        per_view.append(float(np.sqrt(np.mean(np.square(error)))))
    return np.asarray(values, dtype=np.float64), per_view


def _lens_domain_audit(k, d, rectification, projection, image_size):
    """Reject a folded lens fit even when its central training RMS is small."""
    import cv2
    import numpy as np
    from numpy.polynomial import Polynomial as Polynomial
    width, height = image_size
    xx, yy = np.meshgrid(np.linspace(0, width - 1, 37), np.linspace(0, height - 1, 29))
    sensor = np.column_stack([xx.ravel(), yy.ravel()]).reshape(-1, 1, 2)
    criteria = (cv2.TERM_CRITERIA_EPS + cv2.TERM_CRITERIA_MAX_ITER, 300, 1e-12)
    ideal = cv2.undistortPointsIter(sensor, k, d, None, None, criteria).reshape(-1, 2)
    forward = cv2.projectPoints(np.column_stack([ideal, np.ones(len(ideal))]),
                               np.zeros(3), np.zeros(3), k, d)[0].reshape(-1, 2)
    closure = np.linalg.norm(forward - sensor.reshape(-1, 2), axis=1)
    coefficients = np.zeros(8)
    values = np.asarray(d).ravel()
    coefficients[:len(values)] = values
    k1, k2, _, _, k3, k4, k5, k6 = coefficients
    numerator = Polynomial([1, k1, k2, k3])
    denominator = Polynomial([1, k4, k5, k6])
    squared_radius = Polynomial([0, 1])
    derivative = ((numerator + 2 * squared_radius * numerator.deriv()) * denominator
                  - 2 * squared_radius * numerator * denominator.deriv())
    limit = float(np.max(np.linalg.norm(ideal, axis=1)))
    def roots_in_domain(polynomial):
        return [float(np.sqrt(root.real)) for root in polynomial.roots()
                if abs(root.imag) < 1e-7 and 0 < root.real <= limit * limit]
    poles, folds = roots_in_domain(denominator), roots_in_domain(derivative)
    radii = np.linspace(0, limit * limit, 2001)
    radial_derivative = derivative(radii) / denominator(radii) ** 2
    # Sample the full output field without allocating full-resolution gradient
    # arrays for large sensor modes. The radial root check above is analytic.
    grid_size = (min(width, 129), min(height, 97))
    sampled_projection = np.asarray(projection).copy()
    sampled_projection[0] *= (grid_size[0] - 1) / (width - 1)
    sampled_projection[1] *= (grid_size[1] - 1) / (height - 1)
    mx, my = cv2.initUndistortRectifyMap(k, d, rectification, sampled_projection[:, :3],
                                      grid_size, cv2.CV_32FC1)
    dx_y, dx_x = np.gradient(mx.astype(np.float64))
    dy_y, dy_x = np.gradient(my.astype(np.float64))
    determinant = dx_x * dy_y - dx_y * dy_x
    finite = all(np.isfinite(value).all() for value in
                 (ideal, forward, closure, radial_derivative, mx, my, determinant))
    maximum = float(closure.max()) if finite else None
    minimum = float(radial_derivative.min()) if finite else None
    map_minimum = float(determinant.min()) if finite else None
    return {"passed": bool(finite and maximum <= .05 and not poles and not folds
                           and minimum > 0 and map_minimum > 0),
            "sensor_roundtrip_error_max_px": maximum, "radial_denominator_poles": poles,
            "radial_derivative_zeros": folds, "minimum_radial_derivative": minimum,
            "sampled_map_minimum_jacobian_determinant": map_minimum}


def _joint_stereo_fit(objects, left, right, kl, dl, kr, dr, image_size,
                      previous_seed=None, compact_rational_seed=None):
    """Select a physical model using training data only; holdouts never enter."""
    import cv2
    import numpy as np
    candidates, rejected = [], []
    count = sum(len(points) for points in objects)
    compact_rational_flags = (
        cv2.CALIB_RATIONAL_MODEL | cv2.CALIB_FIX_K2 | cv2.CALIB_FIX_K3 |
        cv2.CALIB_FIX_K5 | cv2.CALIB_FIX_K6)
    attempts = [
        ("plumb_bob", 5, 5, 0, "monocular", (kl, dl, kr, dr)),
        ("rational_polynomial", 8, 8, cv2.CALIB_RATIONAL_MODEL, "monocular", (kl, dl, kr, dr)),
    ]
    if compact_rational_seed is not None:
        attempts.append(("rational_polynomial", 8, 4, compact_rational_flags,
                         "monocular compact rational", compact_rational_seed))
        attempts.append(("rational_polynomial", 8, 8, cv2.CALIB_RATIONAL_MODEL,
                         "monocular compact rational", compact_rational_seed))
    if previous_seed is not None:
        attempts.append(("rational_polynomial", 8, 8, cv2.CALIB_RATIONAL_MODEL,
                         "previous training fit", previous_seed))
    for model, size, free_params, extra_flags, initialization, seed in attempts:
        seed_kl, seed_dl, seed_kr, seed_dr = seed
        flags = cv2.CALIB_USE_INTRINSIC_GUESS | extra_flags
        fit = cv2.stereoCalibrateExtended(
            objects, left, right, seed_kl.copy(), seed_dl.copy(), seed_kr.copy(), seed_dr.copy(), image_size,
            None, None, flags=flags,
            criteria=(cv2.TERM_CRITERIA_EPS + cv2.TERM_CRITERIA_MAX_ITER, 300, 1e-9))
        rms, fit_kl, fit_dl, fit_kr, fit_dr, rotation, translation = fit[:7]
        fit_dl, fit_dr = fit_dl.reshape(1, -1)[:, :size], fit_dr.reshape(1, -1)[:, :size]
        rl, rr, pl, pr, *_ = cv2.stereoRectify(
            fit_kl, fit_dl, fit_kr, fit_dr, image_size, rotation, translation,
            flags=cv2.CALIB_ZERO_DISPARITY, alpha=0)
        audit = {"left": _lens_domain_audit(fit_kl, fit_dl, rl, pl, image_size),
                 "right": _lens_domain_audit(fit_kr, fit_dr, rr, pr, image_size)}
        if not all(value["passed"] for value in audit.values()):
            rejected.append({"model": model, "initialization": initialization,
                             "free_distortion_params": free_params,
                             "reason": "noninvertible lens domain", "audit": audit})
            continue
        # Common board-pose parameters cancel in this comparison. Penalize the
        # free distortion terms per camera (BIC) so simpler invertible models win
        # unless extra lens terms materially improve training fit.
        bic = 4 * count * np.log(max(rms * rms / 2, 1e-24)) + (8 + 2 * free_params + 6) * np.log(4 * count)
        per_view = np.asarray(fit[-1]).reshape(-1, 2)
        weights = np.asarray([len(points) for points in objects])
        camera_rms = np.sqrt(np.average(per_view ** 2, axis=0, weights=weights))
        candidates.append({"model": model, "rms": rms, "kl": fit_kl, "dl": fit_dl,
                           "kr": fit_kr, "dr": fit_dr, "rotation": rotation,
                           "translation": translation, "left_rms": float(camera_rms[0]),
                           "right_rms": float(camera_rms[1]), "audit": audit, "bic": float(bic),
                           "initialization": initialization, "free_distortion_params": free_params})
    if not candidates:
        raise ValueError("both lens models fold or fail inversion across the sensor; add edge poses")
    selected = min(candidates, key=lambda item: item["bic"])
    selected["selection"] = {"criterion": "training BIC among invertible sensor models",
                             "candidates": [{"model": item["model"], "initialization": item["initialization"],
                                             "free_distortion_params": item["free_distortion_params"],
                                             "bic": item["bic"], "stereo_rms_px": item["rms"]}
                                            for item in candidates],
                             "rejected": rejected}
    return selected


def _holdout_indices(capture_ids, previous_validation):
    previous = previous_validation or {}
    # Re-solving after adding edge views must not move historical validation
    # images into training, or silently add new holdouts to the old split.
    frozen = previous.get("holdout_capture_ids")
    if frozen is None:
        limit = min(len(capture_ids), previous.get("accepted_pairs", len(capture_ids)))
        frozen = [capture_ids[index] for index in range(limit) if index % 5 == 4]
    return [index for index, identifier in enumerate(capture_ids) if identifier in frozen]


def _previous_training_seed(directory, configuration):
    """An earlier training fit is an initialization, never a held-out fit."""
    import numpy as np
    import yaml
    bundle = directory / "bundle"
    if not (bundle / "manifest.json").is_file():
        return None
    manifest = json.loads((bundle / "manifest.json").read_text(encoding="utf-8"))
    if any(manifest.get(key) != value for key, value in configuration["identity"].items()):
        raise ValueError("previous calibration seed has different camera identities")
    for asset in REQUIRED_ASSETS:
        if manifest.get("assets", {}).get(asset) != sha256(bundle / asset):
            raise ValueError("previous calibration seed asset hash mismatch")
    seed = []
    for name in ("front_left.yaml", "front_right.yaml"):
        document = yaml.safe_load((bundle / name).read_text(encoding="utf-8"))
        if (document["image_width"], document["image_height"]) != (
                configuration["profile"]["image_width"], configuration["profile"]["image_height"]):
            raise ValueError("previous calibration seed has different image dimensions")
        for key in ("camera_matrix", "distortion_coefficients"):
            value = document[key]
            seed.append(np.asarray(value["data"], dtype=np.float64).reshape(value["rows"], value["cols"]))
    return tuple(seed)


def solve_web_session(state_root: Path, session_id: str) -> dict:
    with _session_operation(state_root, session_id) as directory:
        status = _session_status(directory)
        if status["state"] not in {"collecting", "ready", "failed", "passed"}:
            raise ValueError("calibration session is not available to solve")
        try:
            return _solve_web_session(state_root, session_id)
        except Exception as error:
            status = _session_status(directory)
            status["state"] = "failed"
            status["active"] = False
            status["last_error"] = {"operation": "solve", "message": str(error), "interrupted": False}
            status["message"] = f"Calibration solve failed: {error}. Review captures and retry."
            _save_session(directory, status)
            raise
        finally:
            for temporary in directory.glob(".bundle-staging-*"):
                if temporary.is_dir() and not temporary.is_symlink():
                    shutil.rmtree(temporary)


def _solve_web_session(state_root: Path, session_id: str) -> dict:
    import cv2
    import numpy as np
    import yaml
    directory = _session_path(state_root, session_id)
    configuration = json.loads((directory / "configuration.json").read_text(encoding="utf-8"))
    status = _session_status(directory)
    if status["accepted_pairs"] < configuration["thresholds"]["minimum_pairs"]:
        raise ValueError("not enough accepted calibration pairs")
    if status["coverage"]["score"] < configuration["thresholds"]["minimum_coverage"]:
        raise ValueError("capture coverage is incomplete")
    status["state"] = "solving"
    status["message"] = "Solving intrinsics, stereo geometry, and holdout error."
    _save_session(directory, status)
    board = _charuco_board(configuration)
    accepted = [item for item in status["captures"] if item["accepted"]]
    objects, left_points, right_points, capture_ids = [], [], [], []
    image_size = None
    for item in accepted:
        capture_id = item["capture_id"]
        _validate_capture_commit(directory, session_id, capture_id, configuration)
        left = cv2.imread(str(directory / "captures" / f"{capture_id}-left.png"), cv2.IMREAD_GRAYSCALE)
        right = cv2.imread(str(directory / "captures" / f"{capture_id}-right.png"), cv2.IMREAD_GRAYSCALE)
        lc, li, _, _ = _detect_charuco(left, board)
        rc, ri, _, _ = _detect_charuco(right, board)
        common = _common_charuco(lc, li, rc, ri, board)
        if common is None or len(common[0]) < configuration["thresholds"]["minimum_shared_corners"]:
            raise RuntimeError(f"accepted target detection changed before solve: {capture_id}")
        obj, lp, rp, _ = common
        # Refine the actual image corners without model-dependent reprojection
        # or discarding high-error correspondence IDs.
        refinement = (cv2.TERM_CRITERIA_EPS + cv2.TERM_CRITERIA_MAX_ITER, 100, 1e-4)
        lp = cv2.cornerSubPix(left, lp.copy(), (3, 3), (-1, -1), refinement)
        rp = cv2.cornerSubPix(right, rp.copy(), (3, 3), (-1, -1), refinement)
        objects.append(obj); left_points.append(lp); right_points.append(rp)
        capture_ids.append(capture_id)
        image_size = (left.shape[1], left.shape[0])
    minimum = configuration["thresholds"]["minimum_pairs"]
    if len(objects) < minimum:
        raise RuntimeError("accepted target detections changed before solve")
    holdout_indices = _holdout_indices(capture_ids, status.get("validation"))
    train_indices = [index for index in range(len(objects)) if index not in holdout_indices]
    if len(train_indices) < 10 or len(holdout_indices) < 2:
        train_indices = list(range(len(objects)))
        holdout_indices = []

    def select(values, indices): return [values[index] for index in indices]
    train_objects = select(objects, train_indices)
    train_left = select(left_points, train_indices)
    train_right = select(right_points, train_indices)
    compact_rational_flags = (
        cv2.CALIB_RATIONAL_MODEL | cv2.CALIB_FIX_K2 | cv2.CALIB_FIX_K3 |
        cv2.CALIB_FIX_K5 | cv2.CALIB_FIX_K6)
    left_rms, kl, dl, _, _, std_kl, left_view_error = _calibrate_camera(
        train_objects, train_left, image_size)
    right_rms, kr, dr, _, _, std_kr, right_view_error = _calibrate_camera(
        train_objects, train_right, image_size)
    outlier_left_error, outlier_right_error = left_view_error, right_view_error
    mono_invertible = all(_lens_domain_audit(k, d, np.eye(3), k, image_size)["passed"]
                          for k, d in ((kl, dl), (kr, dr)))
    compact_seed = None
    if not mono_invertible:
        _, ckl, cdl, _, _, c_std_kl, c_left_error = _calibrate_camera(
            train_objects, train_left, image_size, flags=compact_rational_flags)
        _, ckr, cdr, _, _, c_std_kr, c_right_error = _calibrate_camera(
            train_objects, train_right, image_size, flags=compact_rational_flags)
        if all(_lens_domain_audit(k, d, np.eye(3), k, image_size)["passed"]
               for k, d in ((ckl, cdl), (ckr, cdr))):
            mono_invertible = True
            outlier_left_error, outlier_right_error = c_left_error, c_right_error
            std_kl, std_kr = c_std_kl, c_std_kr
            compact_seed = (ckl, cdl, ckr, cdr)
    combined = np.maximum(outlier_left_error, outlier_right_error)
    median = float(np.median(combined))
    mad = float(np.median(np.abs(combined - median)))
    cutoff = median + max(.05, 3.5 * 1.4826 * mad)
    keep_local = [index for index, error in enumerate(combined) if error <= cutoff]
    rejected_ids = [capture_ids[train_indices[index]] for index, error in enumerate(combined)
                    if error > cutoff]
    if not mono_invertible:
        # A model that folds at the edge cannot identify image outliers there.
        # Keep those views so the wider joint model can explain them.
        keep_local = list(range(len(train_objects)))
        rejected_ids = []
    if len(keep_local) >= 10 and len(keep_local) < len(train_objects):
        train_objects = select(train_objects, keep_local)
        train_left = select(train_left, keep_local)
        train_right = select(train_right, keep_local)
        left_rms, kl, dl, _, _, std_kl, left_view_error = _calibrate_camera(
            train_objects, train_left, image_size)
        right_rms, kr, dr, _, _, std_kr, right_view_error = _calibrate_camera(
            train_objects, train_right, image_size)
        compact_seed = None
    if compact_seed is None:
        _, ckl, cdl, _, _, c_std_kl, _ = _calibrate_camera(
            train_objects, train_left, image_size, flags=compact_rational_flags)
        _, ckr, cdr, _, _, c_std_kr, _ = _calibrate_camera(
            train_objects, train_right, image_size, flags=compact_rational_flags)
        if all(_lens_domain_audit(k, d, np.eye(3), k, image_size)["passed"]
               for k, d in ((ckl, cdl), (ckr, cdr))):
            compact_seed = (ckl, cdl, ckr, cdr)
            if not all(_lens_domain_audit(k, d, np.eye(3), k, image_size)["passed"]
                       for k, d in ((kl, dl), (kr, dr))):
                std_kl, std_kr = c_std_kl, c_std_kr
    geometry = _joint_stereo_fit(train_objects, train_left, train_right, kl, dl, kr, dr, image_size,
                                _previous_training_seed(directory, configuration),
                                compact_rational_seed=compact_seed)
    stereo_rms, left_rms, right_rms = geometry["rms"], geometry["left_rms"], geometry["right_rms"]
    kl, dl, kr, dr = (geometry[key] for key in ("kl", "dl", "kr", "dr"))
    rotation, translation = geometry["rotation"], geometry["translation"]
    rl, rr, pl, pr, q, roi_l, roi_r = cv2.stereoRectify(
        kl, dl, kr, dr, image_size, rotation, translation,
        flags=cv2.CALIB_ZERO_DISPARITY, alpha=0)
    train_errors, train_per_view = _rectified_vertical_errors(
        train_left, train_right, kl, dl, kr, dr, rl, rr, pl, pr)
    holdout_errors, holdout_per_view = _rectified_vertical_errors(
        select(left_points, holdout_indices), select(right_points, holdout_indices),
        kl, dl, kr, dr, rl, rr, pl, pr) if holdout_indices else (np.array([]), [])
    validation_errors = holdout_errors if holdout_errors.size else train_errors
    baseline = float(np.linalg.norm(translation))
    baseline_error = abs(baseline - configuration["profile"]["baseline_m"])
    thresholds = configuration["thresholds"]
    p50 = float(np.percentile(validation_errors, 50))
    p95 = float(np.percentile(validation_errors, 95))
    maximum = float(np.max(validation_errors))
    passed = (left_rms <= thresholds["maximum_rms_px"] and
              right_rms <= thresholds["maximum_rms_px"] and
              stereo_rms <= thresholds["maximum_rms_px"] and
              p95 <= thresholds["maximum_epipolar_p95_px"] and
              baseline_error <= thresholds["baseline_tolerance_m"] and
              status["coverage"]["score"] >= thresholds["minimum_coverage"])
    authority = "user_validated" if passed else "provisional_recalibration_required"
    bundle = Path(tempfile.mkdtemp(prefix=".bundle-staging-", dir=directory))
    os.chmod(bundle, 0o750)
    common_document = {
        "calibration_status": authority, "baseline_m": baseline,
        "image_width": image_size[0], "image_height": image_size[1],
        "distortion_model": geometry["model"],
    }
    for name, camera_name, k, d, r, p in (
            ("front_left.yaml", "front_left", kl, dl, rl, pl),
            ("front_right.yaml", "front_right", kr, dr, rr, pr)):
        document = {**common_document, "camera_name": camera_name,
                    "camera_matrix": matrix_yaml("K", k),
                    "distortion_coefficients": matrix_yaml("D", d.reshape(1, -1)),
                    "rectification_matrix": matrix_yaml("R", r),
                    "projection_matrix": matrix_yaml("P", p)}
        with (bundle / name).open("x", encoding="utf-8") as target:
            yaml.safe_dump(document, target, sort_keys=False)
    validation = {
        "schema_version": SCHEMA, "status": "pass" if passed else "fail",
        "accepted_pairs": len(objects), "training_pairs": len(train_objects),
        "holdout_pairs": len(holdout_indices), "outlier_capture_ids": rejected_ids,
        "holdout_capture_ids": select(capture_ids, holdout_indices),
        "left_rms_px": float(left_rms), "right_rms_px": float(right_rms),
        "stereo_rms_px": float(stereo_rms),
        "distortion_model": geometry["model"],
        "lens_domain_audit": geometry["audit"],
        "model_selection": geometry["selection"],
        "rectified_vertical_error_p50_px": p50,
        "rectified_vertical_error_p95_px": p95,
        "rectified_vertical_error_max_px": maximum,
        "baseline_m": baseline, "measured_baseline_m": configuration["profile"]["baseline_m"],
        "baseline_absolute_error_m": baseline_error,
        "coverage": status["coverage"],
        "intrinsic_standard_deviation": {
            "left": [float(value) for value in std_kl.reshape(-1)[:18]],
            "right": [float(value) for value in std_kr.reshape(-1)[:18]],
        },
        "intrinsic_standard_deviation_scope": "monocular initialization before joint optimization",
        "per_view": {"training_epipolar_rms_px": train_per_view,
                     "holdout_epipolar_rms_px": holdout_per_view},
        "thresholds": thresholds,
        "accuracy_note": (("Geometric fit and baseline scale passed. Validate absolute depth "
                           "against known distances before a factory release.") if passed else
                          ("Geometric fit or baseline scale failed its configured gate. This "
                           "bundle cannot be activated; recapture the target set.")),
    }
    atomic_json(bundle / "validation.json", validation)
    assets = {name: sha256(bundle / name) for name in REQUIRED_ASSETS}
    profile = configuration["profile"]
    identity = configuration["identity"]
    manifest = {
        "schema_version": SCHEMA, **identity, "preset_id": profile["preset_id"],
        "authority": authority, "assets": assets,
        "profile": {"sensor_mode": profile["sensor_mode"],
                    "image_width": image_size[0], "image_height": image_size[1],
                    "frame_rates_hz": sorted(float(rate) for rate in profile["frame_rates_hz"])},
        "provenance": {"solver": "opencv-charuco-joint-domain-checked-holdout",
                       "distortion_model": geometry["model"],
                       "corner_refinement": {"window_half_size_px": 3, "maximum_iterations": 100,
                                             "epsilon_px": 1e-4, "model_dependent": False},
                       "opencv_version": cv2.__version__, "created_unix_ns": time.time_ns(),
                       "target": {**configuration["target"], "layout_version": CHARUCO_LAYOUT}},
    }
    bundle_id = hashlib.sha256(json.dumps(
        manifest, sort_keys=True, separators=(",", ":")).encode()).hexdigest()
    manifest["bundle_id"] = bundle_id
    atomic_json(bundle / "manifest.json", manifest)
    for asset in REQUIRED_ASSETS:
        with (bundle / asset).open("rb") as source:
            os.fsync(source.fileno())
    fsync_directory(bundle)
    destination = directory / "bundle"
    previous = directory / f".bundle-previous-{uuid.uuid4().hex}"
    if destination.exists():
        os.replace(destination, previous)
    try:
        os.replace(bundle, destination)
        fsync_directory(directory)
    except Exception:
        if previous.exists():
            os.replace(previous, destination)
        raise
    finally:
        if previous.exists():
            shutil.rmtree(previous)
    status["validation"] = validation
    status["bundle_id"] = bundle_id
    status["state"] = "passed" if passed else "failed"
    status["message"] = ("Calibration passed and is ready to save or activate." if passed else
                         "Calibration failed one or more quality gates; review the metrics and recapture.")
    status.pop("last_error", None)
    _save_session(directory, status)
    return status




def activate_web_session(state_root: Path, session_id: str, *,
                         restart_depth: bool = False) -> dict:
    with _session_operation(state_root, session_id) as directory:
        status = _session_status(directory)
        if status.get("state") not in {"passed", "active"}:
            raise ValueError("only a passing calibration can be activated")
        manifest = validate_bundle(directory / "bundle")
        if manifest["bundle_id"] != status.get("bundle_id"):
            raise ValueError("session status disagrees with its solved calibration bundle")
        status["state"] = "activating"
        status["message"] = "Selecting calibration and waiting for depth service readiness."
        _save_session(directory, status)
        try:
            return _activate_web_session(state_root, session_id, restart_depth=restart_depth)
        except Exception as error:
            status = _session_status(directory)
            status["state"] = "passed"
            status["active"] = False
            status["last_error"] = {"operation": "activate", "message": str(error), "interrupted": False}
            status["message"] = f"Calibration activation failed: {error}. The passing bundle remains available."
            _save_session(directory, status)
            raise


def _activate_web_session(state_root: Path, session_id: str, *,
                          restart_depth: bool = False) -> dict:
    directory = _session_path(state_root, session_id)
    status = _session_status(directory)
    if status.get("state") not in {"passed", "active", "activating"}:
        raise ValueError("only a passing calibration can be activated")
    if restart_depth and state_root == Path('/var/lib/nuvo-depth'):
        from nuvo_calibration_control import import_bundle
        bundle_id = import_bundle(Path('/'), directory/'bundle', lock_timeout=5)['bundle_id']
    else:
        bundle_id = CalibrationStore(state_root).activate(
            directory / "bundle", "user",
            restart=restart_depth_service if restart_depth else None)
    status["state"] = "active" if restart_depth else "passed"
    status["active"] = restart_depth
    status["bundle_id"] = bundle_id
    status["message"] = ("Calibration preset is active and depth processing loaded it."
                         if restart_depth else
                         "Calibration preset is selected. Restart depth processing to load it.")
    status.pop("last_error", None)
    _save_session(directory, status)
    return status


def _evaluate_pair_detection(left, right, board, configuration: dict,
                             existing_captures: list[dict]) -> dict:
    lc, li, _, _ = _detect_charuco(left, board)
    rc, ri, _, _ = _detect_charuco(right, board)
    common = _common_charuco(lc, li, rc, ri, board)
    common_ids = [int(cid) for cid in common[3]] if common is not None else []
    common_count = len(common_ids)
    left_metric = _capture_metrics(left, lc) if lc is not None else None
    right_metric = _capture_metrics(right, rc) if rc is not None else None
    minimum_shared = int(configuration["thresholds"]["minimum_shared_corners"])
    quality_reasons: list[str] = []
    reasons: list[str] = []
    duplicate = False
    if common_count < minimum_shared:
        reasons.append("not enough ChArUco corners are visible in both cameras")
    if left_metric is not None and right_metric is not None:
        for side, metric in (("left", left_metric), ("right", right_metric)):
            if metric["sharpness"] < 40.0:
                quality_reasons.append(f"{side} target is blurred")
            if metric["clipped_fraction"] > .08 or not 15.0 <= metric["mean_luma"] <= 240.0:
                quality_reasons.append(f"{side} target exposure is unsuitable")
            if not .012 <= metric["board_area_fraction"] <= .82:
                quality_reasons.append(f"{side} target size is unsuitable")
        reasons.extend(quality_reasons)
        duplicate = _is_duplicate_pose(existing_captures, left_metric)
        if duplicate:
            reasons.append("pose is too similar to an accepted capture")
    elif not reasons:
        reasons.append("ChArUco target was not detected in both cameras")
    quality_ok = left_metric is not None and right_metric is not None and not quality_reasons
    ready_to_capture = common_count >= minimum_shared and quality_ok and not duplicate

    def _serialize_corners(corners, identifiers) -> list[list]:
        if corners is None or identifiers is None:
            return []
        pts = corners.reshape(-1, 2)
        ids = identifiers.reshape(-1)
        return [[int(cid), round(float(pt[0]), 1), round(float(pt[1]), 1)]
                for cid, pt in zip(ids, pts)]

    return {
        "common_corners": common_count,
        "minimum_shared_corners": minimum_shared,
        "quality_ok": quality_ok,
        "duplicate": duplicate,
        "ready_to_capture": ready_to_capture,
        "reasons": reasons,
        "left_corners": _serialize_corners(lc, li),
        "right_corners": _serialize_corners(rc, ri),
        "common_ids": common_ids,
        "metrics": {"left": left_metric, "right": right_metric},
    }


class _LocalRawMonoReader:
    """Read-only SOCK_SEQPACKET client for raw left_mono + right_mono pairs."""

    def __init__(self, data_socket: Path, cadence_mhz: int = 5000):
        self._data_socket = Path(data_socket)
        self._cadence_mhz = cadence_mhz
        self._sock: socket.socket | None = None

    def is_connected(self) -> bool:
        return self._sock is not None

    def close(self) -> None:
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None

    def _connect(self) -> None:
        self.close()
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        try:
            sock.settimeout(1.5)
            sock.connect(str(self._data_socket))
            sock.send(b"NVS2" + struct.pack(">IIII", RAW_MONO_PRODUCT_MASK, self._cadence_mhz, 0, 0))
            ack = sock.recv(16)
            if ack != b"NVA2":
                raise RuntimeError("local frame server rejected raw mono subscription")
            self._sock = sock
        except Exception:
            sock.close()
            raise

    def read_pair(self, wait_ms: int = 400):
        import numpy as np
        last_error: Exception | None = None
        for attempt in range(2):
            try:
                if self._sock is None:
                    self._connect()
                assert self._sock is not None
                self._sock.send(
                    b"NVW2"
                    + struct.pack(">III", RAW_MONO_PRODUCT_MASK, min(max(wait_ms, 1), 500), 0)
                    + bytes(32)
                )
                cmsg_space = socket.CMSG_SPACE(array.array("i", [0]).itemsize * 4)
                message, ancillary, _, _ = self._sock.recvmsg(64, cmsg_space)
                fds: list[int] = []
                for level, kind, data in ancillary:
                    if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                        received = array.array("i")
                        received.frombytes(data[: len(data) - (len(data) % received.itemsize)])
                        fds.extend(received)
                try:
                    if not message:
                        raise ConnectionResetError("local frame server closed connection")
                    if message[:4] == b"NVN2":
                        return None
                    if message[:4] != b"NVR2" or len(message) < 48 or not fds:
                        raise RuntimeError("local frame server returned unexpected packet")
                    wire_bytes = struct.unpack_from(">Q", message, 8)[0]
                    if wire_bytes < 32 or wire_bytes > 32 * 1024 * 1024:
                        raise RuntimeError("local frame payload size is out of bounds")
                    with mmap.mmap(fds[0], wire_bytes, flags=mmap.MAP_PRIVATE, prot=mmap.PROT_READ) as mapping:
                        view = memoryview(mapping)
                        try:
                            if view[:4].tobytes() != b"NUV1":
                                raise RuntimeError("local frame wire magic mismatch")
                            _, _, _, _, _, meta_len, payload_len, seq = struct.unpack_from(">4sHHHHIQQ", view, 0)
                            payload_offset = 32 + meta_len
                            if payload_offset + payload_len > wire_bytes:
                                raise RuntimeError("local frame header exceeds sealed buffer")
                            metadata = json.loads(bytes(view[32:payload_offset]).decode("utf-8"))
                            products = {
                                item.get("kind"): item
                                for item in metadata.get("products", [])
                                if isinstance(item, dict)
                            }
                            left_desc = products.get("left_mono")
                            right_desc = products.get("right_mono")
                            if not left_desc or not right_desc:
                                raise RuntimeError("raw mono pair missing from frame")
                            if left_desc.get("format") != "gray8" or right_desc.get("format") != "gray8":
                                raise RuntimeError("raw mono pair format is not gray8")
                            lw, lh = int(left_desc["width"]), int(left_desc["height"])
                            rw, rh = int(right_desc["width"]), int(right_desc["height"])
                            if (lw, lh) != (rw, rh) or lw <= 0 or lh <= 0:
                                raise RuntimeError("raw mono pair dimensions are mismatched")
                            lo, ll = int(left_desc["offset"]), int(left_desc["length"])
                            ro, rl = int(right_desc["offset"]), int(right_desc["length"])
                            if ll < lw * lh or rl < rw * rh or lo + ll > payload_len or ro + rl > payload_len:
                                raise RuntimeError("raw mono product offsets exceed payload")
                            left = np.frombuffer(
                                view[payload_offset + lo : payload_offset + lo + lw * lh],
                                dtype=np.uint8,
                            ).reshape(lh, lw).copy()
                            right = np.frombuffer(
                                view[payload_offset + ro : payload_offset + ro + rw * rh],
                                dtype=np.uint8,
                            ).reshape(rh, rw).copy()
                            return (
                                int(metadata.get("capture_sequence", seq)),
                                int(metadata.get("capture_time_ns", 0)),
                                left,
                                right,
                            )
                        finally:
                            view.release()
                finally:
                    for descriptor in fds:
                        try:
                            os.close(descriptor)
                        except OSError:
                            pass
            except (OSError, RuntimeError, ValueError) as error:
                last_error = error
                self.close()
                if attempt == 0:
                    continue
                raise last_error
        raise RuntimeError(str(last_error) if last_error else "local frame unavailable")


def run_web_detect_worker(state_root: Path, data_socket: Path,
                          idle_timeout: float = 15.0) -> None:
    """Persistent read-only ChArUco detector for live browser calibration overlay."""
    stopping = False

    def _stop(_signum, _frame):
        nonlocal stopping
        stopping = True

    signal.signal(signal.SIGTERM, _stop)
    signal.signal(signal.SIGINT, _stop)
    reader = _LocalRawMonoReader(data_socket)
    config_cache: dict[str, tuple[int, dict, object]] = {}
    status_cache: dict[str, tuple[int, list[dict]]] = {}
    socket_idle_seconds = min(2.0, max(0.5, idle_timeout))
    last_activity = time.monotonic()

    def _respond(payload: dict) -> bool:
        try:
            sys.stdout.write(json.dumps(payload, separators=(",", ":")) + "\n")
            sys.stdout.flush()
            return True
        except BrokenPipeError:
            return False

    try:
        while not stopping:
            now = time.monotonic()
            remaining_worker = idle_timeout - (now - last_activity)
            if remaining_worker <= 0:
                break
            if reader.is_connected():
                remaining_socket = socket_idle_seconds - (now - last_activity)
                if remaining_socket <= 0:
                    reader.close()
                    wait = remaining_worker
                else:
                    wait = min(remaining_worker, remaining_socket)
            else:
                wait = remaining_worker
            try:
                ready, _, _ = select.select([sys.stdin], [], [], max(0.05, wait))
            except (InterruptedError, ValueError):
                break
            if not ready:
                continue
            line = sys.stdin.readline()
            if not line:
                break
            last_activity = time.monotonic()
            try:
                request = json.loads(line)
            except ValueError:
                if not _respond({"status": "error", "code": "invalid_request",
                                 "error": "invalid detection request"}):
                    break
                continue
            session_id = request.get("session_id") if isinstance(request, dict) else None
            if not isinstance(session_id, str) or not SESSION_ID.fullmatch(session_id):
                if not _respond({"status": "error", "code": "invalid_session",
                                 "error": "unsafe calibration session identifier"}):
                    break
                continue
            directory = _session_path(state_root, session_id)
            config_path = directory / "configuration.json"
            status_path = directory / "status.json"
            if not config_path.is_file() or not status_path.is_file():
                if not _respond({"status": "error", "code": "session_not_found",
                                 "error": "calibration session does not exist"}):
                    break
                continue
            try:
                cfg_mtime = config_path.stat().st_mtime_ns
                cached_cfg = config_cache.get(session_id)
                if cached_cfg is None or cached_cfg[0] != cfg_mtime:
                    configuration = json.loads(config_path.read_text(encoding="utf-8"))
                    board = _charuco_board(configuration)
                    if len(config_cache) >= 8:
                        config_cache.clear()
                    config_cache[session_id] = (cfg_mtime, configuration, board)
                else:
                    _, configuration, board = cached_cfg
                status_mtime = status_path.stat().st_mtime_ns
                cached_status = status_cache.get(session_id)
                if cached_status is None or cached_status[0] != status_mtime:
                    raw_status = json.loads(status_path.read_text(encoding="utf-8"))
                    captures = raw_status.get("captures", [])
                    if not isinstance(captures, list):
                        captures = []
                    if len(status_cache) >= 8:
                        status_cache.clear()
                    status_cache[session_id] = (status_mtime, captures)
                else:
                    _, captures = cached_status
            except (OSError, ValueError, RuntimeError) as error:
                if not _respond({"status": "error", "code": "session_error",
                                 "error": str(error)}):
                    break
                continue
            try:
                pair = reader.read_pair(wait_ms=400)
            except (OSError, RuntimeError, ValueError) as error:
                if not _respond({"status": "error", "code": "daemon_unavailable",
                                 "error": str(error)}):
                    break
                continue
            if pair is None:
                if not _respond({"status": "error", "code": "no_frame",
                                 "error": "no synchronized camera pair available"}):
                    break
                continue
            capture_sequence, capture_time_ns, left, right = pair
            try:
                evaluated = _evaluate_pair_detection(left, right, board, configuration, captures)
            except Exception as error:
                if not _respond({"status": "error", "code": "detect_failed",
                                 "error": str(error)}):
                    break
                continue
            payload = {
                "status": "ok",
                "result": {
                    "schema_version": SCHEMA,
                    "session_id": session_id,
                    "capture_sequence": capture_sequence,
                    "capture_time_ns": capture_time_ns,
                    "width": int(left.shape[1]),
                    "height": int(left.shape[0]),
                    **evaluated,
                },
            }
            if not _respond(payload):
                break
    finally:
        reader.close()


def parser() -> argparse.ArgumentParser:
    root = argparse.ArgumentParser(description="Nuvo stereo calibration workflow")
    commands = root.add_subparsers(dest="command", required=True)
    make = commands.add_parser("solve")
    make.add_argument("--left", required=True); make.add_argument("--right", required=True)
    make.add_argument("--columns", type=int, default=9); make.add_argument("--rows", type=int, default=6)
    make.add_argument("--square-m", type=float, required=True); make.add_argument("--minimum-pairs", type=int, default=20)
    make.add_argument("--maximum-rms", type=float, default=.5); make.add_argument("--maximum-epipolar-p95", type=float, default=.5)
    make.add_argument("--unit-id", required=True); make.add_argument("--left-camera-id", required=True)
    make.add_argument("--right-camera-id", required=True); make.add_argument("--preset-id", required=True)
    make.add_argument("--sensor-mode", default="unspecified")
    make.add_argument("--expected-width", type=int); make.add_argument("--expected-height", type=int)
    make.add_argument("--frame-rates-hz", nargs="+", type=float, required=True)
    make.add_argument("--output", required=True)
    matrix = commands.add_parser("matrix", help="solve every geometry in a reproducible JSON profile plan")
    matrix.add_argument("plan"); matrix.add_argument("--output-root", required=True)
    provisioning = commands.add_parser("provisioning-status")
    provisioning.add_argument("--state-root", default="/var/lib/nuvo-depth")
    provisioning.add_argument("--factory-trust", default="/etc/nuvo-depth/factory-trust.json")
    check = commands.add_parser("validate"); check.add_argument("bundle"); check.add_argument("--factory-trust")
    activate = commands.add_parser("activate"); activate.add_argument("bundle"); activate.add_argument("--state-root",default="/var/lib/nuvo-depth"); activate.add_argument("--namespace",choices=["user","factory"],default="user"); activate.add_argument("--factory-trust",default="/etc/nuvo-depth/factory-trust.json")
    rollback = commands.add_parser("rollback"); rollback.add_argument("--state-root",default="/var/lib/nuvo-depth"); rollback.add_argument("--namespace",choices=["user","factory"],default="user"); rollback.add_argument("--factory-trust",default="/etc/nuvo-depth/factory-trust.json")
    recover = commands.add_parser("recover", help="restore interrupted selections before daemon startup")
    recover.add_argument("--state-root", default="/var/lib/nuvo-depth")
    recover.add_argument("--factory-trust", default="/etc/nuvo-depth/factory-trust.json")
    cleanup = commands.add_parser("web-cleanup", help="remove expired idle calibration evidence")
    cleanup.add_argument("--state-root", default="/var/lib/nuvo-depth")
    web_create = commands.add_parser("web-create", help="create a validated browser calibration session")
    web_create.add_argument("--state-root", default="/var/lib/nuvo-depth")
    web_create.add_argument("--configuration-json", required=True)
    web_status = commands.add_parser("web-status", help="read browser calibration session status")
    web_status.add_argument("--state-root", default="/var/lib/nuvo-depth")
    web_status.add_argument("--session", required=True)
    web_capture = commands.add_parser("web-capture", help="analyze a daemon-captured raw pair")
    web_capture.add_argument("--state-root", default="/var/lib/nuvo-depth")
    web_capture.add_argument("--session", required=True)
    web_capture.add_argument("--capture", required=True)
    web_capture.add_argument("--wait-seconds", type=float, default=8.0)
    web_capture.add_argument("--request-root")
    web_solve = commands.add_parser("web-solve", help="solve and qualify a browser calibration session")
    web_solve.add_argument("--state-root", default="/var/lib/nuvo-depth")
    web_solve.add_argument("--session", required=True)
    web_activate = commands.add_parser("web-activate", help="activate a passing browser calibration")
    web_activate.add_argument("--state-root", default="/var/lib/nuvo-depth")
    web_activate.add_argument("--session", required=True)
    web_activate.add_argument("--restart-depth-service", action="store_true")
    web_rollback = commands.add_parser("web-rollback", help="roll back the active user calibration")
    web_rollback.add_argument("--state-root", default="/var/lib/nuvo-depth")
    web_rollback.add_argument("--restart-depth-service", action="store_true")
    web_detect = commands.add_parser("web-detect-worker", help="run read-only live ChArUco detection worker")
    web_detect.add_argument("--state-root", default="/var/lib/nuvo-depth")
    web_detect.add_argument("--data-socket", default="/run/nuvo-depth/data.sock")
    web_detect.add_argument("--idle-timeout", type=float, default=15.0)
    return root


def main() -> None:
    args = parser().parse_args()
    if args.command == "web-detect-worker":
        run_web_detect_worker(Path(args.state_root), Path(args.data_socket), args.idle_timeout)
        return
    try:
        if args.command == "solve": print(solve(args))
        elif args.command == "matrix": print(solve_matrix(args))
        elif args.command == "validate": print(validate_bundle(Path(args.bundle), trusted_keys=Path(args.factory_trust) if args.factory_trust else None)["bundle_id"])
        elif args.command == "provisioning-status": print(json.dumps(provisioning_status(Path(args.state_root), Path(args.factory_trust))))
        elif args.command == "activate": print(CalibrationStore(Path(args.state_root), Path(args.factory_trust)).activate(Path(args.bundle), args.namespace))
        elif args.command == "rollback": print(CalibrationStore(Path(args.state_root), Path(args.factory_trust)).rollback(args.namespace))
        elif args.command == "recover": print(json.dumps({"recovered": CalibrationStore(
            Path(args.state_root), Path(args.factory_trust)).recover_before_start()}))
        elif args.command == "web-cleanup": print(json.dumps({"removed_sessions": cleanup_web_sessions(Path(args.state_root))}))
        elif args.command == "web-create": print(json.dumps(create_web_session(
            Path(args.state_root), json.loads(args.configuration_json)), separators=(",", ":")))
        elif args.command == "web-status": print(json.dumps(read_web_status(
            Path(args.state_root), args.session), separators=(",", ":")))
        elif args.command == "web-capture": print(json.dumps(analyze_web_capture(
            Path(args.state_root), args.session, args.capture, args.wait_seconds,
            Path(args.request_root) if args.request_root else None), separators=(",", ":")))
        elif args.command == "web-solve": print(json.dumps(solve_web_session(
            Path(args.state_root), args.session), separators=(",", ":")))
        elif args.command == "web-activate": print(json.dumps(activate_web_session(
            Path(args.state_root), args.session, restart_depth=args.restart_depth_service),
            separators=(",", ":")))
        elif args.command == "web-rollback":
            if args.restart_depth_service and Path(args.state_root) == Path('/var/lib/nuvo-depth'):
                from nuvo_calibration_control import rollback
                selected = rollback(Path('/'), 'user', lock_timeout=5)['bundle_id']
            else:
                selected = CalibrationStore(Path(args.state_root)).rollback(
                    "user",restart=restart_depth_service if args.restart_depth_service else None)
            print(json.dumps({'active_bundle_id':selected,'state':'rolled_back'},separators=(',',':')))
    except (ValueError, RuntimeError) as error:
        if args.command.startswith("web-"):
            print(str(error), file=sys.stderr)
            raise SystemExit(1) from None
        raise


if __name__ == "__main__": main()
