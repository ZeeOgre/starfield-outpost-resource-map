// Data source: calls the same engine routine the game's own "ResourceVeinHasKeyword" Papyrus native uses to answer
// "which resources exist at this coordinate". No address is hard-coded: the functions and globals come from the Address Library (addr.h),
// the player class from its RTTI name. Structure offsets are named in offsets.h and validated at run time (see Prepare, GetPlayer).
//   queryAt(mgr, const float* pos, Vec* out)  -> appends BGSResource* for that spot; free(unused, p) frees the returned buffer
//   getPlanet(ref, int* planetId, int* other)
#include "resources.h"
#include "beacon.h"
#include "log.h"
#include "addr.h"
#include "offsets.h"
#include "surfacemap.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstring>
#include <atomic>
#include <map>
#include <array>
#include <deque>
#include <mutex>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rs
{
	static std::atomic<bool> g_useGameResourceColors{ true };
	static std::atomic<bool> g_paletteDirty{ false };
	void SetUseGameResourceColors(bool enabled) { if (g_useGameResourceColors.exchange(enabled) != enabled) g_paletteDirty = true; }
	bool UseGameResourceColors() { return g_useGameResourceColors.load(); }
	static std::atomic<bool> g_biomeOverlay{ false };
	void SetBiomeOverlay(bool enabled) { if (g_biomeOverlay.exchange(enabled) != enabled) g_paletteDirty = true; }
	bool BiomeOverlayEnabled() { return g_biomeOverlay.load(); }
	static std::mutex g_coordinateLock;
	struct CoordinateRequest { float xyz[3]{}; int generation = -1; DWORD requestedAt = 0; unsigned session = 0; };
	// Native plain-value surface coordinate: face byte at0, normalized U/V doubles at8/10.
	struct SurfaceCoordinate { unsigned char face = 255, padding[7]{}; double u = NAN, v = NAN; };
	static_assert(sizeof(SurfaceCoordinate) == 24);
	struct CoordinateAnchor { double x = 0, y = 0, lat = 0, lon = 0; std::uint32_t form = 0, handle = 0; SurfaceCoordinate surface; };
	struct CoordinateCalibration {
		int generation = -1, count = 0; std::uint32_t planet = 0; std::uintptr_t world = 0; CoordinateAnchor anchors[3]{};
		unsigned checks = 0; double maxResidual = 0;
	};
	static CoordinateCalibration g_coordinateCalibration;
	static std::unordered_set<std::uint64_t> g_coordinateChecks;
	static void ObserveCoordinateAnchor(std::uint32_t form, std::uint32_t handle, const float* xyz, const double* pair);
	static CoordinateRequest g_coordinateRequest;
	static std::atomic<bool> g_pointPending{ false };
	static std::atomic<bool> g_coordinateDisplayEnabled{ false };
	void SetCoordinateDisplayEnabled(bool enabled) { g_coordinateDisplayEnabled = enabled; }
	bool CoordinateSamplingNeeded() { return g_coordinateDisplayEnabled.load(); }
	static CoordinateEstimate g_playerCoordinates, g_selectedCoordinates;
	static void RefreshCoordinateEstimates();

	void RequestMapCoordinates(float x, float y, float z, bool fresh)
	{
		if (!std::isfinite(x) || !std::isfinite(y) || std::fabs(x) > 1e7f || std::fabs(y) > 1e7f) return;
		std::lock_guard lock(g_coordinateLock);
		const int generation = MapGeneration();
		const bool changed = generation != g_coordinateRequest.generation || x != g_coordinateRequest.xyz[0]
			|| y != g_coordinateRequest.xyz[1] || !(z == g_coordinateRequest.xyz[2] || (std::isnan(z) && std::isnan(g_coordinateRequest.xyz[2])));
		if (fresh) g_selectedCoordinates.valid = false;
		g_coordinateRequest = { { x, y, z }, generation, GetTickCount(), g_coordinateRequest.session + unsigned(fresh) };
		if (changed || !g_selectedCoordinates.valid) g_pointPending = true;
	}

	void GetCoordinateEstimates(CoordinateEstimate& player, CoordinateEstimate& selected)
	{
		std::lock_guard lock(g_coordinateLock);
		player = g_playerCoordinates; selected = g_selectedCoordinates;
		const auto now = GetTickCount(); const int generation = MapGeneration();
		for (auto* value : { &player, &selected })
			if (!WorldActive() || value->generation != generation || now - value->sampledAt > 2500) value->valid = false;
	}

	static std::atomic<bool> g_handscannerOpen{ false };
	static std::atomic<int> g_scannerDiagnosticRequest{ 0 };
	void ObserveHandscanner(bool open) {
		g_handscannerOpen.store(open);
		if (VerboseLogsEnabled()) g_scannerDiagnosticRequest.store(open ? 2 : 1);
	}
	namespace
	{

		using QueryAtFn = void (*)(void* mgr, const void* pos, void* outVec);
		using GetPlanetFn = std::uint8_t (*)(void* ref, int* planetId, int* other);
		using FreeFn = void (*)(void* unused, void* p);

		struct Vec3Q { std::uintptr_t begin, end, cap; };

		std::uintptr_t g_base = 0;
		std::uintptr_t g_globalG = 0;      // address of the global that holds G (resolved at start-up)
		std::uintptr_t g_playerVtbl = 0;   // PlayerCharacter vtable (RTTI, cross-checked with the Address Library)
		bool           g_resourcesOk = false;   // everything the outpost panel and maps need was found
		QueryAtFn      g_query = nullptr;
		GetPlanetFn    g_getPlanet = nullptr;
		FreeFn         g_free = nullptr;

		std::atomic<RingRange> g_panelRings{ RingRange{} };

		std::mutex g_lock;
		Snapshot   g_latest;      // written on the game thread (or render thread fallback)
		bool       g_haveTask = false;
		DWORD      g_lastTick = 0;
		std::string g_lastLogged;
		std::string g_lastStatus;
		int            g_dbgCur = 0;
		int            g_dbgPlanet = 0;

		template <class T>
		bool Rd(std::uintptr_t addr, T& out)
		{
			__try { out = *reinterpret_cast<const T*>(addr); return true; }
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		// ---- the live PlayerCharacter
		// A global in the game's data holds the pointer (Address Library id addr::PlayerPointer). It is null before a game is loaded, so every read is
		// checked: the object must carry the PlayerCharacter vtable and the player's form id (0x14).
		std::uintptr_t g_playerGlobal = 0;   // address of the global that holds the pointer (0 = unknown for this game version)

		std::uintptr_t GetPlayer()
		{
			if (!g_playerGlobal) return 0;
			std::uintptr_t p = 0, vt = 0;
			std::uint32_t fid = 0;
			if (!Rd(g_playerGlobal, p) || p < 0x10000 || (p & 7) || !Rd(p, vt) || vt != g_playerVtbl || !Rd(p + off::kFormId, fid) || fid != 0x14) return 0;
			static bool s_logged = false;
			if (!s_logged) { s_logged = true; Log("player found: %p (global at rva 0x%llX)", reinterpret_cast<void*>(p), static_cast<unsigned long long>(g_playerGlobal - g_base)); }
			return p;
		}

		// Mirrors the engine's BSFixedString pool entry access: chars at +0x18, bit1 of flags(+0x14) => indirection via +0x08.
		std::string PoolString(std::uintptr_t p)
		{
			if (!p) return {};
			std::uint32_t fl = 0;
			if (!Rd(p + off::kPoolFlags, fl)) return {};
			for (int i = 0; i < 8 && (fl >> 1 & 1); ++i) {
				std::uintptr_t q = 0;
				if (!Rd(p + off::kPoolIndirect, q) || !q) return {};
				p = q;
				if (!Rd(p + off::kPoolFlags, fl)) return {};
			}
			char buf[96]{};
			for (int i = 0; i < 95; ++i) {
				char c = 0;
				if (!Rd(p + off::kPoolChars + i, c) || !c) break;
				buf[i] = c;
			}
			return buf;
		}

		// Read-only diagnostic candidate. A worldspace's biome need not be the biome at
		// every coordinate, so do not expose it as a verified player/tile biome yet.
		void ProbeWorldspaceBiome(bool force = false)
		{
			if (!addr::Resolve(addr::BiomeAtCell)) return;
			if (!VerboseLogsEnabled() || !g_haveTask) return;
			static DWORD lastPoll = 0;
			const DWORD now = GetTickCount();
			if (!force && lastPoll && now - lastPoll < 1000) return;
			lastPoll = now;
			std::uintptr_t cell = 0, world = 0, biome = 0, namePtr = 0, editorPtr = 0;
			std::uint32_t cellId = 0, biomeId = 0;
			char type[96]{};
			std::string worldType, biomeType;
			const char* reason = "player unavailable";
			bool ready = false;
			std::string name, editor;
			static std::uintptr_t cachedCell = 0, cachedWorld = 0;
			static std::uint32_t cachedCellId = 0;
			static int cachedGeneration = -1;
			const int generation = MapGeneration();
			const auto player = GetPlayer();
			if (player && Rd(player + off::kRefParentCell, cell) && cell && addr::RttiNameOf(cell, type, sizeof(type)) && std::strcmp(type, ".?AVTESObjectCELL@@") == 0 && Rd(cell + off::kFormId, cellId)) {
				const bool worldRead = Rd(cell + off::kCellWorldspace, world);
				const bool worldRTTI = worldRead && world && addr::RttiNameOf(world, type, sizeof(type));
				worldType = worldRTTI ? type : "unavailable";
				reason = !worldRead ? "worldspace field unreadable" : !world ? "worldspace field is null" : !worldRTTI ? "worldspace RTTI unreadable" : "worldspace RTTI mismatch";
				if (worldRTTI && std::strcmp(type, ".?AVTESWorldSpace@@") == 0) {
					if (!force && cachedCell == cell && cachedCellId == cellId && cachedWorld == world && cachedGeneration == generation) return;
					const bool biomeRead = Rd(world + off::kWorldspaceBiome, biome);
					const bool biomeRTTI = biomeRead && biome && addr::RttiNameOf(biome, type, sizeof(type));
					biomeType = biomeRTTI ? type : "unavailable";
					reason = !biomeRead ? "biome field unreadable" : !biome ? "biome field is null" : !biomeRTTI ? "biome RTTI unreadable" : "biome RTTI mismatch or form ID unreadable";
					if (biomeRTTI && std::strcmp(type, ".?AVBGSBiome@@") == 0 && Rd(biome + off::kFormId, biomeId)) {
						if (Rd(biome + off::kBiomeEditorIdStr, editorPtr)) editor = PoolString(editorPtr);
						if (Rd(biome + off::kBiomeFullNameCurrent, namePtr)) name = PoolString(namePtr);
						if (name.rfind("<ID=", 0) == 0) { const auto end = name.find('>'); if (end != std::string::npos) name.erase(0, end + 1); }
						ready = !editor.empty() || !name.empty();
						reason = ready ? "candidate read; biome-at-player still unverified" : "biome strings unavailable";
					}
				}
			} else if (player) reason = "parent cell unavailable or type mismatch";
			if (ready) { cachedCell = cell; cachedCellId = cellId; cachedWorld = world; cachedGeneration = generation; }
			else { cachedCell = cachedWorld = 0; cachedGeneration = -1; }
			std::string report = std::to_string(cellId) + ":" + std::to_string(biomeId) + ":" + name + ":" + editor + ":" + reason;
			static std::string lastReport;
			if (force || report != lastReport) {
				RS_VERBOSE_LOG("biome probe: cell=%08X biome=%08X name='%s' editor='%s' generation=%d result=%s; worldspace metadata only, not per-point classification", cellId, biomeId, name.c_str(), editor.c_str(), generation, reason);
				RS_VERBOSE_LOG("biome probe chain: player=%p cell=%p world=%p worldRTTI='%s' biome=%p biomeRTTI='%s' forced=%d", reinterpret_cast<void*>(player), reinterpret_cast<void*>(cell), reinterpret_cast<void*>(world), worldType.c_str(), reinterpret_cast<void*>(biome), biomeType.c_str(), force);
				lastReport = std::move(report);
			}
		}

		std::uintptr_t GuardedFormLookup(std::uint32_t id)
		{
			const auto address = addr::Resolve(addr::LookupForm); // already gated to verified runtime/RVA
			if (!address || !id) return 0;
			__try { return reinterpret_cast<std::uintptr_t (*)(std::uint32_t)>(address)(id); }
			__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
		}

		void LogPlanetBiomeCandidate(std::uint32_t planet, std::uint32_t candidate)
		{
			if (!VerboseLogsEnabled() || !g_haveTask) return;
			static DWORD lastPoll = 0;
			static std::uint32_t lastPlanet = ~0u, lastCandidate = ~0u;
			static int lastGeneration = -1;
			const int generation = MapGeneration();
			const DWORD now = GetTickCount();
			if (lastPoll && now - lastPoll < 1000 && planet == lastPlanet && candidate == lastCandidate && generation == lastGeneration) return;
			lastPoll = now;
			const auto biome = GuardedFormLookup(candidate);
			std::uint32_t actualID = 0;
			char type[96]{};
			std::uintptr_t namePtr = 0, editorPtr = 0;
			const bool valid = biome && Rd(biome + off::kFormId, actualID) && actualID == candidate && addr::RttiNameOf(biome, type, sizeof(type)) && std::strcmp(type, ".?AVBGSBiome@@") == 0;
			std::string name, editor;
			if (valid) {
				if (Rd(biome + off::kBiomeFullNameCurrent, namePtr)) name = PoolString(namePtr);
				if (Rd(biome + off::kBiomeEditorIdStr, editorPtr)) editor = PoolString(editorPtr);
				if (name.rfind("<ID=", 0) == 0) { const auto end = name.find('>'); if (end != std::string::npos) name.erase(0, end + 1); }
			}
			const char* expected = candidate == 0x23C0CE ? "MountainsLifeKreet / Mountains" : candidate == 0x2C9985 ? "VolcanicRoughLifeKreet / Volcanic" : candidate == 0x1DFE04 ? "MountainsNoLife15 / Mountains" : candidate == 0x25F48B ? "HillsNoLife01 / Hills" : candidate == 0xE66AF ? "DesertRockyNoLife09 / Rocky Desert" : "not in supplied reference list";
			static std::string lastReport;
			const std::string report = std::to_string(planet) + ":" + std::to_string(candidate) + ":" + std::to_string(generation) + ":" + type + ":" + name + ":" + editor;
			if (report != lastReport) {
				RS_VERBOSE_LOG("planet-biome output: existing getPlanet id=52188 planet=%08X secondOutput=%08X lookup=%p observedForm=%08X RTTI='%s' verifiedBIOM=%d name='%s' editor='%s' expected='%s' generation=%d; player biome output; BIOM identity verified against observed boundary crossings", planet, candidate, reinterpret_cast<void*>(biome), actualID, type, valid, name.c_str(), editor.c_str(), expected, generation);
				lastReport = report;
			}
			lastPlanet = planet; lastCandidate = candidate; lastGeneration = generation;
		}

		// ---------- raw engine calls (POD only, SEH protected) ----------
		int Prepare(std::uintptr_t player, std::uintptr_t G, int* planetIdOut, std::uintptr_t* mgrOut, const char** why)
		{
			__try {
				const int cur0 = *reinterpret_cast<int*>(G + off::kWorldPlanetId);
				g_dbgCur = cur0;
				if (cur0 == 0) { *why = "Not on a planet"; return -1; }
				float px = 0, py = 0, pz = 0;
				Rd(player + off::kRefLocationX, px); Rd(player + off::kRefLocationX + 4, py); Rd(player + off::kRefLocationX + 8, pz);
				const float lim = 5.0e6f;
				if (!(px > -lim && px < lim && py > -lim && py < lim && pz > -lim && pz < lim)) { *why = "Waiting for game to load"; return -1; }
				int planetId = 0, other = 0;
				if (!g_getPlanet(reinterpret_cast<void*>(player), &planetId, &other)) { *why = "Not on a planet surface"; return -1; }
				g_dbgPlanet = planetId;
				if (cur0 != planetId) { *why = "Planet not loaded"; return -1; }
				const std::uintptr_t mgr = *reinterpret_cast<std::uintptr_t*>(G + off::kWorldResourceMgr);
				if (!mgr) { *why = "Resource manager not ready"; return -1; }
				LogPlanetBiomeCandidate(static_cast<std::uint32_t>(planetId), static_cast<std::uint32_t>(other));
				*planetIdOut = planetId;
				*mgrOut = mgr;
				*why = nullptr;
				return 0;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				*why = "Engine call faulted";
				return -1;
			}
		}

		void LogScannerDiagnostics()
		{
			if (!VerboseLogsEnabled() || !g_haveTask) return;
			const int request = g_scannerDiagnosticRequest.exchange(0);
			const bool open = g_handscannerOpen.load();
			static DWORD lastPulse = 0;
			const DWORD now = GetTickCount();
			if (!request && (!open || (lastPulse && now - lastPulse < 1000))) return;
			lastPulse = now;
			const auto player = GetPlayer();
			float xyz[3]{};
			bool positionOK = player != 0;
			if (player) for (int i = 0; i < 3; ++i) positionOK = Rd(player + off::kRefLocationX + i * 4, xyz[i]) && std::isfinite(xyz[i]) && positionOK;
			std::uintptr_t cell = 0, world = 0, G = 0, mgr = 0;
			std::uint32_t cellID = 0;
			if (player && Rd(player + off::kRefParentCell, cell) && cell) { Rd(cell + off::kFormId, cellID); Rd(cell + off::kCellWorldspace, world); }
			int planet = 0; const char* why = "world unavailable";
			const bool worldOK = player && g_resourcesOk && Rd(g_globalG, G) && G && Prepare(player, G, &planet, &mgr, &why) == 0;
			RS_VERBOSE_LOG("handscanner snapshot: event=%s observedOpen=%d planet=%08X worldValid=%d reason=%s generation=%d cell=%08X world=%p xyzValid=%d xyz=(%.3f,%.3f,%.3f); survey counters/POI anchors not yet instrumented", request == 2 ? "open-observed" : request == 1 ? "close-observed" : "one-second-pulse", open, planet, worldOK, worldOK ? "ready" : why ? why : "unavailable", MapGeneration(), cellID, reinterpret_cast<void*>(world), positionOK, xyz[0], xyz[1], xyz[2]);
			ProbeWorldspaceBiome(request != 0);
		}

		// Resources whose area covers the point (x,y,z). Returns count, or -1 on fault.
		int QueryPointRaw(std::uintptr_t mgr, float x, float y, float z, std::uintptr_t* out, int maxOut)
		{
			alignas(16) float p[8] = { x, y, z, 0, 0, 0, 0, 0 };
			Vec3Q v{ 0, 0, 0 };
			__try { g_query(reinterpret_cast<void*>(mgr), p, &v); } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
			int w = 0;
			__try {   // copy the result out; a fault here must not skip the free below
				int n = static_cast<int>((v.end - v.begin) / 8);
				if (n < 0 || n > 256) n = 0;
				for (int i = 0; i < n && w < maxOut; ++i) out[w++] = reinterpret_cast<std::uintptr_t*>(v.begin)[i];
			} __except (EXCEPTION_EXECUTE_HANDLER) { w = -1; }
			if (v.begin) { __try { g_free(nullptr, reinterpret_cast<void*>(v.begin)); } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; } }
			return w;
		}

		// "ResInorgCommonNickel" -> type "Inorganic", rarity "Common", name "Nickel"
		void ParseEdid(const std::string& edid, std::string& type, std::string& rarity, std::string& name)
		{
			std::string t = edid;
			auto strip = [&](const char* pfx) { const size_t n = std::strlen(pfx); if (t.compare(0, n, pfx) == 0) { t.erase(0, n); return true; } return false; };
			strip("Res");
			if (strip("Inorg")) type = "Inorganic"; else if (strip("Org")) type = "Organic"; else if (strip("Atmo")) type = "Atmospheric";
			if (strip("Uncommon")) rarity = "Uncommon"; else if (strip("Common")) rarity = "Common"; else if (strip("Rare")) rarity = "Rare";
			else if (strip("Exotic")) rarity = "Exotic"; else if (strip("Unique")) rarity = "Unique";
			std::string out;
			for (size_t i = 0; i < t.size(); ++i) {
				if (i && std::isupper(static_cast<unsigned char>(t[i])) && !std::isupper(static_cast<unsigned char>(t[i - 1])) && t[i - 1] != ' ') out += ' ';
				out += (t[i] == '_') ? ' ' : t[i];
			}
			name = out.empty() ? edid : out;
		}

		// ======================= resource map =======================
		// Two grids, kept in memory only (never saved): they are rebuilt after a game load, a planet change, a loading screen / fast travel (the game re-centres its
		// coordinates then) and a hot reload.
		//   coarse - 32 m cells: a 5 km disc around the player, or - while the Surface Map is open - a disc around the centre of its terrain square that reaches the
		//            square's corners. Every cell is probed, so the whole map is there within seconds.
		//   fine   -  8 m cells around the player (1 km) or around what the Surface Map looks at (up to 2.6 km); where it has scanned, it replaces the coarse cells on screen.
		// The game loads its resource data gradually, so cells that answered "nothing" early are asked again while a layer is settling (see Layer).
		// Each cell stores the set of resources found at its centre as a bitmask over a per-planet registry.
		// Cells nearest the scan centre are probed first, inside a small per-frame time budget.
		constexpr std::uint64_t kUnscanned = ~0ull;

		struct Chunk
		{
			std::uint64_t m[4096];
			int           nres = 0;   // cells in this chunk that hold at least one resource (lets drawing skip empty chunks)
			Chunk() { std::fill(std::begin(m), std::end(m), kUnscanned); }
		};

		struct Layer
		{
			float cell = 8.f, radius = 600.f;   // cell size and scan radius, metres
			int   resetCells = 4;               // restart the pass when the scan centre has moved this many cells
			int   refreshCells = 0;             // cells around the centre that are asked again every pass and REPLACED by the live answer
			std::unordered_map<std::int64_t, std::unique_ptr<Chunk>> chunks;   // 64 x 64 cells each
			std::vector<std::pair<int, int>> offsets;   // cell offsets of the scan disc, nearest first
			float  offRadius = 0;
			size_t idx = 0;                     // progress through `offsets`
			int    cx = INT32_MIN, cy = INT32_MIN;   // scan centre (cell coordinates) of the current pass
			bool   passDone = false, passLogged = false;
			long long count = 0;                // cells scanned
			DWORD  lastPassDone = 0;
			// The game loads its resource data gradually after a load, so a cell that answered "nothing" early may have something later. While settling,
			// cells that came back empty are asked again, in separate passes 8 s apart, until two passes in a row find nothing new.
			bool   settling = true, rescanning = false;
			int    quiet = 0;                   // consecutive rescan passes that found nothing new
			long long changed = 0;              // empty cells that turned out to hold a resource during the current rescan pass
			DWORD  nextRescan = 0, settleEnd = 0;

			static std::int64_t CK(int a, int b) { return (static_cast<std::int64_t>(a) << 32) | static_cast<std::uint32_t>(b); }
			static int Slot(int ix, int iy) { return (ix & 63) + ((iy & 63) << 6); }
			mutable std::int64_t lastKey = INT64_MIN;   // one-entry cache: consecutive lookups usually hit the same chunk (all callers hold g_mapLock)
			mutable Chunk*       lastPtr = nullptr;
			std::uint64_t Get(int ix, int iy) const
			{
				const std::int64_t key = CK(ix >> 6, iy >> 6);
				Chunk* p;
				if (key == lastKey) p = lastPtr;
				else { auto it = chunks.find(key); p = it == chunks.end() ? nullptr : it->second.get(); lastKey = key; lastPtr = p; }
				return p ? p->m[Slot(ix, iy)] : kUnscanned;
			}
			void Set(int ix, int iy, std::uint64_t v)
			{
				const std::int64_t key = CK(ix >> 6, iy >> 6);
				auto& p = chunks[key];
				if (!p) { p = std::make_unique<Chunk>(); if (key == lastKey) lastPtr = p.get(); }
				auto& c = p->m[Slot(ix, iy)];
				if (c == kUnscanned) ++count; else if (c) --p->nres;
				if (v) ++p->nres;
				c = v;
			}
			void Clear() { lastKey = INT64_MIN; lastPtr = nullptr; lastPassDone = 0; chunks.clear(); offsets.clear(); offRadius = 0; idx = 0; cx = cy = INT32_MIN; passDone = passLogged = false; count = 0; settling = true; rescanning = false; quiet = 0; changed = 0; nextRescan = settleEnd = 0; }
		};

		struct Ctx { bool valid = false; std::uintptr_t mgr = 0, player = 0; int planetId = 0; };
		Ctx g_ctx;

		struct RegEntry { std::uint32_t formId = 0; std::string edid, name, rarity, type; int rank = 0; unsigned color = 0, overrideColor = 0, gameColor = 0; bool gameColorValid = false; };

		std::mutex                                  g_mapLock;
		int                                         g_mapPlanet = 0;
			std::atomic<int>                           g_mapGen{ 0 };             // bumped whenever the map is cleared (see MapGeneration)
			std::atomic<bool>                          g_worldGone{ false };      // the game left the planet (a loading screen, fast travel) since the map was last cleared
		std::vector<RegEntry>                       g_reg;
		std::unordered_map<std::uint32_t, int>      g_regByForm;
		std::unordered_map<std::uintptr_t, int>     g_regByPtr;
		Layer                                       g_fine, g_coarse;
		bool                                        g_layersInit = false;
		std::atomic<long long> g_mapRev{ 0 };  // changes to drawable cells, filter or palette
		std::atomic<long long> g_scanRev{ 0 }; // coverage includes empty cells
		unsigned long long g_legendRev = 0;     // sorted legend rows, protected by g_mapLock
		long long g_resourceRev = 0;           // nearest-resource search, protected by g_mapLock
		int                                         g_filter = -1;             // -1 = all, else registry index
		volatile bool                               g_interestOn = false;      // Surface Map open: refine the detailed scan where the map looks
			volatile bool                               g_coarseOnly = false;      // Surface Map zoomed far out: draw only the coarse cells and skip the fine scan
		volatile float                              g_icx = 0, g_icy = 0, g_ihalf = 0;

		const unsigned kPalette[] = {
			0xFF4DA6FF, 0xFFFF7043, 0xFF66D17A, 0xFFFFD54F, 0xFFBA68C8, 0xFF4DD0E1, 0xFFF06292, 0xFFAED581,
			0xFFFFB74D, 0xFF9575CD, 0xFF4DB6AC, 0xFFE57373, 0xFF81C784, 0xFFFFF176, 0xFF64B5F6, 0xFFA1887F };  // ABGR for ImGui

		int RarityRank(const std::string& r)
		{
			if (r.rfind("Unique", 0) == 0) return 5;
			if (r.rfind("Exotic", 0) == 0) return 4;
			if (r.rfind("Rare", 0) == 0) return 3;
			if (r.rfind("Uncommon", 0) == 0) return 2;
			if (r.rfind("Common", 0) == 0) return 1;
			return 0;
		}

		void InitLayers()
		{
			if (g_layersInit) return;
			g_layersInit = true;
			g_fine.cell = 8.f;    g_fine.radius = 1000.f;    g_fine.resetCells = 4;
			g_fine.refreshCells = 20;   // 160 m: the beacon radius plus a margin. The game's current answer always wins here
			g_coarse.cell = 32.f; g_coarse.radius = 5000.f; g_coarse.resetCells = 12;
				g_coarse.refreshCells = 0;   // the coarse scan is centred on the terrain, not on the player; the fine layer refreshes the ground around the player
		}

		struct BiomeEntry { std::string name, editor; unsigned color = 0, rgb = 0; };
		std::unordered_map<std::uint32_t, BiomeEntry> g_biomes;
		// Tagged 100 m cells wrap every 25.6 km. Even the widest view (12 km)
		// fits without collisions. Protect its cells from distant background scans.
		struct BiomeCell { int x{}, y{}; std::uint32_t id{}; };
		std::array<BiomeCell, 256 * 256> g_biomeCells{};
		size_t g_biomeCount = 0;
		int g_viewGX = 0, g_viewGY = 0;
		BiomeCell& BiomeSlot(int x, int y) { return g_biomeCells[(x & 255) + 256 * (y & 255)]; }

		std::unordered_set<std::int64_t> g_biomeRetry;
		std::deque<std::pair<std::int64_t, DWORD>> g_retryOrder;
		void ExpireBiomeRetries(DWORD now)
		{
			// Bound time under g_mapLock even after a long pause.
			for (int i = 0; i < 128 && !g_retryOrder.empty() && now - g_retryOrder.front().second >= 5000; ++i) {
				g_biomeRetry.erase(g_retryOrder.front().first);
				g_retryOrder.pop_front();
			}
		}

		void ClearBiomeGrid()
		{
			g_biomeCells.fill({});
			g_biomeCount = 0;
			g_biomeRetry.clear();
			g_retryOrder.clear();
		}
		std::string g_playerBiome;
		bool g_biomeReady = false;
		DWORD g_biomeCheck = 0, g_biomeReport = 0;
		unsigned g_biomeQueries = 0, g_biomeHits = 0, g_biomeFailures = 0;

		// Native callers 9788F0/9A961F pass a plain pair of signed grid coordinates.
		// Main-thread only. No fabricated CELL/reference objects or player movement.
		std::uint32_t BiomeAtGrid(std::uintptr_t world, int x, int y)
		{
			const auto fn = addr::Resolve(addr::BiomeAtCell);
			if (!g_haveTask || !fn || !world) return 0;
			const int xy[2] = { x, y };
			__try { return reinterpret_cast<std::uint32_t (*)(void*, const int*)>(fn)(reinterpret_cast<void*>(world), xy); }
			__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
		}

		const BiomeEntry* CacheBiome(std::uint32_t id)
		{
			if (!id || !addr::Resolve(addr::BiomeAtCell)) return nullptr;
			auto found = g_biomes.find(id);
			if (found != g_biomes.end()) return &found->second;
			const auto form = GuardedFormLookup(id);
			char type[96]{}; std::uint32_t actual = 0, colors[4]{};
			if (!form || !Rd(form + off::kFormId, actual) || actual != id
				|| !addr::RttiNameOf(form, type, sizeof(type)) || std::strcmp(type, ".?AVBGSBiome@@") != 0) return nullptr;
			if (!Rd(form + off::kBiomeColor, colors[0])) return nullptr;
			const bool rockRead = Rd(form + off::kBiomeRockTint, colors[1]);
			const bool surface1Read = Rd(form + off::kBiomeSurface1, colors[2]);
			const bool surface2Read = Rd(form + off::kBiomeSurface2, colors[3]);
			std::uintptr_t ptr = 0; BiomeEntry e;
			if (Rd(form + off::kBiomeEditorIdStr, ptr)) e.editor = PoolString(ptr);
			if (Rd(form + off::kBiomeFullNameCurrent, ptr)) e.name = PoolString(ptr);
			if (e.name.rfind("<ID=", 0) == 0) { const auto end = e.name.find('>'); if (end != std::string::npos) e.name.erase(0, end + 1); }
			if (e.name.empty()) e.name = e.editor.empty() ? "Unknown biome" : e.editor;
			// Compare RGB only: native alpha does not distinguish our fixed-25% tints.
			// Existing assignments never change as more biomes are encountered in this worldcell.
			auto collisionWith = [&](unsigned rgb) {
				std::uint32_t first = 0;
				for (const auto& [otherId, entry] : g_biomes)
					if (entry.rgb == rgb && (!first || otherId < first)) first = otherId;
				return first;
			};
			unsigned c = colors[0];
			const char* selected = "CNAM-main";
			const char* reason = "main-nonblack";
			if ((c & 0x00FFFFFFu) == 0) {
				if (surface1Read) { c = colors[2]; selected = "BMC1-surface1"; reason = "main-black"; }
				else reason = "main-black-surface1-unreadable";
			}
			const auto initialCollision = collisionWith(c & 0x00FFFFFFu);
			if (initialCollision) {
				if (rockRead) { c = colors[1]; selected = "BMC3-rockTint"; reason = "chosen-rgb-collision"; }
				else reason = "chosen-rgb-collision-rockTint-unreadable";
			}
			const auto remainingCollision = collisionWith(c & 0x00FFFFFFu);
			e.rgb = c & 0x00FFFFFFu;
			// File/native uint32 is AARRGGBB (bytes BGRA); ImGui needs AABBGGRR.
			e.color = 0x40000000u | ((c >> 16) & 255u) | (c & 0xFF00u) | ((c & 255u) << 16);
			RS_VERBOSE_LOG("biome record: form=%08X ptr=%p name='%s' editor='%s' CNAM=%08X BMC3=%08X BMC1=%08X BMC2=%08X tintRGB=(%u,%u,%u) opacity=25%% source=loaded-BIOM generation=%d", id, reinterpret_cast<void*>(form), e.name.c_str(), e.editor.c_str(), colors[0], colors[1], colors[2], colors[3], (c >> 16) & 255, (c >> 8) & 255, c & 255, MapGeneration());
			RS_VERBOSE_LOG("biome tint selection: form=%08X selected=%s reason=%s rgb=%06X initialCollision=%08X unresolvedCollision=%08X reads(main,rock,surface1,surface2)=(1,%d,%d,%d) generation=%d; assignment cached until worldcell/origin reset", id, selected, reason, e.rgb, initialCollision, remainingCollision, rockRead, surface1Read, surface2Read, MapGeneration());
			return &g_biomes.emplace(id, std::move(e)).first->second;
		}

		// Native point conversion at 7BD05E..7BD0CC is floor(floatXY * 0.01f), including negative positions.
		int BiomeGrid(float metres) { return static_cast<int>(std::floor(metres * 0.01f)); }

		bool ReadPlayerBiome(std::uintptr_t player, int* planet, int* biome)
		{
			__try { return g_getPlanet && g_getPlanet(reinterpret_cast<void*>(player), planet, biome) != 0; }
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		void CheckBiomePath(float px, float py)
		{
			const DWORD now = GetTickCount();
			if (g_biomeCheck && now - g_biomeCheck < 1000) return;
			if (!std::isfinite(px) || !std::isfinite(py) || std::fabs(px) > 1e7f || std::fabs(py) > 1e7f) { g_biomeReady = false; return; }
			g_biomeCheck = now;
			std::uintptr_t world = 0, cell = 0, data = 0;
			int planet = 0, expected = 0, xy[2]{};
			char cellType[96]{}; std::uint8_t cellFlags = 0;
			bool ok = false;
			if (g_haveTask && addr::Resolve(addr::BiomeAtCell) && Rd(g_globalG, world) && world
				&& Rd(g_ctx.player + off::kRefParentCell, cell) && cell
				&& addr::RttiNameOf(cell, cellType, sizeof(cellType)) && std::strcmp(cellType, ".?AVTESObjectCELL@@") == 0
				&& Rd(cell + off::kCellFlagsCurrent, cellFlags) && !(cellFlags & 1) && Rd(cell + off::kCellData, data) && data
				&& Rd(data, xy[0]) && Rd(data + 4, xy[1])) {
				ok = ReadPlayerBiome(g_ctx.player, &planet, &expected);
			}
			const int gx = BiomeGrid(px), gy = BiomeGrid(py);
			const auto observed = ok && planet == g_ctx.planetId ? BiomeAtGrid(world, gx, gy) : 0;
			const auto* entry = ok ? CacheBiome(static_cast<std::uint32_t>(expected)) : nullptr;
			const bool ready = entry && observed == static_cast<std::uint32_t>(expected) && observed && gx == xy[0] && gy == xy[1];
			g_playerBiome = entry ? entry->name : "unavailable";
			static std::uint32_t lastExpected = 0;
			if (ready != g_biomeReady || lastExpected != static_cast<std::uint32_t>(expected) || !g_biomeReport) {
				RS_VERBOSE_LOG("biome path: playerXY=(%.3f,%.3f) nativeGrid=(%d,%d) parentGrid=(%d,%d) expected=%08X queried=%08X validated=%d planet=%08X generation=%d", px, py, gx, gy, xy[0], xy[1], expected, observed, ready, planet, MapGeneration());
				lastExpected = expected;
			}
			if (ready && !g_biomeReady) { // revisit existing scan positions, retain all resource and successful biome results
				for (Layer* layer : { &g_coarse, &g_fine }) { layer->idx = 0; layer->passDone = false; }
			}
			g_biomeReady = ready;
			if (!g_biomeReport || now - g_biomeReport >= 5000) {
				RS_VERBOSE_LOG("biome cache: generation=%d validated=%d cells=%zu records=%zu newQueries=%u hits=%u unavailable=%u; cached membership retained across map views", MapGeneration(), ready, g_biomeCount, g_biomes.size(), g_biomeQueries, g_biomeHits, g_biomeFailures);
				g_biomeReport = now; g_biomeQueries = g_biomeHits = g_biomeFailures = 0;
			}
		}

		void SampleBiome(float x, float y)
		{
			if (!g_biomeReady) return;
			const int gx = BiomeGrid(x), gy = BiomeGrid(y);
			auto& slot = BiomeSlot(gx, gy);
			if (slot.id && slot.x == gx && slot.y == gy) { if (VerboseLogsEnabled()) ++g_biomeHits; return; }
			if (slot.id && std::abs(slot.x - g_viewGX) <= 62 && std::abs(slot.y - g_viewGY) <= 62) return;
			const auto key = Layer::CK(gx, gy);
			if (g_biomeRetry.contains(key)) return;
			std::uintptr_t world = 0;
			const auto id = Rd(g_globalG, world) ? BiomeAtGrid(world, gx, gy) : 0;
			if (VerboseLogsEnabled()) ++g_biomeQueries;
			if (!CacheBiome(id)) {
				if (g_retryOrder.size() >= 16384) {
					g_biomeRetry.erase(g_retryOrder.front().first);
					g_retryOrder.pop_front();
				}
				g_biomeRetry.insert(key);
				g_retryOrder.emplace_back(key, GetTickCount());
				if (VerboseLogsEnabled()) ++g_biomeFailures;
				return;
			}
			if (!slot.id) ++g_biomeCount;
			slot = { gx, gy, id };
			if (BiomeOverlayEnabled()) ++g_mapRev;
			// Bounded detail; aggregate counters above cover the full scan without per-sample log spam.
			if (g_biomeCount <= 16) RS_VERBOSE_LOG("biome sample: xy=(%.3f,%.3f) grid=(%d,%d) biome=%08X generation=%d", x, y, gx, gy, id, MapGeneration());
		}

		void FillEntry(RegEntry& e, size_t index)
		{
			ParseEdid(e.edid, e.type, e.rarity, e.name);
			e.rank = RarityRank(e.rarity);
			e.color = e.overrideColor = kPalette[index % (sizeof(kPalette) / sizeof(kPalette[0]))];
		}

		void ApplyPaletteChange() // caller holds g_mapLock; never rescans resource/biome membership
		{
			if (!g_paletteDirty.exchange(false)) return;
			const bool game = UseGameResourceColors();
			for (auto& entry : g_reg) entry.color = game && entry.gameColorValid ? entry.gameColor : entry.overrideColor;
			++g_mapRev;
			++g_legendRev;
			RS_VERBOSE_LOG("map appearance: resourcePalette=%s biomeOverlay=%d; cached colors and membership preserved", game ? "game" : "override", BiomeOverlayEnabled());
		}

			// A new planet (or the first one after a load or reload) starts from an empty map: nothing is read from or written to disk.
		void LoadGrid(int planet)   // caller holds g_mapLock
		{
			InitLayers();
			g_mapPlanet = planet;
			++g_mapGen;
			g_biomes.clear(); ClearBiomeGrid(); g_playerBiome.clear(); g_biomeReady = false; g_biomeCheck = g_biomeReport = 0;
			g_reg.clear(); g_regByForm.clear(); g_regByPtr.clear(); g_fine.Clear(); g_coarse.Clear(); g_filter = -1;
			Log("map: new planet %d, scanning from scratch", planet);
		}

		int RegIndexFor(std::uintptr_t ptr)   // caller holds g_mapLock
		{
			auto it = g_regByPtr.find(ptr);
			if (it != g_regByPtr.end()) return it->second;
			std::uint32_t fid = 0;
			std::uintptr_t edidPtr = 0;
			Rd(ptr + off::kFormId, fid);
			Rd(ptr + off::kResourceEditorIdStr, edidPtr);
			auto f = g_regByForm.find(fid);
			int idx;
			if (f != g_regByForm.end()) idx = f->second;
			else {
				if (g_reg.size() >= 62) return -1;
				RegEntry e;
				e.formId = fid;
				e.edid = PoolString(edidPtr);
				FillEntry(e, g_reg.size());
				{ // Cache both palettes once per resource; runtime toggles only recolor cached entries.
					char typeName[96]{};
					float rgb[3]{};
					addr::RttiNameOf(ptr, typeName, sizeof(typeName));
					bool valid = addr::Resolve(addr::BiomeAtCell) && std::strcmp(typeName, ".?AVBGSResource@@") == 0 && e.edid.rfind("Res", 0) == 0 && Rd(ptr + off::kResourceSurfaceColor, rgb[0]) && Rd(ptr + off::kResourceSurfaceColor + 4, rgb[1]) && Rd(ptr + off::kResourceSurfaceColor + 8, rgb[2]);
					for (float value : rgb) valid = valid && std::isfinite(value) && value >= 0.f && value <= 1.f;
					if (valid) {
						const auto channel = [](float value) { return static_cast<unsigned>(std::lround(value * 255.f)); };
						e.gameColor = 0xFF000000u | channel(rgb[0]) | (channel(rgb[1]) << 8) | (channel(rgb[2]) << 16);
						e.gameColorValid = true;
						if (UseGameResourceColors()) e.color = e.gameColor;
						RS_VERBOSE_LOG("resource palette: %s form=%08X source=loaded-IRES-TINC field=E0 rgb=(%.9f,%.9f,%.9f)", e.edid.c_str(), fid, rgb[0], rgb[1], rgb[2]);
						RS_VERBOSE_LOG("resource color bytes: %s form=%08X TINC_RGB=(%u,%u,%u) displayABGR=%08X", e.edid.c_str(), fid, channel(rgb[0]), channel(rgb[1]), channel(rgb[2]), e.gameColor);
					} else if (UseGameResourceColors()) Log("resource palette: %s form=%08X loaded IRES TINC unavailable/invalid; using override palette", e.edid.c_str(), fid);
				}
				idx = static_cast<int>(g_reg.size());
				g_regByForm[fid] = idx;
				g_reg.push_back(e);
			}
			g_regByPtr[ptr] = idx;
			return idx;
		}

		void BuildOffsets(Layer& L)
		{
			L.offsets.clear();
			const int n = static_cast<int>(std::ceil(L.radius / L.cell));
			const float r2 = (L.radius / L.cell) * (L.radius / L.cell);
			for (int dy = -n; dy <= n; ++dy)
				for (int dx = -n; dx <= n; ++dx)
					if (static_cast<float>(dx * dx + dy * dy) <= r2) L.offsets.push_back({ dx, dy });
			std::sort(L.offsets.begin(), L.offsets.end(), [](auto& a, auto& b) { return a.first * a.first + a.second * a.second < b.first * b.first + b.second * b.second; });
			L.offRadius = L.radius;
		}


		// Probe one cell; returns false on engine fault. Normally merges into the stored mask (data may stream in later); replace = trust the live answer.
		bool ProbeCell(Layer& L, int ix, int iy, float pz, bool replace)
		{
			std::uintptr_t buf[64];
			const int n = QueryPointRaw(g_ctx.mgr, (ix + 0.5f) * L.cell, (iy + 0.5f) * L.cell, pz, buf, 64);
			if (n < 0) return false;
			std::uint64_t mask = 0;
			for (int i = 0; i < n; ++i) { const int r = RegIndexFor(buf[i]); if (r >= 0) mask |= (1ull << r); }
			const std::uint64_t cur = L.Get(ix, iy);
			const std::uint64_t nv = (cur == kUnscanned || replace) ? mask : (cur | mask);
			if (nv != cur) {
				++g_scanRev;
				// Empty coarse terrain affects coverage, never the drawn squares.
				// A newly scanned fine cell can still hide a coarse resource.
				if (nv || cur != kUnscanned) { ++g_resourceRev; ++g_mapRev; }
				else if (&L == &g_fine) {
					// Match GetMapView's coarse-centre test, including negative coordinates.
					const float scale = g_coarse.cell / g_fine.cell;
					const int x = static_cast<int>(std::floor(ix / scale));
					const int y = static_cast<int>(std::floor(iy / scale));
					if (ix == std::floor((x + 0.5f) * scale) && iy == std::floor((y + 0.5f) * scale)) {
						const auto coarse = g_coarse.Get(x, y);
						if (coarse && coarse != kUnscanned) ++g_mapRev;
					}
				}
			}
			if (L.rescanning && cur == 0 && nv != 0) ++L.changed;
			L.Set(ix, iy, nv);
			return true;
		}

		inline double QpcMs()
		{
			static LARGE_INTEGER fq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
			LARGE_INTEGER t; QueryPerformanceCounter(&t);
			return 1000.0 * static_cast<double>(t.QuadPart) / static_cast<double>(fq.QuadPart);
		}

		// Scans the cells around the layer's centre that have not been scanned yet, nearest first. Cells close to the centre are asked again
		// on every pass and replaced by the game's current answer (terrain data streams in around the player); further out a cell is probed
		// once and then kept. Returns true while work remains (time budget used up, or an engine fault).
		bool ScanLayer(Layer& L, const char* name, float px, float py, float pz, long long deadlineTicks)
		{
			if (L.offRadius != L.radius || L.offsets.empty()) BuildOffsets(L);
			const int pcx = static_cast<int>(std::floor(px / L.cell)), pcy = static_cast<int>(std::floor(py / L.cell));
			const DWORD tnow = GetTickCount();
			const bool moved = L.cx == INT32_MIN || std::max(std::abs(pcx - L.cx), std::abs(pcy - L.cy)) >= L.resetCells;
			const bool stale = L.idx >= L.offsets.size() && tnow - L.lastPassDone > 30000;   // finished a while ago: refresh the area near the centre again
			if (moved || stale) { L.cx = pcx; L.cy = pcy; L.idx = 0; L.passDone = false; }
			if (L.settling && !L.rescanning && L.passDone && L.idx >= L.offsets.size() && tnow >= L.nextRescan) { L.rescanning = true; L.passDone = false; L.idx = 0; L.changed = 0; }   // time for another look at the empty cells
			LARGE_INTEGER now;
			const int near2 = L.refreshCells * L.refreshCells;
			for (; L.idx < L.offsets.size(); ++L.idx) {
				const int ox = L.offsets[L.idx].first, oy = L.offsets[L.idx].second;
				const int ix = L.cx + ox, iy = L.cy + oy;
				if ((L.idx & (g_biomeReady ? 63 : 1023)) == 0) { QueryPerformanceCounter(&now); if (now.QuadPart > deadlineTicks) return true; }
				SampleBiome((ix + 0.5f) * L.cell, (iy + 0.5f) * L.cell);
				const std::uint64_t cur = L.Get(ix, iy);
				if (cur != kUnscanned && !(L.rescanning && cur == 0) && ox * ox + oy * oy > near2) continue;   // already scanned and not close to the centre: keep it (empty ones are asked again while rescanning)
				if (!ProbeCell(L, ix, iy, pz, cur != kUnscanned)) { g_ctx.valid = false; return true; }
				QueryPerformanceCounter(&now);
				if (now.QuadPart > deadlineTicks) { ++L.idx; return true; }
			}
			if (!L.passDone) {
				L.passDone = true; L.lastPassDone = GetTickCount();
				if (L.rescanning) {
					L.rescanning = false;
					if (L.changed > 0) { L.quiet = 0; Log("map[%s]: %lld empty cells now hold resources (the game was still loading them)", name, L.changed); }
					else if (++L.quiet >= 2) { L.settling = false; L.settleEnd = GetTickCount(); }
				}
				if (L.settling) L.nextRescan = GetTickCount() + 8000;
				if (!L.passLogged) { L.passLogged = true; Log("map[%s]: first pass complete, %lld cells scanned around (%.0f, %.0f)", name, L.count, px, py); }
			}
			return false;
		}

		// Runs every frame on the game thread while a map is shown. Works in short slices and releases g_mapLock between them,
		// so the render thread (GetMapView) is never kept waiting for the whole per-frame budget.
		void MapFrame()
		{
			if (!g_ctx.valid) return;
			float px = 0, py = 0, pz = 0;
			Rd(g_ctx.player + off::kRefLocationX, px); Rd(g_ctx.player + off::kRefLocationX + 4, py); Rd(g_ctx.player + off::kRefLocationX + 8, pz);
			const double budgetMs = g_interestOn ? 3.0 : 1.8;   // per frame; a bit more while the Surface Map is open so it fills in sooner
			const double sliceMs = 0.5;
			const double t0 = QpcMs();
			for (;;) {
				const double used = QpcMs() - t0;
				if (used >= budgetMs) break;
				bool more, ok;
				{
					std::lock_guard lk(g_mapLock);
					InitLayers();
					// after a loading screen the game may have re-centred its coordinates on the new spot (even on the same planet), so what was scanned before no longer applies
					if (g_worldGone.exchange(false)) g_mapPlanet = 0;
					if (g_mapPlanet != g_ctx.planetId) LoadGrid(g_ctx.planetId);
					ExpireBiomeRetries(GetTickCount());
					CheckBiomePath(px, py);
					LARGE_INTEGER fq, now;
					QueryPerformanceFrequency(&fq);
					QueryPerformanceCounter(&now);
					const long long deadline = now.QuadPart + static_cast<long long>(fq.QuadPart * std::min(sliceMs, budgetMs - used) / 1000.0);
					// The coarse scan covers the whole Surface Map terrain: a disc around the terrain square's centre that reaches its corners. (A disc around the
					// player is not enough when the player stands near an edge of that square.) Only while the Surface Map is open (the bounds are not reliable before): otherwise a 5 km disc around the player.
					static bool s_wasOpen = false;   // opening the Surface Map: look at the empty cells again if the last look was a while ago
					if (g_interestOn && !s_wasOpen) for (Layer* l : { &g_coarse, &g_fine }) if (!l->settling && GetTickCount() - l->settleEnd > 60000) { l->settling = true; l->quiet = 0; l->nextRescan = 0; }
					s_wasOpen = g_interestOn;
					float ccx = px, ccy = py, cr = 5000.f, bnd[4];
					if (g_interestOn && GetSurfaceMapBounds(bnd)) { ccx = 0.5f * (bnd[0] + bnd[2]); ccy = 0.5f * (bnd[1] + bnd[3]); cr = 0.5f * std::hypot(bnd[2] - bnd[0], bnd[3] - bnd[1]) + 150.f; }
					g_coarse.radius = cr;
					float fx = px, fy = py;
					float want = 1000.f;
					if (g_interestOn) {   // the Surface Map is open: refine the fine scan where it looks
						fx = g_icx; fy = g_icy;
						want = std::clamp(std::ceil(g_ihalf * 1.25f / 200.f) * 200.f, 1000.f, 2600.f);   // quantised so the offset table is rarely rebuilt
					}
					g_fine.radius = want;
						more = ScanLayer(g_coarse, "coarse", ccx, ccy, pz, deadline) || (!(g_interestOn && g_coarseOnly) && ScanLayer(g_fine, "fine", fx, fy, pz, deadline));   // coarse first: the whole map appears quickly; zoomed far out the fine scan is not needed
					ok = g_ctx.valid;
				}
				if (!more || !ok) break;
			}
		}

		// ---------- area sampling job ----------
		struct Pt { float x, y; bool outer; };

		// One reusable stencil per report. Sample each zone at grid resolution, with
		// bounded work even for huge overrides. Never count the inner boundary twice.
		struct AreaStencil {
			RingRange rings{};
			std::vector<Pt> pts;
			int total[2]{};

			void PreparePoints(RingRange next)
			{
				if (rings == next) return;
				rings = next;
				pts.clear();
				total[0] = total[1] = 0;
				for (int zone = 0; zone < 2; ++zone) {
					const double radius = zone ? rings.outer : rings.primary;
					if (radius <= 0) continue;
					const double inner = zone ? rings.primary : 0.;
					const double step = std::max(8., radius / 96.);
					const int n = static_cast<int>(std::floor(radius / step));
					for (int iy = -n; iy <= n; ++iy) for (int ix = -n; ix <= n; ++ix) {
						const double d2 = (ix * ix + iy * iy) * step * step;
						if (d2 > radius * radius || (zone && d2 <= inner * inner)) continue;
						pts.push_back({ float(ix * step), float(iy * step), zone != 0 });
						++total[zone];
					}
					if (zone && total[1] < 8) {
						// A very thin annulus can fall between lattice points.
						const float mid = float(0.5 * (inner + radius));
						const int count = std::max(8, int(6.2831853 * mid / step));
						for (int i = 0; i < count; ++i) {
							const float angle = 6.2831853f * i / count;
							pts.push_back({ mid * std::cos(angle), mid * std::sin(angle), true });
						}
						total[1] += count;
					}
				}
			}
		};

		struct Job
		{
			bool active = false;
			float cx = 0, cy = 0, cz = 0;
			int planetId = 0;
			std::uintptr_t mgr = 0;
			AreaStencil stencil;
			size_t idx = 0;
			std::map<std::uintptr_t, std::array<int, 2>> hits;
		};
		Job   g_job;
		bool  g_haveResult = false;
		float g_lastCx = 0, g_lastCy = 0;
		DWORD g_lastDone = 0;

		void Publish(Snapshot&& s)
		{
			std::lock_guard g(g_lock);
			s.revision = g_latest.revision + 1;
			g_latest = std::move(s);
		}

		void Finish(Job& j)
		{
			Snapshot s;
			s.valid = true;
			s.rings = j.stencil.rings;
			struct Row { std::uintptr_t r; int c; bool outer; };
			std::vector<Row> rows;
			for (const auto& [id, counts] : j.hits)
				rows.push_back({ id, counts[0] ? counts[0] : counts[1], counts[0] == 0 });
			std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
				return a.outer != b.outer ? !a.outer : a.c > b.c;
			});
			std::string key = std::to_string(s.rings.primary) + "/" + std::to_string(s.rings.outer);
			for (auto& row : rows) {
				std::uintptr_t edidPtr = 0;
				Rd(row.r + off::kResourceEditorIdStr, edidPtr);
				const std::string edid = PoolString(edidPtr);
				ResourceLine l;
				std::string type, rarity;
				ParseEdid(edid, type, rarity, l.name);
				l.rarity = rarity.empty() ? type : (type.empty() ? rarity : rarity + " " + type);
				l.outerOnly = row.outer;
				l.richness = float(row.c) / j.stencil.total[row.outer];
				s.lines.push_back(l);
				key += (row.outer ? "outer:" : "primary:") + edid + ";";
			}
			if (key != g_lastLogged) {
				g_lastLogged = key;
				Log("area r=%.0fm around (%.0f, %.0f) planet %d: %d resources, %zu samples", s.rings.Extent(), j.cx, j.cy, j.planetId, (int)rows.size(), j.stencil.pts.size());
				for (size_t i = 0; i < rows.size(); ++i) {
					std::uint32_t fid = 0; Rd(rows[i].r + off::kFormId, fid);
					Log("   %08X %s %-28s %5.1f%%", fid, rows[i].outer ? "outer" : "primary", s.lines[i].name.c_str(), s.lines[i].richness * 100.f);
				}
			}
			g_haveResult = true;
			g_lastCx = j.cx; g_lastCy = j.cy;
			g_lastDone = GetTickCount();
			Publish(std::move(s));
		}

		void Fail(const char* why)
		{
			Snapshot s;
			s.status = why ? why : "Unavailable";
			if (s.status != g_lastStatus) {
				g_lastStatus = s.status;
				Log("status '%s': planetOfPlayer=%d currentPlanet=%d", s.status.c_str(), g_dbgPlanet, g_dbgCur);
			}
			g_haveResult = false;
			g_job.active = false;
			{ std::lock_guard lk(g_mapLock); g_ctx.valid = false; }
			Publish(std::move(s));
		}

		// One scheduling step; call every frame on the game's main thread.
		// What the overlay currently shows decides what work is done: nothing shown = nothing scanned.
		std::atomic<bool> g_wantArea{ true };    // outpost panel visible
		std::atomic<bool> g_wantMap{ false };    // mini map or Surface Map overlay visible

		DWORD g_stepTick = 0;   // last time the main-thread task ran

		void Step()
		{
			{   // note when the game leaves the planet surface (loading screen, fast travel), even while nothing is shown: the same check the scan makes, every 250 ms
				static DWORD s_lastWorldCheck = 0;
				const DWORD t = GetTickCount();
				std::uintptr_t G = 0;
				if (t - s_lastWorldCheck >= 250 && g_playerGlobal && Rd(g_globalG, G) && G) {
					s_lastWorldCheck = t;
					const std::uintptr_t pl = GetPlayer();
					int pid = 0; std::uintptr_t mgr = 0; const char* why = nullptr;
					if (pl && Prepare(pl, G, &pid, &mgr, &why) != 0 && std::strcmp(why, "Engine call faulted") != 0) {
						// Cancel the old scan now. The map reset can stay pending across new panel scans.
						g_job.active = false;
						g_haveResult = false;
						std::lock_guard lk(g_mapLock);
						g_ctx.valid = false;
						g_worldGone.store(true, std::memory_order_relaxed);
					}
				}
			}
			LogScannerDiagnostics(); // remains active with views hidden, verbose-only and on game thread
			if (!g_wantArea.load(std::memory_order_relaxed)) g_job.active = false;
			if (!g_wantArea.load(std::memory_order_relaxed) && !g_wantMap.load(std::memory_order_relaxed)) { RefreshCoordinateEstimates(); return; }   // nothing is shown: do no work
			ProbeWorldspaceBiome(); // once-second identity check; successful metadata cached by cell/world/generation
			if (g_wantMap.load(std::memory_order_relaxed)) MapFrame();
			RefreshCoordinateEstimates();
			const DWORD now = GetTickCount();
			if (!g_job.active) {
				if (now - g_lastTick < 250) return;
				g_lastTick = now;
				if (!g_resourcesOk) { Fail("Unsupported game version - see OutpostResourceMap.log"); return; }
				std::uintptr_t player = GetPlayer(), G = 0;
				if (!player) { Fail("Looking for player..."); return; }
				if (!Rd(g_globalG, G) || !G) { Fail("Waiting for world"); return; }
				float pos[3]{};
				for (int i = 0; i < 3; ++i) Rd(player + off::kRefLocationX + 4 * i, pos[i]);
				int planetId = 0;
				std::uintptr_t mgr = 0;
				const char* why = nullptr;
				if (Prepare(player, G, &planetId, &mgr, &why) != 0) { Fail(why); return; }
				g_lastStatus.clear();
				{ std::lock_guard lk(g_mapLock); g_ctx = { true, mgr, player, planetId }; }
				if (!g_wantArea.load(std::memory_order_relaxed)) return;   // only the maps need the context; no outpost-panel job
				const float moved = std::hypot(pos[0] - g_lastCx, pos[1] - g_lastCy);
				const RingRange rings = g_panelRings.load();
				if (rings.primary <= 0) return;
				if (rings.Extent() > 1e7f) return;
				const bool radiusChanged = rings != g_latest.rings || planetId != g_job.planetId || mgr != g_job.mgr;
				if (g_haveResult && !radiusChanged && moved < 10.0f && now - g_lastDone < 20000) return;   // resources do not move: rescan only after walking 10 m (or every 20 s)
				Job& j = g_job;
				j.active = true;
				j.cx = pos[0]; j.cy = pos[1]; j.cz = pos[2];
				j.stencil.PreparePoints(rings);
				j.planetId = planetId;
				j.mgr = mgr;
				j.idx = 0;
				j.hits.clear();
			}
			if (!g_wantArea.load(std::memory_order_relaxed) || g_job.stencil.rings != g_panelRings.load()) { g_job.active = false; return; }
			Job& j = g_job;
			std::uintptr_t buf[64];
			const double tA = QpcMs(), tEnd = tA + 0.35;   // spend at most ~0.35 ms of a frame on the scan
			for (int k = 0; j.idx < j.stencil.pts.size(); ++k, ++j.idx) {
				if ((k & 7) == 7 && QpcMs() > tEnd) break;
				const Pt& p = j.stencil.pts[j.idx];
				const int n = QueryPointRaw(j.mgr, j.cx + p.x, j.cy + p.y, j.cz, buf, 64);
				if (n < 0) { Fail("Engine call faulted"); return; }
				for (int i = 0; i < n; ++i) if (buf[i]) ++j.hits[buf[i]][p.outer];
			}
			if (j.idx >= j.stencil.pts.size()) {
				j.active = false;
				Finish(j);
			}
		}

		// ---- SFSE task interface (runs on the game's main thread every frame)
		struct ITask { virtual void Run() = 0; virtual void Destroy() = 0; };
		struct TickTask : ITask
		{
			void Run() override { g_stepTick = GetTickCount(); RefreshBeaconRadius(); Step(); }
			void Destroy() override {}
		};
		TickTask g_task;

		struct SFSEInterface
		{
			std::uint32_t sfseVersion, runtimeVersion, interfaceVersion;
			void* (*QueryInterface)(std::uint32_t);
		};
		struct SFSETaskInterface
		{
			std::uint32_t interfaceVersion;
			void (*AddTask)(void*);
			void (*AddPermanentTask)(void*);
		};
	}

	// POD native-call boundary: inferred from native callers 16DE577..594 and 91099D..9DF,
	// gated to independently mapped format-5 IDs. Angles are diagnostic raw A/B until axis,
	// placement-vs-reference semantics and effective precision have been checked in game.
	static bool DiagnosticReferenceAngles(std::uintptr_t ref, std::uint32_t* planet, double* pair)
	{
		const auto fn = addr::Resolve(addr::ReferencePlanetAngles);
		if (!fn || !ref) return false;
		__try {
			reinterpret_cast<void (*)(std::uint32_t*, double*, void*, void*)>(fn)(planet, pair, reinterpret_cast<void*>(ref), nullptr);
			return *planet != 0 && std::isfinite(pair[0]) && std::isfinite(pair[1]);
		} __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	static bool DiagnosticGridAngles(std::uintptr_t world, const float* xyz, double* pair)
	{
		const auto fn = addr::Resolve(addr::PointSurfaceAngles);
		if (!fn || !world) return false;
		__try {
			reinterpret_cast<void (*)(void*, double*, const float*)>(fn)(reinterpret_cast<void*>(world), pair, xyz);
			return std::isfinite(pair[0]) && std::isfinite(pair[1]);
		} __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	static bool ReadGridSurfaceCoordinate(std::uintptr_t world, int gx, int gy, SurfaceCoordinate* out)
	{
		const auto fn = addr::Resolve(addr::GridSurfaceCoordinate); unsigned char mode = 0;
		if (!world || !fn || !Rd(world + off::kWorldSurfaceMode, mode)) return false;
		const auto context = world + (mode == 3 ? off::kWorldSurfaceContextAlt : off::kWorldSurfaceContext);
		const int xy[2] = { gx, gy };
		__try { reinterpret_cast<void (*)(void*, SurfaceCoordinate*, const void*, const int*)>(fn)(reinterpret_cast<void*>(world), out, reinterpret_cast<const void*>(context), xy); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		return out->face <= 3 && std::isfinite(out->u) && std::isfinite(out->v) && std::fabs(out->u) <= 0.500001 && std::fabs(out->v) <= 0.500001;
	}

	static bool ProjectSurfaceCoordinate(const SurfaceCoordinate* point, double* pair)
	{
		const auto fn = addr::Resolve(addr::SurfaceCoordinateAngles);
		if (!fn || point->face > 3 || !std::isfinite(point->u) || !std::isfinite(point->v)
			|| std::fabs(point->u) > 0.5 || std::fabs(point->v) > 0.5) return false;
		// Pure native projection math: no POI lookup, memory scan or coordinate quantization.
		__try { reinterpret_cast<void (*)(double*, const SurfaceCoordinate*)>(fn)(pair, point); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		return std::isfinite(pair[0]) && std::isfinite(pair[1]);
	}

	static bool FitCoordinates(const CoordinateCalibration& fit, double x, double y, double& lat, double& lon, bool& inside)
	{
		constexpr double pi = 3.1415926535897932384626433832795;
		if (fit.count != 3) return false;
		const auto& a = fit.anchors[0]; const auto& b = fit.anchors[1]; const auto& c = fit.anchors[2];
		const double det = (b.y-c.y)*(a.x-c.x) + (c.x-b.x)*(a.y-c.y);
		if (std::fabs(det) < 10000.0) return false; // at least one 100m grid-square area
		const double wa = ((b.y-c.y)*(x-c.x) + (c.x-b.x)*(y-c.y)) / det;
		const double wb = ((c.y-a.y)*(x-c.x) + (a.x-c.x)*(y-c.y)) / det;
		const double wc = 1.0-wa-wb;
		if (a.surface.face != b.surface.face || a.surface.face != c.surface.face) return false;
		SurfaceCoordinate surface;
		surface.face = a.surface.face;
		surface.u = wa*a.surface.u + wb*b.surface.u + wc*c.surface.u;
		surface.v = wa*a.surface.v + wb*b.surface.v + wc*c.surface.v;
		double pair[2] = { NAN, NAN };
		if (!ProjectSurfaceCoordinate(&surface, pair)) return false;
		lat = pair[1]; lon = std::remainder(pair[0], 2*pi);
		inside = wa >= -1e-9 && wb >= -1e-9 && wc >= -1e-9;
		return std::isfinite(lat) && std::isfinite(lon) && std::fabs(lat) <= pi*0.5;
	}

	static void ObserveCoordinateAnchor(std::uint32_t form, std::uint32_t handle, const float* xyz, const double* pair)
	{
		if (!handle || !std::isfinite(pair[0]) || !std::isfinite(pair[1])) return;
		const int gx = BiomeGrid(xyz[0]), gy = BiomeGrid(xyz[1]);
		const auto key = (std::uint64_t(static_cast<std::uint32_t>(gx)) << 32) | static_cast<std::uint32_t>(gy);
		const double x = (gx + 0.5)*100.0, y = (gy + 0.5)*100.0;
		std::uintptr_t world = 0; std::uint32_t planet = 0; SurfaceCoordinate surface; double projected[2] = { NAN, NAN };
		if (!Rd(g_globalG, world) || !world || !Rd(world + off::kWorldPlanetId, planet) || !planet || !ReadGridSurfaceCoordinate(world, gx, gy, &surface)
			|| !ProjectSurfaceCoordinate(&surface, projected)
			|| std::fabs(projected[0]-pair[0]) > 1e-9 || std::fabs(projected[1]-pair[1]) > 1e-9) {
			RS_VERBOSE_LOG("coordinate calibration: rejected POI form=%08X face=%u U=%.12g V=%.12g projectedRaw=(%.9f,%.9f) referenceRaw=(%.9f,%.9f); surface/native-angle disagreement, no model anchor stored", form, unsigned(surface.face), surface.u, surface.v, projected[0], projected[1], pair[0], pair[1]); return;
		}
		std::lock_guard lock(g_coordinateLock);
		auto& fit = g_coordinateCalibration;
		if (fit.generation != MapGeneration() || fit.planet != planet || fit.world != world) { fit = {}; fit.generation = MapGeneration(); fit.planet = planet; fit.world = world; g_coordinateChecks.clear(); }
		for (int i = 0; i < fit.count; ++i) if (fit.anchors[i].x == x && fit.anchors[i].y == y) return;
		if (fit.count && surface.face != fit.anchors[0].surface.face) return; // fit one native face at a time
		if (fit.count < 3) {
			if (fit.count == 2) {
				const auto& a = fit.anchors[0]; const auto& b = fit.anchors[1];
				if (std::fabs((b.x-a.x)*(y-a.y) - (b.y-a.y)*(x-a.x)) < 10000.0) return;
			}
			fit.anchors[fit.count++] = { x, y, pair[1], pair[0], form, handle, surface };
			RS_VERBOSE_LOG("coordinate calibration anchor: slot=%d form=%08X handle=%08X refXY=(%.3f,%.3f) nativeCenterXY=(%.3f,%.3f) Lat(Y)=%.9f Lon(X)=%.9f face=%u U=%.12g V=%.12g generation=%d", fit.count, form, handle, xyz[0], xyz[1], x, y, pair[1], pair[0], unsigned(surface.face), surface.u, surface.v, fit.generation);
			if (fit.count == 3) RS_VERBOSE_LOG("coordinate calibration: first three non-collinear distinct POI grid centers collected; XYZ-to-native-surface affine model plus native nonlinear angular projection; awaiting independent check generation=%d", fit.generation);
			if (fit.count == 3) {
				const auto& a = fit.anchors[0]; const auto& b = fit.anchors[1]; const auto& c = fit.anchors[2];
				const double det = (b.x-a.x)*(c.y-a.y)-(b.y-a.y)*(c.x-a.x);
				const double ux = ((b.surface.u-a.surface.u)*(c.y-a.y)-(c.surface.u-a.surface.u)*(b.y-a.y))/det;
				const double uy = ((b.x-a.x)*(c.surface.u-a.surface.u)-(c.x-a.x)*(b.surface.u-a.surface.u))/det;
				const double vx = ((b.surface.v-a.surface.v)*(c.y-a.y)-(c.surface.v-a.surface.v)*(b.y-a.y))/det;
				const double vy = ((b.x-a.x)*(c.surface.v-a.surface.v)-(c.x-a.x)*(b.surface.v-a.surface.v))/det;
				RS_VERBOSE_LOG("coordinate formula: face=%u U=%.12g + %.12g*X + %.12g*Y V=%.12g + %.12g*X + %.12g*Y generation=%d; then native surface-to-angle projection, planet/worldcell-specific", unsigned(a.surface.face), a.surface.u-ux*a.x-uy*a.y, ux, uy, a.surface.v-vx*a.x-vy*a.y, vx, vy, fit.generation);
			}
			return;
		}
		if (g_coordinateChecks.size() >= 64) g_coordinateChecks.clear();
		if (!g_coordinateChecks.insert(key).second) return;
		double lat = 0, lon = 0; bool inside = false;
		if (!FitCoordinates(fit, x, y, lat, lon, inside)) return;
		constexpr double pi = 3.1415926535897932384626433832795;
		const double residual = std::hypot(lat-pair[1], std::remainder(lon-pair[0], 2*pi)*std::cos(pair[1]));
		++fit.checks; fit.maxResidual = std::max(fit.maxResidual, residual);
		RS_VERBOSE_LOG("coordinate calibration check: form=%08X nativeCenterXY=(%.3f,%.3f) fitLat(Y)=%.9f fitLon(X)=%.9f nativeLat(Y)=%.9f nativeLon(X)=%.9f angularResidual=%.12g maxResidual=%.12g checks=%u accepted=%d insideAnchorTriangle=%d generation=%d; 5e-7 rad acceptance threshold is not a metre-accuracy guarantee", form, x, y, lat, lon, pair[1], pair[0], residual, fit.maxResidual, fit.checks, fit.maxResidual <= 5e-7, inside, fit.generation);
	}

	// Four native readings are coordinates of 100m CELL CENTERS, not of arbitrary
	// POI XYZ sharing those cells. Native 78D660 adds 0.5 before normalizing each grid
	// axis (constant 4F046A8=0.5). Interpolate that centered lattice, not POI positions.
	static void RefreshCoordinateEstimates()
	{
		constexpr double pi = 3.1415926535897932384626433832795;
		struct AngularNode { double lon, lat; };
		static std::unordered_map<std::uint64_t, AngularNode> nodes;
		static int cacheGeneration = -1, cachePlanet = 0;
		static std::uintptr_t cacheWorld = 0;
		static DWORD lastPoll = 0;
		static std::uintptr_t cachePlayer = 0;
		static bool contextReady = false;
		static std::vector<std::uint64_t> activeNodes;
		static size_t playerNodes = 0;
		if (!CoordinateSamplingNeeded()) return;
		const DWORD now = GetTickCount();
		const int generation = MapGeneration();
		const bool poll = !lastPoll || now - lastPoll >= 1000;
		// Coalesce movement to the latest point on the next game tick. A still
		// cursor only needs the normal heartbeat, as do the player and logs.
		if (!poll && !g_pointPending.load()) return;
		CoordinateRequest request; CoordinateCalibration calibration;
		{
			std::lock_guard lock(g_coordinateLock);
			request = g_coordinateRequest;
			calibration = g_coordinateCalibration;
			g_pointPending = false;
		}
		const bool wantSelected = request.generation == generation && GetTickCount() - request.requestedAt <= 2500;
		if (!poll && !wantSelected) return;
		CoordinateEstimate player, selected;
		player.generation = selected.generation = generation;
		player.sampledAt = selected.sampledAt = now;
		std::uintptr_t world = 0;
		int planet = g_ctx.planetId, biome = 0; std::uint32_t worldPlanet = 0;
		const auto ref = GetPlayer();
		const bool context = g_haveTask && g_ctx.valid && !g_worldGone.load()
			&& addr::Resolve(addr::PointSurfaceAngles) && ref && Rd(g_globalG, world) && world
			&& Rd(world + off::kWorldPlanetId, worldPlanet) && planet != 0 && worldPlanet == static_cast<std::uint32_t>(planet);
		const bool changedContext = cacheGeneration != generation || cachePlayer != ref || cachePlanet != planet || cacheWorld != world;
		const bool refreshPlayer = poll || changedContext;
		if (refreshPlayer) {
			lastPoll = now;
			if (changedContext) {
				nodes.clear(); cacheGeneration = generation; cachePlanet = planet; cacheWorld = world; cachePlayer = ref;
				if (context) RS_VERBOSE_LOG("coordinate cache: reset generation=%d planet=%08X world=%p; native 100m center lattice", generation, planet, reinterpret_cast<void*>(world));
			}
			contextReady = context && ReadPlayerBiome(ref, &planet, &biome) && planet == g_ctx.planetId;
		}
		if (context && contextReady) {
			const bool trace = refreshPlayer && VerboseLogsEnabled();
			unsigned newQueries = 0, cacheHits = 0;
			// The first five keys at most belong to the player. Keep those across
			// point-only updates and replace only the cursor stencil.
			activeNodes.resize(refreshPlayer ? 0 : playerNodes);
			auto nodeAt = [&](int gx, int gy, AngularNode& out) {
				const auto key = (std::uint64_t(static_cast<std::uint32_t>(gx)) << 32) | static_cast<std::uint32_t>(gy);
				activeNodes.push_back(key);
				const auto found = nodes.find(key);
				if (found != nodes.end()) { out = found->second; ++cacheHits; return true; }
				const float center[3] = { (gx + 0.5f) * 100.f, (gy + 0.5f) * 100.f, 0.f };
				if (BiomeGrid(center[0]) != gx || BiomeGrid(center[1]) != gy) return false;
				double raw[2] = { NAN, NAN }; ++newQueries;
				if (!DiagnosticGridAngles(world, center, raw) || std::fabs(raw[0]) > pi + 1e-9 || std::fabs(raw[1]) > pi * 0.5 + 1e-9) return false;
				out = { raw[0], raw[1] }; nodes.emplace(key, out);
				if (trace) RS_VERBOSE_LOG("coordinate grid node: generation=%d grid=(%d,%d) centerXY=(%.3f,%.3f) Lat(Y)=%.9f Lon(X)=%.9f source=native-center", generation, gx, gy, center[0], center[1], out.lat, out.lon);
				return true;
			};
			auto estimate = [&](const char* role, const float* xyz, CoordinateEstimate& out) {
				std::memcpy(out.xyz, xyz, sizeof(out.xyz));
				if (!std::isfinite(xyz[0]) || !std::isfinite(xyz[1]) || std::fabs(xyz[0]) > 1e7f || std::fabs(xyz[1]) > 1e7f) return;
				const double latticeX = double(xyz[0]) / 100.0 - 0.5;
				const double latticeY = double(xyz[1]) / 100.0 - 0.5;
				const int x0 = static_cast<int>(std::floor(latticeX)), y0 = static_cast<int>(std::floor(latticeY));
				const double fx = latticeX - x0, fy = latticeY - y0;
				double modelLat = 0, modelLon = 0; bool withinTriangle = false;
				if (calibration.generation == generation && calibration.planet == worldPlanet && calibration.world == world && calibration.checks > 0 && calibration.maxResidual <= 5e-7
					&& FitCoordinates(calibration, xyz[0], xyz[1], modelLat, modelLon, withinTriangle)) {
					out.latitude = modelLat; out.longitude = modelLon; out.valid = true;
					if (trace) RS_VERBOSE_LOG("coordinate estimate: role=%s xyz=(%.3f,%.3f,%.3f) Lat(Y)=%.9f Lon(X)=%.9f source=calibrated-native-projection checks=%u maxControlResidual=%.12g insideAnchorTriangle=%d planet=%08X generation=%d; continuous estimate, accuracy unverified away from control points", role, xyz[0], xyz[1], xyz[2], out.latitude, out.longitude, calibration.checks, calibration.maxResidual, withinTriangle, planet, generation);
					return;
				}
				AngularNode corners[4]{};
				if (!nodeAt(x0, y0, corners[0]) || !nodeAt(x0 + 1, y0, corners[1])
					|| !nodeAt(x0, y0 + 1, corners[2]) || !nodeAt(x0 + 1, y0 + 1, corners[3])) return;
				const double weights[] = { (1-fx)*(1-fy), fx*(1-fy), (1-fx)*fy, fx*fy };
				double vector[3]{};
				// Blend unit vectors: longitude wrap at +/-pi is handled without an artificial discontinuity.
				for (int i = 0; i < 4; ++i) {
					const double radius = std::cos(corners[i].lat);
					vector[0] += weights[i] * radius * std::cos(corners[i].lon);
					vector[1] += weights[i] * radius * std::sin(corners[i].lon);
					vector[2] += weights[i] * std::sin(corners[i].lat);
				}
				const double horizontal = std::hypot(vector[0], vector[1]);
				if (!std::isfinite(horizontal) || !std::isfinite(vector[2]) || std::hypot(horizontal, vector[2]) < 0.5) return;
				out.latitude = std::atan2(vector[2], horizontal);
				out.longitude = std::atan2(vector[1], vector[0]); out.valid = true;
				if (!trace) return;
				double fitLat = 0, fitLon = 0; bool inside = false;
				const bool fitAvailable = calibration.generation == generation && calibration.planet == worldPlanet && calibration.world == world && FitCoordinates(calibration, xyz[0], xyz[1], fitLat, fitLon, inside);
				const double gridLat = out.latitude, gridLon = out.longitude;
				const double fitDelta = fitAvailable ? std::hypot(fitLat-gridLat, std::remainder(fitLon-gridLon, 2*pi)*std::cos(gridLat)) : NAN;
				// Unvalidated models remain diagnostic; the checked model takes the fast path above.
				RS_VERBOSE_LOG("coordinate method: role=%s selected=%s fitAvailable=%d independentChecks=%u insideAnchorTriangle=%d fitVsGridRadians=%.12g fitLat(Y)=%.9f fitLon(X)=%.9f gridInterpolationLat(Y)=%.9f gridInterpolationLon(X)=%.9f generation=%d", role, "cached-grid-interpolation", fitAvailable, fitAvailable ? calibration.checks : 0u, inside, fitDelta, fitLat, fitLon, gridLat, gridLon, generation);
				AngularNode raw{};
				const auto it = nodes.find((std::uint64_t(std::uint32_t(BiomeGrid(xyz[0]))) << 32) | std::uint32_t(BiomeGrid(xyz[1])));
				const bool rawValid = it != nodes.end();
				if (rawValid) raw = it->second;
				RS_VERBOSE_LOG("coordinate estimate: role=%s xyz=(%.3f,%.3f,%.3f) Lat(Y)=%.9f Lon(X)=%.9f nativeGridValid=%d nativeLat(Y)=%.9f nativeLon(X)=%.9f stencil=(%d,%d)..(%d,%d) weights=(%.6f,%.6f,%.6f,%.6f) planet=%08X generation=%d source=estimated-native-centers-see-coordinate-method; estimate, accuracy unverified", role, xyz[0], xyz[1], xyz[2], out.latitude, out.longitude, rawValid, raw.lat, raw.lon, x0, y0, x0+1, y0+1, weights[0], weights[1], weights[2], weights[3], planet, generation);
			};
			if (refreshPlayer) {
				float xyz[3]{}; bool position = true;
				for (int i = 0; i < 3; ++i) position = Rd(ref + off::kRefLocationX + i*4, xyz[i]) && position;
				if (position) estimate("player", xyz, player);
				playerNodes = activeNodes.size();
			}
			if (wantSelected) estimate("cursor-or-center", request.xyz, selected);
			for (auto it = nodes.begin(); it != nodes.end();) {
				if (std::find(activeNodes.begin(), activeNodes.end(), it->first) == activeNodes.end()) it = nodes.erase(it);
				else ++it;
			}
			if (trace) RS_VERBOSE_LOG("coordinate cache: generation=%d nodes=%zu newQueries=%u hits=%u playerValid=%d selectedValid=%d; successful nodes reused across map views", generation, nodes.size(), newQueries, cacheHits, player.valid, selected.valid);
		} else {
			contextReady = false;
			if (poll) RS_VERBOSE_LOG("coordinate estimate: context unavailable generation=%d; no geographic estimate published", generation);
		}
		std::lock_guard lock(g_coordinateLock);
		if (refreshPlayer || !context) g_playerCoordinates = player;
		if (request.session == g_coordinateRequest.session) g_selectedCoordinates = selected;
	}

	static void LogReferenceAngleSample(const char* role, std::uintptr_t ref, std::uint32_t markerHandle)
	{
		std::uint32_t id = 0, planet = 0; float xyz[3]{};
		if (!ref || !Rd(ref + off::kFormId, id)) return;
		for (int i = 0; i < 3; ++i) if (!Rd(ref + off::kRefLocationX + 4 * i, xyz[i])) return;
		for (float value : xyz) if (!std::isfinite(value) || std::fabs(value) > 1e7f) return;
		double pair[2] = { NAN, NAN }, grid[2] = { NAN, NAN };
		const bool read = DiagnosticReferenceAngles(ref, &planet, pair);
		std::uintptr_t world = 0, cell = 0; std::uint32_t worldPlanet = 0, cellId = 0;
		Rd(ref + off::kRefParentCell, cell); if (cell) Rd(cell + off::kFormId, cellId);
		const bool gridRead = read && Rd(g_globalG, world) && world && Rd(world + off::kWorldPlanetId, worldPlanet)
			&& worldPlanet == planet && DiagnosticGridAngles(world, xyz, grid);
		if (read && gridRead && std::strncmp(role, "marker-", 7) == 0 && pair[0] == grid[0] && pair[1] == grid[1])
			ObserveCoordinateAnchor(id, markerHandle, xyz, pair);
		RS_VERBOSE_LOG("position angle probe: role=%s form=%08X handle=%08X cell=%08X planet=%08X xyz=(%.3f,%.3f,%.3f) referenceRead=%d rawA=%.9f rawB=%.9f candidateLat(Y)=%.9f candidateLon(X)=%.9f gridRead=%d gridA=%.9f gridB=%.9f matches100mGrid=%d generation=%d; raw doubles, axis order/POI-anchor semantics pending; not a 1m precision claim", role, id, markerHandle, cellId, planet, xyz[0], xyz[1], xyz[2], read, pair[0], pair[1], pair[1], pair[0], gridRead, grid[0], grid[1], read && gridRead && pair[0] == grid[0] && pair[1] == grid[1], MapGeneration());
	}

	// 2B6860 mirrors the engine's GetSmartPointer(handle, NiPointer&) wrapper. It
	// transfers a retained object into the output; 384600 is the same release used
	// by the wrapper for its previous output. Never treat a native handle as a FormID.
	static bool DiagnosticResolveHandle(std::uint32_t handle, std::uintptr_t* owned)
	{
		const auto lookup = addr::Resolve(addr::ResolveReferenceHandle);
		if (!handle || !lookup || !addr::Resolve(addr::ReleaseReference)) return false;
		__try { return reinterpret_cast<bool (*)(const std::uint32_t*, std::uintptr_t*)>(lookup)(&handle, owned); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	static void DiagnosticReleaseReference(std::uintptr_t ref)
	{
		const auto release = addr::Resolve(addr::ReleaseReference);
		if (!ref || !release) return;
		__try { reinterpret_cast<void (*)(void*)>(release)(reinterpret_cast<void*>(ref)); }
		__except (EXCEPTION_EXECUTE_HANDLER) { RS_VERBOSE_LOG("POI reference release: fault ref=%p", reinterpret_cast<void*>(ref)); }
	}

	// Validate the MSVC RTTI base list rather than guessing from derived class names.
	// Same public ABI structures used by the existing beacon property-sheet reader.
	static bool DiagnosticIsReference(std::uintptr_t ref)
	{
		__try {
			const auto vt = *reinterpret_cast<const std::uintptr_t*>(ref);
			const auto col = *reinterpret_cast<const std::uintptr_t*>(vt - 8);
			const auto* c = reinterpret_cast<const std::uint32_t*>(col);
			if (c[0] != 1 || c[1] != 0 || g_base + c[5] != col) return false;
			const auto* hierarchy = reinterpret_cast<const std::uint32_t*>(g_base + c[4]);
			if (!hierarchy[2] || hierarchy[2] > 256) return false;
			const auto* bases = reinterpret_cast<const std::uint32_t*>(g_base + hierarchy[3]);
			for (std::uint32_t i = 0; i < hierarchy[2]; ++i) {
				const auto* bd = reinterpret_cast<const std::uint32_t*>(g_base + bases[i]);
				const auto* name = reinterpret_cast<const char*>(g_base + bd[0] + 16);
				if (std::strcmp(name, ".?AVTESObjectREFR@@") == 0) return true;
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {}
		return false;
	}

	static void LogMarkerHandleReference(std::uint32_t handle, const float* markerXYZ)
	{
		if (!handle) return; // synthetic player/center marker has no native handle
		struct OwnedReference {
			std::uintptr_t ptr = 0;
			~OwnedReference() { DiagnosticReleaseReference(ptr); }
		} ref;
		const bool resolved = DiagnosticResolveHandle(handle, &ref.ptr);
		std::uint32_t formId = 0; char type[128]{};
		const bool isReference = ref.ptr && DiagnosticIsReference(ref.ptr);
		const bool identity = isReference && Rd(ref.ptr + off::kFormId, formId) && formId
			&& GuardedFormLookup(formId) == ref.ptr;
		if (ref.ptr) addr::RttiNameOf(ref.ptr, type, sizeof(type));
		float xyz[3] = { NAN, NAN, NAN }; bool position = identity;
		for (int i = 0; i < 3 && identity; ++i)
			position = Rd(ref.ptr + off::kRefLocationX + i * 4, xyz[i]) && std::isfinite(xyz[i]) && position;
		const float delta = position ? std::hypot(std::hypot(xyz[0] - markerXYZ[0], xyz[1] - markerXYZ[1]), xyz[2] - markerXYZ[2]) : NAN;
		RS_VERBOSE_LOG("POI handle resolution: handle=%08X resolved=%d ref=%p form=%08X RTTI='%s' referenceBase=%d formLookupMatch=%d xyzValid=%d markerXYZ=(%.3f,%.3f,%.3f) refXYZ=(%.3f,%.3f,%.3f) deltaMetres=%.6f generation=%d; reference retained through angle query", handle, resolved, reinterpret_cast<void*>(ref.ptr), formId, type, isReference, identity, position, markerXYZ[0], markerXYZ[1], markerXYZ[2], xyz[0], xyz[1], xyz[2], delta, MapGeneration());
		if (resolved && identity && position) LogReferenceAngleSample("marker-handle-reference", ref.ptr, handle);
	}

	void LogSurfaceMapMarkers(void* state)
	{
		if (!CoordinateSamplingNeeded() || !g_haveTask || !addr::Resolve(addr::ReferencePlanetAngles)) return;
		{
			std::uintptr_t world = 0; std::uint32_t planet = 0;
			Rd(g_globalG, world); if (world) Rd(world + off::kWorldPlanetId, planet);
			std::lock_guard lock(g_coordinateLock);
			if (g_coordinateCalibration.generation == MapGeneration() && g_coordinateCalibration.world == world
				&& g_coordinateCalibration.planet == planet && g_coordinateCalibration.checks > 0) return;
		}
		static DWORD lastFrame = 0, lastPoll = 0;
		static int generation = -1;
		static std::uintptr_t previousState = 0;
		struct MarkerStamp { std::uint64_t hash{}; std::uint32_t handle{}; bool valid{}; };
		static std::array<MarkerStamp, 64> seen{};
		const DWORD now = GetTickCount();
		const bool reopened = !lastFrame || now - lastFrame > 500 || previousState != reinterpret_cast<std::uintptr_t>(state);
		lastFrame = now; previousState = reinterpret_cast<std::uintptr_t>(state);
		if (!reopened && lastPoll && now - lastPoll < 1000) return;
		lastPoll = now;
		if (generation != MapGeneration()) { generation = MapGeneration(); seen.fill({}); }
		const auto self = reinterpret_cast<std::uintptr_t>(state);
		std::uintptr_t vt = 0, begin = 0, end = 0, capacity = 0;
		if (!self || !Rd(self, vt) || vt != addr::Resolve(addr::SurfaceMapVtable)
			|| !Rd(self + off::kSmMarkers, begin) || !Rd(self + off::kSmMarkersEnd, end)
			|| !Rd(self + off::kSmMarkersCapacity, capacity) || end < begin || capacity < end
			|| (end - begin) % 0x80 || (end - begin) / 0x80 > 4096 || (capacity - begin) / 0x80 > 8192) {
			RS_VERBOSE_LOG("POI marker snapshot: state=%p rejected owner/vector layout generation=%d", state, generation); return;
		}
		const size_t count = (end - begin) / 0x80;
		const auto inspected = std::min(count, seen.size());
		std::fill(seen.begin() + inspected, seen.end(), MarkerStamp{});
		RS_VERBOSE_LOG("POI marker snapshot: reopened=%d state=%p records=%zu inspected=%zu generation=%d source=SurfaceMapState+8B8; markers contain local XYZ, no verified angular fields", reopened, state, count, inspected, generation);
		const auto player = GetPlayer();
		const bool playerIdentity = player && GuardedFormLookup(0x14) == player;
		static int previousPlayerIdentity = -1;
		if (previousPlayerIdentity != int(playerIdentity) || reopened) {
			RS_VERBOSE_LOG("POI identity check: playerLookupMatchesValidatedPlayer=%d generation=%d; each handle also checks reference RTTI base and numeric form lookup", playerIdentity, generation);
			previousPlayerIdentity = int(playerIdentity);
		}
		LogReferenceAngleSample("player", player, 0);
		for (size_t i = 0; i < inspected; ++i) {
			struct MarkerBytes { unsigned char data[0x80]; } snapshot{};
			if (!Rd(begin + i * 0x80, snapshot)) { seen[i] = {}; continue; }
			const auto& raw = snapshot.data;
			float xyz[3]; std::uint32_t handle = 0;
			std::uintptr_t text[3]{};
			std::memcpy(xyz, raw, sizeof(xyz)); std::memcpy(&handle, raw + 0x40, 4);
			std::memcpy(text, raw + 0x28, sizeof(text));
			std::uint64_t hash = 14695981039346656037ull;
			for (unsigned char value : raw) { hash ^= value; hash *= 1099511628211ull; }
			auto& old = seen[i];
			if (!reopened && old.valid && old.handle == handle && old.hash == hash) continue;
			old = { hash, handle, true };
			RS_VERBOSE_LOG("POI marker: index=%zu handle=%08X xyz=(%.3f,%.3f,%.3f) name28='%s' name30='%s' name38='%s' kind=%u flags64-6D=%02X,%02X,%02X,%02X,%02X,%02X,%02X,%02X,%02X,%02X generation=%d", i, handle, xyz[0], xyz[1], xyz[2], PoolString(text[0]).c_str(), PoolString(text[1]).c_str(), PoolString(text[2]).c_str(), unsigned(raw[0x60]) | (unsigned(raw[0x61]) << 8), raw[0x64], raw[0x65], raw[0x66], raw[0x67], raw[0x68], raw[0x69], raw[0x6A], raw[0x6B], raw[0x6C], raw[0x6D], generation);
			LogMarkerHandleReference(handle, xyz);
			{
				std::lock_guard lock(g_coordinateLock);
				if (g_coordinateCalibration.checks > 0) break;
			}
		}
	}

	void InitWithSFSE(const void* sfse, bool registerTask)
	{
		g_base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
		if (sfse) {
			auto* i = static_cast<const SFSEInterface*>(sfse);
			Log("SFSE %08X, runtime %08X", i->sfseVersion, i->runtimeVersion);
			addr::Init(i->runtimeVersion);
		} else {
			Log("no SFSE interface: cannot determine the game version");
		}
		addr::LogSelfTest();

		g_query = reinterpret_cast<QueryAtFn>(addr::Resolve(addr::QueryAt));
		g_getPlanet = reinterpret_cast<GetPlanetFn>(addr::Resolve(addr::GetPlanet));
		g_free = reinterpret_cast<FreeFn>(addr::Resolve(addr::Free));
		g_globalG = addr::Resolve(addr::GlobalG);
		g_playerGlobal = addr::Resolve(addr::PlayerPointer);

		// the player class is found by its RTTI name (survives updates); the library entry is only a cross-check / fallback
		{
			const DWORD t0 = GetTickCount();
			const std::uintptr_t byRtti = addr::FindVtableByRtti(".?AVPlayerCharacter@@");
			const std::uintptr_t byId = addr::Resolve(addr::PlayerVtable);
			g_playerVtbl = byRtti ? byRtti : byId;
			Log("self-test: PlayerCharacter vtable by RTTI %s (base+0x%llX), by id %s%s; %lu ms", byRtti ? "found" : "NOT found", (unsigned long long)(byRtti ? byRtti - g_base : 0),
				byId ? "found" : "missing", (byRtti && byId && byRtti != byId) ? " - DISAGREES, using RTTI" : "", GetTickCount() - t0);
		}
		g_resourcesOk = g_query && g_getPlanet && g_free && g_globalG && g_playerGlobal && g_playerVtbl;
		if (!g_resourcesOk) Log("resources: required game functions are not available for this game version; outpost panel and maps are disabled");

		if (!registerTask) {
			g_haveTask = true;   // the caller (hot-reload stub) runs ResourcesTick every frame
			Log("resources: driven by an external tick");
		} else if (sfse) {
			auto* i = static_cast<const SFSEInterface*>(sfse);
			auto* t = static_cast<SFSETaskInterface*>(i->QueryInterface ? i->QueryInterface(4) : nullptr);
			if (t && t->AddPermanentTask) {
				t->AddPermanentTask(&g_task);
				g_haveTask = true;
				Log("resources: running on main-thread task");
			}
		}
		if (!g_haveTask) {
			Log("resources: no task interface, falling back to render thread");
			Log("beacon radius: live read unavailable without game-thread task; outer -1 fallback=250m yellow");
		}
	}

	void ResourcesTick() { g_task.Run(); }

	void ResourcesStop()   // before a hot reload: free the map right away instead of waiting for the old module to unload
	{
		std::lock_guard lk(g_mapLock);
		g_fine.Clear(); g_coarse.Clear();
		g_biomes.clear(); ClearBiomeGrid(); g_playerBiome.clear(); g_biomeReady = false; g_biomeCheck = g_biomeReport = 0;
			g_reg.clear(); g_regByForm.clear(); g_regByPtr.clear();
		g_mapPlanet = 0;
	}

	void SetViewsActive(bool wantArea, bool wantMap)
	{
		g_wantArea.store(wantArea, std::memory_order_relaxed);
		g_wantMap.store(wantMap, std::memory_order_relaxed);
	}
	int MapGeneration() { return g_mapGen.load(std::memory_order_relaxed); }

	bool WorldActive() { return g_stepTick != 0 && GetTickCount() - g_stepTick < 1500; }

	bool GetPlayerPos(float* out3)
	{
		const std::uintptr_t p = GetPlayer();
		if (!p) return false;
		for (int i = 0; i < 3; ++i) if (!Rd(p + off::kRefLocationX + 4 * i, out3[i])) return false;
		return true;
	}

	void SetPanelRings(RingRange rings) { g_panelRings.store(rings); }

		void MapSetCoarseOnly(bool on) { g_coarseOnly = on; }

	void MapSetInterest(bool on, float cx, float cy, float half)
	{
		g_interestOn = on && half <= 5200.f;
		g_icx = cx; g_icy = cy; g_ihalf = half;
	}

	const AreaSummary& GetAreaSummary(float cx, float cy, RingRange rings)
	{
		static AreaSummary out;
		static AreaStencil stencil;
		static float lastX = NAN, lastY = NAN;
		static DWORD sampled = 0;
		static int generation = -1;
		static long long scan = -1;
		static bool palette = false;
		const DWORD now = GetTickCount();
		const bool nearby = std::fabs(cx - lastX) < 0.5f && std::fabs(cy - lastY) < 0.5f;
		if (generation == MapGeneration() && palette == UseGameResourceColors() && rings == stencil.rings
			&& ((cx == lastX && cy == lastY && scan == g_scanRev) || now - sampled < (nearby ? 250u : 33u))) return out;

		stencil.PreparePoints(rings);
		out.rows.clear();
		out.hasOuter = false;
		out.partial = true;
		int hits[2][64]{}, scanned[2]{};
		std::lock_guard lk(g_mapLock);
		if (!g_mapPlanet || !g_ctx.valid || g_mapPlanet != g_ctx.planetId) { generation = -1; return out; }
		for (const auto& p : stencil.pts) {
			const float wx = cx + p.x, wy = cy + p.y;
			if (std::fabs(wx) > 1e7f || std::fabs(wy) > 1e7f) continue;
			auto sample = [&](const Layer& l) { return l.Get(int(std::floor(wx / l.cell)), int(std::floor(wy / l.cell))); };
			auto m = sample(g_fine);
			if (m == kUnscanned) m = sample(g_coarse);
			if (m == kUnscanned) continue;
			++scanned[p.outer];
			for (; m; m &= m - 1) ++hits[p.outer][std::countr_zero(m)];
		}
		out.partial = scanned[0] < stencil.total[0] || scanned[1] < stencil.total[1];
		for (size_t b = 0; b < g_reg.size(); ++b) {
			const bool outer = !hits[0][b];
			if (!hits[outer][b]) continue;
			const auto& reg = g_reg[b];
			out.rows.push_back({ reg.name, reg.rarity, reg.color, reg.rank, float(hits[outer][b]) / scanned[outer], outer });
			out.hasOuter |= outer;
		}
		std::sort(out.rows.begin(), out.rows.end(), [](const AreaEntry& a, const AreaEntry& b) {
			if (a.outerOnly != b.outerOnly) return !a.outerOnly;
			return a.rank != b.rank ? a.rank > b.rank : a.coverage > b.coverage;
		});
		scan = g_scanRev.load();
		generation = MapGeneration(); palette = UseGameResourceColors();
		lastX = cx; lastY = cy; sampled = now;
		return out;
	}

	void MapCycleFilter()
	{
		std::lock_guard lk(g_mapLock);
		const int n = static_cast<int>(g_reg.size());
		g_filter = (g_filter + 2 > n) ? -1 : g_filter + 1;
		++g_mapRev;   // the drawn squares are rebuilt only when the revision changes: without this a new filter showed after the next depth refresh (up to a second later)
	}

	long long MapRevision()
	{
		// Apply F5 before the Surface Map decides whether to reuse its geometry.
		if (g_paletteDirty.load()) { std::lock_guard lk(g_mapLock); ApplyPaletteChange(); }
		return g_mapRev.load(std::memory_order_relaxed);
	}

	void GetMapView(MapView& out, float half, float panX, float panY, float mapPx, const float* clip, bool wantCells, bool coarseOnly, bool mini)
	{
		// Reuse the caller's storage. A status-only refresh leaves its visible
		// cells intact so a new depth image can reproject the same data.
		out.valid = false;
		out.filterName.clear();
		std::lock_guard lk(g_mapLock);
		ApplyPaletteChange();
		if (!g_ctx.valid || !g_mapPlanet || g_mapPlanet != g_ctx.planetId) return;
		float px = 0, py = 0, yaw = 0;
		Rd(g_ctx.player + off::kRefLocationX, px); Rd(g_ctx.player + off::kRefLocationX + 4, py);
		Rd(g_ctx.player + off::kRefAngleZ, yaw);   // rotation z sits just before the position (x,y,z at +0x8C): radians, 0 = north, clockwise
		if (!std::isfinite(yaw) || std::fabs(yaw) > 7.f) yaw = 0.f;
		out.valid = true;
		out.heading = yaw;
		out.playerBiome = g_playerBiome;
		out.filter = g_filter;
		out.scanning = g_coarse.idx < g_coarse.offsets.size() || g_fine.idx < g_fine.offsets.size();
		if (g_filter >= 0 && g_filter < static_cast<int>(g_reg.size())) out.filterName = g_reg[g_filter].name;
		const float mx = px + panX, my = py + panY;       // map centre in world metres
		if (!std::isfinite(mx) || !std::isfinite(my) || std::fabs(mx) > 1e7f || std::fabs(my) > 1e7f) { out.valid = false; return; }
		g_viewGX = BiomeGrid(mx);
		g_viewGY = BiomeGrid(my);
		// A turn changes only the mini map transform. Keep the same visible cells.
		if (wantCells && out.generation == MapGeneration() && mini
			&& out.revision == g_mapRev.load() && out.centerX == mx && out.centerY == my
			&& out.half == half && out.pixels == mapPx && out.mini) wantCells = false;
		if (wantCells) {
			out.mini = mini;
			out.generation = MapGeneration(); out.revision = g_mapRev.load();
			out.centerX = mx; out.centerY = my; out.half = half; out.pixels = mapPx;
			out.cells.clear(); out.biomeCells.clear(); out.swatches.clear();
			++out.cellVersion;
		}
		const float ppm = mapPx / (2.f * half);

		auto colorFor = [&](std::uint64_t m) -> unsigned {
			if (!m) return 1;   // scanned, nothing here
			if (g_filter >= 0) return (m >> g_filter & 1) ? g_reg[g_filter].color : 1;
			int best = -1, bestRank = -1;
			for (size_t r = 0; r < g_reg.size(); ++r) if ((m >> r & 1) && g_reg[r].rank > bestRank) { best = static_cast<int>(r); bestRank = g_reg[r].rank; }
			return best >= 0 ? g_reg[best].color : 1;
		};

		// Hybrid detail: coarse cells wherever they exist, fine cells replace them where the fine layer has scanned. Zoomed far out only
		// every n-th cell is drawn (n times larger), so the number of squares stays bounded.
		std::uint64_t cachedMask = 0; unsigned cachedCol = 1;   // colorFor() for the last mask seen: neighbouring cells usually share it
		bool     haveCached = false;
		auto colorCached = [&](std::uint64_t m) -> unsigned {
			if (haveCached && m == cachedMask) return cachedCol;
			cachedMask = m; cachedCol = colorFor(m); haveCached = true;
			return cachedCol;
		};
		if (wantCells) out.cells.reserve(30000);
		auto emit = [&](const Layer& L, const Layer* hiddenBy) {
			const float cpx = L.cell * ppm;
			const int stride = std::max(1, static_cast<int>(std::ceil(2.2f / cpx)));
			const float span = L.cell * 64.f;
			for (auto& kv : L.chunks) {
				if (!kv.second->nres) continue;   // only empty cells in this chunk: nothing to draw
				const int ccx = static_cast<int>(kv.first >> 32), ccy = static_cast<int>(kv.first & 0xFFFFFFFF);
				const float x0 = ccx * span, y0 = ccy * span;
				if (x0 > mx + half || x0 + span < mx - half || y0 > my + half || y0 + span < my - half) continue;
				for (int i = 0; i < 4096; ++i) {
					const std::uint64_t m = kv.second->m[i];
					if (m == kUnscanned || !m) continue;   // not scanned yet, or nothing here
					const int ix = ccx * 64 + (i & 63), iy = ccy * 64 + (i >> 6);
					if (stride > 1 && ((ix % stride + stride) % stride || (iy % stride + stride) % stride)) continue;
					const float wx = ix * L.cell, wy = iy * L.cell;
					if (wx > mx + half || wx + L.cell < mx - half || wy > my + half || wy + L.cell < my - half) continue;
					if (clip && (wx + L.cell * 0.5f < clip[0] || wx + L.cell * 0.5f > clip[2] || wy + L.cell * 0.5f < clip[1] || wy + L.cell * 0.5f > clip[3])) continue;
					const unsigned col = colorCached(m);
					if (col == 1) continue;   // filtered out
					if (hiddenBy && hiddenBy->Get(static_cast<int>(std::floor((wx + L.cell * 0.5f) / hiddenBy->cell)), static_cast<int>(std::floor((wy + L.cell * 0.5f) / hiddenBy->cell))) != kUnscanned) continue;   // the fine layer covers this spot
					out.cells.push_back({ wx - mx, wy - my, L.cell * stride, col });
				}
			}
		};
		if (wantCells) {
			emit(g_coarse, coarseOnly ? nullptr : &g_fine);
			if (!coarseOnly) emit(g_fine, nullptr);
		}

		// Biome membership is sampled once per native 100m grid cell in the existing resource pass.
		if (wantCells && BiomeOverlayEnabled()) {
			const float minX = clip ? std::max(mx - half, clip[0]) : mx - half;
			const float maxX = clip ? std::min(mx + half, clip[2]) : mx + half;
			const float minY = clip ? std::max(my - half, clip[1]) : my - half;
			const float maxY = clip ? std::min(my + half, clip[3]) : my + half;
			// Probe visible grid keys, not every accumulated membership entry on each frame.
			if (minX <= maxX && minY <= maxY) for (int gx = BiomeGrid(minX) - 1; gx <= BiomeGrid(maxX); ++gx) {
				for (int gy = BiomeGrid(minY) - 1; gy <= BiomeGrid(maxY); ++gy) {
					const auto& cell = BiomeSlot(gx, gy);
					if (!cell.id || cell.x != gx || cell.y != gy) continue;
					const float wx = gx * 100.f, wy = gy * 100.f;
					if (wx + 100.f < minX || wy + 100.f < minY) continue;
					const auto entry = g_biomes.find(cell.id);
					if (entry == g_biomes.end()) continue;
					out.biomeCells.push_back({ wx - mx, wy - my, 100.f, entry->second.color, cell.id });
					if (!out.mini && std::none_of(out.swatches.begin(), out.swatches.end(), [&](const auto& b) { return b.id == cell.id; }))
						out.swatches.push_back({ cell.id, entry->second.color | 0xff000000u, entry->second.name });
				}
			}
		}

		// legend: nearest known cell for each resource; recomputed at most every 2 s, and only if a cell changed or the player moved
		static DWORD lastLegend = 0;
		static long long lastCount = -1;
		static float lastLx = 1e30f, lastLy = 1e30f;
		static std::vector<MapLegendEntry> cachedLegend;
		const DWORD now = GetTickCount();
		const long long cnt = g_resourceRev; // palette, biome and empty-cell changes do not affect distances
		const bool legendMoved = (px - lastLx) * (px - lastLx) + (py - lastLy) * (py - lastLy) > 25.f;
		static int legendGeneration = -1;
		if (legendGeneration != MapGeneration() || cachedLegend.size() != g_reg.size() || (now - lastLegend > 2000 && (cnt != lastCount || legendMoved))) {
			++g_legendRev;
			legendGeneration = MapGeneration();
			lastLegend = now; lastCount = cnt; lastLx = px; lastLy = py;
			cachedLegend.assign(g_reg.size(), MapLegendEntry{});
			float nd2[64], ndx[64], ndy[64];
			for (size_t r = 0; r < g_reg.size(); ++r) {
				cachedLegend[r].name = g_reg[r].name; cachedLegend[r].rarity = g_reg[r].rarity.empty() ? g_reg[r].type : g_reg[r].rarity + " " + g_reg[r].type;
				cachedLegend[r].color = g_reg[r].color; cachedLegend[r].rank = g_reg[r].rank; cachedLegend[r].nearest = -1.f;
				nd2[r] = 3.0e38f; ndx[r] = ndy[r] = 0.f;
			}
			for (const Layer* L : { &g_fine, &g_coarse }) {   // fine and coarse cells may overlap; the nearest of either counts
				for (auto& kv : L->chunks) {
					if (!kv.second->nres) continue;
					const int ccx = static_cast<int>(kv.first >> 32), ccy = static_cast<int>(kv.first & 0xFFFFFFFF);
					for (int i = 0; i < 4096; ++i) {
						std::uint64_t m = kv.second->m[i];
						if (m == kUnscanned || !m) continue;
						const float dx = (ccx * 64 + (i & 63) + 0.5f) * L->cell - px, dy = (ccy * 64 + (i >> 6) + 0.5f) * L->cell - py;
						const float d2 = dx * dx + dy * dy;
						while (m) {
							const int r = static_cast<int>(std::countr_zero(m));
							m &= m - 1;
							if (r >= static_cast<int>(g_reg.size())) break;
							if (d2 < nd2[r]) { nd2[r] = d2; ndx[r] = dx; ndy[r] = dy; }
						}
					}
				}
			}
			for (size_t r = 0; r < g_reg.size(); ++r) if (nd2[r] < 3.0e38f) { cachedLegend[r].nearest = std::sqrt(nd2[r]); cachedLegend[r].bearing = std::atan2(ndx[r], ndy[r]) * 57.29578f; }
		}
		// Reuse the sorted rows until distances or swatches change.
		if (out.legendRevision != g_legendRev || out.legend.size() != cachedLegend.size()) {
			out.legend = cachedLegend;
			for (size_t i = 0; i < out.legend.size(); ++i) out.legend[i].color = g_reg[i].color;
			std::sort(out.legend.begin(), out.legend.end(), [](const auto& a, const auto& b) {
				return a.rank != b.rank ? a.rank > b.rank : a.name < b.name;
			});
			out.legendRevision = g_legendRev;
		}
	}

	void Update(Snapshot& out)
	{
		if (!g_haveTask) Step();
		std::lock_guard g(g_lock);
		if (out.revision != g_latest.revision) out = g_latest;
		if (!out.valid && out.status.empty()) out.status = "Starting...";
	}
}
