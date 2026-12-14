#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#ifndef _WIN32
#include <ucontext.h>
#if !defined(__ANDROID__)
#include <execinfo.h>
#endif
#endif

#include "build.h"
#include "jsrt.h"
#include "repl.h"
#include "runtime.h"
#include "util/file.h"
#include "util/debug.h"

/* Crash backtrace ---------------------------------------------------------
 * On non-Android use glibc execinfo. On Android, execinfo's backtrace() is
 * only declared from API 33 in bionic, so building against API 24 fails.
 * Use the NDK-provided <unwind.h> (_Unwind_Backtrace), available at every
 * API level, and print each frame instruction pointer. Symbols are kept in
 * the release binary (--strip-debug, not --strip-all), so the IPs can be
 * resolved with llvm-addr2line against this exact binary.
 */
/* Async-signal-safe crash reporting.
 * Old handler used fprintf/fflush/dladdr/_Unwind_Backtrace inside a signal
 * handler. On a heap-corruption SIGABRT (Scudo/MTE) malloc state is already
 * inconsistent, so those abort again and yield a bogus unwind
 * ("libunwind: unsupported .eh_frame_hdr version: 127") that cannot be
 * symbolized -- exactly what was seen on-device. New handler uses only
 * write(2) plus an AArch64/x86_64 frame-pointer (x29/x30 / rbp) chain walk,
 * independent of the corrupted .eh_frame_hdr. Build with -fno-omit-frame-pointer.
 */
/* Defined in util/free_guard.c; dumps last free() calls on crash. */
extern void jsrt_free_guard_dump(void);

static const char* sig_name(int sig) {
  switch (sig) {
    case SIGABRT: return "SIGABRT";
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS:  return "SIGBUS";
    case SIGFPE:  return "SIGFPE";
    case SIGILL:  return "SIGILL";
    default:      return "SIGNAL";
  }
}
static void safe_puts(const char* s) {
  size_t n = 0; while (s[n]) n++;
  (void)write(2, s, n);
}
static void safe_putptr(void* p) {
  char buf[32]; const char hex[] = "0123456789abcdef";
  unsigned long long v = (unsigned long long)(uintptr_t)p;
  int i = 0; buf[i++]='0'; buf[i++]='x';
  int started = 0;
  for (int shift = 60; shift >= 0; shift -= 4) {
    unsigned d = (unsigned)((v >> shift) & 0xf);
    if (d || started || shift == 0) { buf[i++]=hex[d]; started=1; }
  }
  (void)write(2, buf, (size_t)i);
}
static void safe_putint(int v) {
  char buf[16]; int i=0;
  if (v==0) buf[i++]='0';
  else { char t[16]; int j=0; while(v>0){t[j++]=(char)('0'+v%10); v/=10;} while(j>0) buf[i++]=t[--j]; }
  (void)write(2, buf, (size_t)i);
}
#ifndef _WIN32
static void segfault_handler(int sig, siginfo_t* info, void* ucontext) {
  safe_puts("\n=== FATAL "); safe_puts(sig_name(sig));
  safe_puts(" (signal "); safe_putint(sig); safe_puts(") ===\n");
  /* ASLR anchor: runtime address of a known symbol. Subtract its link-time
   * offset (nm <jsrt> | grep segfault_handler) to get the load base, then
   * addr2line every frame below with: llvm-addr2line -e <jsrt> <frame - base>.
   * This makes device backtraces exactly symbolizable regardless of PIE base. */
  safe_puts("ASLR_ANCHOR segfault_handler="); safe_putptr((void*)&segfault_handler); safe_puts("\n");
  /* si_addr is the exact faulting address: a small/ASCII value means a wild
   * pointer dereference, ~0 means null+offset, a stack address means overflow. */
  if (info) {
    safe_puts("Fault address (si_addr): "); safe_putptr((void*)info->si_addr);
    safe_puts("  si_code="); safe_putint(info->si_code); safe_puts("\n");
  }
  safe_puts("Fault PC + frame chain (llvm-addr2line -f -C <jsrt> <pc>):\n");
  void* pc = NULL;  /* fault PC, also printed in the tail summary */
#if defined(__aarch64__) || defined(__x86_64__)
  void** fp = NULL;
  if (ucontext) {
    ucontext_t* uc = (ucontext_t*)ucontext;
#if defined(__aarch64__)
    pc = (void*)uc->uc_mcontext.pc;
    fp = (void**)uc->uc_mcontext.regs[29];
#else
    pc = (void*)uc->uc_mcontext.gregs[REG_RIP];
    fp = (void**)uc->uc_mcontext.gregs[REG_RBP];
#endif
  }
  safe_puts("  PC "); safe_putptr(pc); safe_puts("\n");
  safe_puts("  #0 "); safe_putptr(pc); safe_puts("\n");
  for (int i = 1; i < 64 && fp; i++) {
    void* lr = fp[1];
    safe_puts("  #"); safe_putint(i); safe_puts(" "); safe_putptr(lr); safe_puts("\n");
    void** next = (void**)fp[0];
    if ((uintptr_t)next <= (uintptr_t)fp || ((uintptr_t)next-(uintptr_t)fp) > 1048576UL) break;
    fp = next;
  }
#else
  void* bt[32]; int n = backtrace(bt, 32);
  for (int i = 0; i < n; i++) { safe_puts("  #"); safe_putint(i); safe_puts(" "); safe_putptr(bt[i]); safe_puts("\n"); }
#endif
  safe_puts("=== END BACKTRACE ===\n");
  jsrt_free_guard_dump();
  /* Re-print the two decisive values LAST, after the 128-line alloc dump, so
   * they survive logcat buffer truncation (which dropped this section in the
   * last three on-device reports). */
  safe_puts("\n>>> FAULT SUMMARY (last line before crash) <<<\n");
  safe_puts(">>> si_addr=");
  if (info) safe_putptr((void*)info->si_addr); else safe_puts("(null)");
  safe_puts("  pc="); safe_putptr(pc);
  safe_puts("  sig="); safe_putint(sig); safe_puts("\n");
  safe_puts(">>> END FAULT SUMMARY <<<\n");
  signal(sig, SIG_DFL);
  raise(sig);
}
#endif /* !_WIN32 */

void PrintHelp(bool is_error);
void PrintVersion(const char* executable_path);

int main(int argc, char** argv) {
  // [JSRT-TURBO-FIX] The string-key atom bug (obj[s.charAt(0)] returning
  // undefined for single-char numeric keys) is fixed at the ENGINE level
  // by upstream patch 0004 (vm/src/common/property/string-key-lookup.inc),
  // which is compiled into libqjs.a. The atomless string-key fast path is
  // kept ENABLED; no kill switch and no JS monkey-patching are needed.

  // Ignore SIGPIPE - on Android (and other platforms), writing to a closed
  // pipe (e.g., when stdout/stderr is redirected) would kill the process
  // silently without this. This is the #1 cause of "nothing displayed" crashes.
#ifdef SIGPIPE
  signal(SIGPIPE, SIG_IGN);
#endif

  // Disable stdout buffering - on Android, stdout is typically a pipe (not a tty),
  // so it defaults to full buffering. If the process crashes, all buffered output
  // is lost. Setting unbuffered mode ensures all output is immediately visible.
  setvbuf(stdout, NULL, _IONBF, 0);

#ifndef _WIN32
  {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = segfault_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
  }
  JSRT_Dbg("signal handlers installed");
#endif
  // Always check if this executable contains embedded bytecode first
  // This handles self-contained executables with or without arguments
  int ret = JSRT_CmdRunEmbeddedBytecode(argv[0], argc, argv);
  JSRT_Dbg("embedded bytecode ret=%d", ret);
  if (ret == 0) {
    return ret;  // Successfully executed embedded bytecode
  }

  // Check for compact-node flag (enabled by default)
  bool compact_node = true;
  bool compile_cache_allowed = true;
  bool module_hook_trace = false;
  int script_arg_start = 1;

  // Handle explicit stdin flag
  if (argc == 2 && strcmp(argv[1], "-") == 0) {
    ret = JSRT_CmdRunStdin(false, true, module_hook_trace, argc, argv);
    return ret;
  }

  // Check for JSRT_NO_COMPILE_CACHE environment variable
  const char* no_cache_env = getenv("JSRT_NO_COMPILE_CACHE");
  if (no_cache_env &&
      (strcmp(no_cache_env, "1") == 0 || strcmp(no_cache_env, "true") == 0 || strcmp(no_cache_env, "yes") == 0)) {
    compile_cache_allowed = false;
  }

  // Process command line flags
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--compact-node") == 0) {
      compact_node = true;
      script_arg_start++;
    } else if (strcmp(argv[i], "--no-compact-node") == 0) {
      compact_node = false;
      script_arg_start++;
    } else if (strcmp(argv[i], "--no-compile-cache") == 0) {
      compile_cache_allowed = false;
      script_arg_start++;
    } else if (strcmp(argv[i], "--trace-module-hooks") == 0) {
      module_hook_trace = true;
      script_arg_start++;
    } else {
      // Stop processing flags when we hit a non-flag
      break;
    }
  }

  if (argc < script_arg_start + 1) {
    // If no embedded bytecode and no arguments, check for piped stdin input
    if (!isatty(STDIN_FILENO)) {
      ret = JSRT_CmdRunStdin(compact_node, compile_cache_allowed, module_hook_trace, argc, argv);
      return ret;
    }

    // No embedded bytecode and no piped input - start REPL
    return JSRT_CmdRunREPL(argc, argv);
  }

  const char* command = argv[script_arg_start];

  // Handle special commands
  if (strcmp(command, "help") == 0 || strcmp(command, "--help") == 0 || strcmp(command, "-h") == 0) {
    PrintHelp(false);
    return 0;
  }

  if (strcmp(command, "version") == 0 || strcmp(command, "--version") == 0 || strcmp(command, "-v") == 0) {
    PrintVersion(argv[0]);
    return 0;
  }

  if (strcmp(command, "build") == 0) {
    if (argc < 3) {
      fprintf(stderr, "Error: build command requires a filename\n");
      fprintf(stderr, "Usage: jsrt build <filename> [target]\n");
      return 1;
    }
    const char* filename = argv[2];
    const char* target = argc >= 4 ? argv[3] : NULL;
    return BuildExecutable(argv[0], filename, target);
  }

  if (strcmp(command, "repl") == 0) {
    return JSRT_CmdRunREPL(argc - script_arg_start, argv + script_arg_start);
  }

  // If no embedded bytecode, handle regular file execution
  // In compact-node mode, prepend argv[0] (executable path) to match Node.js behavior
  // where process.argv[0] is the Node executable and process.argv[1] is the script
  if (compact_node) {
    // Create new argv array with executable path prepended
    int new_argc = argc - script_arg_start + 1;
    char** new_argv = (char**)malloc((new_argc + 1) * sizeof(char*));
    new_argv[0] = argv[0];  // Executable path
    for (int i = 0; i < argc - script_arg_start; i++) {
      new_argv[i + 1] = argv[script_arg_start + i];
    }
    new_argv[new_argc] = NULL;

    JSRT_Dbg("running file: %s", command);
    ret = JSRT_CmdRunFile(command, compact_node, compile_cache_allowed, module_hook_trace, new_argc, new_argv);
    JSRT_Dbg("file ret=%d", ret);
    free(new_argv);
  } else {
    ret = JSRT_CmdRunFile(command, compact_node, compile_cache_allowed, module_hook_trace, argc - script_arg_start,
                          argv + script_arg_start);
  }

  return ret;
}

void PrintHelp(bool is_error) {
  fprintf(is_error ? stderr : stdout,
          "Welcome to jsrt, a small JavaScript runtime.\n"
          "Author:   LEI Zongmin <leizongmin@gmail.com>\n"
          "Homepage: https://github.com/leizongmin/jsrt\n"
          "License:  MIT\n"
          "\n"
          "Usage: jsrt <filename> [args]            Run script file\n"
          "       jsrt --no-compact-node <file> [args] Disable Node.js compact mode\n"
          "       jsrt <url> [args]                 Run script from URL\n"
          "       jsrt build <filename> [target]    Create self-contained binary file\n"
          "       jsrt repl                         Run REPL\n"
          "       jsrt version                      Print version\n"
          "       jsrt help                         Print this help message\n"
          "       jsrt -                            Read JavaScript code from stdin\n"
          "       echo 'code' | jsrt                Pipe JavaScript code from stdin\n"
          "\n"
          "Node.js Compatibility:\n"
          "  Enabled by default                   Compact Node.js mode is always on:\n"
          "                                        - Load modules without 'node:' prefix\n"
          "                                        - Provide __dirname and __filename\n"
          "                                        - Expose global process object\n"
          "  --no-compact-node                     Disable compact Node.js mode\n"
          "\n"
          "Module System:\n"
          "  --no-compile-cache                    Disable compilation cache\n"
          "  --trace-module-hooks                  Enable verbose hook execution tracing\n"
          "\n");
}

void PrintVersion(const char* executable_path) {
#ifdef JSRT_VERSION
  const char* version = JSRT_VERSION;
#else
  const char* version = "unknown";
#endif

  printf("jsrt v%s\n", version);
  printf("A lightweight, fast JavaScript runtime built on QuickJS and libuv\n");
  printf("Copyright © 2024-2025 LEI Zongmin\n");
  printf("License: MIT\n");
}
