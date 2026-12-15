#pragma once
// Declarations shared by the resources translation units (resources.cpp, resources_coords.cpp, biomes.cpp). Not a public header.
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <windows.h>

namespace rs
{
	void RefreshCoordinateEstimates();   // resources_coords.cpp; called every step by resources.cpp
}

namespace rs::res
{
	// The map context of the current step: written by the game-thread step under g_mapLock.
	struct Ctx { bool valid = false; std::uintptr_t mgr = 0, player = 0; int planetId = 0; };
	extern Ctx g_ctx;
	extern std::uintptr_t g_base;      // module base of the game
	extern std::uintptr_t g_globalG;   // address of the global that holds G (resolved at start-up)
	extern bool g_haveTask;            // the per-frame step runs on a game-thread task (or an external tick)
	extern std::atomic<bool> g_worldGone;   // the game left the planet (a loading screen, fast travel) since the map was last cleared

	inline std::uint64_t GridKey(int a, int b) { return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) << 32) | static_cast<std::uint32_t>(b); }
	int BiomeGrid(float metres);   // 100 m grid cell of a coordinate

	std::uintptr_t GetPlayer();
	std::string PoolString(std::uintptr_t p);   // a game string (inline or pooled)
	bool ReadPos(std::uintptr_t ref, float* xyz);
	std::uintptr_t GuardedFormLookup(std::uint32_t id);
	bool ReadPlayerBiome(std::uintptr_t player, int* planet, int* biome);
	void ReadBiomeNames(std::uintptr_t form, std::string& name, std::string& editor);

	using GetPlanetFn = std::uint8_t (*)(void* ref, int* planetId, int* other);
	extern GetPlanetFn g_getPlanet;   // the game function behind ReadPlayerBiome

	// ---- biomes.cpp: biome records and the 100 m cell grid they are sampled into
	struct BiomeEntry { std::string name, editor; unsigned color = 0, rgb = 0; };
	// Tagged 100 m cells wrap every 25.6 km. Even the widest view (12 km)
	// fits without collisions. Protect its cells from distant background scans.
	struct BiomeCell { int x{}, y{}; std::uint32_t id{}; };
	extern std::unordered_map<std::uint32_t, BiomeEntry> g_biomes;
	extern std::array<BiomeCell, 256 * 256> g_biomeCells;
	extern size_t g_biomeCount;
	extern int g_viewGX, g_viewGY;
	inline BiomeCell& BiomeSlot(int x, int y) { return g_biomeCells[(x & 255) + 256 * (y & 255)]; }
	extern std::unordered_set<std::int64_t> g_biomeRetry;
	extern std::deque<std::pair<std::int64_t, DWORD>> g_retryOrder;
	extern std::string g_playerBiome;
	extern bool g_biomeReady;
	extern DWORD g_biomeCheck, g_biomeReport;
	extern unsigned g_biomeQueries, g_biomeHits, g_biomeFailures;
	void ExpireBiomeRetries(DWORD now);
	void ClearBiomeGrid();
	std::uint32_t BiomeAtGrid(std::uintptr_t world, int x, int y);
	const BiomeEntry* CacheBiome(std::uint32_t id);
	void CheckBiomePath(float px, float py);
	void SampleBiome(float x, float y);
}
