#!/usr/bin/env python3
"""SSH-oriented configuration and raw depth output for the minimal Pi package."""
from __future__ import annotations

import argparse
from contextlib import contextmanager
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'lib/nuvo-depth'))
import nuvoctl as admin

SERVICE = 'nuvo-depthd-native.service'
CALIBRATION_BINARY = '/usr/lib/nuvo-depth/nuvo-calibration'
SESSION_ID = re.compile(r'^[a-f0-9]{32}$')
CAPTURE_ID = re.compile(r'^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$')
HEADER = struct.Struct('>4sHHHHIQQ')
CONFLICTS = ('nuvo-depth', 'nuvo-depth-core', 'nuvo-depth-platform-pi5', 'nuvo-depth-tools', 'nuvo-depthd', 'nuvo-depth-factory')


def configuration(root: Path) -> dict:
    return {name: json.loads((root/'etc/nuvo-depth'/f'{name}.json').read_text())
            for name in ('stereo', 'exposure')}


def set_value(root: Path, key: str, text: str) -> dict:
    section, separator, field = key.partition('.')
    if not separator or section not in ('stereo', 'exposure'):
        raise ValueError('use a stereo.FIELD or exposure.FIELD shown by config show')
    path = root/'etc/nuvo-depth'/f'{section}.json'
    original = path.read_bytes()
    current = json.loads(original)
    if field == 'schema_version' or field not in current:
        raise ValueError('use a stereo.FIELD or exposure.FIELD shown by config show')
    revision = '"' + hashlib.sha256(original).hexdigest() + '"'
    try:
        value = json.loads(text)
    except json.JSONDecodeError:
        value = text
    current[field] = value
    setter = admin.set_stereo if section == 'stereo' else admin.set_exposure
    return setter(root, current, revision)


def set_profile(root: Path, name: str) -> dict:
    path = root / 'etc/nuvo-depth/stereo.json'
    revision = ('"' + hashlib.sha256(path.read_bytes()).hexdigest() + '"'
                if path.is_file() else None)
    return admin.apply_depth_profile(root, name, revision)


def configure(root: Path, input_fn=input) -> dict:
    original = {name: (root/'etc/nuvo-depth'/f'{name}.json').read_bytes() for name in ('stereo', 'exposure')}
    current = {name: json.loads(data) for name, data in original.items()}
    prompts = (('exposure', 'mode', 'Exposure mode (manual/auto)'),
               ('exposure', 'manual_exposure_us', 'Manual exposure, microseconds'),
               ('exposure', 'manual_analogue_gain', 'Manual analogue gain'),
               ('stereo', 'algorithm', 'Stereo algorithm (sgbm/bm/census_sgm)'),
               ('stereo', 'search_range', 'Disparity search range (multiple of 16)'),
               ('stereo', 'max_disparity', 'Maximum disparity'),
               ('stereo', 'block_size', 'Odd block size'),
               ('stereo', 'opencv_threads', 'OpenCV threads (1..4)'))
    for section, key, label in prompts:
        answer = input_fn(f'{label} [{current[section][key]}]: ').strip()
        if answer:
            try: current[section][key] = json.loads(answer)
            except json.JSONDecodeError: current[section][key] = answer
    if current['stereo'].get('algorithm') == 'census_sgm':
        current['stereo']['sgbm_mode'] = '3way'
    admin.validate_stereo(current['stereo'])
    admin.validate_exposure(current['exposure'])
    with admin.configuration_lock(root):
        for name, data in original.items():
            if (root/'etc/nuvo-depth'/f'{name}.json').read_bytes() != data:
                raise ValueError('configuration changed while answering; rerun configure')
        for name, document in current.items():
            admin.atomic_write(root/'etc/nuvo-depth'/f'{name}.json', json.dumps(document, sort_keys=True, separators=(',', ':'))+'\n', 0o644)
    return {'saved': current, 'application': 'The running daemon reloads these controls; inspect status for applied revisions.'}


def decode_capture(data: bytes) -> tuple[dict, bytes, bytes]:
    if len(data) < HEADER.size: raise ValueError('truncated depth frame')
    magic, major, minor, kind, flags, metadata_size, payload_size, sequence = HEADER.unpack_from(data)
    if ((magic, major, minor, kind, flags) != (b'NUV1', 1, 0, 5, 0) or not sequence
            or not 0 < metadata_size <= 65536 or not 0 < payload_size <= 64*1024**2
            or len(data) != HEADER.size + metadata_size + payload_size):
        raise ValueError('invalid bounded NuvoStream frame')
    metadata = json.loads(data[HEADER.size:HEADER.size+metadata_size])
    if metadata.get('schema_version') != 1 or metadata.get('depth_unit') != 'metres':
        raise ValueError('unsupported depth metadata or units')
    payload = memoryview(data)[HEADER.size+metadata_size:]
    products = metadata.get('products', [])
    if len(products) != 2 or {p['kind'] for p in products} != {'depth', 'validity'}:
        raise ValueError('expected only associated depth and validity')
    selected = {}
    intervals = []
    for product in products:
        name = product['kind']
        width, height, offset, length = (product[k] for k in ('width', 'height', 'offset', 'length'))
        if any(type(n) is not int for n in (width, height, offset, length)):
            raise ValueError('invalid product dimensions')
        size = 4 if name == 'depth' else 1
        if (product['format'] != ('float32_le' if name == 'depth' else 'uint8')
                or width <= 0 or height <= 0 or offset < 0 or length != width*height*size
                or offset+length > len(payload)):
            raise ValueError('invalid product bounds or encoding')
        intervals.append((offset, offset+length))
        selected[name] = (width, height, bytes(payload[offset:offset+length]))
    intervals.sort()
    if intervals[0][0] != 0 or intervals[0][1] != intervals[1][0] or intervals[1][1] != len(payload):
        raise ValueError('overlapping or incomplete product payload')
    if selected['depth'][:2] != selected['validity'][:2]:
        raise ValueError('depth and validity dimensions differ')
    return metadata, selected['depth'][2], selected['validity'][2]


def reader_command(args) -> list[str]:
    return [args.reader, '--socket', args.socket, '--frames', str(args.frames),
            '--hz', str(args.hz), '--timeout-seconds', str(args.timeout_seconds)]


def depth_output(args) -> None:
    if not math.isfinite(args.hz) or not 0.001 <= args.hz <= 60:
        raise ValueError('hz must be in 0.001..60')
    if not 1 <= args.timeout_seconds <= 120 or not 0 <= args.frames <= 1_000_000:
        raise ValueError('invalid timeout or frame count')
    if args.format == 'f32' and (args.frames != 1 or args.output == '-'):
        raise ValueError('f32 capture needs one frame and a file; use nuv for streaming')
    command = reader_command(args)
    if args.output == '-':
        subprocess.run(command, check=True)
        return
    target = Path(args.output)
    names = [target] if args.format == 'nuv' else [target, Path(str(target)+'.validity.u8'), Path(str(target)+'.json')]
    created = []
    try:
        # Reserve every output without overwriting previous recordings.
        with context_files(names, created) as files:
            if args.format == 'nuv':
                subprocess.run(command, stdout=files[0], check=True)
            else:
                result = subprocess.run(command, stdout=subprocess.PIPE, check=True)
                metadata, depth, validity = decode_capture(result.stdout)
                files[0].write(depth)
                files[1].write(validity)
                files[2].write((json.dumps(metadata, sort_keys=True, indent=2)+'\n').encode())
        print(json.dumps({'files': [str(p) for p in names], 'format': args.format}), file=sys.stderr)
    except BaseException:
        for path in created: path.unlink(missing_ok=True)
        raise


@contextmanager
def context_files(names, created):
    files = []
    try:
        for path in names:
            files.append(path.open('xb'))
            created.append(path)
        yield files
    finally:
        for output in files: output.close()


def _calibration_tool_path(root: Path, override: str | None = None) -> str:
    candidate = Path(override) if override else (root / CALIBRATION_BINARY.lstrip('/'))
    if not candidate.is_file() or not os.access(candidate, os.X_OK):
        raise ValueError(
            f'Missing {candidate}; install the matching nuvo-depth-calibration package '
            '(sudo apt install ./nuvo-depth-calibration_<version>_all.deb)'
        )
    return str(candidate)


def _run_calibration(tool: str, arguments: list[str], *, timeout: int = 300, run=subprocess.run) -> dict:
    result = run([tool, *arguments], capture_output=True, text=True, timeout=timeout, check=False)
    if result.returncode != 0:
        raise RuntimeError(result.stderr.strip() or 'nuvo-calibration command failed')
    return json.loads(result.stdout)


def _validate_session_id(session_id: str) -> str:
    if not SESSION_ID.fullmatch(session_id):
        raise ValueError('unsafe calibration session id')
    return session_id


def _build_calibration_config(root: Path, args, run=subprocess.run) -> dict:
    import nuvo_calibration_control as calibration_control
    unit_path = root / 'var/lib/nuvo-depth/identity/device.uuid'
    unit_id = unit_path.read_text(encoding='utf-8').strip()
    if not unit_id:
        raise ValueError('device UUID file is empty; initialize device state first')
    cfg = calibration_control.configuration(root, run)
    mapping = (cfg['capture']['left_camera_index'], cfg['capture']['right_camera_index'])
    if mapping not in ((0, 1), (1, 0)):
        raise ValueError('configured camera mapping must be (0, 1) or (1, 0)')
    contract = json.loads((root / 'usr/share/nuvo-depth/calibration/profile.json').read_text(encoding='utf-8'))
    left_id, right_id = (
        (contract['left_camera_id'], contract['right_camera_id'])
        if mapping == (0, 1)
        else (contract['right_camera_id'], contract['left_camera_id'])
    )
    width = int(cfg['capture']['width'])
    height = int(cfg['capture']['height'])
    sensor = cfg['rig']['sensor']
    sensor_mode = str(cfg['capture'].get('sensor_mode') or f'{sensor}_{width}x{height}')
    return {
        'schema_version': 1,
        'identity': {
            'unit_id': unit_id,
            'left_camera_id': left_id,
            'right_camera_id': right_id,
        },
        'profile': {
            'preset_id': cfg['product']['profile_id'],
            'sensor_mode': sensor_mode,
            'image_width': width,
            'image_height': height,
            'frame_rates_hz': [float(cfg['capture']['target_hz'])],
            'baseline_m': float(args.baseline_m),
        },
        'target': {
            'type': 'charuco',
            'squares_x': int(args.squares_x),
            'squares_y': int(args.squares_y),
            'square_m': float(args.square_mm) / 1000.0,
            'marker_m': float(args.marker_mm) / 1000.0,
            'dictionary': args.dictionary,
        },
        'thresholds': {
            'minimum_pairs': int(args.minimum_pairs),
            'minimum_shared_corners': int(args.minimum_shared_corners),
            'maximum_rms_px': float(args.maximum_rms_px),
            'maximum_epipolar_p95_px': float(args.maximum_epipolar_p95_px),
            'baseline_tolerance_m': float(args.baseline_tolerance_mm) / 1000.0,
            'minimum_coverage': float(args.minimum_coverage),
        },
    }


def format_capture_line(status: dict) -> str:
    cov = status.get('coverage') or {}
    captures = status.get('captures') or []
    last = captures[-1] if captures else {}
    verdict = 'ACCEPT' if last.get('accepted') else 'RETAKE'
    corners = last.get('common_corners', 0)
    left_q = (last.get('quality') or {}).get('left') or {}
    sharp = left_q.get('sharpness')
    sharp_text = f'{sharp:.0f}' if isinstance(sharp, (int, float)) else '-'
    outer_l = len(cov.get('outer_boxes_left') or ())
    outer_r = len(cov.get('outer_boxes_right') or ())
    max_r = max(float(cov.get('max_radius_left') or 0.0), float(cov.get('max_radius_right') or 0.0)) * 100.0
    bands = ','.join(cov.get('size_bands') or ()) or '-'
    reasons = '; '.join(last.get('reasons') or ())
    line = (
        f"{verdict} {status.get('accepted_pairs', 0)}/{status.get('required_pairs', 0)} "
        f"cells={cov.get('occupied_cells', 0)}/{cov.get('total_cells', 9)} "
        f"bands=[{bands}] outer={outer_l}/{outer_r}of8 maxR={max_r:.0f}% "
        f"corners={corners} sharp={sharp_text}"
    )
    return f'{line} | {reasons}' if reasons else line


def calibrate_dispatch(args, root: Path, *, run=subprocess.run, input_fn=input, out=sys.stdout) -> dict:
    mutating = args.operation in ('create', 'capture', 'solve', 'activate', 'rollback', 'run')
    if mutating and root == Path('/') and os.geteuid() != 0:
        raise ValueError('run calibration commands with sudo')
    state_root = str(root / 'var/lib/nuvo-depth')
    request_root = str(root / 'run/nuvo-depth/calibration/requests')
    tool = _calibration_tool_path(root, getattr(args, 'calibration_binary', None))
    if args.operation == 'create':
        config = _build_calibration_config(root, args, run=run)
        return _run_calibration(tool, ['web-create', '--state-root', state_root,
                                       '--configuration-json', json.dumps(config, separators=(',', ':'))],
                                timeout=30, run=run)
    if args.operation == 'status':
        session = _validate_session_id(args.session)
        return _run_calibration(tool, ['web-status', '--state-root', state_root, '--session', session],
                                timeout=15, run=run)
    if args.operation == 'capture':
        session = _validate_session_id(args.session)
        capture_id = args.capture_id or f'cap_{time.time_ns()}'
        if not CAPTURE_ID.fullmatch(capture_id):
            raise ValueError('unsafe capture id')
        return _run_calibration(tool, ['web-capture', '--state-root', state_root, '--session', session,
                                       '--capture', capture_id, '--wait-seconds', str(args.wait_seconds),
                                       '--request-root', request_root],
                                timeout=max(30, int(args.wait_seconds) + 20), run=run)
    if args.operation == 'solve':
        session = _validate_session_id(args.session)
        return _run_calibration(tool, ['web-solve', '--state-root', state_root, '--session', session],
                                timeout=420, run=run)
    if args.operation == 'activate':
        session = _validate_session_id(args.session)
        cmd = ['web-activate', '--state-root', state_root, '--session', session]
        if not args.no_restart:
            cmd.append('--restart-depth-service')
        return _run_calibration(tool, cmd, timeout=300, run=run)
    if args.operation == 'rollback':
        cmd = ['web-rollback', '--state-root', state_root]
        if not args.no_restart:
            cmd.append('--restart-depth-service')
        return _run_calibration(tool, cmd, timeout=300, run=run)
    if args.operation == 'run':
        import nuvo_calibration_control as calibration_control
        ready = calibration_control.readiness(root, run)
        if ready.get('camera_service', {}).get('status') != 'running':
            raise RuntimeError(
                'depthd is not running; start it first (for an uncalibrated unit, run '
                'depthd --uncalibrated-raw-only --run or enable preview briefly before capturing)'
            )
        config = _build_calibration_config(root, args, run=run)
        status = _run_calibration(tool, ['web-create', '--state-root', state_root,
                                         '--configuration-json', json.dumps(config, separators=(',', ':'))],
                                  timeout=30, run=run)
        session = _validate_session_id(status['session_id'])
        print(f'Created calibration session {session}. Press Enter to capture, "s" to solve, "q" to quit.',
              file=out, flush=True)
        index = 1
        while True:
            answer = input_fn('> ').strip().lower()
            if answer == 'q':
                return status
            if answer == 's':
                break
            if answer != '':
                print('Enter=capture, s=solve, q=quit', file=out, flush=True)
                continue
            capture_id = f'cap_{index:03d}'
            index += 1
            status = _run_calibration(tool, ['web-capture', '--state-root', state_root, '--session', session,
                                             '--capture', capture_id, '--wait-seconds', str(args.wait_seconds),
                                             '--request-root', request_root],
                                      timeout=max(30, int(args.wait_seconds) + 20), run=run)
            print(format_capture_line(status), file=out, flush=True)
        print(f'Solving session {session} (may take several minutes on Pi 5)...', file=out, flush=True)
        status = _run_calibration(tool, ['web-solve', '--state-root', state_root, '--session', session],
                                  timeout=420, run=run)
        validation = status.get('validation') or {}
        print(json.dumps({'state': status.get('state'), 'bundle_id': status.get('bundle_id'),
                          'validation': validation}, sort_keys=True, indent=2), file=out, flush=True)
        if status.get('state') != 'passed':
            return status
        confirm = input_fn('Activate this calibration bundle and restart depthd? [y/N]: ').strip().lower()
        if confirm in ('y', 'yes'):
            status = _run_calibration(tool, ['web-activate', '--state-root', state_root, '--session', session,
                                             '--restart-depth-service'], timeout=300, run=run)
            print(f"Activated bundle {status.get('bundle_id')}.", file=out, flush=True)
        return status
    raise ValueError(f'unknown calibrate operation: {args.operation}')


def _add_calibration_target_args(parser):
    parser.add_argument('--baseline-m', type=float, required=True, help='Measured physical baseline in metres')
    parser.add_argument('--squares-x', type=int, default=13)
    parser.add_argument('--squares-y', type=int, default=9)
    parser.add_argument('--square-mm', type=float, default=34.0)
    parser.add_argument('--marker-mm', type=float, default=25.0)
    parser.add_argument('--dictionary', default='DICT_5X5_100')
    parser.add_argument('--minimum-pairs', type=int, default=30)
    parser.add_argument('--minimum-shared-corners', type=int, default=20)
    parser.add_argument('--maximum-rms-px', type=float, default=0.50)
    parser.add_argument('--maximum-epipolar-p95-px', type=float, default=0.50)
    parser.add_argument('--baseline-tolerance-mm', type=float, default=2.0)
    parser.add_argument('--minimum-coverage', type=float, default=0.65)


def cli_parser():
    parser = argparse.ArgumentParser(prog='nuvoctl', description=__doc__)
    parser.add_argument('--root', type=Path, default=Path('/'), help=argparse.SUPPRESS)
    commands = parser.add_subparsers(dest='command', required=True)
    import nuvo_diagnostics
    nuvo_diagnostics.add_command(commands)
    import nuvo_ros_environment
    nuvo_ros_environment.add_command(commands)
    import nuvo_calibration_control
    nuvo_calibration_control.add_commands(commands)
    calibrate = commands.add_parser(
        'calibrate',
        help='Headless ChArUco calibration session workflow (requires nuvo-depth-calibration)',
    ).add_subparsers(dest='operation', required=True)
    for op in ('create', 'run'):
        sub = calibrate.add_parser(op)
        _add_calibration_target_args(sub)
        if op == 'run':
            sub.add_argument('--wait-seconds', type=float, default=8.0)
        sub.add_argument('--json', action='store_true')
        sub.add_argument('--calibration-binary', help=argparse.SUPPRESS)
    for op in ('status', 'solve', 'activate'):
        sub = calibrate.add_parser(op)
        sub.add_argument('--session', required=True)
        if op == 'activate':
            sub.add_argument('--no-restart', action='store_true')
        sub.add_argument('--json', action='store_true')
        sub.add_argument('--calibration-binary', help=argparse.SUPPRESS)
    cap = calibrate.add_parser('capture')
    cap.add_argument('--session', required=True)
    cap.add_argument('--capture-id')
    cap.add_argument('--wait-seconds', type=float, default=8.0)
    cap.add_argument('--json', action='store_true')
    cap.add_argument('--calibration-binary', help=argparse.SUPPRESS)
    rb = calibrate.add_parser('rollback')
    rb.add_argument('--no-restart', action='store_true')
    rb.add_argument('--json', action='store_true')
    rb.add_argument('--calibration-binary', help=argparse.SUPPRESS)
    commands.add_parser('configure', help='Guided exposure and stereo configuration')
    profile = commands.add_parser('profile', help='Inspect or apply named matcher profiles').add_subparsers(dest='operation', required=True)
    profile.add_parser('list')
    profile_show = profile.add_parser('show')
    profile_show.add_argument('name', nargs='?')
    profile_set = profile.add_parser('set')
    profile_set.add_argument('name')
    config = commands.add_parser('config').add_subparsers(dest='operation', required=True)
    config.add_parser('show')
    config.add_parser('validate')
    change = config.add_parser('set')
    change.add_argument('key'); change.add_argument('value')
    status = commands.add_parser('status'); status.add_argument('--json', action='store_true')
    for name in ('start', 'stop', 'restart'): commands.add_parser(name)
    depth = commands.add_parser('depth').add_subparsers(dest='operation', required=True)
    for operation in ('capture', 'stream'):
        output = depth.add_parser(operation)
        output.add_argument('--frames', type=int, default=1 if operation == 'capture' else 0)
        output.add_argument('--hz', type=float, default=10.0, help='Requested rate; actual throughput depends on matcher settings')
        output.add_argument('--timeout-seconds', type=int, default=10)
        output.add_argument('--format', choices=('f32', 'nuv'), default='f32' if operation == 'capture' else 'nuv')
        output.add_argument('--output', default='depth.f32' if operation == 'capture' else '-')
        output.add_argument('--socket', default='/run/nuvo-depth/data.sock')
        output.add_argument('--reader', default='/usr/lib/nuvo-depth/nuvo-depth-read', help=argparse.SUPPRESS)
    return parser


def main(argv=None):
    if (argv or sys.argv[1:])[:1] == ['install']:
        return install_main((argv or sys.argv[1:])[1:])
    args = cli_parser().parse_args(argv)
    root = args.root
    if args.command == 'diagnostics':
        import nuvo_diagnostics
        return nuvo_diagnostics.dispatch(args,root,'minimal')
    if args.command == 'ros':
        import nuvo_ros_environment
        print(json.dumps(nuvo_ros_environment.environment(root), sort_keys=True, indent=2))
        return
    if args.command == 'depth': return depth_output(args)
    if args.command == 'calibrate':
        result = calibrate_dispatch(args, root)
        if args.operation == 'capture' and not args.json:
            print(format_capture_line(result))
            return
        if args.operation != 'run' or args.json:
            print(json.dumps(result, sort_keys=True, indent=2, allow_nan=False))
        return
    if args.command in ('start', 'stop', 'restart'):
        subprocess.run(['systemctl', args.command, SERVICE], check=True)
        return
    if args.command == 'configure': result = configure(root)
    elif args.command == 'profile':
        if args.operation == 'list': result = admin.list_depth_profiles(root)
        elif args.operation == 'show': result = admin.show_depth_profile(root, args.name)
        else: result = set_profile(root, args.name)
    elif args.command in ('status', 'calibration'):
        import nuvo_calibration_control as calibration_control
        result = calibration_control.status(root) if args.command == 'status' else calibration_control.dispatch(args,root)
    elif args.operation == 'set': result = set_value(root, args.key, args.value)
    else:
        controls = configuration(root)
        admin.validate_stereo(controls['stereo']); admin.validate_exposure(controls['exposure'])
        effective = subprocess.check_output(['depthd', '--dump-effective-config', str(root/'etc/nuvo-depth/daemon.yaml')], text=True)
        result = {'controls': controls, 'daemon': json.loads(effective)}
    print(json.dumps(result, sort_keys=True, indent=2, allow_nan=False))


def install_preflight(root: Path, run=subprocess.run, *, kernel=None, allow_untested_platform=False) -> dict:
    if not admin.device_model(root).startswith('Raspberry Pi 5'):
        raise ValueError('minimal capture requires a Raspberry Pi 5')
    values = dict(line.split('=', 1) for line in (root/'etc/os-release').read_text().splitlines() if '=' in line)
    codename = values.get('VERSION_CODENAME', '').strip('"') or 'unknown'
    if codename != 'trixie':
        if not allow_untested_platform:
            raise ValueError('use Raspberry Pi OS Lite 64-bit Trixie (or pass --allow-untested-platform)')
        print(f'WARNING: OS codename {codename!r} is outside the qualified cohort (--allow-untested-platform)', file=sys.stderr)
    arch = run(['dpkg', '--print-architecture'], check=True, capture_output=True, text=True).stdout.strip()
    if arch != 'arm64': raise ValueError('arm64 userspace is required')
    conflicts = []
    for package in CONFLICTS:
        result = run(['dpkg-query', '-W', '-f=${db:Status-Status}', package], capture_output=True, text=True)
        if result.returncode == 0 and result.stdout.strip() == 'installed': conflicts.append(package)
    if conflicts: raise ValueError('minimal and full installations are exclusive; existing packages: '+', '.join(conflicts))
    if run(['dpkg', '--audit'], check=True, capture_output=True, text=True).stdout.strip():
        raise ValueError('repair the interrupted dpkg transaction before installing')
    return {'architecture': arch, 'kernel': kernel or platform.release(), 'codename': codename,
            'untested_platform': bool(allow_untested_platform)}


def install_main(argv=None):
    import nuvo_release as release
    parser = argparse.ArgumentParser(description='Install the minimal raw-depth Pi runtime; existing SSH/network configuration is retained.')
    parser.add_argument('--bundle', type=Path, help='Extracted signed minimal bundle')
    parser.add_argument('--package', type=Path, help='Local Actions artifact package (no release required)')
    parser.add_argument('--platform', type=Path, help='release-platform.json from the same Actions artifact')
    parser.add_argument('--repository', default=release.DEFAULT_REPOSITORY)
    parser.add_argument('--release')
    parser.add_argument('--public-key', type=Path)
    parser.add_argument('--dry-run', action='store_true')
    parser.add_argument('--allow-provisional-preview', action='store_true', help='Explicitly enable preview with unverified distance accuracy')
    parser.add_argument('--calibration-bundle', type=Path, help='Import an existing compatible per-unit calibration')
    parser.add_argument('--defer-capture', action='store_true', help='Leave capture disabled; overrides the fresh minimal preview default')
    parser.add_argument('--depth-profile', help='Optional matcher profile to apply (for example optimized_10hz; default balanced)')
    parser.add_argument('--allow-untested-platform', action='store_true', help='Allow installation on an untested OS codename or kernel')
    parser.add_argument('--reboot', action='store_true')
    args = parser.parse_args(argv)
    if sum(bool(value) for value in (args.allow_provisional_preview, args.calibration_bundle, args.defer_capture)) > 1:
        parser.error('choose one of --calibration-bundle, --allow-provisional-preview or --defer-capture')
    if args.package and (args.bundle or not args.platform): parser.error('--package requires --platform and cannot be combined with --bundle')
    selected_depth_profile = None
    if args.depth_profile:
        selected_depth_profile, _ = admin.depth_profile_controls(
            admin.load_depth_profiles(Path('/')), args.depth_profile
        )
    if not args.dry_run and os.geteuid() != 0: parser.error('run installation with sudo')
    with tempfile.TemporaryDirectory(prefix='nuvo-minimal-') as temporary:
        directory = Path(temporary)
        if args.package:
            package = args.package.resolve()
            fields = subprocess.check_output(['dpkg-deb', '-f', str(package), 'Package', 'Architecture', 'Version'], text=True)
            metadata = dict(line.split(': ', 1) for line in fields.strip().splitlines())
            if metadata.get('Package') != 'nuvo-depth-minimal' or metadata.get('Architecture') != 'arm64':
                raise ValueError('select the ARM64 nuvo-depth-minimal Actions artifact package')
            cohort = release.validate_platform(release.load_json(args.platform))
            packages = [package]
        else:
            key = args.public_key
            if key is None:
                key = directory/'release.pub'; key.write_text(release.DEFAULT_PUBLIC_KEY)
            manifest, packages = release.acquire_release(directory, key, args.repository, args.release, args.bundle, profile='minimal')
            if manifest.get('profile') != 'minimal': raise ValueError('select a minimal bundle')
            cohort = manifest['platform']
        state = install_preflight(Path('/'), allow_untested_platform=args.allow_untested_platform)
        if state['kernel'] not in cohort['kernels']:
            if not args.allow_untested_platform:
                raise ValueError('kernel is outside the artifact qualified cohort (pass --allow-untested-platform to override)')
            print(f"WARNING: kernel {state['kernel']!r} is outside the qualified cohort (--allow-untested-platform)", file=sys.stderr)
        # Validate the managed boot changes before touching installed packages.
        preparation = admin.platform_prepare(Path('/'), False)
        old = subprocess.run(['dpkg-query', '-W', '-f=${Version}', 'nuvo-depth-minimal'], capture_output=True, text=True)
        args.existing_installation = old.returncode == 0 and bool(old.stdout.strip())
        version = subprocess.check_output(['dpkg-deb', '-f', str(packages[0]), 'Version'], text=True).strip()
        if args.existing_installation and subprocess.run(['dpkg', '--compare-versions', old.stdout.strip(), 'gt', version]).returncode == 0:
            raise ValueError('refusing an implicit package downgrade')
        command = ['apt-get', '--no-install-recommends', '--no-remove', '--reinstall', 'install', *map(str, packages)]
        summary = {'profile': 'minimal', 'platform': state, 'packages': list(map(str, packages)), 'boot': preparation}
        if selected_depth_profile: summary['depth_profile'] = selected_depth_profile
        print(json.dumps(summary, indent=2), flush=True)
        if not args.dry_run: subprocess.run(['apt-get', 'update'], check=True)
        subprocess.run(['apt-get', '--simulate', *command[1:]], check=True)
        if args.dry_run: return
        # Serialize package/boot changes independently of the control-file lock.
        lock_path = Path('/var/lib/nuvo-depth-minimal-install.lock')
        import fcntl
        with lock_path.open('a') as install_lock:
            fcntl.flock(install_lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return apply_install(command, preparation, args)


def apply_install(command, preparation, args):
    install_preflight(Path('/'), allow_untested_platform=getattr(args, 'allow_untested_platform', False))
    environment = dict(os.environ, DEBIAN_FRONTEND='noninteractive')
    subprocess.run([*command[:1], '--yes', '-o', 'Dpkg::Options::=--force-confdef', '-o', 'Dpkg::Options::=--force-confold', *command[1:]], env=environment, check=True)
    if getattr(args, 'depth_profile', None):
        applied = set_profile(Path('/'), args.depth_profile)
        print(f"Applied depth profile: {applied['profile']} ({applied['label']})")
    preparation = admin.platform_prepare(Path('/'), True)
    subprocess.run(['depthd', '--check-config', '/etc/nuvo-depth/daemon.yaml'], check=True)
    subprocess.run(['systemctl', 'daemon-reload'], check=True)
    subprocess.run(['systemctl', 'enable', SERVICE], check=True)
    subprocess.run(['systemctl', 'enable', '--now', 'nuvo-depth-calibration-control.socket'], check=True)
    import nuvo_ros_environment
    import nuvo_calibration_control as calibration_control
    fresh_preview = not getattr(args, 'existing_installation', True) and not args.calibration_bundle and not getattr(args, 'defer_capture', False)
    enable_preview = args.allow_provisional_preview or fresh_preview
    print('Minimal defaults to provisional preview on a new installation; distance accuracy remains unverified. Upgrades preserve the existing capture policy. Import with --calibration-bundle or leave capture disabled with --defer-capture.')
    if getattr(args, 'defer_capture', False):
        calibration_control.preview(Path('/'), False)
    if preparation['reboot_required'] or not admin.platform_preflight(Path('/'))['ready']:
        if enable_preview:
            policy = calibration_control.CapturePolicy(Path('/'))
            policy.apply(calibration_control.preview_policy(Path('/'),True,policy.snapshot()))
            subprocess.run(['systemctl','daemon-reload'],check=True)
        if args.calibration_bundle:
            calibration_control.import_bundle(Path('/'),args.calibration_bundle,True)
            print('After reboot, import and verify: sudo nuvoctl calibration import '+str(args.calibration_bundle.resolve()))
        print('Camera boot configuration prepared; capture verification is pending. Reboot, reconnect over SSH, inspect sudo nuvoctl calibration status, then capture depth after enabling calibration or preview.')
        nuvo_ros_environment.print_install_hint()
        if args.reboot: subprocess.run(['systemctl', 'reboot'], check=True)
        return
    if args.calibration_bundle:
        calibration_control.import_bundle(Path('/'),args.calibration_bundle)
    elif enable_preview:
        calibration_control.preview(Path('/'),True)
    elif not (Path('/')/calibration_control.MARKER).is_file():
        ready = calibration_control.readiness()
        print(ready['label']+': '+ready['message']+' Next: '+ready['next_action'])
        nuvo_ros_environment.print_install_hint()
        return
    else:
        subprocess.run(['systemctl', 'restart', SERVICE], check=True)
    # Service readiness alone does not exercise the demand-driven matcher.
    subprocess.run(['/usr/lib/nuvo-depth/nuvo-depth-read', '--frames', '3', '--timeout-seconds', '30'], stdout=subprocess.DEVNULL, check=True)
    print('Minimal installation verified: three fresh raw depth frames. Configure with sudo nuvoctl configure.')
    ready = calibration_control.readiness()
    print(ready['label']+': '+ready['message']+' Next: '+ready['next_action'])
    nuvo_ros_environment.print_install_hint()


if __name__ == '__main__':
    try: main()
    except (ValueError, RuntimeError, OSError, subprocess.CalledProcessError) as error:
        print('nuvoctl: '+str(error), file=sys.stderr)
        raise SystemExit(2)
    except KeyboardInterrupt:
        raise SystemExit(130)
