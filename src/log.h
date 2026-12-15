#pragma once
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <windows.h>

// Log file: Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log. Log() appends a line; every part of the plugin (including the hot-reload
// stub and earlier reloaded cores) writes to the same file. Each module keeps one append-only handle open (opened on first use, shared with the
// other modules, closed by LogClose) and writes a line with a single WriteFile; implementation in log.cpp.
namespace rs
{
	inline std::atomic<bool> g_verboseLogs{ false };
	inline bool VerboseLogsEnabled() { return g_verboseLogs.load(std::memory_order_relaxed); }
	inline void SetVerboseLogs(bool enabled) { g_verboseLogs.store(enabled, std::memory_order_relaxed); }

	// Folder for the mod's own data: settings.ini (remembered views) and controls.ini (key bindings). Created and resolved once.
	const std::filesystem::path& DataDir();
	const std::filesystem::path& LogPath();

	void Log(const char* fmt, ...);
	// Closes this module's log handle (the next Log reopens it). Call when the module stops or unloads.
	void LogClose();

	// Cheap gate for RS_LOG_THROTTLED: true at most once per `intervalMs` for the given per-call-site timestamp.
	inline bool LogThrottleOpen(std::atomic<unsigned long>& last, unsigned long intervalMs)
	{
		const unsigned long now = GetTickCount() | 1;   // never 0, so 0 means "never logged"
		unsigned long prev = last.load(std::memory_order_relaxed);
		if (prev != 0 && now - prev < intervalMs) return false;
		return last.compare_exchange_strong(prev, now, std::memory_order_relaxed);
	}
}

// Guard argument evaluation, formatting and file I/O for optional diagnostics.
#define RS_VERBOSE_LOG(...) do { if (::rs::VerboseLogsEnabled()) ::rs::Log(__VA_ARGS__); } while (false)

// Logs at most once per `interval_ms` from this call site (arguments are not evaluated when throttled). For messages in per-frame code.
#define RS_LOG_THROTTLED(interval_ms, ...) do { \
		static ::std::atomic<unsigned long> rsLogLast_{ 0 }; \
		if (::rs::LogThrottleOpen(rsLogLast_, (interval_ms))) ::rs::Log(__VA_ARGS__); \
	} while (false)
