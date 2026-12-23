"""CLI configuration/export contracts without cameras or privileged writes."""
import argparse
import io
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'tools'))
import nuvo_minimal_cli as cli


def frame():
    metadata = {'schema_version': 1, 'depth_unit': 'metres', 'calibration_authority': 1,
                'products': [dict(kind='depth', format='float32_le', width=2, height=1, offset=0, length=8),
                             dict(kind='validity', format='uint8', width=2, height=1, offset=8, length=2)]}
    document = json.dumps(metadata).encode()
    payload = struct.pack('<ffBB', 1.25, float('nan'), 1, 0)
    return cli.HEADER.pack(b'NUV1', 1, 0, 5, 0, len(document), len(payload), 1)+document+payload


class MinimalCliTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(); self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        (self.root/'etc/nuvo-depth').mkdir(parents=True)
        for name in ('stereo.json', 'exposure.json'):
            shutil.copyfile(ROOT/'config'/name, self.root/'etc/nuvo-depth'/name)

    def test_partial_configuration_uses_existing_validation_and_atomic_writes(self):
        cli.set_value(self.root, 'exposure.manual_exposure_us', '6000')
        self.assertEqual(cli.configuration(self.root)['exposure']['manual_exposure_us'], 6000)
        before = (self.root/'etc/nuvo-depth/stereo.json').read_bytes()
        for key, value in [('stereo.search_range','17'), ('stereo.block_size','6'),
                           ('stereo.unknown','4'), ('exposure.manual_analogue_gain','NaN')]:
            with self.assertRaises(ValueError): cli.set_value(self.root, key, value)
        self.assertEqual((self.root/'etc/nuvo-depth/stereo.json').read_bytes(), before)

    def test_profile_list_show_and_set_keeps_balanced_default_and_applies_optimized_10hz(self):
        listing = cli.admin.list_depth_profiles(self.root)
        self.assertEqual(listing['default_profile'], 'balanced')
        self.assertEqual(listing['active_profile'], 'balanced')
        self.assertIn('optimized_10hz', {p['name'] for p in listing['profiles']})
        applied = cli.set_profile(self.root, 'optimized-10hz')
        self.assertEqual(applied['profile'], 'optimized_10hz')
        self.assertEqual(cli.admin.active_depth_profile(self.root), 'optimized_10hz')
        stereo = cli.configuration(self.root)['stereo']
        self.assertEqual((stereo['algorithm'], stereo['sgbm_mode'], stereo['search_range'],
                          stereo['uniqueness_ratio'], stereo['disparity_12_max_diff'],
                          stereo['median_filter_size'], stereo['opencv_threads']),
                         ('census_sgm', '3way', 128, 3, 2, 3, 2))
        shown = cli.admin.show_depth_profile(self.root)
        self.assertEqual(shown['active_profile'], 'optimized_10hz')
        before = (self.root/'etc/nuvo-depth/stereo.json').read_bytes()
        with self.assertRaisesRegex(ValueError, 'unknown depth profile'):
            cli.set_profile(self.root, 'nonexistent_profile')
        self.assertEqual((self.root/'etc/nuvo-depth/stereo.json').read_bytes(), before)
        cli.set_value(self.root, 'stereo.uniqueness_ratio', '7')
        self.assertEqual(cli.admin.active_depth_profile(self.root), 'custom')

    def test_wizard_validates_all_controls_before_writing(self):
        before = cli.configuration(self.root)
        answers = iter(['auto', '', '', '', '17', '', '', ''])
        with self.assertRaises(ValueError): cli.configure(self.root, lambda _: next(answers))
        self.assertEqual(cli.configuration(self.root), before)
        cli.set_value(self.root, 'stereo.sgbm_mode', 'standard')
        answers_census = iter(['', '', '', 'census_sgm', '', '', '', ''])
        saved = cli.configure(self.root, lambda _: next(answers_census))['saved']['stereo']
        self.assertEqual(saved['algorithm'], 'census_sgm')
        self.assertEqual(saved['sgbm_mode'], '3way')

    def test_depth_and_validity_export_retains_geometry_and_authority(self):
        metadata, depth, validity = cli.decode_capture(frame())
        self.assertEqual(struct.unpack('<f', depth[:4])[0], 1.25)
        self.assertEqual(validity, b'\x01\x00')
        self.assertEqual(metadata['calibration_authority'], 1)
        output = self.root/'depth.f32'
        args = argparse.Namespace(frames=1, hz=10.0, timeout_seconds=10, format='f32', output=str(output), reader='reader', socket='socket')
        with mock.patch.object(cli.subprocess, 'run', return_value=subprocess.CompletedProcess([], 0, frame())):
            cli.depth_output(args)
            with self.assertRaises(FileExistsError): cli.depth_output(args)
        self.assertEqual(output.read_bytes(), depth)
        self.assertEqual(Path(str(output)+'.validity.u8').read_bytes(), validity)
        self.assertEqual(json.loads(Path(str(output)+'.json').read_text()), metadata)

    def test_malformed_frame_and_stream_as_f32_are_rejected(self):
        for data in (b'', frame()[:-1], frame()+b'x', b'FAIL'+frame()[4:]):
            with self.assertRaises(ValueError): cli.decode_capture(data)
        args = argparse.Namespace(frames=0, hz=10.0, timeout_seconds=10, format='f32', output='-')
        with self.assertRaises(ValueError): cli.depth_output(args)

    def test_failed_capture_removes_only_its_own_partial_files(self):
        target = self.root/'depth.f32'
        args = argparse.Namespace(frames=1, hz=10.0, timeout_seconds=10, format='f32', output=str(target), reader='reader', socket='socket')
        sentinel = Path(str(target)+'.json'); sentinel.write_text('keep')
        with self.assertRaises(FileExistsError): cli.depth_output(args)
        self.assertFalse(target.exists()); self.assertEqual(sentinel.read_text(), 'keep')
        sentinel.unlink()
        with mock.patch.object(cli.subprocess, 'run', side_effect=subprocess.CalledProcessError(2, ['reader'])):
            with self.assertRaises(subprocess.CalledProcessError): cli.depth_output(args)
        self.assertFalse(any(self.root.glob('depth.f32*')))

    def test_help_exposes_only_terminal_configuration_and_raw_output(self):
        result = subprocess.check_output([sys.executable, str(ROOT/'tools/nuvo_minimal_cli.py'), '--help'], text=True)
        self.assertIn('configure', result); self.assertIn('depth', result); self.assertIn('calibrate', result)
        for excluded in ('wifi', 'transport', 'encoding', 'identity', 'usb'):
            self.assertNotIn(excluded, result)

    def test_calibrate_missing_binary_prints_install_guidance(self):
        args = argparse.Namespace(operation='status', session='a'*32, json=False, calibration_binary=None)
        with self.assertRaisesRegex(ValueError, 'nuvo-depth-calibration'):
            cli.calibrate_dispatch(args, self.root)

    def test_calibrate_create_capture_format_and_injection_guard(self):
        (self.root/'var/lib/nuvo-depth/identity').mkdir(parents=True)
        (self.root/'var/lib/nuvo-depth/identity/device.uuid').write_text('unit-123\n')
        (self.root/'usr/share/nuvo-depth/calibration').mkdir(parents=True)
        shutil.copyfile(ROOT/'config/calibration/nuvo_depth_100mm/profile.json',
                        self.root/'usr/share/nuvo-depth/calibration/profile.json')
        fake_tool = self.root/'nuvo-calibration'
        fake_tool.write_text('#!/bin/sh\n')
        fake_tool.chmod(0o755)
        cfg = {'product': {'profile_id': 'balanced_728x544_10'},
               'rig': {'sensor': 'imx296'},
               'capture': {'width': 728, 'height': 544, 'target_hz': 10.0,
                           'left_camera_index': 1, 'right_camera_index': 0}}
        fake_status = {
            'session_id': 'a'*32, 'accepted_pairs': 12, 'required_pairs': 30,
            'coverage': {'occupied_cells': 5, 'total_cells': 9, 'size_bands': ['far', 'mid'],
                         'outer_boxes_left': [0, 2, 6, 8], 'outer_boxes_right': [0, 2, 8],
                         'max_radius_left': 0.85, 'max_radius_right': 0.87},
            'captures': [{'accepted': True, 'common_corners': 64,
                          'quality': {'left': {'sharpness': 210.4}}, 'reasons': []}],
        }
        calls = []
        def fake_run(cmd, **kwargs):
            calls.append(cmd)
            return subprocess.CompletedProcess(cmd, 0, json.dumps(fake_status), '')
        with mock.patch('nuvo_calibration_control.configuration', return_value=cfg):
            create_args = argparse.Namespace(
                operation='create', baseline_m=0.1002, squares_x=13, squares_y=9,
                square_mm=34.0, marker_mm=25.0, dictionary='DICT_5X5_100',
                minimum_pairs=30, minimum_shared_corners=20, maximum_rms_px=0.5,
                maximum_epipolar_p95_px=0.5, baseline_tolerance_mm=2.0,
                minimum_coverage=0.65, json=False, calibration_binary=str(fake_tool),
            )
            with mock.patch.object(cli.os, 'access', return_value=True):
                result = cli.calibrate_dispatch(create_args, self.root, run=fake_run)
        self.assertEqual(result['session_id'], 'a'*32)
        payload = json.loads(calls[0][calls[0].index('--configuration-json') + 1])
        self.assertEqual(payload['identity']['unit_id'], 'unit-123')
        # Swapped CSI (1, 0) swaps left/right camera IDs cleanly.
        self.assertTrue(payload['identity']['left_camera_id'].endswith('i2c@88000/imx296@1a'))
        self.assertTrue(payload['identity']['right_camera_id'].endswith('i2c@80000/imx296@1a'))
        line = cli.format_capture_line(fake_status)
        self.assertIn('ACCEPT 12/30', line)
        self.assertIn('outer=4/3of8', line)
        self.assertIn('maxR=87%', line)
        bad_args = argparse.Namespace(operation='status', session='../escape', json=False, calibration_binary=str(fake_tool))
        with mock.patch.object(cli.os, 'access', return_value=True), self.assertRaises(ValueError):
            cli.calibrate_dispatch(bad_args, self.root, run=fake_run)


if __name__ == '__main__': unittest.main()
