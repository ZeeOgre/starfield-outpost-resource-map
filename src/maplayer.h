#pragma once
// The resource map's cell storage: 64 x 64 cell chunks of per-cell resource bitmasks, and the Layer (one grid: cell size, scan state,
// chunk store) that owns them. Moved out of resources.cpp unchanged. Layers are guarded by the map lock in resources.cpp.
#include "resources_internal.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rs::res
{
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
		std::uint64_t any = 0;    // union of every mask ever stored here (a superset once cells are replaced): lets the legend search skip chunks that cannot improve a resource's nearest cell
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

		static std::int64_t CK(int a, int b) { return static_cast<std::int64_t>(GridKey(a, b)); }
		static void ChunkXY(std::int64_t key, int& ccx, int& ccy) { ccx = static_cast<int>(key >> 32); ccy = static_cast<int>(key & 0xFFFFFFFF); }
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
			c = v; p->any |= v;
		}
		// Visits every scanned cell that holds a resource: f(ix, iy, mask). chunkOk(ccx, ccy, chunk) can skip a whole chunk first. Caller holds g_mapLock.
		template <class ChunkPred, class Fn>
		void ForEachCell(ChunkPred chunkOk, Fn f) const
		{
			for (const auto& kv : chunks) {
				const Chunk& ch = *kv.second;
				if (!ch.nres) continue;   // only empty cells in this chunk: nothing to visit
				int ccx, ccy; ChunkXY(kv.first, ccx, ccy);
				if (!chunkOk(ccx, ccy, ch)) continue;
				for (int i = 0; i < 4096; ++i) {
					const std::uint64_t m = ch.m[i];
					if (m == kUnscanned || !m) continue;   // not scanned yet, or nothing here
					f(ccx * 64 + (i & 63), ccy * 64 + (i >> 6), m);
				}
			}
		}
		// Frees chunks farther than keepChunks (Chebyshev, in chunks) from the chunk holding cell (pcx, pcy), except those touching any of the keep rectangles
		// (world metres: minx, miny, maxx, maxy). Returns true when a chunk holding resources was dropped. Caller holds g_mapLock.
		bool EvictFar(int pcx, int pcy, int keepChunks, const float (*keep)[4], int nkeep)
		{
			const int c0x = pcx >> 6, c0y = pcy >> 6;
			const float span = cell * 64.f;
			bool droppedResources = false;
			for (auto it = chunks.begin(); it != chunks.end();) {
				int ccx, ccy; ChunkXY(it->first, ccx, ccy);
				bool drop = std::max(std::abs(ccx - c0x), std::abs(ccy - c0y)) > keepChunks;
				for (int k = 0; drop && k < nkeep; ++k)
					if (ccx * span <= keep[k][2] && (ccx + 1) * span >= keep[k][0] && ccy * span <= keep[k][3] && (ccy + 1) * span >= keep[k][1]) drop = false;
				if (!drop) { ++it; continue; }
				for (int i = 0; i < 4096; ++i) if (it->second->m[i] != kUnscanned) --count;
				droppedResources |= it->second->nres > 0;
				it = chunks.erase(it);
			}
			lastKey = INT64_MIN; lastPtr = nullptr;
			return droppedResources;
		}
		void Clear() { lastKey = INT64_MIN; lastPtr = nullptr; lastPassDone = 0; chunks.clear(); offsets.clear(); offRadius = 0; idx = 0; cx = cy = INT32_MIN; passDone = passLogged = false; count = 0; settling = true; rescanning = false; quiet = 0; changed = 0; nextRescan = settleEnd = 0; }
	};

	extern Layer g_fine, g_coarse;
	extern std::atomic<long long> g_mapRev;   // changes to drawable cells, filter or palette
}
