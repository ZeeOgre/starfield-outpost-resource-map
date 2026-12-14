# Findings (Starfield 1.16.244)

All addresses are RVAs from the `Starfield.exe` image base. They are specific to this build.

## Address Library / CommonLibSF
- The installed Address Library is **format 5**: a flat array of u32 offsets indexed by ID, 0x60-byte header.
- CommonLibSF's IDs (vtables, singletons) are **stale for this build** - they resolve to unrelated data. Find things from the exe itself
  (RTTI type descriptors -> COL -> vtable, string cross-references, `.pdata` function table).

## Resource lookup ("what is at this coordinate")
- Global world object `G` at `0x5FD9C30`: `G+0x80` = current planet id, `G+0x130` = resource-vein manager.
- `0x79DF70  queryAt(mgr, const float* pos, Vec* out)` appends `BGSResource*` for that spot (out = {begin,end,cap}, 8-byte entries).
- Free the out buffer with `0x31A780(unused, begin)`.
- `0x7BCBD0  getPlanet(ref, int* planetId, int* other)`.
- `BGSResource`: formID `+0x28`, editor-id pool string pointer `+0xB0`. Editor ids look like `ResInorgCommonNickel`.
- Player position is at `player+0x8C` (x, y, z in metres, 1 unit = 1 m). The player object is read from a global (Address Library id 883420, `addr::PlayerPointer`), which
  is null until a game is loaded; each read checks that the object has the `PlayerCharacter` vtable and formID (`+0x28`) `0x14`. Nothing is searched for.
- Vein data only exists for a window (~7 km across) around the player that the game loads gradually; elsewhere the query returns nothing.
  An "empty" cell is therefore only trustworthy inside areas where resources were seen.

## Surface Map camera
- `StarMap::SurfaceMapState` vtable `0x4C99A00`; per-frame update is vtable slot 4 = `0x16DA0B0(this, ?, float dt)` - hooked to capture `this`.
- Controller fields: pitch `+0x8F0`, yaw `+0x8F4`, zoom range `+0x8F8/+0x8FC`, zoom position `+0x900`.
- Camera parameter object = `*(this+0x78)`: target `+0x30` (x,y,z), camera position `+0x50`, distance `+0x64`, FOV `+0xB0` (stored 35).
  Camera sits `dist` away at 45 degrees pitch looking along +y. Measured in game: **60 degrees horizontal** (= ~36 vertical on 16:9) projects correctly.
- The map target uses the same world coordinates as the player.
- The live camera object is `*(params+0x20)` (a NiCamera): position at `+0x70`, and four 4-float rows at `+0x180`: x_clip, y_clip, depth, w.
  Row 0 [0] = 1/tan(hfov/2) (1.7321 = 60 degrees horizontal). Row 3 = view-space depth (unit forward vector, constant). Row 2 = lambda*row3 + mu.
- Stored depth (the main depth+stencil buffer, format R32G8X24_TYPELESS, half-res copy 1280x720 is complete) is `d = (1 - lambda) - mu / zview`,
  so `zview = -mu / (d - (1 - lambda))`. World position follows by inverting [row0; row1; row3]. Checked in game: predicted vs measured depth at the
  map target agree within 1%.
- The depth buffer always covers the whole screen. Empty space beyond the terrain is *not* zero depth - the game draws dark geometry there - so the
  visible edge cannot be found from depth.
- Visible terrain = the rectangle the camera is clamped to: bounds = (centreCell -/+ K) * 100 -/+ margin, with the centre cell ints at
  `*(base+0x5E716F8)+0x130/+0x134` (fallback `+0xC4/+0xC8`), K int at `base+0x5F2ACE0`, margin float at `base+0x5F2AD00` (K=36, margin 40 on Zamka).
  Confirmed visually: it lies exactly on the edge of the drawn terrain.

## Things that did not work
- The surface map's planet-wide resource layer is generated on the GPU (render-graph passes, 1024x1024 textures, unnamed); copying
  arbitrary textures back gives aliased leftovers.
- No usable per-point terrain-height function was found (`ExportTerrainHeightMap` is a stub in release); heights come from the depth buffer instead.

## Gotchas
- Ghidra 12.2 needs JDK 25+; headless heap comes from `GHIDRA_HEADLESS_MAXMEM`, not `launch.properties`.
- Do not run full Ghidra auto-analysis on `Starfield.exe` (runs out of memory even at 24 GB); import with `-noanalysis` and decompile single functions.
- Windows Smart App Control blocks unsigned plugin DLLs.

## Outpost placement rules (research, from Starfield.esm and the exe)
- Beacon build circle: actor value `OutpostBuildAreaRadius` (AVIF 0x63FC5) on `OutpostBeaconActivator` (0x2C60E9) = **150 m**. (Other activators: player house / FC07 outpost = 250.)
- `WorkshopRestrictedBuildRadius` (AVIF 0x6CA31) is **not** an area rule: it is a spacing of 15-50 m set on extractors/harvesters and wind turbines.
- Planet-wide gates: `OutpostAllowPlacementConditions` (CNDF 0x2DFD42) = four Planetary Habitation skill checks against temperature, pressure, atmosphere and gravity.
- Keyword `OutpostPreventPlacement` (KYWD 0x6902E, bound by default object `OutpostNoPlacementKeyword_DO`) is on 13 LCTN records: the big cities/settlements
  (New Atlantis, Akila, Cydonia, Neon, Hope Town, Kreet, New Homestead, Azure Brook Farms, Paradiso, Gagarin, Eleos Retreat, New Atlantis UC distribution).
- Engine placement result messages (game settings): PLACEMENT_RESTRICTED_AREA, RADIUS_OVERLAP, PLACEMENT_OVERLAPS_WORKSHOP, OUTSIDE_BUILD_AREA,
  OUTSIDE_PLAYABLE_AREA, IN_WATER / NOT_IN_WATER, TERRAIN_ONLY, FLOATING, INTERSECTING, sWorkshopOutpostPlacementError. Community sources say no outpost
  within about 500 m of an existing location (unverified).
- Not found: the engine function that evaluates these, or the runtime list of workshops/locations with positions. Two stack-sampling traces
  (research scripts, not part of this repo) only showed generic update chains. The Papyrus scripts contain no placement rule.

## Structure offsets (src/offsets.h)
Every game-structure offset the mod reads is a named constant in `src/offsets.h` with its source:
- Confirmed by CommonLibSF (Starfield-Reverse-Engineering/CommonLibSF, `main`): `TESForm::formID // 28`, `TESObjectREFR::data // 80` (angle 0x00, location 0x0C -> rotation z 0x88, position 0x8C),
  `parentCell // B0`, `BGSResource::formEditorID // A8` (editor-id string pointer 0xB0). These also match what was measured in game.
- Found by reverse engineering (not in CommonLibSF): the string-pool entry, the world service `G` (+0x80 planet, +0x130 resource manager), the Surface Map
  controller/camera objects, and the NiAVObject world transform (+0x80).
The Address Library has no entries for field offsets; they are validated at run time instead.

## Resource map (src/resources.cpp)
- Source: the engine's own "which resources are at this point" query, one call per cell (about 10 us each), run on the game thread inside a small per-frame budget.
- Two grids per planet, **in memory only** (nothing is saved to disk, so the map cannot go stale; it is rebuilt after a game load, a planet change, a loading screen / fast travel or a hot reload):
  - **coarse**: 32 m cells out to 5 km around the player, every cell probed once. Gives a complete map within seconds.
  - **fine**: 8 m cells around the player (1 km) or around what the Surface Map looks at (up to 2.6 km). Where the fine grid has scanned, it replaces the coarse cells on screen.
- The fine layer asks again about the cells within 160 m of its centre on every pass and replaces them by the live answer; everything else is probed once and kept (empty cells are re-checked while a layer is settling, below), so revisiting an area costs nothing.
- The scan works in 0.5 ms slices and releases the map lock between them, so the render thread never waits for a whole frame's budget.
- Memory: coarse is about 76k cells and fine at most about 330k cells (8 bytes each, allocated in 64 x 64 chunks); both are freed on a planet change.
- Depth-buffer terrain heights (src/depthcap.cpp) are kept separately. The mod holds references to at most 10 depth textures (and 256 MB of video memory) so the game cannot free them while a readback is pending.

## Drawing the resource squares on the Surface Map (src/overlay.cpp, src/depthcap.cpp)
- Each square is placed on the terrain with a height taken from the scene depth buffer (read back every ~66 ms while the view changes, once a second when still).
  `TerrainHeightRobust` replaces a height that is more than 12 m off the median of its neighbours for resource squares. The radius rings do not sample terrain heights.
- The game has no per-point terrain height function, so a square can only be placed where the Surface Map camera has seen the ground.
- Squares are not depth-tested by the overlay, so a square with a slightly low height used to appear "inside" a hill as a stray dot. `DepthHidden` fixes that
  the way a renderer would: the newest depth capture is kept (`DepthView`, together with the view-projection it was rendered with); a square whose
  centre lies clearly behind the surface in that capture (tolerance max(6 m, 1.2 % of its distance), whole 3 x 3 pixel neighbourhood) is skipped.
  This also hides squares behind ridges.
- Tried and dropped: wider hole filling of the height grid, hiding a coarse square only once all its fine cells are scanned, rejecting cells whose depth
  samples disagree (rejected far too many valid cells on slopes), and only replacing a known height after a second reading.

### Surface Map frame cost (what keeps it at full frame rate)
- A still map costs almost nothing: the finished quads are kept (`s_quads`) and only rebuilt when the camera, the map data or (every 3 s) the depth capture changes.
- While the view moves, a rebuild culls squares that are clearly off screen first, then looks up heights and tests visibility.
- Level of detail follows the zoom: coarse squares (drawn as 2 x 2 pieces of 16 m, each with its own height and visibility test) from the 250 m scale-bar step up, fine squares closer in.
  The fine scan is paused while the coarse view is shown. Joining neighbouring squares into one quad only happens while they are narrower than 7 px.
- Quads are written straight into the ImGui draw list (`PrimReserve` / `PrimWriteVtx`); `AddQuadFilled` would add an anti-aliasing fringe to every square.
- Tried and dropped: a height at each corner of a coarse square (the corners sit where heights are unreliable, so squares twisted into spikes).

### Data that arrives late (src/resources.cpp, `Layer::settling`)
- The game loads its resource data gradually in the first minute after a load. A cell probed early can answer "nothing" and be wrong a moment later;
  keeping that answer left whole parts of the map empty (reproducible when the player starts near an edge of the terrain). A reload minutes later found them all.
- While a layer is `settling` (at a planet start, and again when the Surface Map is opened more than a minute after the last settling ended) the cells that came back
  empty are asked again in extra passes 8 s apart, until two passes in a row find no new resources. The log says how many cells changed.
- While the Surface Map is open the coarse scan is centred on the terrain square (from the camera bounds) and reaches its corners; otherwise it is a 5 km disc around the player.

### Fast travel on the same planet
- After a loading screen the game re-centres its world coordinates on the new landing spot even when the planet is the same (the player is at about (60, 12) after every load).
  Everything keyed by world coordinates - the map cells and the depth-derived terrain heights - is then wrong, and the planet id alone does not tell.
- `Step()` therefore runs the scan's own "is the player on a planet surface?" check (`Prepare`) every 250 ms even when nothing is shown; a failure sets `g_worldGone`,
  and the next map use clears the layers and the registry (`LoadGrid`, `MapGeneration()` changes) and the height grid is wiped through that generation counter.
  Watching only for the planet number dropping to 0 is not enough: it stays non-zero during fast travel.

## Hiding over game menus
The game's UI object (Address Library id 937580, `addr::UiGlobal`) keeps an array of the menus that are up (count at +0x430, element pointer at +0x438).
In plain gameplay it holds `HUDMenu` and `HUDMessagesMenu` (plus `MonocleMenu` in the scanner view). Every full menu adds `CursorMenu` and its own entry
(`DataMenu` for Tab, `PauseMenu` for Escape, `StarMapMenu` for the map, a fader/loading menu while loading). The class name of each entry is read from
its RTTI (vtable, then the complete object locator, then the type descriptor), so no per-menu address is needed.
- Any menu outside the HUD set: the panel, the mini map and their scanning stop until it closes.
- On the Surface Map only the map's own menu and the cursor are expected; anything else (the fast-travel prompt) keeps the squares but leaves the
  prompt's area free, hides the base circle and cross, and freezes the "Build at the +" point.
- The panel and mini map are restored from `settings.ini` as before; they are only hidden while a menu or loading screen is up.

## Mini map heading (the live camera)
The mini map turns with the camera the player sees. That camera is one NiCamera that the game uses in every view (first person, third person, vehicles,
ships), reached without any search: the PlayerCamera singleton (Address Library id 937788, `addr::PlayerCamera`) -> `cameraRoot` (+0x08, an NiNode) -> its
NiCamera child (matched by the RTTI vtable) -> world transform at +0x80, whose first rotation row is the view direction (`atan2(x, y)` is the heading).
- The NiNode child array is found structurally (the first pointer array in the node, +0x100..+0x200, whose entries name the node as their parent at +0x38),
  because two other Starfield plugins disagree on its documented offset. The offset found is logged once.
- The camera is cached and re-checked on every call (vtable and parent still match); after a load the walk simply runs again, at most four times a second.
- Nothing is hooked and no memory is scanned. When a step fails the log says which one and the mini map follows the player's body heading instead.
- Not covered: free camera / photo mode may not follow this object (another plugin reports the renderer uses the active camera state there).

## Key bindings
`src/keybinds.cpp` reads `Documents\My Games\Starfield\SFSE\OutpostResourceMap\controls.ini` once at start-up (the file is written with the defaults when it is missing and
never rewritten, so a user's edits stay). Actions: `panel` (F1), `miniMap` (F2), `zoomIn` (Num+), `zoomOut` (Num-), `cycleResource` (Num.). A key is a name (`F1`..`F24`, letters, digits,
`Num0`..`Num9`, `Num+ Num- Num* Num/ Num.`, a few named keys) or a raw virtual-key code (`0x75`); empty or `None` switches the action off. A bad value is logged and the default kept.
- The panel key has two jobs: while the Surface Map is open it switches the resource squares on the map, otherwise it switches the Outpost Resources panel.
- The 4 ms polling thread in `overlay.cpp` latches presses for exactly the bound keys; each frame the presses are copied into a local table, so two actions may share a key.
- The hints drawn on screen (panel footer, Surface Map banner) are built from `KeyName()` of the current bindings; an unbound action is left out of the hint.
- `F11` (hot reload, dev build only) is fixed and not part of this file. The old on-screen log (F7) was removed; the log file is the only log.

## Displayed radius settings and beacon fallback

Edit `Documents\My Games\Starfield\SFSE\OutpostResourceMap\settings.ini` and restart the game to configure the displayed rings:

```ini
miniMapInnerRing=-1
miniMapOuterRing=250
overlayInnerRing=-1
overlayOuterRing=250
miniMapZoom=100
```

Ring values accept positive finite metres or -1. Inner -1 means the verified vanilla 150m baseline.
Outer -1 attempts a native read of OutpostBuildAreaRadius (AVIF 0x63FC5) from the loaded OutpostBeaconActivator
base record (0x2C60E9), including loaded overrides, without placing an outpost. If unavailable, outer -1 uses 250m and stays yellow.
A successful read makes any matching display radius green; different radii are yellow. Green is drawn last when rings overlap.
With a live value of 250m, inner -1 is 150m yellow and outer -1 is 250m green. With a live value of 150m,
inner -1 is green and a manually set 250m outer ring is yellow. On read failure all rings are yellow: no live match is claimed.
Invalid settings retain the default or previous valid value. WorkshopRestrictedBuildRadius (AVIF 0x6CA31 / WRBR) is not used.
The log reports the read result or fallback reason and each ring's configured value, resolved radius, source, and color when they change.
This reads the loaded base record, not reference-specific modifiers on a placed beacon. Curve-backed properties are unsupported.

Both maps show inner and outer rings around the candidate build point: the player on the mini map, the cursor-ground point on the Surface Map
(map centre when unavailable). Surface Map rings and their centre marker share one flat plane at the map target height; terrain does not warp them.
These settings affect displayed rings only; the resource scan/panel and "Build at the +" summary still use 150m.
The default mini map zoom is a 100m half-width (200m-wide span), centred on the player. An explicitly saved zoom is honored (60-600m half-width).
The settings save path preserves all five values when visibility or zoom changes. Key bindings remain in `controls.ini`.

## Resolution diagnostics and transient depth candidates

- At overlay startup and after a successful resize, logs report actual swapchain dimensions and label 3840x1440, 5120x1440, 3840x2160 and 5120x2160 target modes. Startup also reports backbuffer and client dimensions.
- Depth creation diagnostics report observed candidate texture dimensions matching full, half or quarter dimensions of those targets. A texture-size match alone does not establish the active output mode or a successful capture.
- Candidates allow dimensions from 640x360 through 8192x4320, with a 16 Mi-pixel ceiling, single sampling and the existing depth/stencil format checks. The existing held-texture count and memory budgets remain.
- Almost-empty captures and candidates missing centre terrain depth are deferred for 1000ms instead of permanently rejected, allowing streaming terrain to arrive and other candidates to be tried. Camera-model mismatches still reject new candidates.
- These are diagnostics and candidate/retry improvements, not evidence that an ultrawide rendering bug is fixed. None of the four target output modes was observed or validated during this change; no game runtime validation or tests were performed.

### Native beacon read implementation and validation limits
- SFSE revision 48535cc4306ab345252bf740c20a1c6194929b0e (0.2.21, Starfield 1.16.244) documents TESForm::GetFormByNumericID at RVA 0x5DE3B0 in sfse/GameForms.cpp. Reverse lookup in the installed format-5 versionlib-1-16-244-0.bin gives the unique ID 47401. The resolver gates this lookup to 1.16.244 and verifies that RVA before calling; other runtimes use the explicit fallback.
- Lookup source: https://github.com/ianpatt/sfse/blob/48535cc4306ab345252bf740c20a1c6194929b0e/sfse/GameForms.cpp
- CommonLibSF revision 9caec209f0a3662dbaa94baeeadc37b6aba7a42b documents BGSPropertySheet, BSTArray and BSTTuple3<TESForm*, TESForm*, SharedVal>. Its lookup ID 86125 is format 2, incompatible with our resolver, and must never be called through the format-5 database.
- Source: https://github.com/Starfield-Reverse-Engineering/CommonLibSF/tree/9caec209f0a3662dbaa94baeeadc37b6aba7a42b/include/RE
- The property component is located through the MSVC x64 RTTI base-class descriptors, rather than the stale TESObjectACTI field-offset comments. Reads validate returned form IDs/classes, non-virtual component metadata, array bounds, the exact AVIF pointer, no curve, a unique entry and a positive finite float. Faults fail closed.
- xEdit's Starfield PRPS definition documents Actor Value, Value and optional Curve Table: https://github.com/TES5Edit/TES5Edit/blob/dev-4.1.5/Core/wbDefinitionsSF1.pas
- Reads run every two seconds on the existing game-thread task; render code consumes a mutex-protected snapshot. Without a task tick, rendering keeps the explicit unavailable fallback. The 150m resource scan is unchanged.
- The initial native reader built successfully, but the 12:11:48 user log reported a guarded read fault and both rings stayed yellow. Review identified the incompatible format-2 lookup ID; the corrected format-5 mapping requires a new runtime validation. Fault logs now identify the read stage. No automated tests were added or run.

### User runtime observation, 2026-12-13
- Startup at 12:00:55 reports swapchain/backbuffer/client all 5120x1440. At 12:01:38, transient 2560x720 candidates are deferred, then a 2560x720 buffer is accepted with 100% depth coverage and 100,614 height cells updated. At 12:03:33 another capture is accepted with 99% coverage. The user reports the map working in this run.
- This validates capture initialization for that exact output/run; it does not prove all ultrawide modes are fixed. The earlier 5120x1409 session had no accepted capture and its cause is unresolved. The other target modes and resize recovery remain unverified.
- This session predates the native beacon-radius reader; it is not validation of that reader.

## Standard depth preference for nonstandard output
- Output presets (width x height): FHD/1080p 1920x1080, UW-FHD 2560x1080, QHD/WQHD/1440p 2560x1440, UW-QHD 3440x1440, UW-QHD+ 3840x1440, Dual QHD/DQHD 5120x1440, 4K UHD 3840x2160, 5K2K/WUHD 5120x2160, 5K 5120x2880, 6K 6016x3384 and 6144x3456, 8K UHD 7680x4320. These are preference names, not tested-mode claims.
- Select the closest core preset by squared relative width/height distance (equivalently compare half dimensions). For output 5120x1409, actual half 2560x704.5 snaps to preferred standard depth 2560x720, from Dual QHD 5120x1440.
- Try eligible textures at the standard half-size first. If missing/rejected/deferred, try actual half-size/padded textures, then other candidates. Keep a successful texture until invalidated; camera mismatch of a selected texture now defers it so fallback can run. Output-size changes invalidate selection and discard pending captures from the previous output generation.
- Actual texture dimensions still define readback allocation/footprints and depth inversion; actual output dimensions still define projection. Rounding does not fabricate a texture, change the game resolution, rescale copied memory, or waive validation.
- Log all eligible depth texture dimensions, chosen preset/preferred half-size and actual attempted texture. A throttled message identifies an empty tracked-texture pool. Existing 16 Mi-pixel and held-texture budgets remain: at 8K output the 3840x2160 half-size fits, but a full 8K depth texture exceeds the pixel cap and is excluded.
- Native beacon read now observed succeeding at 150m (12:23:51) and 250m (12:27:28), with the expected colors. Fullscreen depth works at 5120x1440; nonstandard output selection and the added 6K/8K presets still require runtime validation.

## Windowed capture follow-up and runtime validation

- Correct Map's exclusive end to offset + (height-1)*pitch + width*sizeof(float). GetCopyableFootprints omits final-row padding: for 2508x704 the old range exceeded the allocation by 208 bytes and Map returned 0x80070057. Validate the range against the allocation.
- Prefer actual full-size/padded textures (relative squared size error <0.005), then standard half-size and other candidates. Preserve actual dimensions for copy and projection. Candidate presets through 8K are selection aids, not claims of tested modes.
- Resource serials define conservative retirement boundaries before ResizeBuffers and for new near-half creation batches (>250ms apart). Include siblings created during the prior 250ms so full-size textures created just before half-size siblings remain eligible. Exclude older batches before ranking. This is a retirement heuristic, not GPU-write verification: unrelated allocations may force reacquisition, and excluded reused textures do not become eligible automatically.
- Invalidate old capture epochs, clear selection/depth state, and retain in-flight references until completion. Try all untried candidates before deferred retries; retry the oldest eligible deadline, preserving ranked order for ties.
- Validate reconstructed heights across the capture before selecting or writing cells. Reject if >1% of decoded samples are non-finite or exceed target Z +/- max(1000m, 2*camera distance). This experimental heuristic is not a verified game terrain bound and may reject unusually tall/distant terrain. Individual outlier samples are excluded.
- Write heights for new cells or changes >5cm. With an unchanged camera matrix and dimensions, retain the published view when no cells materially change. Streaming, scan revisions and camera movement can still rebuild stationary geometry.
- Rings draw independently of temporary resource-scan invalidity. Hold cursor-ground coordinates during misses only while the camera/projection, output and map generation remain unchanged, without a rendering gap >=500ms. Rings and center marker continue to share one flat camera-target plane.
- VerboseLogs=0 is the default, including absent/invalid settings. VerboseLogs=1 enables optional texture/preset, candidate, retirement, readback, visibility, redraw and height measurements after restart. The value is serialized when settings.ini is rewritten. Disabled mode skips optional probe-log loops, redraw accounting and verbose argument formatting/file writes. Startup/resize dimensions, accepted sources and failures remain logged.
- Runtime evidence: 5120x1440 startup accepted 2560x720 depth; nonstandard 5120x1409 exercised 5016x1408 full-size and 2508x704 half-size sources. A half-size source passed the center check but reconstructed extreme heights; full-size preference and multi-point validation address that observed failure. User subsequently verified multiple opens/reopens with zoom/scroll working. No universal resolution/terrain claim; 6K/8K remain unverified. Loaded beacon values 150m and 250m were observed with matching ring colors.
- Release builds passed; no automated tests added or run.
## Follow-up: resource colors, biome layer and coordinates (PR7 work)

- Separate branch biome-colors-coordinates, based on the published PR6 update. Existing local resource palette option and Cell XYZ display are carried forward here, excluded from PR6.
- UseGameResourceColors=0 default, 1 opt-in, persisted in settings.ini. Read documented BGSResource NiColor surfaceColor at 0xD8 (CommonLibSF revision 9caec209); validate RTTI, resource EDID and finite RGB in [0,1], otherwise retain the plugin palette. Visual matching requires runtime verification of the UI's shading.
- Player XYZ comes from the existing reference position; selected point XY uses the current candidate build point and Z uses captured terrain heights. User identifies XYZ as metre offsets from the current worldcell origin. Labels use Cell; unknown terrain Z remains unavailable. These are not planetary coordinates.
- Planned biome layer: F3 default/rebindable toggle in controls.ini, around 25% opacity per coarse square, biome legend and current biome footer. No verified coordinate-to-biome function exists in the inspected local source; no fake toggle or resource-based biome inference implemented.
- POI/location editor IDs sometimes encode Lat/Lon, but unnamed Surface cells and locations make this unreliable. Need a verified worldcell-to-planet anchor/orientation/conversion before latitude/longitude display. No guessed offsets or decimal scaling.
### PR7 polling and biome investigation
- Coordinate display snapshots update once per second, with immediate invalidation on map generation changes; Surface Map display also refreshes after a rendering gap >=500ms. XY and terrain Z are sampled together. Existing per-frame positions needed for rendering/scan interest are not throttled. The area-summary cache is currently 250ms; coordinate polling does not change scan cadence.
- Existing local Papyrus ObjectReference.psc exposes GetBiomeActors/GetBiomeFlora for the reference's biome, confirming a biome-dependent native path but not its calling convention/address or a direct name lookup. CommonLibSF documents TESWorldSpace::biome at 0x2B0, BGSBiome display/editor names and biome colors. This does not prove the worldspace field tracks arbitrary/player-point biome boundaries.
- Added verbose-only read-only worldspace-biome probe on the game thread. Documented field chain: validated player -> parent CELL -> WRLD -> BIOM; every object RTTI checked, all reads guarded. Successful metadata is cached by cell identity, worldspace and map generation; a cheap once-second identity check detects transitions, failed reads retry. Logs report name/editor/form IDs or the failed stage. No game function is called and no guessed offset is used. Result deliberately not displayed as verified current biome until runtime comparison.
- Future tint membership cache must be cell/world-coordinate data keyed by planet/cell identity and coordinate-origin generation, surviving map reopen/pan/zoom. Projection may redraw but does not rescan biomes. No per-point lookup, tint mesh or F3 toggle is faked in this candidate.
- PR7 verbose scanner candidate: polled MonocleMenu open/close, one-second game-thread context snapshots, finer worldspace/BIOM failure reasons, and validation of the existing getPlanet function's previously unused second output against BIOM form identity. Geotag's supplied source motivates this output interpretation; historical foreign Address Library IDs are not used. Details and external research limitations are in BIOME_RESEARCH.md. No survey counters/POI anchors or geographic conversion are claimed; current-biome output still awaits runtime comparison.
- PR7 control preparation: retain F1/F2 semantics; coordinates=F4 toggles Surface Map-only lat/lon section and resourceColors=F5 toggles cached resource palettes. Always show existing XYZ. Persist mapCoordinates (0 default) and coordinateFormat (radians default or dms) in settings.ini alongside UseGameResourceColors. Current lat/lon text is explicitly unavailable because no verified angular source is connected. This adds the format/state interface, not a working geographic conversion. F3 biome action remains unimplemented rather than pretending cached tile classifications exist.
- Cache both resource palettes when a resource is registered. F5 recolors registered entries and increments map revision without clearing membership grids or restarting scans. Existing per-resource validated color fallback remains. Surface geometry rebuilds once to apply recoloring; scanner/cache behavior is unchanged.
- Local PR7 test configuration enabled panel, minimap, Surface Map, VerboseLogs, game resource colors and mapCoordinates; retained saved 350m half-width, ring values and radians format. Release defaults remain conservative (zoom 100, verbose/colors/latlon section off). Generated missing settings.ini and release reference INIs now include every base key. Packaging includes reference files in Examples, never overwrites the user's Documents settings. Serialization uses float max_digits10 to retain valid radii through save/reload.

### Local PR7: verified file color formats and native lookup trace
IRES TINC is RGB bytes, confirmed against game colors. Runtime 1.16.244 loader converts these into floats at +E0/E4/E8; the previous CommonLib D8 layout was stale. Controlled CK/xEdit BIOM override confirms CNAM/BMC1/BMC2 BGRA; BMC3 is treated consistently as requested. Native loader destinations are +3E8/+3EC/+3F0/+3F4. BGSBiome TESFullName is at +38, string +40 in this runtime. All new reads are runtime-gated.
Native biome lookup format-5 ID51773/RVA78EFA0 accepts G plus signed exterior-grid XY, transforms them into planet surface-map coordinates and returns the biome FormID. Native point conversion floors XY*0.01. Local code validates this at the player against the existing biome query and parent-cell grid before sampling other positions inline with resource sampling. Cached successful membership survives map view changes and sublocation movement within the current coordinate generation. F3/biomeOverlay toggles 25% native CNAM tint; player-biome footer polls once per second. Verbose logs record loaded IDs/names/colors, validation comparisons and bounded sample/cache counters. This build still needs user runtime validation; no PR push is authorized. See BIOME_RESEARCH.md for trace details and remaining lat/lon work.

Local PR7 native biome tint fallback: main CNAM; if RGB black choose BMC1 Surface Color 1; if the chosen RGB collides with an existing cached assignment choose BMC3 Rock Tint. Compare RGB, use fixed 25% opacity, preserve earlier assignments until existing worldcell/origin invalidation. No BMC2/custom palette fallback. Log chosen field/reason and initial/unresolved collision FormIDs with VerboseLogs=1. Latest Bessel run has black CNAM for both Hills/Mountains but distinct BMC1 #59595E/#865F5C, explaining the poor distinction and the expected improvement.

Local POI trace: SurfaceMapState's confirmed update owner contains an80-byte-stride marker vector at+8B8/+8C0/+8C8. Producer16DD370 reads tracked reference handles and copies reference XYZ into marker+0/4/8; marker+40 is a handle, not FormID. Shared native helper ID56990/RVA910690 outputs planet and raw double pair from cached type81 extra data or native point fallback ID51760/RVA78D1F0. The fallback floors XY to100m cells before angle conversion, so double storage does not imply metre accuracy. New verbose-only bounded snapshots/angle comparisons after the existing map-update hook require runtime validation; all HUD lat/lon remains unavailable. Six-decimal radians display accepted by user; keep raw doubles and nine-decimal logs. See BIOME_RESEARCH.md for trace and probe limits.

Local marker-handle diagnostics follow-up: verified format-5 ID35643/RVA2B6860 resolves handle into retained NiPointer-style reference; ID38742/RVA384600 releases it. RAII retains through validated FormID/RTTI/XYZ and angle reads, releasing every returned owned reference. Logs report marker/ref XYZ distance and raw double angle pair with candidate Lat(Y)=B, Lon(X)=A plus100m-grid comparison. No handle-layout guesses, synthetic references, new hooks or gameplay writes. Manual marker refinfo is optional only if the next runtime results are ambiguous. Build/runtime evidence and validation limits are recorded in BIOME_RESEARCH.md.

Local continuous-coordinate follow-up, 2026-12-14: verified native grid->surface helper ID51765/RVA78D660 yields face and double U/V; pure surface->angles ID124762/RVA2332410 projects them to longitude/latitude. Three distinct non-collinear POI grid-center controls derive a per-planet/worldcell affine XYZ->U/V mapping, with independent POI residual checks before use. Actual player/cursor XY then uses native nonlinear angular projection without100m quantization. Cached four-center spherical interpolation provides a fallback. Background game-thread polling1s; model/grid cache survives map views and sublocations and resets with planet/world/origin generation. F4 displays estimated player and point Lat(Y)/Lon(X), radians six decimals or working DMS, no normal HUD lat/lon. Verbose logs retain nine decimals plus controls/formula/residual/source/cache counts. No hardcoded planet radius, tests or push; runtime accuracy awaits user validation. See BIOME_RESEARCH.md.

### Runtime validation: Bessel III-b, 2026-12-14 00:14 local
The user reports the coordinate display working. Logs collected three distinct same-face POI controls at00:14:16 and derived U=-0.12890625 +2.03450520833e-7*X (+ negligible Y cross term), V=0.40625 +2.03450520834e-7*Y (+ negligible X cross term), face1. Three additional POIs independently matched native grid-center angles; maximum angular residual2.45954555124e-15 radians, with all checks accepted and no rejected anchors. This validates reproduction of the engine control readings, not independently measured geographic accuracy.
The inspected log contained75 calibrated player/selected-point estimates after calibration. The stationary player estimate stayed stable while cursor changes used the calibrated-native-projection source; recent snapshots show both valid, with newQueries=0. The cache retained four initial fallback nodes and performed no new native grid lookups on the calibrated path. Startup used the cached-grid fallback while calibration was pending. Validation remains specific to this planet/worldcell; other planets, landing-origin changes, face boundaries and DMS display still need user runtime observations. All changes remain local.

### Extended runtime observations: Bessel III-b and Kreet, 2026-12-14
The user reports good split-biome visuals. The accumulated log contains calibrated estimates for Bessel III-b (0005E020) and Kreet (0003F59F), five recorded formula constructions, and ten independent POI checks, all accepted. Kreet generations1..4 show different fitted face origins after location/origin changes; each location obtains its own calibration. Across the inspected log there are606 calibrated player/point estimates and96 distinct player XYZ readings. Worst recorded control residual remains2.45954555124e-15 radians; no rejected independent calibration checks were found.
Kreet player-biome changes include Volcanic->Mountains and Volcanic->a third BIOM000D9BAC, with native queried IDs matching the player query. Loaded native tint selections have no unresolved collisions in the inspected recent entries. Late coordinate snapshots retain newQueries=0 after calibration; player remains valid, while selectedValid=0 is expected after the Surface Map point request expires outside an active map view. These observations extend validation to movement, multiple local origins and two planets; they do not establish every planet, surface face seam or DMS formatting. No push or configuration changes made.
