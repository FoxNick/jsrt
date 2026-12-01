cmake_minimum_required(VERSION 3.12)

# Point to the libuv source directory (deps/libuv/ in the project tree)
set(LIBUV_DIR ${CMAKE_CURRENT_LIST_DIR}/libuv)

include(CheckTypeSize)

set(SOURCES    
    ${LIBUV_DIR}/src/fs-poll.c
    ${LIBUV_DIR}/src/idna.c
    ${LIBUV_DIR}/src/inet.c
    ${LIBUV_DIR}/src/random.c
    ${LIBUV_DIR}/src/strscpy.c
    #${LIBUV_DIR}/src/strtok.c
    #${LIBUV_DIR}/src/thread-common.c
    ${LIBUV_DIR}/src/threadpool.c
    ${LIBUV_DIR}/src/timer.c
    ${LIBUV_DIR}/src/uv-common.c
    ${LIBUV_DIR}/src/uv-data-getter-setters.c
    ${LIBUV_DIR}/src/version.c
    
    ${LIBUV_DIR}/src/unix/async.c
    ${LIBUV_DIR}/src/unix/core.c
    ${LIBUV_DIR}/src/unix/dl.c
    ${LIBUV_DIR}/src/unix/fs.c
    ${LIBUV_DIR}/src/unix/getaddrinfo.c
    ${LIBUV_DIR}/src/unix/getnameinfo.c
    ${LIBUV_DIR}/src/unix/loop-watcher.c
    ${LIBUV_DIR}/src/unix/loop.c
    ${LIBUV_DIR}/src/unix/pipe.c
    ${LIBUV_DIR}/src/unix/poll.c
    ${LIBUV_DIR}/src/unix/process.c
    ${LIBUV_DIR}/src/unix/random-devurandom.c
    ${LIBUV_DIR}/src/unix/signal.c
    ${LIBUV_DIR}/src/unix/stream.c
    ${LIBUV_DIR}/src/unix/tcp.c
    ${LIBUV_DIR}/src/unix/thread.c
    ${LIBUV_DIR}/src/unix/tty.c
    ${LIBUV_DIR}/src/unix/udp.c

    ${LIBUV_DIR}/src/unix/android-ifaddrs.c
    ${LIBUV_DIR}/src/unix/linux-core.c
    ${LIBUV_DIR}/src/unix/linux-inotify.c
    ${LIBUV_DIR}/src/unix/linux-syscalls.c
    ${LIBUV_DIR}/src/unix/procfs-exepath.c
    ${LIBUV_DIR}/src/unix/pthread-fixes.c
    ${LIBUV_DIR}/src/unix/random-getentropy.c
    ${LIBUV_DIR}/src/unix/random-getrandom.c
    ${LIBUV_DIR}/src/unix/random-sysctl-linux.c
    ${LIBUV_DIR}/src/unix/epoll.c

    ${LIBUV_DIR}/src/unix/proctitle.c
)

add_library(uv STATIC ${SOURCES})
set_property(TARGET uv PROPERTY POSITION_INDEPENDENT_CODE ON)

target_include_directories(uv PRIVATE ${LIBUV_DIR}/src)
target_include_directories(uv PUBLIC ${LIBUV_DIR}/include)

check_type_size("void*" SIZEOF_VOID_P)
if (SIZEOF_VOID_P EQUAL 8)
    target_compile_definitions(uv PRIVATE _FILE_OFFSET_BITS=64 _LARGEFILE_SOURCE)
endif ()

target_compile_definitions(uv PRIVATE _GNU_SOURCE)
target_include_directories(uv PRIVATE ${LIBUV_DIR}/src/unix)

# Android优化配置
if(ANDROID)
    target_compile_options(uv PRIVATE
        -O3                          # 最高级别优化
        -flto=thin
        -fvisibility=hidden          # 隐藏符号，减小体积
        -ffunction-sections          # 拆分段，配合链接器瘦身
        -fdata-sections
        # 注意：不使用 -flto=thin，NDK 24存在LTO bug会导致异常处理崩溃
    )
    target_link_options(uv PRIVATE
        -Wl,--gc-sections            # 移除未使用代码
        -flto=thin
        -O3
        # 注意：不使用 -flto=thin，避免NDK LTO bug
    )
endif()


