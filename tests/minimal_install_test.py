"""Minimal installer conflict handling and signed profile separation."""
import copy
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'tools'))
import nuvo_minimal_cli as cli
import nuvo_release as release
import build_install_release as builder


class PreflightTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(); self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        (self.root/'proc/device-tree').mkdir(parents=True)
        (self.root/'proc/device-tree/model').write_bytes(b'Raspberry Pi 5 Model B\x00')
        (self.root/'etc').mkdir(); (self.root/'etc/os-release').write_text('ID=debian\nVERSION_CODENAME=trixie\n')
        self.calls = []

    def runner(self, args, **kwargs):
        self.calls.append(args)
        return subprocess.CompletedProcess(args, 0, 'arm64\n' if args == ['dpkg','--print-architecture'] else '')

    def test_preflight_requires_no_network_manager_or_wifi_tools(self):
        self.assertEqual(cli.install_preflight(self.root, self.runner, kernel='fixture')['kernel'], 'fixture')
        self.assertTrue(all(args[0] in ('dpkg', 'dpkg-query') for args in self.calls))

    def test_existing_full_install_is_rejected_before_mutation(self):
        def installed(args, **kwargs):
            if args[-1] == 'nuvo-depth-core': return subprocess.CompletedProcess(args, 0, 'installed')
            return self.runner(args, **kwargs)
        with self.assertRaisesRegex(ValueError, 'exclusive'):
            cli.install_preflight(self.root, installed)
        self.assertNotIn('nuvo-depth-calibration', cli.CONFLICTS)

    def test_allow_untested_platform_permits_non_trixie_but_keeps_arch_and_board(self):
        (self.root/'etc/os-release').write_text('ID=debian\nVERSION_CODENAME=forky\n')
        with self.assertRaisesRegex(ValueError, 'allow-untested-platform'):
            cli.install_preflight(self.root, self.runner)
        result = cli.install_preflight(self.root, self.runner, kernel='6.12.99-custom', allow_untested_platform=True)
        self.assertEqual(result['codename'], 'forky')
        self.assertTrue(result['untested_platform'])
        armhf = lambda args, **kw: subprocess.CompletedProcess(args, 0, 'armhf\n' if args == ['dpkg', '--print-architecture'] else '')
        with self.assertRaisesRegex(ValueError, 'arm64'):
            cli.install_preflight(self.root, armhf, allow_untested_platform=True)

    def test_minimal_bootstrap_syntax_and_package_flag_handling(self):
        script = (ROOT / 'install-nuvo-depth-minimal.sh').read_text(encoding='utf-8')
        if shutil.which('bash'):
            subprocess.run(['bash', '-n', str(ROOT / 'install-nuvo-depth-minimal.sh')], check=True)
        self.assertIn('--package|--platform|--depth-profile)', script)
        self.assertIn('--depth-profile NAME', script)
        self.assertIn('--allow-untested-platform', script)

    def test_existing_disabled_capture_gets_control_socket_without_policy_change(self):
        import nuvo_calibration_control as calibration
        import nuvo_ros_environment as ros
        args = SimpleNamespace(existing_installation=True, calibration_bundle=None, defer_capture=False,
                               allow_provisional_preview=False, reboot=False)
        with mock.patch.object(cli, 'install_preflight'), \
             mock.patch.object(cli.admin, 'platform_prepare', return_value={'reboot_required': True}), \
             mock.patch.object(cli.subprocess, 'run') as run, \
             mock.patch.object(calibration, 'preview') as preview, \
             mock.patch.object(calibration, 'import_bundle') as load, \
             mock.patch.object(ros, 'print_install_hint'):
            cli.apply_install(['apt-get', 'install', 'fixture.deb'], {}, args)
        preview.assert_not_called(); load.assert_not_called()
        run.assert_any_call(['systemctl', 'enable', '--now', 'nuvo-depth-calibration-control.socket'], check=True)
        self.assertFalse(any(call.args[0][:2] in (['systemctl', 'restart'], ['systemctl', 'start'])
                             for call in run.call_args_list))

    def test_optional_depth_profile_is_applied_only_when_requested(self):
        import nuvo_calibration_control as calibration
        import nuvo_ros_environment as ros
        args_default = SimpleNamespace(existing_installation=True, calibration_bundle=None, defer_capture=False,
                                       allow_provisional_preview=False, reboot=False, depth_profile=None)
        args_robot = SimpleNamespace(existing_installation=True, calibration_bundle=None, defer_capture=False,
                                     allow_provisional_preview=False, reboot=False, depth_profile='optimized_10hz')
        with mock.patch.object(cli, 'install_preflight'), \
             mock.patch.object(cli.admin, 'platform_prepare', return_value={'reboot_required': True}), \
             mock.patch.object(cli.subprocess, 'run'), \
             mock.patch.object(calibration, 'preview'), \
             mock.patch.object(calibration, 'import_bundle'), \
             mock.patch.object(ros, 'print_install_hint'), \
             mock.patch.object(cli, 'set_profile', return_value={'profile': 'optimized_10hz', 'label': 'Optimized 10 Hz'}) as set_prof:
            cli.apply_install(['apt-get', 'install', 'fixture.deb'], {}, args_default)
            set_prof.assert_not_called()
            cli.apply_install(['apt-get', 'install', 'fixture.deb'], {}, args_robot)
            set_prof.assert_called_once_with(Path('/'), 'optimized_10hz')


@unittest.skipUnless(shutil.which('dpkg-deb') and shutil.which('openssl'), 'Debian fixture tools required')
class SignedMinimalTest(unittest.TestCase):
    def test_signed_minimal_bundle_and_appliance_contract_remain_separate(self):
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory); packages = base/'packages'; packages.mkdir()
            tree = base/'package/DEBIAN'; tree.mkdir(parents=True)
            (tree/'control').write_text('Package: nuvo-depth-minimal\nVersion: 1.2.3\nArchitecture: arm64\nMaintainer: Test <test@example.com>\nDescription: fixture\n')
            subprocess.run(['dpkg-deb', '--build', '--root-owner-group', str(tree.parent), str(packages/'minimal.deb')], check=True, capture_output=True)
            key = base/'key'
            subprocess.run(['openssl', 'genpkey', '-algorithm', 'ED25519', '-out', str(key)], check=True, capture_output=True)
            platform = release.load_json(ROOT/'deployment/release-platform.json')
            assets = base/'assets'
            manifest = builder.build(ROOT, packages, assets, 'test/nuvo', 'v1.2.3', '1.2.3', platform, key, profile='minimal')
            self.assertEqual(manifest['profile'], 'minimal')
            with zipfile.ZipFile(assets/'nuvo-install.pyz') as archive:
                self.assertNotIn('nuvo_setup.py', archive.namelist())
                self.assertIn('nuvo_minimal_cli.py', archive.namelist())
                self.assertIn('depth-profiles.json', archive.namelist())
            help_text = subprocess.check_output([sys.executable, str(assets/'nuvo-install.pyz'), '--help'], text=True)
            self.assertIn('--package', help_text); self.assertIn('--depth-profile', help_text); self.assertNotIn('--factory', help_text)
            _, files = release.acquire_release(base, assets/'release.pub', bundle=assets, profile='minimal')
            self.assertEqual(len(files), 1)
            with self.assertRaisesRegex(ValueError, 'profile'):
                release.acquire_release(base, assets/'release.pub', bundle=assets)
            mixed = copy.deepcopy(manifest); mixed.pop('profile')
            with self.assertRaises(ValueError): release.validate_manifest(mixed)
            publication = base/'publication'
            builder.publish_bundle(assets, publication, key)
            self.assertEqual({p.name for p in publication.iterdir()}, {
                release.MINIMAL_BUNDLE_NAME, release.MINIMAL_BUNDLE_NAME+'.sig', 'install-nuvo-depth-minimal.sh'})
            # A shared release can carry both profiles without mixing package
            # cohorts, installers or download names, even from one input directory.
            for package in sorted(release.RUNTIME_PACKAGES):
                (tree/'control').write_text(f'Package: {package}\nVersion: 1.2.3\nArchitecture: arm64\nMaintainer: Test <test@example.com>\nDescription: fixture\n')
                subprocess.run(['dpkg-deb', '--build', '--root-owner-group', str(tree.parent), str(packages/(package+'.deb'))], check=True, capture_output=True)
            full = base/'full'
            full_manifest = builder.build(ROOT, packages, full, 'test/nuvo', 'v1.2.3', '1.2.3', platform, key)
            self.assertEqual({f['package'] for f in full_manifest['files'] if 'package' in f}, release.RUNTIME_PACKAGES)
            full_downloads = base/'full-downloads'
            builder.publish_bundle(full, full_downloads, key)
            names = {p.name for p in publication.iterdir()} | {p.name for p in full_downloads.iterdir()}
            self.assertEqual(len(names), 6)
            for profile, folder, bundle, script in (
                ('appliance', full_downloads, release.BUNDLE_NAME, 'install-nuvo-depth.sh'),
                ('minimal', publication, release.MINIMAL_BUNDLE_NAME, 'install-nuvo-depth-minimal.sh'),
            ):
                release.verify_signature(folder/bundle, folder/(bundle+'.sig'), assets/'release.pub')
                unpacked = base/('unpacked-'+profile)
                release.unpack_bundle(folder/bundle, unpacked)
                cohort, files = release.acquire_release(base, assets/'release.pub', bundle=unpacked, profile=profile)
                self.assertEqual({f['package'] for f in cohort['files'] if 'package' in f}, release.PROFILE_PACKAGES[profile])
                self.assertEqual(len(files), len(release.PROFILE_PACKAGES[profile]))
                self.assertIn('DEFAULT_RELEASE="v1.2.3"', (folder/script).read_text())


if __name__ == '__main__': unittest.main()
