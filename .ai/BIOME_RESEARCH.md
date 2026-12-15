# Native colors, biomes and coordinate conversion

## Scope and runtime gates

These findings apply to Starfield 1.16.244. `src/addr.cpp` requires that runtime and each independently inspected format-5 Address Library ID/RVA pair before exposing the new helpers. File record evidence came from CK/xEdit comparisons and user-confirmed resource colors; runtime layouts and calling conventions were traced separately. Older CommonLib/Geotag IDs or layouts are not interchangeable with this runtime. Calls and memory reads are guarded; unreadable data disables the corresponding result or uses its documented fallback.

No extracted game files or decompiled source are included. FTTU's marker-related patch led to the game's existing SurfaceMapState marker producer; no FTTU patch/signature is imported. Supplied Geotag source helped identify reference/planet context, but no foreign offsets or historical IDs were adopted without independent verification. CPS is not a dependency. There are no travel actions, marker placement, exploration changes or game/save writes.

## Resource colors

IRES TINC stores RGB bytes. Confirmed examples are Nickel `5F442100` -> RGB(95,68,33), Lead `444F5400` -> RGB(68,79,84), and Iron `75403A00` -> RGB(117,64,58). User comparisons confirmed these and subsequent in-game native resource colors.

The 1.16.244 loader converts TINC bytes to normalized floats at **BGSResource+0xE0/+0xE4/+0xE8**. The older CommonLib +0xD8 layout is incompatible. Require BGSResource RTTI, resource editor ID and finite components in [0,1]; cache loaded/native and plugin colors per encountered resource. Invalid native values fall back per resource. F5 switches cached palettes without membership rescans. Loaded overrides are honored.

## Biome identity and point lookup

The existing `GetPlanet` query's second output is a BIOM FormID. Resolve and validate that form before decoding its name. BGSBiome's TESFullName base is +0x38, with the localized string pointer at **+0x40**; interpreting +0x38 itself as a string reads the vtable. Editor ID is at +0x78.

Arbitrary point membership uses `BiomeAtCell(G, signedGridXY)`, with native grid coordinates `floor(XY * 0.01f)`. The helper converts that 100m exterior grid to native surface coordinates, then indexes the biome map. Before enabling this path, compare its player-position result with the existing native player-biome query and parent-cell grid (parent CELL +0xB0, cell data +0x58, flags +0x48). A null WRLD pointer does not block this independently validated path; worldspace metadata alone did not establish per-point membership.

Populate a shared successful-membership cache inline with existing resource ScanLayer samples. Fine/coarse resource passes reuse signed 100m grid keys; biome lookup does not introduce a separate map-wide scan. Cache lifetime follows the existing planet/world/coordinate-origin generation, including loading invalidation. Map reopening, camera movement, zoom and sublocations reuse recent results. The 256 × 256 grid tags each slot with its signed coordinates. Distant cells may replace older entries outside the active view. Failed lookups use a five-second cooldown with a 16,384-entry limit and incremental expiry during scanning. Player biome and player coordinates update once per second. The selected point also updates on movement. Unknown points stay untinted.

## Loaded biome colors

The four-byte loaded fields are BGRA:

| File field | Runtime offset | Role |
|---|---|---|
| CNAM | +0x3E8 | Main Color |
| BMC3 | +0x3EC | Rock Tint |
| BMC1 | +0x3F0 | Surface Color 1 |
| BMC2 | +0x3F4 | Surface Color 2 |

A controlled CK override changed CNAM to red, BMC1 to magenta and BMC2 to RGB(85,255,0); xEdit channel comparisons confirmed the decoding and the native loader confirmed field destinations. Rock Tint uses the same four-byte representation, consistent with its neighboring native fields; it was not separately changed in that controlled override.

Choose CNAM unless RGB is black, then BMC1. If the chosen RGB duplicates an existing assignment in the current cache, try that new biome's BMC3. Existing assignments stay stable. If Rock Tint also collides, retain the native color and report the unresolved collision only in verbose mode. Failed optional reads keep the last readable choice. BMC2 is diagnostic only. Both maps render approximately 25% opacity (alpha 0x40); resource squares retain their own alpha.

Bessel Hills (0025F48B) and Mountains (001DFE04) both have black CNAM. Their BMC1 values are FF59595E and FF865F5C, yielding distinct gray and reddish tints. The user confirmed the improved split-biome colors. Kreet runtime membership matched native player queries for Volcanic (002C9985), Mountains (0023C0CE) and a third BIOM (000D9BAC).

## Verified native helpers

All RVAs below are hexadecimal and specific to 1.16.244; IDs are decimal format-5 indices.

| Address Library ID | RVA | Contract |
|---|---|---|
| 51773 | 78EFA0 | BIOM FormID from G and signed grid XY |
| 94986 | 16DA0B0 | Existing SurfaceMapState update hook |
| 35643 | 2B6860 | Resolve handle into an owned reference pointer |
| 38742 | 384600 | Release owned handle reference |
| 56990 | 910690 | Planet and double angle-pair outputs from reference/optional cell |
| 51760 | 78D1F0 | G and XYZ to quantized 100m-center angle pair |
| 51765 | 78D660 | G, output surface coordinate, context, signed grid XY |
| 124762 | 2332410 | Pure surface-coordinate-to-angle projection |

See [PORTABILITY.md](PORTABILITY.md) and `src/addr.h` for the resolver contract. Startup self-test lines report availability. New mappings are not inferred from similarly numbered old IDs.

## Marker positions, handles and ownership

SurfaceMapState's validated vtable is 4C99A00; the existing update is slot 4. Its marker vector begin/end/capacity is at +0x8B8/+0x8C0/+0x8C8, stride 0x80. XYZ occupies +0/+4/+8, native handle +0x40, strings +0x28/+0x30/+0x38 and associated FormID vector +0x48. A handle is not a FormID.

The producer copies tracked-reference XYZ (+0x8C/+0x90/+0x94) into each marker, preserves the handle and appends to this vector. Resolve a nonzero handle using the native owned-pointer wrapper. A local RAII holder retains the result through all reads and releases exactly once, including failed validation paths. Require TESObjectREFR in its RTTI base hierarchy and identical pointer identity from numeric FormID lookup. Runtime logs confirmed matching marker/reference positions; visiting each POI is unnecessary.

The reference angle getter uses extra-data type 0x81 when present (planet +0x28, double pair +0x18), otherwise derives angles from reference XYZ and world context. Native raw order is longitude first, latitude second. The fallback floors XY to 100m cells; its angles describe **grid centers**, not exact reference XYZ. Generated POI/location names can encode rounded placement anchors but are not a reliable arbitrary-point conversion and are not parsed here.

## Continuous estimated latitude/longitude

The native surface value is 24 bytes: face byte at 0, U/V doubles at +0x8/+0x10. Context is G+0xC8, or G+0x1C0 when mode byte G+0x20 equals 3. The grid conversion adds 0.5 before normalization, establishing the center offset.

The first three distinct non-collinear same-face marker grid centers determine affine U(X,Y) and V(X,Y). Use center XY rather than the POI's exact XYZ as the controls. Each control must reproduce its observed angular pair through the native projection before storage. An independent fourth/later POI must pass an angular residual threshold of 5e-7 radians; a failed check disables that model. Three fitted points alone are not validation.

Apply the accepted U/V formula to actual unquantized player/cursor XY, then use the native nonlinear projection to obtain double radians. This is planet/worldcell-specific; there is no hardcoded radius. Extrapolation outside the control triangle remains within supported face U/V bounds and is explicitly diagnostic. Accuracy away from checked control centers is unverified.

When calibration is pending, rejected or outside its supported face, use cached four-center interpolation of spherical unit vectors where native readings are available. This handles longitude wrap. Cache calibration by generation, planet and world pointer. Retain only the active player/selected native center stencils after each poll (eight functional nodes, up to ten with verbose raw-point probes); overlap is reused and older nodes are evicted. Resource/biome membership is not rescanned for coordinate updates.

The game thread samples the player and refreshes the selected point once per second. With F4 enabled, cursor movement also queues the latest point for the next game tick. Intermediate requests coalesce. Cursor-only updates reuse the checked calibration or cached fallback grid and leave player sampling and diagnostic logging on their normal schedule. Selected XYZ and angles use the same completed snapshot. Values expire after 2.5 seconds or a generation change. Display order is Lat(Y), then Lon(X): six decimal radians, or DMS with hemisphere letters and centisecond rounding/carry. Canonical values remain double radians. Angular values appear only on the Surface Map with F4; XYZ remains on its respective map.

Functional sampling runs with `VerboseLogs=0` when coordinates are enabled. It can prepare native grid data after the resource world context becomes available, even with views hidden. POI calibration waits for the first SurfaceMapState marker update. Both logging modes stop functional marker collection after the first independent check. Only validated handle references supply anchors. Change detection keeps one handle and hash per inspected index in 64 fixed slots. Reordering replaces old entries and shrinking the list clears unused slots. Verbose mode traces the same bounded marker snapshots during calibration (at most 64 records), nine-decimal raw/estimated angles, controls, coefficients, residuals and cache statistics. Optional formatting/file writes are skipped when disabled.

## Runtime evidence and limits

User observations on Bessel III-b (0005E020) and Kreet (0003F59F) confirmed movement, repeated map opens, resources and split-biome rendering. The inspected accumulated log contains five formula constructions across location generations, ten accepted independent POI checks, 606 calibrated player/point estimates and 96 distinct player XYZ readings. Worst control residual was 2.45954555124e-15 radians. This measures reproduction of native control readings, not independently measured geographic accuracy.

Different Kreet origins produced separate fitted origins; caches reached `newQueries=0` after calibration. A selected-point expiry after closing the map is expected. Biome cache results survived map view changes and followed player biome transitions. Native resource colors were visually confirmed.

Release builds passed before publication review. No automated tests were added or run, as requested. Not established by these observations: all planets/runtimes, poles/face seams, DMS in-game formatting, geographic accuracy away from controls, or a complete runtime session with verbose diagnostics disabled after this final feature build. Code and reference defaults keep VerboseLogs and new optional displays off; essential startup/errors remain logged.
