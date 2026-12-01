# Android ARM64 native VM backend

Status: **build-verified** (Android NDK r27d / Clang 18 / bionic, API 24–35).
Runtime CTest and benchmarks require an Android device or emulator and are not
covered by host CI. The PORTABLE backend remains fully supported on Android.

## Why this works without new ABI contracts

The NDK target triple is `aarch64-linux-android<api>`. It defines `__linux__`,
uses the AAPCS64 calling convention and the bionic C library. We measured the
full reviewed AArch64 foundation with `measure_abi.py` on both toolchains:

- Linux GCC 13.3 (`aarch64-linux-gnu`): 199 values + 20 bitfields
- Android NDK Clang 18 (`aarch64-linux-android24`): 199 values + 20 bitfields

All sizes, offsets, constants, alignments, bitfields and `compiler_features`
(ARMv8 / no BTI / no PAC / 8-byte pointers) are **byte-for-byte identical**.
Android therefore reuses the existing reviewed `linux-aarch64-aapcs64` ABI
profile and pin unchanged; no new contract and no re-review is required.

## What changed (minimal, iron-clad-rule safe)

| File | Change | Pinned? |
|---|---|---|
| `cmake/arm64/InterpreterOptions.cmake` | Gate now admits Clang 16+ in addition to GNU 13+ (backend-specific probe still enforces real AArch64 LE LP64, no BTI/PAC) | No |
| `cmake/arm64/toolchains/android-aarch64-clang.cmake` | New: NDK toolchain, presents as a Linux cross triple, bionic pthread fix, clang atomic workaround | No |

No pinned file was touched: `profile.json`, `measure_abi.py`, `ABI.cmake`, the
77 files carrying `/linux/` tokens, and every core-injection source are byte-for-byte
unchanged. The `linux-aarch64-aapcs64` platform label in generated receipts is
intentionally reused: it names the ABI, not the operating system.

Two toolchain-level adaptations are required and are documented in the toolchain
file itself:

1. **`-DQJS_FAST_INSTANCEOF_NO_DIRECT_DATA`**: Clang rejects `__atomic_load_n()`
   on a `_Atomic`-typed object (GCC tolerates it). The arm64 generated instanceof
   fast path uses that GCC-only spelling. The toolchain selects the existing
   supported slow path (`mode=1`) so no common source or core hash changes. A
   follow-up can replace it with the equivalent C11 `atomic_load_explicit()` and
   re-baseline core hashes.
2. **`CMAKE_HAVE_LIBC_PTHREAD=TRUE`**: bionic provides pthread in libc. Because
   the toolchain presents as Linux, `FindThreads` can misdetect and fall back to
   a nonexistent `-lpthreads`; the explicit fact prevents that.

## Build

```bash
export ANDROID_NDK_HOME=/path/to/android-ndk   # r26+ (tested: r27d)
cmake -S vm -B build/android-arm64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=vm/cmake/arm64/toolchains/android-aarch64-clang.cmake \
  -DQJS_FRAME_BACKEND=LINUX_AARCH64 \
  -DQJS_ANDROID_API=24
cmake --build build/android-arm64 -j
```

Result: `build/android-arm64/qjs` is an ELF64 AArch64 PIE linked against
`/system/bin/linker64`. Verify the backend was selected via
`build/android-arm64/interpreter-backend.json`
(`"effective":"LINUX_AARCH64"`, empty `fallback_reason`).

To lower the minimum API level or use a different NDK, set `QJS_ANDROID_API`
and `ANDROID_NDK_HOME` respectively.

## Verification performed

- `measure_abi.py` on PORTABLE Android core: `AARCH64_CORE_ABI_MEASURED 199
  values 20 bitfields`; `compiler_features={arm_arch:8,bti:0,pac:0,pointer_size:8}`;
  every ABI value identical to Linux GCC.
- Full native backend build: configure + C compilation + generated-VM C
  compilation + all `asm/arm64/linux/*.S` assembly + final link, `BUILD_RC=0`.
  Generated VM object and `libqjs.a` report ELF64 / AArch64 / little-endian.
- Feature gate across API levels 24, 28, 31, 34, 35: all default to
  `(8,0,0,8)`. Only an explicit `-mbranch-protection=standard` produces
  `(8,1,1,8)` and is rejected by the foundation (same as Linux).

## Limitations

- No host runtime: ELF is bionic-linked and cannot execute on Linux; runtime
  CTest/benchmarks need an Android device/emulator. Static ELF/ABI checks are
  host-verifiable.
- `check_vm.py` expects GNU `readelf --debug-dump=frames` syntax; use a GNU
  AArch64 `readelf` (not NDK `llvm-readelf`) on the host for static checks.
- PORTABLE backend on Android continues to receive all common overlays
  (realm isolation, regexp 16-bit captures, anchored-fast-path fix) unchanged.
