#ifdef __ANDROID__

#include "libretro_android.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <mutex>
#include <thread>

#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unwind.h>

// What a crash handler may use: write(2) on a descriptor opened beforehand and
// buffers that already exist. Nothing here allocates once a signal arrives.

namespace
{
	int g_fd = -1;
	std::atomic<bool> g_running{false};
	std::atomic<bool> g_in_handler{false};
	std::chrono::steady_clock::time_point g_start;

	constexpr int k_signals[] = {SIGSYS, SIGABRT, SIGILL, SIGBUS, SIGFPE};
	struct sigaction g_old_actions[sizeof(k_signals) / sizeof(k_signals[0])];
	bool g_installed = false;
	struct sigaction g_old_usr2;

	// Whether RetroArch's main thread is in the core (1) or in RetroArch (0), and
	// since when. A main thread stuck in either for seconds is what makes
	// Android say the app is not responding.
	std::atomic<int> g_main_state{2}; // 2: no call has come yet
	std::atomic<long long> g_main_since_ms{0};
	std::atomic<int> g_main_tid{0};
	std::atomic<long long> g_last_dump_ms{-100000};
	std::atomic<int> g_dumps{0};

	long long now_ms()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_start).count();
	}

	std::thread g_heartbeat;
	std::mutex g_hb_mutex;
	std::condition_variable g_hb_cv;

	void put(const char* text)
	{
		if (g_fd < 0 || !text)
			return;
		std::size_t left = std::strlen(text);
		while (left)
		{
			const ssize_t n = ::write(g_fd, text, left);
			if (n <= 0)
				return;
			text += n;
			left -= static_cast<std::size_t>(n);
		}
	}

	// Decimal and hexadecimal without printf, which is not async-signal-safe
	void put_u64(unsigned long long v)
	{
		char buf[24];
		int i = 23;
		buf[i] = 0;
		do
		{
			buf[--i] = static_cast<char>('0' + (v % 10));
			v /= 10;
		} while (v && i > 0);
		put(buf + i);
	}

	void put_hex(unsigned long long v)
	{
		char buf[24];
		int i = 23;
		buf[i] = 0;
		do
		{
			buf[--i] = "0123456789abcdef"[v & 15];
			v >>= 4;
		} while (v && i > 2);
		buf[--i] = 'x';
		buf[--i] = '0';
		put(buf + i);
	}

	const char* signal_name(int sig)
	{
		switch (sig)
		{
		case SIGSYS: return "SIGSYS (system call refused by the seccomp filter)";
		case SIGABRT: return "SIGABRT (abort)";
		case SIGILL: return "SIGILL (illegal instruction)";
		case SIGBUS: return "SIGBUS (bus error)";
		case SIGFPE: return "SIGFPE (arithmetic fault)";
		default: return "signal";
		}
	}

	struct backtrace_state
	{
		void* frames[48];
		int count = 0;
	};

	_Unwind_Reason_Code unwind_cb(struct _Unwind_Context* ctx, void* arg)
	{
		auto* state = static_cast<backtrace_state*>(arg);
		const uintptr_t pc = _Unwind_GetIP(ctx);
		if (pc)
		{
			if (state->count >= 48)
				return _URC_END_OF_STACK;
			state->frames[state->count++] = reinterpret_cast<void*>(pc);
		}
		return _URC_NO_REASON;
	}

	void put_elapsed()
	{
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_start).count();
		put_u64(static_cast<unsigned long long>(ms / 1000));
		put(".");
		const unsigned long long frac = static_cast<unsigned long long>(ms % 1000);
		if (frac < 100)
			put("0");
		if (frac < 10)
			put("0");
		put_u64(frac);
		put("s ");
	}

	int signal_index(int sig)
	{
		for (std::size_t i = 0; i < sizeof(k_signals) / sizeof(k_signals[0]); i++)
		{
			if (k_signals[i] == sig)
				return static_cast<int>(i);
		}
		return -1;
	}

	void put_backtrace()
	{
		backtrace_state state;
		_Unwind_Backtrace(unwind_cb, &state);
		for (int i = 0; i < state.count; i++)
		{
			put("  #");
			put_u64(static_cast<unsigned long long>(i));
			put(" ");
			put_hex(reinterpret_cast<unsigned long long>(state.frames[i]));
			Dl_info dl{};
			if (dladdr(state.frames[i], &dl) && dl.dli_fname)
			{
				put(" ");
				put(dl.dli_fname);
				put(" +");
				put_hex(reinterpret_cast<unsigned long long>(state.frames[i]) - reinterpret_cast<unsigned long long>(dl.dli_fbase));
				if (dl.dli_sname)
				{
					put(" ");
					put(dl.dli_sname);
				}
			}
			put("\n");
		}
	}

	// SIGUSR2, sent by the heartbeat thread to the main thread when it has not
	// left the core (or RetroArch) for seconds: where it is standing.
	void stuck_handler(int, siginfo_t*, void* uctx)
	{
		put("  main thread is here:\n");
#if defined(__aarch64__)
		if (uctx)
		{
			const auto* uc = static_cast<const ucontext_t*>(uctx);
			put("  pc=");
			put_hex(static_cast<unsigned long long>(uc->uc_mcontext.pc));
			put("\n");
		}
#else
		(void)uctx;
#endif
		put_backtrace();
		::fsync(g_fd);
	}

	void write_fatal(int sig, siginfo_t* info, void* uctx)
	{
		// A fault inside the handler goes straight to the previous action
		if (!g_in_handler.exchange(true))
		{
			put("\n");
			put_elapsed();
			put("FATAL ");
			put(signal_name(sig));
			put("\n  si_code=");
			put_u64(static_cast<unsigned long long>(info ? info->si_code : 0));
			if (info && sig == SIGSYS)
			{
				// siginfo for SIGSYS: the union starts at byte 16 with the address of the
				// system call instruction (8 bytes), then the system call number (int).
				// Read by offset so this does not depend on the headers' field names.
				int syscall_nr = -1;
				unsigned long long call_addr = 0;
				std::memcpy(&call_addr, reinterpret_cast<const char*>(info) + 16, sizeof(call_addr));
				std::memcpy(&syscall_nr, reinterpret_cast<const char*>(info) + 24, sizeof(syscall_nr));
				put(" syscall=");
				put_u64(static_cast<unsigned long long>(static_cast<unsigned int>(syscall_nr)));
				put(" at ");
				put_hex(call_addr);
			}
			else if (info)
			{
				put(" si_addr=");
				put_hex(reinterpret_cast<unsigned long long>(info->si_addr));
			}
			put("\n");
#if defined(__aarch64__)
			if (uctx)
			{
				const auto* uc = static_cast<const ucontext_t*>(uctx);
				put("  pc=");
				put_hex(static_cast<unsigned long long>(uc->uc_mcontext.pc));
				put(" sp=");
				put_hex(static_cast<unsigned long long>(uc->uc_mcontext.sp));
				put(" lr=");
				put_hex(static_cast<unsigned long long>(uc->uc_mcontext.regs[30]));
				put("\n");
			}
#else
			(void)uctx;
#endif

			put_backtrace();
			::fsync(g_fd);
		}
	}

	void fatal_handler(int sig, siginfo_t* info, void* uctx)
	{
		write_fatal(sig, info, uctx);

		// Give the signal to what handled it before this: Android's own handler
		// writes the system's crash report, which is what a bug report needs too.
		const int idx = signal_index(sig);
		if (idx >= 0)
			::sigaction(sig, &g_old_actions[idx], nullptr);
		else
			::signal(sig, SIG_DFL);
		::raise(sig);
	}

	// One value of a "Name:   123 kB" line of a /proc file
	bool read_proc_kb(const char* path, const char* key, unsigned long long& out)
	{
		FILE* f = std::fopen(path, "r");
		if (!f)
			return false;
		char line[256];
		const std::size_t key_len = std::strlen(key);
		bool found = false;
		while (std::fgets(line, sizeof(line), f))
		{
			if (!std::strncmp(line, key, key_len))
			{
				out = std::strtoull(line + key_len, nullptr, 10);
				found = true;
				break;
			}
		}
		std::fclose(f);
		return found;
	}

	void heartbeat_loop()
	{
		unsigned long long peak_rss = 0;
		unsigned beat = 0;
		std::unique_lock<std::mutex> lock(g_hb_mutex);
		while (g_running)
		{
			unsigned long long rss = 0, vsz = 0, threads = 0, avail = 0, swapfree = 0;
			read_proc_kb("/proc/self/status", "VmRSS:", rss);
			read_proc_kb("/proc/self/status", "VmSize:", vsz);
			read_proc_kb("/proc/self/status", "Threads:", threads);
			read_proc_kb("/proc/meminfo", "MemAvailable:", avail);
			read_proc_kb("/proc/meminfo", "SwapFree:", swapfree);
			if (rss > peak_rss)
				peak_rss = rss;

			char line[256];
			std::snprintf(line, sizeof(line), "%u.0s heartbeat rss=%llu MB peak=%llu MB virt=%llu MB threads=%llu available=%llu MB swapfree=%llu MB\n",
				beat, rss / 1024, peak_rss / 1024, vsz / 1024, threads, avail / 1024, swapfree / 1024);
			// Not through put_elapsed: the beat number is the elapsed whole seconds
			put(line);
			beat++;

			const int state = g_main_state.load();
			const long long now = now_ms();
			if (state != 2 && now - g_main_since_ms.load() > 4000 && now - g_last_dump_ms.load() > 10000 && g_dumps.load() < 8)
			{
				g_last_dump_ms = now;
				g_dumps++;
				char note[160];
				std::snprintf(note, sizeof(note), "%u.0s main thread has been %s for %llu s\n", beat - 1,
					state == 1 ? "inside the core" : "in RetroArch, not calling the core",
					static_cast<unsigned long long>((now - g_main_since_ms.load()) / 1000));
				put(note);
				if (const int tid = g_main_tid.load())
					::syscall(SYS_tgkill, ::getpid(), tid, SIGUSR2);
			}

			g_hb_cv.wait_for(lock, std::chrono::seconds(1), [] { return !g_running.load(); });
		}
	}
}

void lr_android_diag_fault(int sig, siginfo_t* info, void* uctx)
{
	if (g_fd >= 0)
		write_fatal(sig, info, uctx);
}

void lr_android_diag_enter()
{
	g_main_since_ms = now_ms();
	g_main_state = 1;
}

void lr_android_diag_leave()
{
	g_main_since_ms = now_ms();
	g_main_state = 0;
}

void lr_android_diag_note(const char* text)
{
	if (g_fd < 0 || !g_running)
		return;
	put_elapsed();
	put(text);
	put("\n");
}

void lr_android_diag_start(const std::string& rpcs3_dir)
{
	if (g_running.exchange(true))
		return;

	g_start = std::chrono::steady_clock::now();
	g_in_handler = false;

	::mkdir(rpcs3_dir.c_str(), 0775);
	const std::string path = rpcs3_dir + "/rpcs3_android_trace.log";
	::rename(path.c_str(), (path + ".prev").c_str());
	g_fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0664);
	if (g_fd < 0)
	{
		g_running = false;
		return;
	}

	put("RPCS3 libretro Android trace. A line saying the core was unloaded cleanly ends a run that went well;\n"
		"without it the process was ended from outside (check the last heartbeat for memory) or crashed.\n");

	// An alternate stack so a stack overflow can still be reported
	static char alt_stack[64 * 1024];
	stack_t ss{};
	ss.ss_sp = alt_stack;
	ss.ss_size = sizeof(alt_stack);
	ss.ss_flags = 0;
	::sigaltstack(&ss, nullptr);

	for (std::size_t i = 0; i < sizeof(k_signals) / sizeof(k_signals[0]); i++)
	{
		struct sigaction sa{};
		sa.sa_sigaction = fatal_handler;
		sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
		sigemptyset(&sa.sa_mask);
		::sigaction(k_signals[i], &sa, &g_old_actions[i]);
	}
	{
		struct sigaction sa{};
		sa.sa_sigaction = stuck_handler;
		sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
		sigemptyset(&sa.sa_mask);
		::sigaction(SIGUSR2, &sa, &g_old_usr2);
		g_main_tid = static_cast<int>(::syscall(SYS_gettid));
	}
	g_installed = true;

	g_heartbeat = std::thread(heartbeat_loop);
}

void lr_android_diag_stop()
{
	if (!g_running.exchange(false))
		return;

	{
		std::lock_guard<std::mutex> lock(g_hb_mutex);
	}
	g_hb_cv.notify_all();
	if (g_heartbeat.joinable())
		g_heartbeat.join();

	if (g_installed)
	{
		for (std::size_t i = 0; i < sizeof(k_signals) / sizeof(k_signals[0]); i++)
			::sigaction(k_signals[i], &g_old_actions[i], nullptr);
		::sigaction(SIGUSR2, &g_old_usr2, nullptr);
		g_installed = false;
	}

	if (g_fd >= 0)
	{
		put_elapsed();
		put("core unloaded cleanly\n");
		::fsync(g_fd);
		::close(g_fd);
		g_fd = -1;
	}
}

#endif // __ANDROID__
