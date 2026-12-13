#!/usr/bin/env bash
# Real Flatpak application fixture, using the same runtime as the Hytale launcher.
# Only test files are installed; no game files, account or GPU are required.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$root"
app=org.example.AuroraABITest
stage=$(mktemp -d)
trap 'rm -rf -- "$stage"' EXIT
flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
flatpak install --user -y --noninteractive flathub org.gnome.Platform//49 org.gnome.Sdk//49
flatpak build-init "$stage/app" "$app" org.gnome.Sdk org.gnome.Platform 49
mkdir -p "$stage/app/files/bin"
printf '#!/bin/sh\nexit 0\n' > "$stage/app/files/bin/fixture"
chmod +x "$stage/app/files/bin/fixture"
flatpak build-finish --command=fixture "$stage/app"
flatpak build-export "$stage/repo" "$stage/app" 49
flatpak remote-add --user --no-gpg-verify aurora-fixture "$stage/repo"
flatpak install --user --noninteractive -y aurora-fixture "$app//49"
flatpak info --show-runtime "$app"
flatpak info --show-sdk "$app"
runtime_glibc=$(flatpak run --command=getconf "$app" GNU_LIBC_VERSION)
echo "Runtime: $runtime_glibc"
test "$runtime_glibc" = "glibc 2.42"
flatpak run --devel --command=sh "$app" -c 'getconf GNU_LIBC_VERSION; cc --version; pkg-config --modversion cairo'

# The newer glibc comes from Fedora 44, independent of the runner's host.
# Also compile an exact sqrtf reproducer so the test is not compiler-optimization dependent.
mkdir -p build
printf '#include <math.h>\nfloat aurora_abi_fixture(float x) { return sqrtf(x); }\n' > build/sqrtf-fixture.c
docker run --rm -v "$root:/src" -w /src \
  -e AU_DLSS -e "CI_UID=$(id -u)" -e "CI_GID=$(id -g)" fedora:44 bash -euxc '
    dnf -y install gcc glibc-devel binutils pkgconf-pkg-config cairo-devel
    test "$(getconf GNU_LIBC_VERSION)" = "glibc 2.43"
    cc -shared -fPIC -fno-builtin-sqrtf build/sqrtf-fixture.c -o build/sqrtf-fixture.so -lm
    objdump -T build/sqrtf-fixture.so | grep -E "GLIBC_2\.43.*sqrtf"
    bash build.sh
    chown -R "$CI_UID:$CI_GID" build
  '
# A minimal SDL dependency stands in for the proprietary original.
mkdir -p build/abi-client
printf 'void aurora_original_fixture(void) {}\n' | cc -x c -shared -fPIC - \
  -Wl,-soname,libSDL3.aurora-original.so -o build/abi-client/libSDL3.so
python3 tools/linux_test/flatpak_integration.py "$app"
