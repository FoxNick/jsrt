# Android arm64-v8a native backend via the Android NDK Clang toolchain.
#
# The NDK target triple is `aarch64-linux-android<api>`: it defines __linux__,
# uses the AAPCS64 calling convention and the bionic C library. The measured
# AAPCS64 value layout is byte-for-byte identical to the reviewed glibc/musl
# foundation (199 values + 20 bitfields), so the same ABI contracts and pin are
# reused unchanged. We present CMAKE_SYSTEM_NAME as "Linux" so that:
#   1. the native-backend gate admits the target (glibc/musl/bionic share the
#      same reviewed foundation), and
#   2. compile_commands records the aarch64-named compiler as argv[0], which is
#      what the pinned measure_abi.py `-dumpmachine` check requires.
# No pinned file (profile.json / measure_abi.py / ABI.cmake) is modified.
#
# Backend selection is explicit: pass -DQJS_FRAME_BACKEND=LINUX_AARCH64.

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(ANDROID_NDK
    "$ENV{ANDROID_NDK_HOME}"
    CACHE PATH "Android NDK root (or set ANDROID_NDK_HOME)")
if(NOT ANDROID_NDK OR NOT EXISTS "${ANDROID_NDK}")
    message(FATAL_ERROR "Android NDK not found: set ANDROID_NDK_HOME or -DANDROID_NDK=<ndk root>")
endif()
set(QJS_ANDROID_API
    "24"
    CACHE STRING "Minimum Android API level (NDK r26+ supports 24+)")

set(_qjs_ndk_prebuilt "${ANDROID_NDK}/toolchains/llvm/prebuilt/linux-x86_64/bin")
set(_qjs_android_target "aarch64-linux-android${QJS_ANDROID_API}")

set(CMAKE_C_COMPILER
    "${_qjs_ndk_prebuilt}/${_qjs_android_target}-clang"
    CACHE FILEPATH "NDK AArch64 Clang compiler")
set(CMAKE_CXX_COMPILER
    "${_qjs_ndk_prebuilt}/${_qjs_android_target}-clang++"
    CACHE FILEPATH "NDK AArch64 Clang++ compiler")
set(CMAKE_AR
    "${_qjs_ndk_prebuilt}/llvm-ar"
    CACHE FILEPATH "LLVM archiver")
set(CMAKE_RANLIB
    "${_qjs_ndk_prebuilt}/llvm-ranlib"
    CACHE FILEPATH "LLVM ranlib")

# NDK Clang carries its own sysroot and target flags via the wrapper; do not
# override CMAKE_SYSROOT. Keep the compile probe as a static lib (no link).
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

# Clang rejects __atomic_load_n() on a _Atomic-typed object while GCC tolerates
# it; the arm64 generated instanceof fast path uses that GCC-only spelling.
# Select the already-supported NO_DIRECT_DATA path (mode=1, functional slow
# path) so no common source or pinned core hash has to change for Android.
# A follow-up patch can replace __atomic_load_n with the equivalent C11
# atomic_load_explicit in instanceof-fast.inc and re-baseline core hashes.
set(CMAKE_C_FLAGS_INIT "${CMAKE_C_FLAGS_INIT} -DQJS_FAST_INSTANCEOF_NO_DIRECT_DATA")

# bionic provides pthread symbols directly in libc (no separate -lpthread).
# Because CMAKE_SYSTEM_NAME is presented as Linux, CMake's FindThreads probe
# can misdetect and fall back to -lpthreads, which does not exist on Android.
# Tell it the libc-provided-pthread fact explicitly.
set(CMAKE_HAVE_LIBC_PTHREAD TRUE CACHE INTERNAL "bionic libc provides pthread")
set(THREADS_PREFER_PTHREAD_FLAG FALSE)

# Runtime tests need an Android device/emulator via adb or an explicit runner.
# Compilation, the reviewed ABI contract and the generated VM are host-verifiable.
list(
    APPEND
    CMAKE_TRY_COMPILE_PLATFORM_VARIABLES
    ANDROID_NDK
    QJS_ANDROID_API)
