"""Exercise the production Flatpak validator and SDK fallback with real binaries."""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import linux_flatpak
import linux_hook
import linux_install


def reject(app, root, client, proxy, expected):
    try:
        linux_flatpak.validate(app, root, client, proxy)
    except ValueError as error:
        if expected not in str(error):
            raise AssertionError(f"Expected {expected!r}, got {error}") from error
        print(f"PASS: real Flatpak loader rejected {expected}")
    else:
        raise AssertionError(f"Runtime unexpectedly accepted {expected}")


def main():
    app = sys.argv[1]
    root = linux_install.ROOT
    client = root / "build/abi-client"
    original = client / linux_hook.LIBRARY
    before = hashlib.sha256(original.read_bytes()).hexdigest()
    proxy = root / "build/libaurora-sdl.so"
    fixture = root / "build/sqrtf-fixture.so"
    env = os.environ.copy()
    mode = env["AU_DLSS"]
    assert mode in ("0", "1")

    # Reproduce the exact versioned-symbol failure on the actual runtime.
    reject(app, root, client, fixture, "GLIBC_2.43")
    host_symbols = subprocess.check_output(["objdump", "-T", str(proxy)], text=True)
    print("Host proxy GLIBC requirements:")
    print("\n".join(line for line in host_symbols.splitlines() if "GLIBC_2.43" in line))
    if "GLIBC_2.43" in host_symbols:
        reject(app, root, client, proxy, "GLIBC_2.43")
    else:
        # A compiler may inline sqrtf. In that case exercise the fallback with the
        # exact bad binary rather than falsely claim this particular build failed.
        print("Host proxy does not import GLIBC_2.43; using exact sqrtf fixture for fallback.")
        shutil.copy2(fixture, proxy)

    # This is the real production fallback: real flatpak run --devel, real build.sh,
    # then real runtime loader validation, with GPU capability already selected.
    linux_flatpak.ensure_compatible(app, root, client, proxy, env)
    assert linux_hook.MARKER in proxy.read_bytes()
    for artifact in (proxy, root / "build/libaurora.so"):
        assert (linux_hook.DLSS_MARKER in artifact.read_bytes()) == (mode == "1")
        symbols = subprocess.check_output(["objdump", "-T", str(artifact)], text=True)
        assert "GLIBC_2.43" not in symbols, f"New GLIBC requirement in {artifact}"
    assert hashlib.sha256(original.read_bytes()).hexdigest() == before
    assert not (client / linux_hook.BACKUP).exists()

    # Installer integration: run the cached build through the real runtime validator,
    # and verify it does not need another SDK build. GPU detection is mocked only
    # because the CI runner has no NVIDIA GPU.
    with patch.object(linux_install, "APP_ID", app), \
            patch.object(linux_install.linux_dlss, "configure", return_value=mode == "1"), \
            patch.object(linux_flatpak, "build_with_sdk", side_effect=AssertionError("unnecessary rebuild")):
        assert linux_install.build_proxy(False, "flatpak", client) == proxy
    assert hashlib.sha256(original.read_bytes()).hexdigest() == before
    print(f"PASS: real GNOME 49 runtime, SDK rebuild, cached installer validation, DLSS={mode}")


if __name__ == "__main__":
    main()
