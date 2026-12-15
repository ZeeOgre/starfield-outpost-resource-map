#pragma once
// One SEH-guarded read helper for the whole plugin. Reading game memory can fault (stale pointer, freed object); these never throw
// and never crash: they return false and leave `out` unspecified when the address is not readable.
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace rs
{
	// Copies n bytes from `address` into `dst`. False when any byte is unreadable.
	inline bool SafeReadBytes(std::uintptr_t address, void* dst, std::size_t n)
	{
		__try { std::memcpy(dst, reinterpret_cast<const void*>(address), n); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	// Reads one trivially copyable value.
	template <class T>
	inline bool SafeRead(std::uintptr_t address, T& out)
	{
		static_assert(std::is_trivially_copyable_v<T>, "SafeRead needs a plain value type");
		return SafeReadBytes(address, &out, sizeof(T));
	}
	template <class T>
	inline bool SafeRead(const void* address, T& out) { return SafeRead(reinterpret_cast<std::uintptr_t>(address), out); }
}
