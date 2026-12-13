"""Build and validate the Linux proxy against the Flatpak execution environment."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

import linux_hook

# Use the runtime's loader, not the host's ldd or the SDK's loader.
LOADER_CHECK = """set -eu
for loader in /lib64/ld-linux-x86-64.so.2 /lib/x86_64-linux-gnu/ld-linux-x86-64.so.2 /usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2; do
    if [ -x "$loader" ]; then
        exec "$loader" --library-path "$1:$2${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" --list "$1/libSDL3.so"
    fi
done
echo "Flatpak runtime dynamic loader not found" >&2
exit 1
"""


def validate(app_id, root, client, proxy):
    """Resolve dependencies and symbol versions before touching the game files."""
    library = client / linux_hook.LIBRARY
    original = client / linux_hook.BACKUP if linux_hook.is_proxy(library) else library
    if not original.is_file():
        raise ValueError("Original SDL3 library is missing; repair Hytale first")
    with tempfile.TemporaryDirectory(prefix=".flatpak-abi-", dir=root / "build") as temporary:
        stage = Path(temporary)
        shutil.copy2(proxy, stage / "libSDL3.so")
        shutil.copy2(original, stage / linux_hook.BACKUP)
        result = subprocess.run(
            ["flatpak", "run", "--command=sh", "--env=LC_ALL=C",
             f"--filesystem={stage}:ro", f"--filesystem={client}:ro",
             app_id, "-c", LOADER_CHECK, "aurora-abi", str(stage), str(client)],
            capture_output=True, text=True, timeout=60)
    output = "\n".join((result.stdout, result.stderr)).strip()
    if result.returncode or re.search(r"\bnot found\b", output, re.I):
        raise ValueError(f"Flatpak cannot load the Aurora SDL3 proxy:\n{output}")
    print("Flatpak SDL3 dependency and symbol-version check passed.", flush=True)


def sdk_for(app_id):
    sdk = subprocess.run(["flatpak", "info", "--show-sdk", app_id],
                         capture_output=True, text=True, check=True).stdout.strip()
    if not sdk:
        raise ValueError("Flatpak did not report an SDK for Hytale")
    return sdk


def build_with_sdk(app_id, root, env):
    sdk = sdk_for(app_id)
    installed = subprocess.run(["flatpak", "info", sdk], capture_output=True, text=True)
    if installed.returncode:
        raise ValueError(f"Compatible Flatpak SDK is not installed: {sdk}. "
                         f"Install that SDK from your Flatpak remote and rerun ./install.sh --build. "
                         "No game files were changed by this attempt.")
    args = ["flatpak", "run", "--devel", "--command=bash",
            f"--filesystem={root}:rw", f"--env=AU_DLSS={env['AU_DLSS']}"]
    # Support explicit header locations without granting access to the whole host.
    for key in ("DLSS_SDK_DIR", "VULKAN_HEADERS_DIR"):
        if env.get(key):
            path = Path(env[key]).resolve()
            args.extend([f"--filesystem={path}:ro", f"--env={key}={path}"])
    print(f"Rebuilding Aurora with Flatpak SDK {sdk}.", flush=True)
    subprocess.run([*args, app_id, str(root / "build.sh")], check=True, timeout=300)


def ensure_compatible(app_id, root, client, proxy, env):
    try:
        validate(app_id, root, client, proxy)
    except ValueError as first:
        print(str(first), flush=True)
        build_with_sdk(app_id, root, env)
        validate(app_id, root, client, proxy)
