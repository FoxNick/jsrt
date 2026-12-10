#!/usr/bin/env bash
# Android arm64-v8a native VM product build + test harness. MIT.
#
# Builds the LINUX_AARCH64 native VM backend with the Android NDK Clang
# toolchain, statically verifies the produced ELF is an AArch64 Android
# executable, and -- when an Android device/emulator is reachable via adb --
# pushes the built binaries and runs a smoke test on-device. Host-only runs
# (no adb device) still perform the full compile + ABI/backend verification.
#
# Usage:
#   bash vm/tools/arm64/build/product-android.sh [build-dir] [install-prefix]
#
# Environment:
#   ANDROID_NDK_HOME     NDK root (auto-detected from common locations if unset)
#   ANDROID_API          Minimum API level (default 24)
#   QJS_BUILD_JOBS       Parallel build jobs (default 4)
#   QJS_TOOLCHAIN_FILE   Override the CMake toolchain file
#   QJS_ADB_SERIAL       adb serial to target a specific device/emulator
set -euo pipefail

task_root=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
task_repo=$(dirname -- "$task_root")
task_build=$(realpath -m -- "${1:-$task_repo/build/android-arm64-native}")
task_prefix=$(realpath -m -- "${2:-$task_build/install}")
task_api="${ANDROID_API:-24}"
task_jobs="${QJS_BUILD_JOBS:-4}"

# 1. Locate the Android NDK.
task_ndk="${ANDROID_NDK_HOME:-}"
if [[ -z "$task_ndk" || ! -d "$task_ndk" ]]; then
    for candidate in \
        "${ANDROID_HOME:-}/ndk"/* \
        "${ANDROID_SDK_ROOT:-}/ndk"/* \
        /opt/android-ndk* \
        /tmp/ndk/android-ndk-*; do
        if [[ -d "$candidate" && -x "$candidate"/ndk-build ]]; then
            task_ndk="$candidate"
            break
        fi
    done
fi
if [[ -z "$task_ndk" || ! -d "$task_ndk" ]]; then
    printf '%s\n' \
        'Android NDK not found. Set ANDROID_NDK_HOME to the NDK root.' \
        'Auto-detected: $ANDROID_HOME/ndk/*, $ANDROID_SDK_ROOT/ndk/*, /opt/android-ndk*, /tmp/ndk/android-ndk-*' >&2
    exit 2
fi
printf 'Using Android NDK: %s\n' "$task_ndk"

# 2. Locate the toolchain file.
task_tc="${QJS_TOOLCHAIN_FILE:-$task_root/cmake/arm64/toolchains/android-aarch64-clang.cmake}"
if [[ ! -f "$task_tc" ]]; then
    printf 'Toolchain file not found: %s\n' "$task_tc" >&2
    exit 2
fi

# 3. Configure + build. ANDROID_NDK_HOME is consumed by the toolchain file.
export ANDROID_NDK_HOME="$task_ndk"
task_args=(-S "$task_root" -B "$task_build" -G Ninja
    -DCMAKE_BUILD_TYPE=Release
    -DQJS_FRAME_BACKEND=LINUX_AARCH64
    -DCMAKE_TOOLCHAIN_FILE="$task_tc"
    -DQJS_ANDROID_API="$task_api"
    -DQJS_FRAME_BUILD_TESTS=OFF
    -DQJS_BUILD_LIBC=ON
    -DQJS_BACKPORT_CONTEXT_OOM=ON
    -DQJS_BACKPORT_MAP_POINTER_HASH=ON
    -DQJS_PROPERTY_IC=ON
    -DQJS_BACKPORT_PORTABLE_REGEXP=ON
    -DQJS_AARCH64_VM_INSTRUMENT=OFF
    -DCMAKE_INSTALL_PREFIX="$task_prefix")
cmake "${task_args[@]}"
cmake --build "$task_build" --parallel "$task_jobs"

# 4. Verify the effective backend is the native ARM64 backend.
python3 - "$task_build/interpreter-backend.json" << 'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    d = json.load(f)
eff = d.get("effective")
if eff != "LINUX_AARCH64":
    raise SystemExit(f"Expected LINUX_AARCH64 backend, got {eff!r}")
print("Verified effective backend:", eff)
PY

# 5. Statically verify the produced qjs is an AArch64 Android ELF.
python3 - "$task_build/qjs" << 'PY'
import struct, sys
path = sys.argv[1]
with open(path, "rb") as f:
    hdr = f.read(20)
if len(hdr) < 20 or hdr[:4] != b"\x7fELF" or hdr[4] != 2 or hdr[5] != 1:
    raise SystemExit(f"Not a little-endian ELF64: {path}")
machine = struct.unpack_from("<H", hdr, 18)[0]
if machine != 183:  # EM_AARCH64
    raise SystemExit(f"Expected EM_AARCH64 (183), got {machine}")
print(f"Verified AArch64 ELF: {path}")
PY

# 6. Run on-device smoke test when adb is available and a device is connected.
task_adb=$(command -v adb || true)
task_device=""
if [[ -n "$task_adb" ]]; then
    if [[ -n "${QJS_ADB_SERIAL:-}" ]]; then
        task_device="$QJS_ADB_SERIAL"
    else
        task_device=$("$task_adb" get-state 2> /dev/null > /dev/null &&
            "$task_adb" devices 2> /dev/null | awk 'NR>1 && $2=="device" {print $1; exit}' || true)
    fi
fi

if [[ -n "$task_device" ]]; then
    printf 'Running on-device smoke test via adb device %s\n' "$task_device"
    task_remote=/data/local/tmp/qjs-turbo-arm64
    "$task_adb" -s "$task_device" shell "mkdir -p $task_remote"
    for bin in qjs qjsc api-test; do
        if [[ -f "$task_build/$bin" ]]; then
            "$task_adb" -s "$task_device" push "$task_build/$bin" "$task_remote/$bin" > /dev/null
            "$task_adb" -s "$task_device" shell "chmod +x $task_remote/$bin"
        fi
    done
    "$task_adb" -s "$task_device" shell "printf 'print(\\\"ANDROID_SMOKE_OK\\\")' > $task_remote/smoke.js"
    "$task_adb" -s "$task_device" shell "LD_LIBRARY_PATH=$task_remote $task_remote/qjs $task_remote/smoke.js"
    printf '%s\n' 'Android on-device smoke test passed.'
else
    printf '%s\n' \
        'No adb device detected: skipped on-device smoke test.' \
        'Compile + backend + AArch64 ELF verification completed on host.'
fi

cmake --install "$task_build"
printf '%s\n' "Android arm64 build/verification finished: $task_prefix"
