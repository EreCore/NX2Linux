#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
export DEVKITPRO="$PWD/opt/devkitpro"
export PATH="$DEVKITPRO/tools/bin:$DEVKITPRO/devkitA64/bin:$PATH"
# Static target uses no Switch 2 portlibs. Supply the SDK cross pkg-config wrapper.
mkdir -p "$DEVKITPRO/portlibs/switch2/bin"
ln -s ../../switch/bin/aarch64-none-elf-pkg-config "$DEVKITPRO/portlibs/switch2/bin/"
cmake -S . -B build-console -DNX2_TARGET=switch2 -DNX2_PROFILE=release -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/libounce/cmake/Switch2.cmake" -DNX2_MESA_SOFTPIPE_DIR="$1"
cmake --build build-console -j"${JOBS:-6}"
tools/check-release.sh build-console
