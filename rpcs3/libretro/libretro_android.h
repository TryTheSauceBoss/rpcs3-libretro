#pragma once

// Android-only diagnostics: what an Android crash leaves behind.
//
// A native crash on Android ends RetroArch with no message of its own. Fatal
// signals the core's own code does not handle (SIGSYS, which is Android's
// seccomp filter refusing a system call, SIGABRT, SIGILL, SIGBUS, SIGFPE) are
// written to <system>/rpcs3/rpcs3_android_trace.log, with a backtrace, before
// the previous handler gets them. A one-second heartbeat in the same file
// records memory use, so a process the system killed for memory (which no
// signal handler can see) shows as a heartbeat that stops with the memory
// climbing. A clean unload writes a closing line, so a trace without one is a
// run that did not end cleanly.
//
// The previous run's file is kept as rpcs3_android_trace.log.prev.

#include <string>
#include <signal.h>

#ifdef __ANDROID__
void lr_android_diag_start(const std::string& rpcs3_dir);
void lr_android_diag_stop();
// One line of the trace, marking where the core is (boot started, firmware
// installed, and so on). Safe to call from any thread, and when the
// diagnostics are not running.
void lr_android_diag_note(const char* text);
// The main thread goes into the core and comes out of it (retro_load_game, retro_run).
// If it stays in one place for seconds, the trace log gets a backtrace of it.
void lr_android_diag_enter();
void lr_android_diag_leave();
// A SIGSEGV that RPCS3's own handler could not place in guest memory, with
// registers and a backtrace. Called from that handler, which then passes the
// fault on as before. Not for faults RPCS3 handles (those are normal).
void lr_android_diag_fault(int sig, siginfo_t* info, void* uctx);
#else
inline void lr_android_diag_start(const std::string&) {}
inline void lr_android_diag_stop() {}
inline void lr_android_diag_note(const char*) {}
inline void lr_android_diag_enter() {}
inline void lr_android_diag_leave() {}
inline void lr_android_diag_fault(int, siginfo_t*, void*) {}
#endif
