#!/usr/bin/env python3
"""End-to-end synthetic ChArUco stereo calibration regression."""

from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
from calibration_session_test import commit_fixture

try:
    import cv2
    import numpy as np
except ImportError:  # A minimal host build can omit the optional Python binding.
    cv2 = None
    np = None


ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location(
    "nuvo_calibration", ROOT / "tools" / "calibration" / "nuvo_calibration.py")
CALIBRATION = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(CALIBRATION)


class CharucoCompatibilityTest(unittest.TestCase):
    def test_added_views_preserve_the_original_holdout_split(self) -> None:
        identifiers = [f"capture{index}" for index in range(44)]
        original = CALIBRATION._holdout_indices(identifiers[:38], None)
        self.assertEqual(CALIBRATION._holdout_indices(identifiers, {"accepted_pairs": 38}), original)
        frozen = {"accepted_pairs": 44, "holdout_capture_ids": [identifiers[i] for i in original]}
        self.assertEqual(CALIBRATION._holdout_indices(identifiers + ["new-edge"], frozen), original)

    def test_missing_aruco_is_an_actionable_error(self) -> None:
        with patch.dict("sys.modules", {"cv2": SimpleNamespace(__version__="4.10.0")}):
            with self.assertRaisesRegex(RuntimeError, r"requires OpenCV >= 4\.6 with aruco support"):
                CALIBRATION._opencv_aruco()

    def test_pre_46_bindings_are_rejected(self) -> None:
        with patch.dict("sys.modules", {"cv2": SimpleNamespace(__version__="4.5.5")}):
            with self.assertRaisesRegex(RuntimeError, r"found 4\.5\.5"):
                CALIBRATION._opencv_aruco()

    def test_legacy_detector_interpolates_only_detected_markers(self) -> None:
        parameters = SimpleNamespace(cornerRefinementMethod=None)
        dictionary, board, image = object(), SimpleNamespace(dictionary=object()), object()
        board.dictionary = dictionary
        marker_corners, marker_ids = [object()], [[3]]
        detect = Mock(return_value=(marker_corners, marker_ids, []))
        interpolate = Mock(return_value=(2, "corners", "identifiers"))
        legacy = SimpleNamespace(DetectorParameters_create=lambda: parameters,
                                 CORNER_REFINE_NONE=0, detectMarkers=detect,
                                 interpolateCornersCharuco=interpolate)
        with patch.object(CALIBRATION, "_opencv_aruco", return_value=legacy):
            self.assertEqual(CALIBRATION._detect_charuco(image, board),
                             ("corners", "identifiers", marker_corners, marker_ids))
            detect.assert_called_once_with(image, dictionary, parameters=parameters)
            interpolate.assert_called_once_with(marker_corners, marker_ids, image, board, minMarkers=2)
            self.assertEqual(parameters.cornerRefinementMethod, 0)
            detect.return_value = ([], None, [])
            interpolate.reset_mock()
            self.assertEqual(CALIBRATION._detect_charuco(image, board), (None, None, [], None))
            interpolate.assert_not_called()

    def test_legacy_and_modern_target_rendering(self) -> None:
        for name in ("draw", "generateImage"):
            draw = Mock(return_value="image")
            board = SimpleNamespace(**{name: draw})
            self.assertEqual(CALIBRATION._draw_charuco_board(board, (700, 500)), "image")
            draw.assert_called_once_with((700, 500), marginSize=0, borderBits=1)


@unittest.skipIf(cv2 is None, "Python OpenCV is unavailable")
class SyntheticCharucoTest(unittest.TestCase):
    def test_lens_domain_rejects_a_radial_fold_away_from_the_centre(self) -> None:
        k = np.asarray([[400., 0., 364.], [0., 400., 272.], [0., 0., 1.]])
        identity = np.eye(3)
        physical = CALIBRATION._lens_domain_audit(k, np.zeros((1, 5)), identity, k, (728, 544))
        self.assertTrue(physical["passed"], physical)
        folded = CALIBRATION._lens_domain_audit(
            k, np.asarray([[-.5, 0., 0., 0., 0.]]), identity, k, (728, 544))
        self.assertFalse(folded["passed"], folded)
        self.assertTrue(folded["radial_derivative_zeros"] or
                        folded["sensor_roundtrip_error_max_px"] > .05, folded)

    def test_wide_lens_validation_uses_a_converged_inverse(self) -> None:
        k = np.asarray([[400., 0., 364.], [0., 400., 272.], [0., 0., 1.]])
        d = np.asarray([[-.2, .03, 0., 0., .01]])
        x, y = np.meshgrid(np.linspace(-.8, .8, 8), np.linspace(-.55, .55, 7))
        rays = np.column_stack([x.ravel(), y.ravel(), np.ones(x.size)])
        left = cv2.projectPoints(rays, np.zeros(3), np.zeros(3), k, d)[0]
        right = cv2.projectPoints(rays, np.zeros(3), np.asarray([-.1, 0., 0.]), k, d)[0]
        default_error = np.abs(cv2.undistortPoints(left, k, d, P=k)[:, 0, 1] -
                               cv2.undistortPoints(right, k, d, P=k)[:, 0, 1])
        self.assertGreater(float(default_error.max()), .001)
        converged, _ = CALIBRATION._rectified_vertical_errors(
            [left], [right], k, d, k, d, np.eye(3), np.eye(3), k, k)
        self.assertLess(float(converged.max()), 1e-8)

    def test_odd_and_even_rows_keep_the_canonical_target_layout(self) -> None:
        for rows in (4, 5):
            target = {"type": "charuco", "squares_x": 7, "squares_y": rows,
                      "square_m": .03, "marker_m": .015, "dictionary": "DICT_5X5_100"}
            board = CALIBRATION._charuco_board({"target": target})
            pattern = CALIBRATION._draw_charuco_board(board, (700, rows * 100))
            self.assertEqual(int(pattern[0, 0]), 0)
            _, identifiers, _, _ = CALIBRATION._detect_charuco(pattern, board)
            self.assertIsNotNone(identifiers)
            np.testing.assert_array_equal(np.sort(identifiers.reshape(-1)), np.arange(6 * (rows - 1)))
        with self.assertRaisesRegex(ValueError, "unsupported ChArUco layout_version"):
            CALIBRATION._charuco_board({"target": {**target, "layout_version": "pre-4.6"}})

    def test_recovers_stereo_baseline_and_holdout_geometry(self) -> None:
        cv2.setNumThreads(1)
        configuration = {
            "schema_version": 1,
            "identity": {"unit_id": "synthetic-unit", "left_camera_id": "synthetic-left",
                         "right_camera_id": "synthetic-right"},
            "profile": {"preset_id": "synthetic-728x544", "sensor_mode": "synthetic-728x544",
                        "image_width": 728, "image_height": 544,
                        "frame_rates_hz": [60], "baseline_m": .1},
            "target": {"type": "charuco", "squares_x": 7, "squares_y": 5,
                       "square_m": .03, "marker_m": .015,
                       "dictionary": "DICT_5X5_100"},
            "thresholds": {"minimum_pairs": 12, "minimum_shared_corners": 6,
                           "maximum_rms_px": 1.5,
                           "maximum_epipolar_p95_px": 1.0,
                           "baseline_tolerance_m": .02, "minimum_coverage": .1},
        }
        with tempfile.TemporaryDirectory() as temporary:
            state_root = Path(temporary)
            status = CALIBRATION.create_web_session(state_root, configuration)
            session_id = status["session_id"]
            captures = state_root / "calibration-sessions" / session_id / "captures"
            board = CALIBRATION._charuco_board(configuration)
            pattern = CALIBRATION._draw_charuco_board(board, (700, 500))
            pattern = np.where(pattern < 128, 25, 235).astype(np.uint8)
            camera = np.asarray([[600., 0., 364.], [0., 600., 272.], [0., 0., 1.]])
            pattern_corners, pattern_ids, _, _ = CALIBRATION._detect_charuco(pattern, board)
            self.assertIsNotNone(pattern_ids)
            object_corners = CALIBRATION._charuco_board_corners(board)[pattern_ids.reshape(-1)]
            board_center = np.mean(object_corners, axis=0)
            poses = []
            for row, center_y in enumerate((175., 272., 369.)):
                for column, center_x in enumerate((300., 400., 500.)):
                    for distance_index, distance in enumerate((.44, .62, .84)):
                        poses.append((center_x, center_y, distance,
                                      .28 * (row - 1) + .035 * (distance_index - 1),
                                      -.30 * (column - 1) - .03 * (distance_index - 1),
                                      .10 * ((row + column + distance_index) % 3 - 1)))
            for index, (center_x, center_y, distance, rx, ry, rz) in enumerate(poses):
                rotation, _ = cv2.Rodrigues(np.asarray([rx, ry, rz]))
                desired_center = np.asarray(
                    [(center_x - 364.) * distance / 600.,
                     (center_y - 272.) * distance / 600., distance])
                translation = desired_center - rotation @ board_center
                images = []
                for camera_offset in (np.zeros(3), np.asarray([.1, 0., 0.])):
                    projected = []
                    for point in object_corners:
                        camera_point = rotation @ point + translation - camera_offset
                        pixel = camera @ camera_point
                        projected.append((pixel[:2] / pixel[2]).astype(np.float32))
                    homography, _ = cv2.findHomography(
                        pattern_corners.reshape(-1, 2), np.asarray(projected, np.float32))
                    images.append(cv2.warpPerspective(
                        pattern, homography, (728, 544),
                        flags=cv2.INTER_LINEAR, borderValue=205))
                capture_id = f"synthetic{index:03d}"
                cv2.imwrite(str(captures / f"{capture_id}-left.png"), images[0])
                cv2.imwrite(str(captures / f"{capture_id}-right.png"), images[1])
                commit_fixture(CALIBRATION, captures, session_id, capture_id,
                               {"left_camera_id": "synthetic-left", "right_camera_id": "synthetic-right"},
                               sequence=index + 1)
                status = CALIBRATION.analyze_web_capture(
                    state_root, session_id, capture_id, 0)
            self.assertGreaterEqual(status["accepted_pairs"], 12)
            self.assertGreaterEqual(status["coverage"]["score"], .1)
            solved = CALIBRATION.solve_web_session(state_root, session_id)
            validation = solved["validation"]
            self.assertEqual(validation["status"], "pass", validation)
            self.assertGreaterEqual(validation["holdout_pairs"], 2)
            self.assertLess(validation["rectified_vertical_error_p95_px"], 1.0)
            self.assertAlmostEqual(validation["baseline_m"], .1, delta=.02)
            CALIBRATION.validate_bundle(
                state_root / "calibration-sessions" / session_id / "bundle")
            saved_configuration = json.loads((captures.parent / "configuration.json").read_text())
            self.assertEqual(saved_configuration["target"]["layout_version"], "opencv-4.6")
            manifest = json.loads((captures.parent / "bundle/manifest.json").read_text())
            self.assertEqual(manifest["provenance"]["target"]["layout_version"], "opencv-4.6")

    def test_wide_angle_barrel_lens_recovers_invertible_rational_model(self) -> None:
        cv2.setNumThreads(1)
        image_size = (728, 544)
        k_true = np.asarray([[485., 0., 364.], [0., 485., 272.], [0., 0., 1.]])
        # Wide-angle IMX296-like barrel curve (Pade 1/1): 5-term plumb_bob folds at corners.
        d_true = np.asarray([[0.18, 0.0, 0.0002, 0.0004, 0.0, 0.62, 0.0, 0.0]])
        grid = np.zeros((8 * 12, 3), np.float32)
        grid[:, :2] = np.mgrid[0:12, 0:8].T.reshape(-1, 2) * 0.034
        center = np.mean(grid, axis=0)
        rng = np.random.default_rng(7)
        objects, left_views, right_views = [], [], []
        for cx, cy, z, rx, ry, rz in (
            (364, 272, 0.55, 0.20, -0.15, 0.05), (364, 272, 0.78, -0.22, 0.18, -0.06),
            (220, 170, 0.72, 0.25, 0.22, 0.08), (510, 170, 0.72, 0.25, -0.22, -0.08),
            (220, 380, 0.72, -0.25, 0.22, -0.08), (510, 380, 0.72, -0.25, -0.22, 0.08),
            (180, 272, 0.85, 0.05, 0.30, 0.10), (550, 272, 0.85, -0.05, -0.30, -0.10),
            (364, 150, 0.85, 0.30, 0.05, -0.05), (364, 400, 0.85, -0.30, -0.05, 0.05),
            (280, 220, 0.62, 0.18, 0.26, 0.12), (450, 330, 0.62, -0.18, -0.26, -0.12),
            (260, 340, 0.95, -0.20, 0.15, 0.04), (470, 200, 0.95, 0.20, -0.15, -0.04),
            (364, 272, 1.05, 0.12, 0.12, 0.02), (310, 250, 0.50, -0.12, 0.10, -0.04),
        ):
            rot, _ = cv2.Rodrigues(np.asarray([rx, ry, rz], dtype=np.float64))
            target = np.asarray([(cx - 364.) * z / 485., (cy - 272.) * z / 485., z])
            tvec = target - rot @ center
            lp = cv2.projectPoints(grid, rot, tvec, k_true, d_true)[0]
            rp = cv2.projectPoints(grid, rot, tvec + np.asarray([-0.100, 0., 0.]), k_true, d_true)[0]
            lp = (lp + rng.normal(0.0, 0.08, lp.shape)).astype(np.float32)
            rp = (rp + rng.normal(0.0, 0.08, rp.shape)).astype(np.float32)
            mask = (
                (lp[:, 0, 0] >= 8) & (lp[:, 0, 0] <= 720) & (lp[:, 0, 1] >= 8) & (lp[:, 0, 1] <= 536) &
                (rp[:, 0, 0] >= 8) & (rp[:, 0, 0] <= 720) & (rp[:, 0, 1] >= 8) & (rp[:, 0, 1] <= 536)
            )
            if int(mask.sum()) >= 16:
                objects.append(grid[mask])
                left_views.append(lp[mask])
                right_views.append(rp[mask])
        _, kl, dl, _, _, _, _ = CALIBRATION._calibrate_camera(objects, left_views, image_size)
        _, kr, dr, _, _, _, _ = CALIBRATION._calibrate_camera(objects, right_views, image_size)
        compact_flags = (
            cv2.CALIB_RATIONAL_MODEL | cv2.CALIB_FIX_K2 | cv2.CALIB_FIX_K3 |
            cv2.CALIB_FIX_K5 | cv2.CALIB_FIX_K6)
        _, ckl, cdl, _, _, _, _ = CALIBRATION._calibrate_camera(
            objects, left_views, image_size, flags=compact_flags)
        _, ckr, cdr, _, _, _, _ = CALIBRATION._calibrate_camera(
            objects, right_views, image_size, flags=compact_flags)
        geometry = CALIBRATION._joint_stereo_fit(
            objects, left_views, right_views, kl, dl, kr, dr, image_size,
            compact_rational_seed=(ckl, cdl, ckr, cdr))
        self.assertEqual(geometry["model"], "rational_polynomial")
        self.assertTrue(geometry["audit"]["left"]["passed"])
        self.assertTrue(geometry["audit"]["right"]["passed"])
        self.assertLess(geometry["rms"], 0.35)
        self.assertAlmostEqual(float(np.linalg.norm(geometry["translation"])), 0.100, delta=0.002)


if __name__ == "__main__":
    unittest.main()
