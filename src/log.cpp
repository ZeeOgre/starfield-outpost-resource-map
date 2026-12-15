#include "log.h"

#include <cstdarg>
#include <shlobj.h>

namespace rs
{
	namespace
	{
		std::filesystem::path DocumentsSubdir(const wchar_t* sub)
		{
			PWSTR docs = nullptr;
			std::filesystem::path p;
			if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) p = docs;
			CoTaskMemFree(docs);
			p /= sub;
			std::error_code ec;
			std::filesystem::create_directories(p, ec);
			return p;
		}

		// One append handle per module. FILE_APPEND_DATA makes each WriteFile an atomic append, also across the handles of the stub and
		// the reloaded cores, so no lock is needed around the write itself.
		std::atomic<HANDLE> g_file{ nullptr };
		SRWLOCK             g_openLock = SRWLOCK_INIT;
		std::atomic<DWORD>  g_openFailedAt{ 0 };

		HANDLE OpenFile()
		{
			AcquireSRWLockExclusive(&g_openLock);
			HANDLE h = g_file.load(std::memory_order_acquire);
			if (!h) {
				const DWORD now = GetTickCount() | 1;
				const DWORD failed = g_openFailedAt.load(std::memory_order_relaxed);
				if (failed == 0 || now - failed >= 5000) {   // a log that cannot be opened is retried every 5 s, not on every line
					h = CreateFileW(LogPath().c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
					if (h == INVALID_HANDLE_VALUE) { h = nullptr; g_openFailedAt.store(now, std::memory_order_relaxed); }
					else g_file.store(h, std::memory_order_release);
				}
			}
			ReleaseSRWLockExclusive(&g_openLock);
			return h;
		}
	}

	const std::filesystem::path& DataDir()
	{
		static const std::filesystem::path path = DocumentsSubdir(L"My Games\\Starfield\\SFSE\\OutpostResourceMap");
		return path;
	}

	const std::filesystem::path& LogPath()
	{
		static const std::filesystem::path path = DocumentsSubdir(L"My Games\\Starfield\\SFSE\\Logs") / L"OutpostResourceMap.log";
		return path;
	}

	void Log(const char* fmt, ...)
	{
		char buf[1100];
		SYSTEMTIME t;
		GetLocalTime(&t);
		int n = snprintf(buf, sizeof(buf), "[%02d:%02d:%02d] ", t.wHour, t.wMinute, t.wSecond);
		va_list a;
		va_start(a, fmt);
		const int m = vsnprintf(buf + n, sizeof(buf) - n - 1, fmt, a);
		va_end(a);
		if (m < 0) return;
		n += (n + m < static_cast<int>(sizeof(buf)) - 1) ? m : static_cast<int>(sizeof(buf)) - 2 - n;
		buf[n++] = '\n';

		HANDLE h = g_file.load(std::memory_order_acquire);
		if (!h) h = OpenFile();
		if (!h) return;
		DWORD written = 0;
		WriteFile(h, buf, static_cast<DWORD>(n), &written, nullptr);
	}

	void LogClose()
	{
		AcquireSRWLockExclusive(&g_openLock);
		if (HANDLE h = g_file.exchange(nullptr, std::memory_order_acq_rel)) CloseHandle(h);
		ReleaseSRWLockExclusive(&g_openLock);
	}
}
