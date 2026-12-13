from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import linux_flatpak
import linux_hook
import linux_install


class FlatpakABITests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / "build").mkdir()
        self.client = self.root / "Client"
        self.client.mkdir()
        (self.client / linux_hook.LIBRARY).write_bytes(b"original")
        self.proxy = self.root / "build/libaurora-sdl.so"
        self.proxy.write_bytes(linux_hook.MARKER)
        self.app = "com.hypixel.HytaleLauncher"
        self.env = {"AU_DLSS": "1"}

    @patch.object(linux_flatpak.subprocess, "run")
    def test_runtime_check_rejects_glibc_243(self, run):
        run.return_value = subprocess.CompletedProcess([], 1, "", "libm.so.6: version 'GLIBC_2.43' not found")
        with self.assertRaisesRegex(ValueError, "GLIBC_2.43"):
            linux_flatpak.validate(self.app, self.root, self.client, self.proxy)
        self.assertEqual((self.client / linux_hook.LIBRARY).read_bytes(), b"original")
        self.assertNotIn("--devel", run.call_args.args[0])

    @patch.object(linux_flatpak.subprocess, "run")
    def test_missing_dependency_even_if_loader_returns_zero(self, run):
        run.return_value = subprocess.CompletedProcess([], 0, "libcairo.so.2 => not found", "")
        with self.assertRaisesRegex(ValueError, "libcairo"):
            linux_flatpak.validate(self.app, self.root, self.client, self.proxy)

    @patch.object(linux_flatpak.subprocess, "run")
    def test_installed_proxy_uses_original_backup(self, run):
        (self.client / linux_hook.LIBRARY).write_bytes(linux_hook.MARKER)
        (self.client / linux_hook.BACKUP).write_bytes(b"backup")
        def loader(args, **kwargs):
            stage = Path(args[-2])
            self.assertEqual((stage / linux_hook.BACKUP).read_bytes(), b"backup")
            self.assertEqual((stage / "libSDL3.so").read_bytes(), linux_hook.MARKER)
            return subprocess.CompletedProcess(args, 0, "libm.so.6 => /usr/lib/libm.so.6", "")
        run.side_effect = loader
        linux_flatpak.validate(self.app, self.root, self.client, self.proxy)

    @patch.object(linux_flatpak, "build_with_sdk")
    @patch.object(linux_flatpak, "validate")
    def test_compatible_host_build_does_not_need_sdk(self, validate, build):
        linux_flatpak.ensure_compatible(self.app, self.root, self.client, self.proxy, self.env)
        build.assert_not_called()
        validate.assert_called_once()

    @patch.object(linux_flatpak, "build_with_sdk")
    @patch.object(linux_flatpak, "validate", side_effect=[ValueError("GLIBC_2.43"), None])
    def test_incompatible_host_build_rebuilds_and_rechecks(self, validate, build):
        linux_flatpak.ensure_compatible(self.app, self.root, self.client, self.proxy, self.env)
        build.assert_called_once_with(self.app, self.root, self.env)
        self.assertEqual(validate.call_count, 2)

    @patch.object(linux_flatpak, "build_with_sdk")
    @patch.object(linux_flatpak, "validate", side_effect=ValueError("GLIBC_2.43"))
    def test_failed_sdk_build_validation_stops_install(self, validate, build):
        with self.assertRaisesRegex(ValueError, "GLIBC_2.43"):
            linux_flatpak.ensure_compatible(self.app, self.root, self.client, self.proxy, self.env)

    @patch.object(linux_flatpak.subprocess, "run")
    def test_missing_sdk_is_not_installed_automatically(self, run):
        run.side_effect = [subprocess.CompletedProcess([], 0, "org.gnome.Sdk/x86_64/49\n"),
                           subprocess.CompletedProcess([], 1)]
        with self.assertRaisesRegex(ValueError, "org.gnome.Sdk/x86_64/49"):
            linux_flatpak.build_with_sdk(self.app, self.root, self.env)
        self.assertEqual(run.call_count, 2)

    @patch.object(linux_flatpak.subprocess, "run")
    def test_sdk_build_preserves_dlss_choice(self, run):
        run.side_effect = [subprocess.CompletedProcess([], 0, "org.gnome.Sdk/x86_64/49\n"),
                           subprocess.CompletedProcess([], 0),
                           subprocess.CompletedProcess([], 0)]
        linux_flatpak.build_with_sdk(self.app, self.root, self.env)
        args = run.call_args.args[0]
        self.assertIn("--devel", args)
        self.assertIn("--env=AU_DLSS=1", args)
        self.assertEqual(args[-2:], [self.app, str(self.root / "build.sh")])

    @patch.object(linux_install.linux_hook, "install")
    @patch.object(linux_install, "prepare")
    @patch.object(linux_install, "build_proxy", side_effect=ValueError("GLIBC_2.43 not found"))
    @patch.object(linux_install.linux_hook, "require_stopped")
    @patch.object(linux_install, "validate_client")
    @patch.object(linux_install, "detect")
    def test_main_rejects_incompatible_proxy_before_game_changes(
            self, detect, valid, stopped, build, prepare, install):
        detect.return_value = (self.client, "flatpak")
        with patch.object(sys, "argv", ["install.sh", "--backend", "flatpak"]):
            with self.assertRaises(SystemExit) as error:
                linux_install.main()
        self.assertEqual(error.exception.code, 1)
        build.assert_called_once_with(False, "flatpak", self.client)
        prepare.assert_not_called()
        install.assert_not_called()
        self.assertEqual((self.client / linux_hook.LIBRARY).read_bytes(), b"original")


if __name__ == "__main__":
    unittest.main()
