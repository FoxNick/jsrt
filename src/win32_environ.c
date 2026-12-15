/* win32_environ.c
 * The prebuilt turbo.13 QuickJS library (libqjs.a) references __imp__environ
 * (MSVC dllimport-style environ pointer). MinGW/UCRT provides the environment
 * through __p__environ() but no __imp_ alias. Provide the alias, initialized
 * at load time via a constructor, so the static link resolves and environ
 * points at the real process environment.
 * Compiled only on Windows.
 */
#ifdef _WIN32
#include <stdlib.h>

static char** jsrt_environ_value = NULL;
char*** __imp__environ = &jsrt_environ_value;

__attribute__((constructor)) static void jsrt_init_environ(void) {
  jsrt_environ_value = *__p__environ();
}
#endif
