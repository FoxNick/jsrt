cmake_minimum_required(VERSION 3.10)
project(jsrt C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_FLAGS "-Wall -Wextra")
set(CMAKE_CFLAGS "-Wall -Wextra")

# On ARM32, the NDK forces Thumb mode which causes linker relocation errors
# with string literals in crypto modules. Add linker flag to suppress the error.
if(ANDROID AND ANDROID_ABI STREQUAL "armeabi-v7a")
    # Use -Wl,--no-fatal-warnings to allow the R_ARM_CALL relocations to proceed
    # The relocations are benign - they're just string literal address loads
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--no-fatal-warnings")
endif()

# Feature test macros for POSIX extensions (preadv/pwritev, LLONG_MAX, etc.)
# Note: Android/Bionic requires _GNU_SOURCE for preadv/pwritev
add_definitions(-D_GNU_SOURCE -D_DEFAULT_SOURCE)

# Check if the turbo engine prebuilt library and headers are present.
# NOTE: this build is fully independent of qjs_final/Bellard: there is no
# deps/quickjs engine directory. dbuf is provided by src/util/dbuf.c.
if(NOT EXISTS "${CMAKE_SOURCE_DIR}/deps/quickjs-turbo/include/quickjs.h")
    message(FATAL_ERROR "QuickJS-Turbo headers missing: deps/quickjs-turbo/include/quickjs.h")
endif()
if(NOT EXISTS "${CMAKE_SOURCE_DIR}/deps/libuv/CMakeLists.txt")
    message(FATAL_ERROR "Git submodules are not initialized. Please run: git submodule update --init --recursive")
endif()
if(NOT EXISTS "${CMAKE_SOURCE_DIR}/deps/llhttp/package.json")
    message(FATAL_ERROR "Git submodules are not initialized. Please run: git submodule update --init --recursive")
endif()
if(NOT EXISTS "${CMAKE_SOURCE_DIR}/deps/zlib/zlib.h")
    message(FATAL_ERROR "Git submodules are not initialized. Please run: git submodule update --init --recursive")
endif()

# optimization flags
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    # Note: -s flag is obsolete in modern linkers, use strip command instead if needed
    # set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -s")
endif()

# Android optimization: -O2 + ThinLTO + static linking + aggressive size reduction
# Enabled for Release builds when targeting Android (NDK r24+, API 21+)
# Applies globally to all targets (quickjs, zlib, brotli, llhttp, wasm3, libuv, jsrt)
# User-requested flags: -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--strip-all
#   -Wl,-z,max-page-size=16384 -flto=thin -O2
# -ffunction-sections/-fdata-sections enable --gc-sections to discard unused code.
# -Wl,--exclude-libs,ALL hides all symbols from static deps (only jsrt exports remain).
# -Wl,--strip-all removes all symbols/relinfo for minimal binary size.
# -Wl,-z,max-page-size=16384 aligns to 16KB pages (Android 15+ requirement).
if(ANDROID AND CMAKE_BUILD_TYPE STREQUAL "Release")
    # ThinLTO is opt-in: it changes code layout, so the switch stays off
    # unless the build explicitly asks for it.
    if(NOT DEFINED JSRT_ENABLE_LTO)
        set(JSRT_ENABLE_LTO OFF)
    endif()
    # -fsigned-char: AArch64 (AAPCS64) defaults to unsigned char while x86 uses
    # signed char. QuickJS/libuv string & byte paths assume signed char on some
    # platforms; force signed char to keep arm64 behavior byte-identical to x86.
    # -fno-omit-frame-pointer: keep x29(FP)/x30(LR) chain so the async-signal-safe
    # crash handler can walk frames without relying on the (often corrupted on
    # Scudo/MTE aborts) .eh_frame_hdr unwind tables. Negligible (<2%) cost, kept
    # as a stability/crash-diagnosis safety net.
    # NOTE: -fno-inline was removed for the optimized release build. It was only
    # needed while diagnosing crashes (so return-address stacks stayed stable).
    # Inlining is now enabled so -O2 delivers normal release performance.
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O2 -fsigned-char -fno-omit-frame-pointer -fPIC -ffunction-sections -fdata-sections")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O2 -fsigned-char -fno-omit-frame-pointer -fPIC -ffunction-sections -fdata-sections")
    # Keep the symbol table (--strip-debug only drops debug info, not .symtab)
    # so backtrace_symbols_fd() in the crash handler can print function names
    # on-device. --strip-all previously removed everything, leaving only bare
    # addresses and making Android crashes impossible to diagnose.
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fuse-ld=lld -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,max-page-size=16384")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -fuse-ld=lld -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,max-page-size=16384")
    # Force dynamic Bionic libc even if the caller passes -static via
    # CMAKE_EXE_LINKER_FLAGS: static libc breaks getaddrinfo/DNS on Android.
    # Also drop -libstdc++ injected by NDK r30 toolchain: libc++ is linked
    # statically below (libc++_static.a) and Android has no libstdc++.so.
    # NDK r30 clang++ driver also injects -lc++_shared by default; add
    # -static-libstdc++ so the binary only needs system libs on device
    # (libc++_static.a/libc++abi.a in JSRT_LINK_LIBS cover the C++ runtime).
    # NOTE: the REPLACE below strips "-static" as a substring, so apply it
    # BEFORE adding -static-libstdc++.
    string(REPLACE "-static" "" CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS}")
    string(REPLACE "-static" "" CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS}")
    string(REPLACE "-libstdc++" "" CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS}")
    string(REPLACE "-libstdc++" "" CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS}")
    string(APPEND CMAKE_EXE_LINKER_FLAGS " -static-libstdc++")
    string(APPEND CMAKE_SHARED_LINKER_FLAGS " -static-libstdc++")
    set(CMAKE_CXX_IMPLICIT_LINK_LIBRARIES "")
    message(STATUS "Android Release build (optimized): -O2 + inlining -fsigned-char + size opt + crash backtrace symbols (NDK r26, API 24+)")
    message(STATUS "  CFLAGS: ${CMAKE_C_FLAGS}")
    message(STATUS "  EXE LDFLAGS: ${CMAKE_EXE_LINKER_FLAGS}")
endif()

# debug flags
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DDEBUG")

    # enable address sanitizer
    if(ENABLE_ASAN)
        set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fsanitize=address -fno-omit-frame-pointer")
        set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=address")
    endif()
endif()

# enable coverage
if(ENABLE_COVERAGE)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fprofile-arcs -ftest-coverage")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fprofile-arcs -ftest-coverage")
endif()

# Find libffi for enhanced FFI support
# Skip libffi detection when cross-compiling for Android (no libffi available in NDK)
if(NOT ANDROID)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(LIBFFI QUIET libffi)
    endif()
endif()

# Optional: Enable libffi integration
# Note: On macOS, libffi will be dynamically linked even in static builds since static libffi is not available
# On Linux, static libffi is available through libffi-dev/libffi-devel packages
# Disabled for Android cross-compilation (libffi not available in NDK)
if(ANDROID)
    set(ENABLE_LIBFFI OFF CACHE BOOL "libffi disabled for Android" FORCE)
    set(LIBFFI_FOUND FALSE)
else()
    option(ENABLE_LIBFFI "Enable libffi integration for robust FFI calling conventions" ${LIBFFI_FOUND})
endif()

if(JSRT_STATIC_OPENSSL AND ENABLE_LIBFFI AND LIBFFI_FOUND)
    if(APPLE)
        message(STATUS "libffi will be dynamically linked in static builds (static libffi not available on macOS)")
    else()
        message(STATUS "libffi can be statically linked in static builds on this platform")
    endif()
endif()

if(ENABLE_LIBFFI AND LIBFFI_FOUND)
    message(STATUS "libffi support enabled")
    add_definitions(-DHAVE_LIBFFI=1)
    include_directories(${LIBFFI_INCLUDE_DIRS})
    set(FFI_LIBRARIES ${LIBFFI_LIBRARIES})
else()
    message(STATUS "libffi support disabled - using basic calling conventions")
    set(FFI_LIBRARIES "")
endif()

# ---- Engine: QuickJS-Turbo (QuickJS-NG 0.17.0 + native asm VM) ----
# 头文件与预编译静态库来自 deps/quickjs-turbo/（x86_64 / arm64 各一份）。
set(QJS_TURBO_DIR "${CMAKE_SOURCE_DIR}/deps/quickjs-turbo")
set(QJS_TURBO_INC "${QJS_TURBO_DIR}/include")
include_directories(src ${QJS_TURBO_INC} deps/libuv/include deps/libuv/src deps/readline deps/llhttp/build deps/wasm3 deps/zlib deps/ada/singleheader)

# 让所有 C/C++ 翻译单元在 quickjs.h 之后自动获得 API 兼容映射（Bellard -> NG 命名）。
#
# Applied per target (jsrtcore / jsrt) instead of add_definitions(): a directory
# level -include would also be inherited by the vendored QuickJS-Turbo source
# tree when JSRT_ENGINE_FROM_SOURCE=ON, where the Bellard->NG macros rewrite
# JS_NewClassID / JS_IsError / JS_IsArray into one-argument forms and break the
# engine's own definitions.
set(JSRT_COMPAT_INCLUDE "${CMAKE_SOURCE_DIR}/deps/quickjs-turbo/include/quickjs-compat.h")

# Windows/MinGW: 强制注入 POSIX shim（strndup/readlink/strnlen），仅 WIN32
if(WIN32)
    add_definitions(-include win32_compat.h)
endif()

# Read jsrt version from VERSION file
file(STRINGS VERSION JSRT_VERSION)

# turbo 引擎版本
set(QUICKJS_VERSION "0.17.0+turbo")
message(STATUS "QUICKJS_VERSION: '${QUICKJS_VERSION}' (QuickJS-Turbo / NG)")

# Engine selection.
#
# Two ways to obtain the QuickJS-Turbo engine:
#   1. JSRT_ENGINE_FROM_SOURCE=ON -- compile deps/quickjs-turbo/source with the
#      current toolchain. This is the only correct option for targets the
#      checked-in archives cannot serve (Windows COFF, Android Bionic, and
#      Android x86_64, which the vendored lib/arm64 archive does not cover).
#   2. default -- link one of the checked-in archives (Linux glibc only:
#      lib/x86_64/libqjs.a and lib/arm64/libqjs.a).
# -DQJS_TURBO_LIB=<path> still overrides the archive choice.
option(JSRT_ENGINE_FROM_SOURCE "Build QuickJS-Turbo from the vendored source instead of the prebuilt archive" OFF)

if(JSRT_ENGINE_FROM_SOURCE)
    # The engine is built with the active toolchain and its own platform backend
    # (LINUX_X86_64 / LINUX_AARCH64 / ANDROID_ARM64 / WIN_X86_64 / PORTABLE).
    # jsrt's directory-scoped flags are hidden from the subdirectory: the vendored
    # tree configures its own, and -include quickjs-compat.h (a Bellard->NG mapping
    # that rewrites JS_NewClassID / JS_IsError / JS_IsArray into one-argument
    # forms) would otherwise break the engine's own definitions.
    get_directory_property(_jsrt_saved_defs COMPILE_DEFINITIONS)
    get_directory_property(_jsrt_saved_opts COMPILE_OPTIONS)
    set_property(DIRECTORY PROPERTY COMPILE_DEFINITIONS "")
    set_property(DIRECTORY PROPERTY COMPILE_OPTIONS "")
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "Engine is linked statically" FORCE)
    set(QJS_ENABLE_TURBO ON CACHE BOOL "QuickJS-Turbo VM" FORCE)
    set(QJS_BUILD_CLI OFF CACHE BOOL "Engine library only" FORCE)
    set(QJS_BUILD_LIBC OFF CACHE BOOL "jsrt supplies its own std helpers" FORCE)
    set(QJS_ENABLE_INSTALL OFF CACHE BOOL "No install rules" FORCE)
    set(QJS_ENABLE_GC_STRESS OFF CACHE BOOL "" FORCE)
    # The checked-in archives were built with this backport; jsrt's ALS module
    # calls JS_GetAsyncLocalSnapshot / JS_SwapAsyncLocalSnapshot, so the source
    # build must match or the link fails.
    set(QJS_ASYNC_LOCAL_STORAGE ON CACHE BOOL "AsyncLocalStorage snapshot backport" FORCE)
    add_subdirectory("${QJS_TURBO_DIR}/source" "${CMAKE_BINARY_DIR}/quickjs-turbo" EXCLUDE_FROM_ALL)
    set_property(DIRECTORY PROPERTY COMPILE_DEFINITIONS ${_jsrt_saved_defs})
    set_property(DIRECTORY PROPERTY COMPILE_OPTIONS ${_jsrt_saved_opts})
    if(NOT TARGET qjs)
        message(FATAL_ERROR "QuickJS-Turbo source build did not produce the 'qjs' target")
    endif()
    add_library(quickjs ALIAS qjs)
    # No archive to inspect with nm: the engine has no quickjs-libc.c, so the
    # js_std_dump_error shim in src/util/js_std_compat.c is used.
    set(QJS_TURBO_LIB "")
    set(_jsrt_engine_native_dump_error OFF)
    message(STATUS "QuickJS-Turbo library: built from vendored source")
else()
    if(NOT DEFINED QJS_TURBO_LIB OR QJS_TURBO_LIB STREQUAL "")
        if(ANDROID)
            set(QJS_TURBO_LIB "${QJS_TURBO_DIR}/lib/arm64/libqjs.a")
        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
            # Native linux arm64 (and any other non-Android aarch64 target) must use
            # the aarch64 archive: the x86_64 one fails to link with
            # "Relocations in generic ELF (EM: 62)". Previously this branch always
            # picked x86_64, so every native arm64 build required an explicit
            # -DQJS_TURBO_LIB=... override.
            set(QJS_TURBO_LIB "${QJS_TURBO_DIR}/lib/arm64/libqjs.a")
        else()
            set(QJS_TURBO_LIB "${QJS_TURBO_DIR}/lib/x86_64/libqjs.a")
        endif()
    endif()
    if(NOT EXISTS "${QJS_TURBO_LIB}")
        message(FATAL_ERROR "QuickJS-Turbo prebuilt library missing: ${QJS_TURBO_LIB}")
    endif()
    add_library(quickjs STATIC IMPORTED GLOBAL)
    set_target_properties(quickjs PROPERTIES IMPORTED_LOCATION "${QJS_TURBO_LIB}")
    set(_jsrt_engine_native_dump_error ON)
    message(STATUS "QuickJS-Turbo library: ${QJS_TURBO_LIB}")
endif()

# dbuf 由 jsrt 自带的独立实现 src/util/dbuf.c 提供（纯 C 标准库，引擎无关）。
# 不依赖 deps/quickjs（Bellard/qjs_final 引擎），确保本工程与 qjs_final 源完全独立。
add_library(jsrt_dbuf STATIC src/util/dbuf.c)
target_compile_definitions(jsrt_dbuf PRIVATE _GNU_SOURCE)
target_include_directories(jsrt_dbuf PRIVATE src/util)

# build zlib as static library
set(ZLIB_LIB_FILES
    deps/zlib/adler32.c
    deps/zlib/compress.c
    deps/zlib/crc32.c
    deps/zlib/deflate.c
    deps/zlib/gzclose.c
    deps/zlib/gzlib.c
    deps/zlib/gzread.c
    deps/zlib/gzwrite.c
    deps/zlib/infback.c
    deps/zlib/inffast.c
    deps/zlib/inflate.c
    deps/zlib/inftrees.c
    deps/zlib/trees.c
    deps/zlib/uncompr.c
    deps/zlib/zutil.c
)
add_library(zlib_static STATIC ${ZLIB_LIB_FILES})
target_include_directories(zlib_static PUBLIC deps/zlib)
# Define _GNU_SOURCE for Linux glibc extensions
# Define HAVE_UNISTD_H=1 to ensure zlib includes <unistd.h> for lseek() on POSIX systems
# The zlib zconf.h checks "#if HAVE_UNISTD_H-0" so we need to set it to 1, not just define it
target_compile_definitions(zlib_static PRIVATE _GNU_SOURCE HAVE_UNISTD_H=1)
message(STATUS "zlib static library configured")

# build brotli as static library (for Brotli compression/decompression in fetch & zlib module)
set(BROTLI_LIB_FILES
    deps/brotli/c/common/constants.c
    deps/brotli/c/common/context.c
    deps/brotli/c/common/dictionary.c
    deps/brotli/c/common/platform.c
    deps/brotli/c/common/shared_dictionary.c
    deps/brotli/c/common/transform.c
    deps/brotli/c/dec/bit_reader.c
    deps/brotli/c/dec/decode.c
    deps/brotli/c/dec/huffman.c
    deps/brotli/c/dec/prefix.c
    deps/brotli/c/dec/state.c
    deps/brotli/c/dec/static_init.c
    deps/brotli/c/enc/backward_references.c
    deps/brotli/c/enc/backward_references_hq.c
    deps/brotli/c/enc/bit_cost.c
    deps/brotli/c/enc/block_splitter.c
    deps/brotli/c/enc/brotli_bit_stream.c
    deps/brotli/c/enc/cluster.c
    deps/brotli/c/enc/command.c
    deps/brotli/c/enc/compound_dictionary.c
    deps/brotli/c/enc/compress_fragment.c
    deps/brotli/c/enc/compress_fragment_two_pass.c
    deps/brotli/c/enc/dictionary_hash.c
    deps/brotli/c/enc/encode.c
    deps/brotli/c/enc/encoder_dict.c
    deps/brotli/c/enc/entropy_encode.c
    deps/brotli/c/enc/fast_log.c
    deps/brotli/c/enc/histogram.c
    deps/brotli/c/enc/literal_cost.c
    deps/brotli/c/enc/memory.c
    deps/brotli/c/enc/metablock.c
    deps/brotli/c/enc/static_dict.c
    deps/brotli/c/enc/static_dict_lut.c
    deps/brotli/c/enc/static_init.c
    deps/brotli/c/enc/utf8_util.c
)
add_library(brotli_static STATIC ${BROTLI_LIB_FILES})
target_include_directories(brotli_static PUBLIC deps/brotli/c/include)
message(STATUS "brotli static library configured")

# build qjs and qjsc, use flag -DBUILD_QJS=ON to enable
option(BUILD_QJS "Build qjs and qjsc executable" OFF)
if(BUILD_QJS)
    # host 工具用官方 turbo 源码（非 deps/quickjs，避免引入 Bellard 引擎）
    set(TURBO_SRC_DIR "${CMAKE_SOURCE_DIR}/deps/quickjs-turbo/source")
    add_executable(qjsc ${TURBO_SRC_DIR}/qjsc.c ${TURBO_SRC_DIR}/quickjs-libc.c)
    target_compile_definitions(qjsc PRIVATE CONFIG_VERSION="${QUICKJS_VERSION}" _GNU_SOURCE)
    target_include_directories(qjsc PRIVATE ${TURBO_SRC_DIR})
    target_link_libraries(qjsc quickjs)
    # build qjsrepl.c
    add_custom_command(OUTPUT qjsrepl.c
    COMMAND qjsc -c -o qjsrepl.c -m ${CMAKE_CURRENT_SOURCE_DIR}/deps/quickjs-turbo/source/repl.js
    DEPENDS qjsc)
    set_source_files_properties(qjsrepl.c PROPERTIES GENERATED TRUE)
    # build qjs
    add_executable(qjs ${TURBO_SRC_DIR}/qjs.c qjsrepl.c ${TURBO_SRC_DIR}/quickjs-libc.c)
    target_compile_definitions(qjs PRIVATE CONFIG_VERSION="${QUICKJS_VERSION}" _GNU_SOURCE)
    target_include_directories(qjs PRIVATE ${TURBO_SRC_DIR})
    target_link_libraries(qjs quickjs)
endif()

# build libuv
# Force libuv to use Windows build on MinGW to avoid Cygwin path conflicts
if(WIN32)
    # Override system detection variables before libuv processes them
    set(CMAKE_SYSTEM_NAME "Windows" CACHE STRING "Force Windows system name for libuv" FORCE)
    set(WIN32 TRUE CACHE BOOL "Force WIN32 for libuv" FORCE)
    set(MSYS FALSE CACHE BOOL "Force MSYS to FALSE for libuv" FORCE)
    set(CYGWIN FALSE CACHE BOOL "Force CYGWIN to FALSE for libuv" FORCE)
    
    # Also unset any MSYS detection that might have happened
    unset(MSYS CACHE)
    unset(CYGWIN CACHE)
    
    # Force libuv to treat this as pure Windows build
    set(CMAKE_HOST_SYSTEM_NAME "Windows" CACHE STRING "Override host system for libuv" FORCE)
    set(CMAKE_HOST_WIN32 TRUE CACHE BOOL "Force host WIN32 for libuv" FORCE)
    
    # Additional forced variables for libuv platform detection
    set(__MSYS__ FALSE CACHE BOOL "Force MSYS detection off" FORCE)
    set(__CYGWIN__ FALSE CACHE BOOL "Force CYGWIN detection off" FORCE)
    set(__MINGW32__ TRUE CACHE BOOL "Force MinGW32 detection on" FORCE)
    set(__MINGW64__ TRUE CACHE BOOL "Force MinGW64 detection on" FORCE)
    
    # Set environment variables that libuv checks
    set(ENV{MSYSTEM} "")
    set(ENV{CYGWIN} "")
    
    # Force compiler predefined macros for Windows
    add_definitions(-DWIN32=1 -D_WIN32=1 -D__WIN32__=1)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        add_definitions(-DWIN64=1 -D_WIN64=1 -D__WIN64__=1)
    endif()
    
    message(STATUS "Windows detected: Forcing libuv to use Windows build path (not Cygwin/MSYS/Unix)")
    message(STATUS "CMAKE_SYSTEM_NAME: ${CMAKE_SYSTEM_NAME}")
    message(STATUS "WIN32: ${WIN32}")
    message(STATUS "MSYS: ${MSYS}")
    message(STATUS "CYGWIN: ${CYGWIN}")
endif()

# Apply Windows fixes for libuv before building
if(WIN32)
    include(scripts/fix-libuv-windows.cmake)
endif()

# Build libuv
# For Android: use the custom libuv.cmake (libuv 1.43.0 from uv.zip) which
# includes android-ifaddrs.c and Android-specific -O2 -flto=thin optimizations.
# For other platforms: use libuv's own CMakeLists.txt via add_subdirectory.
if(ANDROID)
    include(deps/libuv.cmake)
    # The custom libuv.cmake creates target "uv" (not "uv_a")
    if(TARGET uv)
        message(STATUS "libuv 1.43.0 (uv.zip) configured for Android with -O2 -flto=thin")
    endif()
else()
    # Disable libuv shared library for non-Android static builds
    set(LIBUV_BUILD_SHARED OFF CACHE BOOL "Disable libuv shared" FORCE)
    # libuv 1.43.0 uses cmake_minimum_required < 3.5; allow it with policy override
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
    add_subdirectory(deps/libuv)
    unset(CMAKE_POLICY_VERSION_MINIMUM)
endif()

# Fix Android-specific issues: libuv needs LLONG_MAX from limits.h
if(ANDROID)
    if(TARGET uv)
        target_compile_definitions(uv PRIVATE -DLLONG_MAX=9223372036854775807LL)
    endif()
else()
    target_compile_definitions(uv_a PRIVATE -DLLONG_MAX=9223372036854775807LL)
endif()

# Verify and fix libuv build after configuration
if(WIN32)
    # Get the uv_a target properties for diagnostics
    get_target_property(UV_SOURCES uv_a SOURCES)
    if(UV_SOURCES)
        list(LENGTH UV_SOURCES UV_SOURCES_COUNT)
        message(STATUS "libuv configured with ${UV_SOURCES_COUNT} source files")
        
        # Check for problematic files
        foreach(source ${UV_SOURCES})
            if(source MATCHES "unix/(cygwin|bsd-ifaddrs)")
                message(WARNING "libuv included problematic Unix source: ${source}")
                message(STATUS "This may cause build failures. Consider using libuv Windows-only build.")
            endif()
        endforeach()
    endif()
endif()

# build wasm3
# wasm3 is a high-performance WebAssembly interpreter (replaces WAMR)
set(WASM3_LIB_FILES
    deps/wasm3/m3_core.c
    deps/wasm3/m3_env.c
    deps/wasm3/m3_parse.c
    deps/wasm3/m3_compile.c
    deps/wasm3/m3_exec.c
    deps/wasm3/m3_function.c
    deps/wasm3/m3_module.c
    deps/wasm3/m3_bind.c
    deps/wasm3/m3_code.c
    deps/wasm3/m3_info.c
    deps/wasm3/m3_api_libc.c
)
add_library(wasm3 STATIC ${WASM3_LIB_FILES})
target_include_directories(wasm3 PUBLIC deps/wasm3)
# wasm3 needs this define for proper platform detection
target_compile_definitions(wasm3 PRIVATE _GNU_SOURCE)
target_compile_options(wasm3 PRIVATE -fno-strict-aliasing)
message(STATUS "wasm3 static library configured")

# build ada (WHATWG URL reference implementation, vendored singleheader at
# deps/ada, MIT / Apache-2.0 dual license). Fixed at -O2: GCC 13 rejects
# always_inline + std::ranges indirect calls at -O1/Debug levels.
set_source_files_properties(deps/ada/singleheader/ada.cpp PROPERTIES
    COMPILE_OPTIONS "-O2")
add_library(ada STATIC deps/ada/singleheader/ada.cpp)
set_target_properties(ada PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
message(STATUS "ada static library configured (WHATWG URL parser)")

# build llhttp (minimal implementation)
# Check if llhttp generated files exist, if not, build them
if(NOT EXISTS "${CMAKE_SOURCE_DIR}/deps/llhttp/build/c/llhttp.c")
    message(STATUS "llhttp build files not found, attempting to build llhttp...")
    
    # Cross-platform approach to finding and running npm
    set(NPM_COMMAND "")
    set(NPM_INSTALL_COMMAND "")
    set(NPM_BUILD_COMMAND "")
    
    if(WIN32)
        # On Windows, try multiple approaches to find working npm
        find_program(NPM_EXECUTABLE npm HINTS "C:/Program Files/nodejs" "C:/Program Files (x86)/nodejs")
        find_program(NODE_EXECUTABLE node HINTS "C:/Program Files/nodejs" "C:/Program Files (x86)/nodejs")
        find_program(CMD_EXECUTABLE cmd)
        find_program(SH_EXECUTABLE sh)
        
        # Check if npm is a shell script (common in MSYS2/MinGW environments)
        set(NPM_IS_SHELL_SCRIPT FALSE)
        if(NPM_EXECUTABLE)
            file(READ "${NPM_EXECUTABLE}" NPM_FILE_CONTENT LIMIT 100)
            if(NPM_FILE_CONTENT MATCHES "^#!/")
                set(NPM_IS_SHELL_SCRIPT TRUE)
                message(STATUS "Detected npm as shell script: ${NPM_EXECUTABLE}")
            endif()
        endif()
        
        # Strategy 1: Use node.exe directly with npm-cli.js (most reliable)
        find_file(NPM_CLI_JS npm-cli.js HINTS 
            "C:/Program Files/nodejs/node_modules/npm/bin" 
            "C:/Program Files (x86)/nodejs/node_modules/npm/bin"
            "${NPM_EXECUTABLE}/../lib/node_modules/npm/bin"
            "${NPM_EXECUTABLE}/../../lib/node_modules/npm/bin")
        
        if(NODE_EXECUTABLE AND NPM_CLI_JS)
            set(NPM_INSTALL_COMMAND "${NODE_EXECUTABLE}" "${NPM_CLI_JS}" "install")
            set(NPM_BUILD_COMMAND "${NODE_EXECUTABLE}" "${NPM_CLI_JS}" "run" "build")
            message(STATUS "Found node at: ${NODE_EXECUTABLE} with npm-cli.js: ${NPM_CLI_JS}")
        elseif(NPM_EXECUTABLE AND NOT NPM_IS_SHELL_SCRIPT AND CMD_EXECUTABLE)
            # Strategy 2: Use cmd.exe with npm.exe (native Windows npm)
            set(NPM_INSTALL_COMMAND "${CMD_EXECUTABLE}" "/c" "${NPM_EXECUTABLE}" "install")
            set(NPM_BUILD_COMMAND "${CMD_EXECUTABLE}" "/c" "${NPM_EXECUTABLE}" "run" "build")
            message(STATUS "Found npm executable at: ${NPM_EXECUTABLE} (using cmd.exe)")
        elseif(NPM_EXECUTABLE AND NPM_IS_SHELL_SCRIPT AND SH_EXECUTABLE)
            # Strategy 3: Use sh.exe for shell script npm (MSYS2/MinGW)
            set(NPM_INSTALL_COMMAND "${SH_EXECUTABLE}" "-c" "${NPM_EXECUTABLE} install")
            set(NPM_BUILD_COMMAND "${SH_EXECUTABLE}" "-c" "${NPM_EXECUTABLE} run build")
            message(STATUS "Found npm shell script at: ${NPM_EXECUTABLE} (using sh.exe)")
        endif()
    else()
        # On Unix-like systems, npm should work normally
        find_program(NPM_EXECUTABLE npm)
        if(NPM_EXECUTABLE)
            set(NPM_INSTALL_COMMAND ${NPM_EXECUTABLE} install)
            set(NPM_BUILD_COMMAND ${NPM_EXECUTABLE} run build)
            message(STATUS "Found npm at: ${NPM_EXECUTABLE}")
        endif()
    endif()
    
    if(NPM_INSTALL_COMMAND)
        # Try npm install
        execute_process(
            COMMAND ${NPM_INSTALL_COMMAND}
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/deps/llhttp
            RESULT_VARIABLE NPM_INSTALL_RESULT
            OUTPUT_VARIABLE NPM_INSTALL_OUTPUT
            ERROR_VARIABLE NPM_INSTALL_ERROR
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_STRIP_TRAILING_WHITESPACE
        )
        
        if(NOT NPM_INSTALL_RESULT EQUAL 0)
            message(STATUS "npm install failed with code: ${NPM_INSTALL_RESULT}")
            message(STATUS "npm install output: ${NPM_INSTALL_OUTPUT}")
            message(STATUS "npm install error: ${NPM_INSTALL_ERROR}")
            
            # On Windows, provide specific troubleshooting
            if(WIN32)
                message(FATAL_ERROR 
                    "Failed to build llhttp dependencies on Windows.\n"
                    "This commonly happens due to Node.js/npm execution issues in Windows build environments.\n"
                    "\n"
                    "Possible solutions:\n"
                    "  1. Use WSL (Windows Subsystem for Linux) for building: wsl git clone ... && wsl make\n"
                    "  2. Use pre-built binaries from the releases page\n"
                    "  3. Manually run in Command Prompt: cd deps\\llhttp && npm install && npm run build\n"
                    "  4. Install Node.js from nodejs.org (not via package managers like chocolatey)\n"
                    "\n"
                    "Debug info:\n"
                    "  npm executable: ${NPM_EXECUTABLE}\n"
                    "  node executable: ${NODE_EXECUTABLE}\n"
                    "  npm-cli.js: ${NPM_CLI_JS}\n"
                    "  npm is shell script: ${NPM_IS_SHELL_SCRIPT}\n"
                    "  npm install command: ${NPM_INSTALL_COMMAND}\n"
                    "  exit code: ${NPM_INSTALL_RESULT}\n"
                    "  output: ${NPM_INSTALL_OUTPUT}\n"
                    "  error: ${NPM_INSTALL_ERROR}")
            else()
                message(FATAL_ERROR 
                    "Failed to build llhttp dependencies.\n"
                    "Please either:\n"
                    "  1. Install Node.js and npm, then run: npm install && npm run build in deps/llhttp\n"
                    "  2. Or use a pre-built release that includes the generated llhttp files")
            endif()
        endif()
        
        # Try npm run build
        execute_process(
            COMMAND ${NPM_BUILD_COMMAND}
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/deps/llhttp
            RESULT_VARIABLE NPM_BUILD_RESULT
            OUTPUT_VARIABLE NPM_BUILD_OUTPUT
            ERROR_VARIABLE NPM_BUILD_ERROR
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_STRIP_TRAILING_WHITESPACE
        )
        
        if(NOT NPM_BUILD_RESULT EQUAL 0)
            message(STATUS "npm run build failed with code: ${NPM_BUILD_RESULT}")
            message(STATUS "npm run build output: ${NPM_BUILD_OUTPUT}")
            message(STATUS "npm run build error: ${NPM_BUILD_ERROR}")
            
            if(WIN32)
                message(FATAL_ERROR 
                    "Failed to generate llhttp C files on Windows.\n"
                    "This requires Node.js with TypeScript support.\n"
                    "\n"
                    "Recommended solutions:\n"
                    "  1. Use WSL for building: wsl git clone ... && wsl make\n"
                    "  2. Use pre-built binaries from the releases page\n"
                    "  3. Build on Linux/macOS where Node.js toolchain works more reliably\n"
                    "\n"
                    "Debug info:\n"
                    "  npm build command: ${NPM_BUILD_COMMAND}\n"
                    "  exit code: ${NPM_BUILD_RESULT}\n"
                    "  output: ${NPM_BUILD_OUTPUT}\n"
                    "  error: ${NPM_BUILD_ERROR}")
            else()
                message(FATAL_ERROR 
                    "Failed to generate llhttp C files.\n"
                    "This requires Node.js with TypeScript support.\n"
                    "Please either:\n"
                    "  1. Ensure Node.js 18+ is installed and run: npm install && npm run build in deps/llhttp\n"
                    "  2. Or use a pre-built release that includes the generated llhttp files")
            endif()
        endif()
        
        message(STATUS "llhttp build completed successfully")
    else()
        # No npm found
        if(WIN32)
            message(FATAL_ERROR 
                "llhttp build files are missing and Node.js/npm is not available on Windows.\n"
                "The llhttp library requires generated C files that are built from TypeScript sources.\n"
                "\n"
                "Recommended solutions:\n"
                "  1. Install Node.js from https://nodejs.org/\n"
                "  2. Use pre-built binaries from GitHub releases\n"
                "  3. Use WSL (Windows Subsystem for Linux): wsl git clone ... && wsl make\n"
                "  4. Build on Linux/macOS where the toolchain is more reliable\n"
                "\n"
                "If Node.js is installed but not found, check your PATH environment variable.")
        else()
            message(FATAL_ERROR 
                "llhttp build files are missing and npm is not available.\n"
                "The llhttp library requires generated C files that are built from TypeScript sources.\n"
                "Please either:\n"
                "  1. Install Node.js and npm, then run: git submodule update --init --recursive && cd deps/llhttp && npm install && npm run build\n"
                "  2. Or use a pre-built release that includes the generated llhttp files")
        endif()
    endif()
endif()

add_library(llhttp STATIC
    deps/llhttp/build/c/llhttp.c
    deps/llhttp/src/native/api.c
    deps/llhttp/src/native/http.c
)
target_include_directories(llhttp PUBLIC deps/llhttp/build deps/llhttp/src/native)
target_compile_definitions(llhttp PRIVATE _GNU_SOURCE)

# Add option for Node.js compatibility
option(JSRT_NODE_COMPAT "Enable Node.js compatibility layer" ON)

# Static OpenSSL linking is always enabled — no runtime dlopen/dlsym.
option(JSRT_STATIC_OPENSSL "Enable static OpenSSL linking instead of runtime loading" ON)
set(JSRT_STATIC_OPENSSL ON CACHE BOOL "Static OpenSSL (always on)" FORCE)

# Find OpenSSL for static linking when enabled
set(OPENSSL_LIBRARIES "")
set(OPENSSL_INCLUDE_DIRS "")
if(JSRT_STATIC_OPENSSL)
    if(WIN32)
        # Windows-specific OpenSSL static linking
        message(STATUS "Looking for OpenSSL static libraries on Windows...")

        # 显式 BORINGSSL_ROOT 优先（MinGW 交叉编译 BoringSSL 场景，与其他平台一致）
        if(BORINGSSL_ROOT AND EXISTS "${BORINGSSL_ROOT}/lib/libssl.a" AND EXISTS "${BORINGSSL_ROOT}/lib/libcrypto.a")
            set(OPENSSL_LIBRARIES
                "${BORINGSSL_ROOT}/lib/libssl.a"
                "${BORINGSSL_ROOT}/lib/libcrypto.a"
                ws2_32 crypt32 bcrypt)
            set(OPENSSL_INCLUDE_DIRS "${BORINGSSL_ROOT}/include")
            message(STATUS "Using BORINGSSL_ROOT for Windows: ${BORINGSSL_ROOT}")
        endif()

        # Common MSYS2 OpenSSL installation paths
        set(OPENSSL_SEARCH_PATHS
            "C:/msys64/ucrt64/lib"
            "C:/msys64/mingw64/lib"
            "C:/msys64/usr/lib"
            "${CMAKE_INSTALL_PREFIX}/lib"
            "${CMAKE_PREFIX_PATH}/lib"
        )
        
        # Look for static library files in MSYS2 paths
        find_library(OPENSSL_CRYPTO_STATIC
            NAMES libcrypto.a crypto.lib libcrypto-3-x64.lib libcrypto-3.lib
            PATHS ${OPENSSL_SEARCH_PATHS}
            NO_DEFAULT_PATH
        )
        
        find_library(OPENSSL_SSL_STATIC  
            NAMES libssl.a ssl.lib libssl-3-x64.lib libssl-3.lib
            PATHS ${OPENSSL_SEARCH_PATHS}
            NO_DEFAULT_PATH
        )
        
        # Look for include directory
        find_path(OPENSSL_INCLUDE_DIR
            NAMES openssl/opensslconf.h openssl/ssl.h
            PATHS
                "C:/msys64/ucrt64/include"
                "C:/msys64/mingw64/include" 
                "C:/msys64/usr/include"
                "${CMAKE_INSTALL_PREFIX}/include"
                "${CMAKE_PREFIX_PATH}/include"
            NO_DEFAULT_PATH
        )
        
        if(BORINGSSL_ROOT AND EXISTS "${BORINGSSL_ROOT}/lib/libssl.a")
            # 已在上方通过 BORINGSSL_ROOT 显式设置，跳过 MSYS2 自动搜索
            message(STATUS "Windows SSL (BORINGSSL_ROOT): ${OPENSSL_LIBRARIES}")
        elseif(OPENSSL_CRYPTO_STATIC AND OPENSSL_SSL_STATIC AND OPENSSL_INCLUDE_DIR)
            set(OPENSSL_LIBRARIES ${OPENSSL_SSL_STATIC} ${OPENSSL_CRYPTO_STATIC})
            set(OPENSSL_INCLUDE_DIRS ${OPENSSL_INCLUDE_DIR})
            
            # Add required Windows system libraries for static OpenSSL
            list(APPEND OPENSSL_LIBRARIES ws2_32 crypt32 bcrypt)
            
            message(STATUS "Found OpenSSL static libraries for Windows:")
            message(STATUS "  SSL: ${OPENSSL_SSL_STATIC}")  
            message(STATUS "  Crypto: ${OPENSSL_CRYPTO_STATIC}")
            message(STATUS "  Include: ${OPENSSL_INCLUDE_DIR}")
        else()
            message(WARNING "OpenSSL static libraries not found on Windows, trying fallback...")
            find_package(OpenSSL QUIET)
            if(OpenSSL_FOUND)
                message(STATUS "Using OpenSSL dynamic libraries as fallback")
                set(OPENSSL_LIBRARIES OpenSSL::Crypto OpenSSL::SSL)
                set(OPENSSL_INCLUDE_DIRS ${OPENSSL_INCLUDE_DIR})
            else()
                message(FATAL_ERROR "JSRT_STATIC_OPENSSL enabled but OpenSSL not found")
            endif()
        endif()
    else()
        # Unix/Linux/macOS/Android static linking
        # For Android cross-compilation, use BoringSSL (Google's OpenSSL fork)
        # which is optimized for Android and smaller than OpenSSL.
        # BoringSSL is built separately with -O2 -flto=thin for Android arm64.
        # BORINGSSL_ROOT lets non-Android cross builds (e.g. linux arm64) reuse
        # the same prebuilt static BoringSSL instead of host glibc OpenSSL.
        if(ANDROID OR BORINGSSL_ROOT)
            # Explicit BORINGSSL_ROOT takes precedence over OPENSSL_ROOT_DIR.
            if(BORINGSSL_ROOT)
                set(OPENSSL_ROOT_DIR "${BORINGSSL_ROOT}")
            endif()
            # Default to BoringSSL install directory if not specified
            if(NOT OPENSSL_ROOT_DIR)
                set(OPENSSL_ROOT_DIR "/data/user/work/boringssl-android" CACHE PATH "BoringSSL root directory")
            endif()
            # Use direct path checks instead of find_library for cross-compilation
            if(EXISTS "${OPENSSL_ROOT_DIR}/lib/libssl.a" AND EXISTS "${OPENSSL_ROOT_DIR}/lib/libcrypto.a" AND EXISTS "${OPENSSL_ROOT_DIR}/include/openssl/ssl.h")
                set(OPENSSL_LIBRARIES "${OPENSSL_ROOT_DIR}/lib/libssl.a" "${OPENSSL_ROOT_DIR}/lib/libcrypto.a")
                set(OPENSSL_INCLUDE_DIRS "${OPENSSL_ROOT_DIR}/include")
                message(STATUS "Using BoringSSL (static) for Android:")
                message(STATUS "  SSL: ${OPENSSL_ROOT_DIR}/lib/libssl.a")
                message(STATUS "  Crypto: ${OPENSSL_ROOT_DIR}/lib/libcrypto.a")
                message(STATUS "  Include: ${OPENSSL_ROOT_DIR}/include")
            else()
                message(FATAL_ERROR "BoringSSL/OpenSSL not found in OPENSSL_ROOT_DIR=${OPENSSL_ROOT_DIR}. Build BoringSSL first.")
            endif()
        else()
        find_package(OpenSSL QUIET)
        if(OpenSSL_FOUND)
            message(STATUS "OpenSSL found for static linking: ${OPENSSL_VERSION}")
            
            # For true static linking, we need to find the .a files instead of using imported targets
            get_target_property(OPENSSL_CRYPTO_LIB OpenSSL::Crypto IMPORTED_LOCATION)
            get_target_property(OPENSSL_SSL_LIB OpenSSL::SSL IMPORTED_LOCATION)
            
            # Convert .dylib paths to .a paths for static linking
            if(OPENSSL_CRYPTO_LIB)
                string(REPLACE ".dylib" ".a" OPENSSL_CRYPTO_STATIC ${OPENSSL_CRYPTO_LIB})
                string(REPLACE ".so" ".a" OPENSSL_CRYPTO_STATIC ${OPENSSL_CRYPTO_STATIC})
            endif()
            if(OPENSSL_SSL_LIB) 
                string(REPLACE ".dylib" ".a" OPENSSL_SSL_STATIC ${OPENSSL_SSL_LIB})
                string(REPLACE ".so" ".a" OPENSSL_SSL_STATIC ${OPENSSL_SSL_STATIC})
            endif()
            
            # Check if static libraries exist
            if(EXISTS "${OPENSSL_CRYPTO_STATIC}" AND EXISTS "${OPENSSL_SSL_STATIC}")
                set(OPENSSL_LIBRARIES ${OPENSSL_SSL_STATIC} ${OPENSSL_CRYPTO_STATIC})
                message(STATUS "Using OpenSSL static libraries:")
                message(STATUS "  SSL: ${OPENSSL_SSL_STATIC}")
                message(STATUS "  Crypto: ${OPENSSL_CRYPTO_STATIC}")
            else()
                message(WARNING "OpenSSL static libraries not found, using dynamic linking")
                message(STATUS "  Looked for: ${OPENSSL_SSL_STATIC}")
                message(STATUS "  Looked for: ${OPENSSL_CRYPTO_STATIC}")
                set(OPENSSL_LIBRARIES OpenSSL::Crypto OpenSSL::SSL)
            endif()
            
            set(OPENSSL_INCLUDE_DIRS ${OPENSSL_INCLUDE_DIR})
        else()
            # Try pkg-config as fallback
            find_package(PkgConfig QUIET)
            if(PkgConfig_FOUND)
                pkg_check_modules(OPENSSL_PKG QUIET openssl)
                if(OPENSSL_PKG_FOUND)
                    message(STATUS "OpenSSL found via pkg-config for static linking")
                    set(OPENSSL_LIBRARIES ${OPENSSL_PKG_LDFLAGS})
                    set(OPENSSL_INCLUDE_DIRS ${OPENSSL_PKG_INCLUDE_DIRS})
                endif()
            endif()
            
            if(NOT OPENSSL_LIBRARIES)
                message(FATAL_ERROR "JSRT_STATIC_OPENSSL enabled but OpenSSL not found")
            endif()
        endif()
        endif()
    endif()
endif()

# Try to find system readline with robust detection
set(READLINE_WORKING FALSE)

# First try pkg-config
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(READLINE QUIET readline)
    if(READLINE_FOUND)
        set(READLINE_TEST_LIBRARIES ${READLINE_LIBRARIES})
        set(READLINE_TEST_INCLUDE_DIRS ${READLINE_INCLUDE_DIRS})
    endif()
endif()

# If pkg-config didn't work, try manual detection
if(NOT READLINE_FOUND)
    find_library(READLINE_LIBRARY NAMES readline)
    find_path(READLINE_INCLUDE_DIR readline/readline.h)
    if(READLINE_LIBRARY AND READLINE_INCLUDE_DIR)
        set(READLINE_TEST_LIBRARIES ${READLINE_LIBRARY})
        set(READLINE_TEST_INCLUDE_DIRS ${READLINE_INCLUDE_DIR})
        
        # Also try to find termcap/ncurses which readline usually depends on
        find_library(TERMCAP_LIBRARY NAMES termcap ncurses)
        if(TERMCAP_LIBRARY)
            list(APPEND READLINE_TEST_LIBRARIES ${TERMCAP_LIBRARY})
        endif()
        
        set(READLINE_FOUND TRUE)
    endif()
endif()

# If we found readline candidates, test if they actually work
if(READLINE_FOUND)
    include(CheckCSourceCompiles)
    set(CMAKE_REQUIRED_LIBRARIES ${READLINE_TEST_LIBRARIES})
    set(CMAKE_REQUIRED_INCLUDES ${READLINE_TEST_INCLUDE_DIRS})
    
    check_c_source_compiles("
        #include <stdio.h>
        #include <readline/readline.h>
        #include <readline/history.h>
        int main() {
            char *line = readline(\"test: \");
            if (line) {
                add_history(line);
                rl_on_new_line();
                rl_redisplay();
                free(line);
            }
            return 0;
        }
    " READLINE_COMPILES_AND_LINKS)
    
    if(READLINE_COMPILES_AND_LINKS)
        set(READLINE_WORKING TRUE)
        set(READLINE_LIBRARIES ${READLINE_TEST_LIBRARIES})
        set(READLINE_INCLUDE_DIRS ${READLINE_TEST_INCLUDE_DIRS})
        message(STATUS "Using system readline (verified working)")
    else()
        message(STATUS "System readline found but doesn't work properly")
        set(READLINE_WORKING FALSE)
    endif()
    
    # Clean up test variables
    unset(CMAKE_REQUIRED_LIBRARIES)
    unset(CMAKE_REQUIRED_INCLUDES)
endif()

if(READLINE_WORKING)
    # Use system readline
    add_library(readline INTERFACE)
    target_link_libraries(readline INTERFACE ${READLINE_LIBRARIES})
    target_include_directories(readline INTERFACE ${READLINE_INCLUDE_DIRS})
    target_compile_definitions(readline INTERFACE HAVE_READLINE=1)
else()
    # Provide a minimal readline replacement
    message(STATUS "Using minimal readline fallback")
    add_library(readline STATIC src/minimal_readline.c)
    target_include_directories(readline PUBLIC src)
    target_compile_definitions(readline PUBLIC MINIMAL_READLINE=1)
endif()

# Platform-specific libraries
if(WIN32)
    # Windows doesn't need dl, m is built into MSVCRT, pthread is handled by libuv
    # For static builds, we may need additional system libraries
    set(JSRT_PLATFORM_LIBS)
    
    # Add additional Windows libraries for static linking
    if(JSRT_STATIC_OPENSSL)
        # These are already added to OPENSSL_LIBRARIES but ensure they're available
        list(APPEND JSRT_PLATFORM_LIBS ws2_32 crypt32 bcrypt)
        # BoringSSL (thread_pthread.cc) and libuv on llvm-mingw/UCRT use
        # winpthreads. Link it explicitly; harmless when provided transitively.
        list(APPEND JSRT_PLATFORM_LIBS winpthread)
    endif()
elseif(APPLE)
    # On macOS, dl and m are part of system libraries and don't need explicit linking
    # libuv already handles pthread linking on Unix systems
    set(JSRT_PLATFORM_LIBS "")
elseif(ANDROID)
    # Android must link libc/libm/libdl/liblog dynamically: static Bionic libc
    # has no netd client and never reads /etc/resolv.conf, so getaddrinfo/DNS
    # fails with EAI_NONAME. libc++ remains static (libc++_static.a +
    # libc++abi.a below) so no libc++_shared.so is needed on device.
    set(JSRT_PLATFORM_LIBS dl m log)
else()
    # Linux and other Unix systems may need explicit dl and m linking
    # Note: libuv already links pthread on Unix systems, so we only add dl and m to avoid duplicates
    set(JSRT_PLATFORM_LIBS dl m)
endif()

# build jsrt
file(GLOB_RECURSE JSRT_STD_FILES "src/std/*.c")
file(GLOB_RECURSE JSRT_URL_FILES "src/url/*.c")
file(GLOB_RECURSE JSRT_CRYPTO_FILES "src/crypto/*.c")
file(GLOB_RECURSE JSRT_UTIL_FILES "src/util/*.c")
file(GLOB_RECURSE JSRT_HTTP_FILES "src/http/*.c")
file(GLOB_RECURSE JSRT_WASM_FILES "src/wasm/*.c")
file(GLOB_RECURSE JSRT_MODULE_FILES "src/module/*.c" "src/module/**/*.c")

# URL implementation now uses modular src/url/ directory structure

# fetch.c is pulled in via #include by fetch_static.c; exclude the standalone TU
# (the old crypto_subtle_static.c / http_client.c were removed as dead files).
list(REMOVE_ITEM JSRT_HTTP_FILES 
    "${CMAKE_SOURCE_DIR}/src/http/fetch.c")

# js_std_dump_error: prefer the engine-native symbol exported by libqjs.a
# (quickjs-libc.c.o: JS_IsError + cause chain + non-Error backtrace, closer to
# Node). Some prebuilt libs (e.g. the NDK-rebuilt Android arm64 lib) omit
# quickjs-libc.c and thus do NOT export it; in that case keep the hand-written
# shim so linking still succeeds. Detect the symbol from the selected library.
if(_jsrt_engine_native_dump_error)
    find_program(QJS_NM_TOOL nm)
    if(QJS_NM_TOOL)
        execute_process(
            COMMAND ${QJS_NM_TOOL} -g "${QJS_TURBO_LIB}"
            OUTPUT_VARIABLE _qjs_symbols
            ERROR_QUIET)
        if(_qjs_symbols MATCHES " T js_std_dump_error")
            list(REMOVE_ITEM JSRT_UTIL_FILES
                "${CMAKE_SOURCE_DIR}/src/util/js_std_compat.c")
            message(STATUS "js_std_dump_error: using engine-native symbol from ${QJS_TURBO_LIB}")
        else()
            message(STATUS "js_std_dump_error: lib has no native symbol, using js_std_compat shim")
        endif()
    endif()
else()
    message(STATUS "js_std_dump_error: engine built from source, using js_std_compat shim")
endif()
# Add unified core and static HTTP implementations
list(APPEND JSRT_CRYPTO_FILES "${CMAKE_SOURCE_DIR}/src/crypto/crypto_unified.c")
list(APPEND JSRT_CRYPTO_FILES "${CMAKE_SOURCE_DIR}/src/crypto/crypto_setup.c")
list(APPEND JSRT_HTTP_FILES "${CMAKE_SOURCE_DIR}/src/http/fetch_static.c")
list(APPEND JSRT_UTIL_FILES "${CMAKE_SOURCE_DIR}/src/util/http_client_static.c")

# QuickJS-Turbo API 兼容层实现
list(APPEND JSRT_UTIL_FILES "${QJS_TURBO_INC}/quickjs-compat.c")
message(STATUS "Static OpenSSL: Using full static implementations")

# Add Node.js compatibility sources
set(NODE_SOURCES "")
if(JSRT_NODE_COMPAT)
    file(GLOB_RECURSE NODE_SOURCES "src/node/*.c")
    # node_crypto_module.c / node_dns.c are aggregate translation units: they
    # #include the implementation files below. Compiling those files a second
    # time as standalone TUs duplicated every symbol (nm showed two strong
    # definitions of js_crypto_create_secret_key etc.), doubled compile time
    # and made "which implementation is actually linked" ambiguous. Keep the
    # aggregate unit as the single compilation entry point.
    list(REMOVE_ITEM NODE_SOURCES
        "${CMAKE_SOURCE_DIR}/src/node/crypto/node_crypto_cipher.c"
        "${CMAKE_SOURCE_DIR}/src/node/crypto/node_crypto_dh.c"
        "${CMAKE_SOURCE_DIR}/src/node/crypto/node_crypto_hash.c"
        "${CMAKE_SOURCE_DIR}/src/node/crypto/node_crypto_hmac.c"
        "${CMAKE_SOURCE_DIR}/src/node/crypto/node_crypto_kdf.c"
        "${CMAKE_SOURCE_DIR}/src/node/crypto/node_crypto_keyobject.c"
        "${CMAKE_SOURCE_DIR}/src/node/crypto/node_crypto_random.c"
        "${CMAKE_SOURCE_DIR}/src/node/crypto/node_crypto_sign.c"
        "${CMAKE_SOURCE_DIR}/src/node/crypto/node_crypto_util.c"
        "${CMAKE_SOURCE_DIR}/src/node/dns/dns_module.c")
endif()

set(JSRT_LIB_FILES
    ${JSRT_STD_FILES}
    ${JSRT_URL_FILES}
    ${JSRT_CRYPTO_FILES}
    ${JSRT_UTIL_FILES}
    ${JSRT_HTTP_FILES}
    ${JSRT_WASM_FILES}
    ${JSRT_MODULE_FILES}
    ${NODE_SOURCES}
    src/jsrt.c
    src/repl.c
    src/runtime.c
    src/runtime_sab.c)

# Android: libuv 1.43.0 (from uv.zip) includes android-ifaddrs.c (getifaddrs)
# and linux-syscalls.c (uv__preadv/uv__pwritev via syscall). However,
# fs_sync_fd.c calls preadv/pwritev directly (not through libuv), so we
# provide weak stubs that fall back to syscall on API 21.
if(ANDROID)
    list(APPEND JSRT_LIB_FILES "${CMAKE_SOURCE_DIR}/src/android_ifaddrs_stub.c")
    message(STATUS "Android: adding preadv/pwritev + malloc_trim stubs (API 21 / bionic)")
endif()

if(WIN32)
    # libqjs.a references __imp__environ (MSVC dllimport); provide the alias.
    list(APPEND JSRT_LIB_FILES "${CMAKE_SOURCE_DIR}/src/win32_environ.c")
endif()

set(JSRT_LINK_LIBS
    jsrtcore
    quickjs
    jsrt_dbuf
    zlib_static
    brotli_static
    )

# libuv target name differs: "uv" (Android, from libuv.cmake) vs "uv_a" (other platforms)
if(ANDROID)
    list(APPEND JSRT_LINK_LIBS uv)
else()
    list(APPEND JSRT_LINK_LIBS uv_a)
endif()

# nghttp2 static library for node:http2 (multiplexing client). Built from
# source per-platform into deps/nghttp2/lib/<abi>/libnghttp2.a.
set(NGHTTP2_LIB_DIR "")
if(ANDROID)
    if(ANDROID_ABI STREQUAL "x86_64")
        set(NGHTTP2_LIB_DIR "x86_64-android")
    else()
        set(NGHTTP2_LIB_DIR "arm64")
    endif()
elseif(WIN32)
    set(NGHTTP2_LIB_DIR "win64")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    set(NGHTTP2_LIB_DIR "linux-aarch64")
else()
    set(NGHTTP2_LIB_DIR "x86_64")
endif()
if(EXISTS "${CMAKE_SOURCE_DIR}/deps/nghttp2/lib/${NGHTTP2_LIB_DIR}/libnghttp2.a")
    list(APPEND JSRT_LINK_LIBS "${CMAKE_SOURCE_DIR}/deps/nghttp2/lib/${NGHTTP2_LIB_DIR}/libnghttp2.a")
    include_directories("${CMAKE_SOURCE_DIR}/deps/nghttp2/include")
    add_compile_definitions(NGHTTP2_STATICLIB)  # no __declspec(dllimport) on Windows static build
    message(STATUS "node:http2: linking nghttp2 (${NGHTTP2_LIB_DIR})")
else()
    message(WARNING "node:http2: nghttp2 static lib not found at lib/${NGHTTP2_LIB_DIR}; http2.connect will be unavailable")
endif()

list(APPEND JSRT_LINK_LIBS
    llhttp
    wasm3
    ada
    ${JSRT_PLATFORM_LIBS}
    ${FFI_LIBRARIES}
    ${OPENSSL_LIBRARIES})

# BoringSSL is C++ (ssl/*.cc, crypto/*.cc); the jsrt project is C-only, so the
# NDK toolchain does not auto-link the C++ runtime. Add libc++_static + libc++abi
# (placed AFTER BoringSSL so the linker resolves C++ typeinfo/vtable/RTTI and
# __cxxabiv1 base-class typeinfo symbols referenced by BoringSSL). Must come
# after --exclude-libs,ALL still allows internal resolution (hidden != undefined).
if(ANDROID)
    # 按 ANDROID_ABI 选择 C++ 运行时架构目录（arm64-v8a -> aarch64, x86_64 -> x86_64）
    if(ANDROID_ABI STREQUAL "x86_64")
        set(_jsrt_cxx_abi_dir "x86_64-linux-android")
    elseif(ANDROID_ABI STREQUAL "armeabi-v7a" OR ANDROID_ABI STREQUAL "arm-linux-androideabi")
        set(_jsrt_cxx_abi_dir "arm-linux-androideabi")
    else()
        set(_jsrt_cxx_abi_dir "aarch64-linux-android")
    endif()
    list(APPEND JSRT_LINK_LIBS
        ${CMAKE_SYSROOT}/usr/lib/${_jsrt_cxx_abi_dir}/libc++_static.a
        ${CMAKE_SYSROOT}/usr/lib/${_jsrt_cxx_abi_dir}/libc++abi.a)
    message(STATUS "Android: linking C++ static runtime (${_jsrt_cxx_abi_dir}) for BoringSSL")
else()
    list(APPEND JSRT_LINK_LIBS stdc++)
    message(STATUS "Native: linking C++ runtime (libstdc++) for BoringSSL")
endif()

# Add readline libraries separately to ensure they're linked
if(READLINE_WORKING)
    # Directly link readline library
    find_library(READLINE_LIB readline REQUIRED)
    find_library(NCURSES_LIB ncurses)
    list(APPEND JSRT_LINK_LIBS ${READLINE_LIB})
    if(NCURSES_LIB)
        list(APPEND JSRT_LINK_LIBS ${NCURSES_LIB})
    endif()
endif()
add_library(jsrtcore STATIC ${JSRT_LIB_FILES})
# Node-compat: jsrt modules use JS_ThrowInternalError for catchable runtime
# errors (zlib data errors, I/O, loaders), but quickjs-turbo marks
# InternalError as uncatchable by JS code. Force-include a shim remapping it
# to the catchable JS_ThrowPlainError in every jsrtcore TU.
# NOTE: target_compile_options() de-duplicates identical list entries, which
# collapses two bare "-include <file>" pairs into a single -include. The SHELL:
# prefix keeps each pair as one distinct item.
target_compile_options(jsrtcore
    PRIVATE "SHELL:-include ${JSRT_COMPAT_INCLUDE}"
            "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/src/compat_error_shim.h")
target_compile_definitions(jsrtcore PRIVATE JSRT_VERSION="${JSRT_VERSION}" QUICKJS_VERSION="${QUICKJS_VERSION}")
if(JSRT_NODE_COMPAT)
    target_compile_definitions(jsrtcore PRIVATE JSRT_NODE_COMPAT)
endif()
# Always define JSRT_STATIC_OPENSSL and include OpenSSL headers
target_compile_definitions(jsrtcore PRIVATE JSRT_STATIC_OPENSSL)
target_include_directories(jsrtcore PRIVATE ${OPENSSL_INCLUDE_DIRS})
# Link brotli/zlib statically so their PUBLIC include directories
# (deps/brotli/c/include) are visible when compiling jsrtcore sources
# (parser.c, zlib_*.c) that #include <brotli/decode.h> / <zlib.h>.
target_link_libraries(jsrtcore PRIVATE readline brotli_static zlib_static)
add_executable(jsrt src/main.c src/build.c free_guard.c)
# Android ARM64 Bionic requires PT_TLS p_align >= 64. A dedicated TU compiled
# with -fno-emulated-tls contributes a 64-byte-aligned real TLS block so lld
# emits PT_TLS p_align=0x40. Turbo engine's emulated TLS is untouched.
if(ANDROID AND ANDROID_ABI STREQUAL "arm64-v8a")
    target_sources(jsrt PRIVATE src/android_tls_align.c)
    set_source_files_properties(src/android_tls_align.c PROPERTIES
        COMPILE_OPTIONS "-fno-emulated-tls")
    message(STATUS "ARM64 real-TLS alignment stub enabled (PT_TLS -> 0x40)")
endif()
if(ANDROID)
    # The prebuilt engine archive is built against glibc and references the
    # glibc 2.38+ hardened / ISO C23 entry points that bionic does not
    # provide. These wrappers must be linked into the executable directly:
    # inside the static core library they would not be pulled in when the
    # engine archive is scanned later on the link line.
    target_sources(jsrt PRIVATE src/android_glibc_compat.c)
    message(STATUS "Android: glibc compat entry points enabled (strtol/printf_chk/errno)")
endif()
if(ANDROID AND CMAKE_BUILD_TYPE STREQUAL "Release" AND JSRT_ENABLE_LTO)
    # ThinLTO for the jsrt targets: it lets the compiler inline across the
    # translation units of the core library and the executable, which -O2
    # alone cannot do. libuv, BoringSSL and the engine archive are already
    # built with -flto=thin, so the whole link is LTO-capable.
    # src/android_tls_align.c is excluded: it must keep -fno-emulated-tls so
    # the 64-byte aligned PT_TLS block is emitted exactly as before.
    set(JSRT_LTO_COMPILE_OPTS -flto=thin)
    set(JSRT_LTO_LINK_OPTS -flto=thin)
    foreach(_t jsrt jsrtcore)
        if(TARGET ${_t})
            target_compile_options(${_t} PRIVATE ${JSRT_LTO_COMPILE_OPTS})
            target_link_options(${_t} PUBLIC ${JSRT_LTO_LINK_OPTS})
        endif()
    endforeach()
    set_source_files_properties(src/android_tls_align.c PROPERTIES
        COMPILE_OPTIONS "-fno-emulated-tls")
    message(STATUS "Android Release: ThinLTO enabled for jsrt/jsrtcore")
endif()

target_compile_definitions(jsrt PRIVATE JSRT_VERSION="${JSRT_VERSION}" QUICKJS_VERSION="${QUICKJS_VERSION}")
target_compile_options(jsrt PRIVATE "SHELL:-include ${JSRT_COMPAT_INCLUDE}")
target_link_libraries(jsrt ${JSRT_LINK_LIBS})
if(ANDROID)
    # 静态链接 x86_64 下 Bionic 无真实 TLS，free_guard 的返回地址捕获会崩溃；
    # 提供 JSRT_FREE_GUARD=OFF 开关禁用 wrap（仅诊断用途，不影响运行时功能）
    if(NOT DEFINED JSRT_FREE_GUARD)
        set(JSRT_FREE_GUARD ON)
    endif()
    if(JSRT_FREE_GUARD)
        target_link_options(jsrt PRIVATE -Wl,--wrap=free -Wl,--wrap=realloc)
        message(STATUS "free_guard: --wrap=free --wrap=realloc enabled")
    else()
        message(STATUS "free_guard: DISABLED (JSRT_FREE_GUARD=OFF)")
    endif()
endif()

# build jsrt tests using individual jsrt runs
enable_testing()

# Test timeout configuration (default: 20 seconds)
# Can be overridden with: make test TIMEOUT=30
if(NOT DEFINED TEST_TIMEOUT)
    if(DEFINED ENV{TEST_TIMEOUT})
        set(TEST_TIMEOUT $ENV{TEST_TIMEOUT})
    else()
        set(TEST_TIMEOUT 20)
    endif()
endif()
message(STATUS "Test timeout: ${TEST_TIMEOUT} seconds")

# testing js files - include both .js and .mjs files
file(GLOB_RECURSE JSRT_TEST_JS_FILES "test/test_*.js" "test/test_*.mjs")

# Create individual test cases for each test file
foreach(test_file ${JSRT_TEST_JS_FILES})
    # Get relative path for test name
    file(RELATIVE_PATH test_name ${CMAKE_SOURCE_DIR} ${test_file})
    # Replace path separators with underscores to create valid test names
    string(REPLACE "/" "_" test_name ${test_name})
    string(REPLACE "\\" "_" test_name ${test_name})
    
    # Check if this is a compact-node test
    if(test_file MATCHES "test/node/compact/test_compact_node_basic\\.js")
        # Compact mode should be active by default
        add_test(NAME ${test_name} COMMAND jsrt ${test_file})
    elseif(test_file MATCHES "test/node/compact/test_compact_node_esm\\.mjs")
        # Ensure legacy flag still works for ES module scenarios
        add_test(NAME ${test_name} COMMAND jsrt --compact-node ${test_file})
    elseif(test_file MATCHES "test/node/compact/test_compact_node_disabled\\.js")
        # This test should explicitly disable compact-node mode
        add_test(NAME ${test_name} COMMAND jsrt --no-compact-node ${test_file})
    else()
        # Regular test without special flags
        add_test(NAME ${test_name} COMMAND jsrt ${test_file})
    endif()

    # Set environment variables for specific tests
    if(test_file MATCHES "test_module_http\\.mjs")
        set_tests_properties(${test_name} PROPERTIES
            ENVIRONMENT "SKIP_HTTP_MODULE_TESTS=1")
    endif()

    set_tests_properties(${test_name} PROPERTIES
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_ON_FAILURE ON
        TIMEOUT ${TEST_TIMEOUT})
endforeach()
