# Windows (MinGW/MSVC) libuv build fixes.
# libuv 1.43 ships its own CMakeLists that already handles Windows; this file
# only applies defensive compile definitions so the jsrt top-level build works
# with MinGW cross-compilation. Kept intentionally minimal.
if(WIN32)
  add_definitions(-D_WIN32_WINNT=0x0600)
  add_definitions(-DWIN32_LEAN_AND_MEAN)
endif()
