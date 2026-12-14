Outpost Resource Map 1.0.0
=========================================
Shows the resources on the planet where you have landed. They are painted, color-coded, over the in-game Surface Map, draped
on the 3D terrain, with a legend of the nearest of each and two configurable cursor-centred radius rings.
Also includes an Outpost Resources panel (what a beacon at your position could extract) and a mini map of nearby resources that turns with your view.

REQUIREMENTS
- Starfield (Steam) with SFSE (Starfield Script Extender)
- Address Library for SFSE Plugins (versionlib file for your game version must be in Data\SFSE\Plugins)
- Windows 11/10 with D3D12 (the game's own renderer)

INSTALL
Copy the Data folder into your Starfield folder (or install with a mod manager). Launch through sfse_loader.exe.
Result: Starfield\Data\SFSE\Plugins\OutpostResourceMap.dll

KEYS
F1          Outpost Resources panel on/off (while the Surface Map is open: the resource squares on the map on/off)
F2          Mini map on/off
Numpad - +  Mini map zoom out / in
Numpad .    Show one resource at a time on the maps (cycle)

These are the defaults. To change a key, edit
Documents\My Games\Starfield\SFSE\OutpostResourceMap\controls.ini (created the first time the game runs) and restart the game.
The file lists the key names you can use (F1-F24, letters, digits, Num0-Num9, Num+ Num- Num* Num/ Num., Insert, PageUp ...); leave a key empty to switch
that action off. The hints shown on screen follow the keys you set.

SETTINGS
The mod remembers which views you have open and the mini map zoom in
Documents\My Games\Starfield\SFSE\OutpostResourceMap\settings.ini. Delete that file to go back to the defaults.
The panel and the mini map hide while a game menu (pause, Tab, inventory, loading) is open and come back when it closes.

Edit Documents\My Games\Starfield\SFSE\OutpostResourceMap\settings.ini and restart the game to configure the displayed rings:

miniMapInnerRing=-1
miniMapOuterRing=250
overlayInnerRing=-1
overlayOuterRing=250
miniMapZoom=100
VerboseLogs=0
UseGameResourceColors=0
mapCoordinates=0
coordinateFormat=radians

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
The settings save path preserves all five values when visibility or zoom changes. Key bindings remain in controls.ini.

UNINSTALL
Delete Data\SFSE\Plugins\OutpostResourceMap.dll. Optional: delete Documents\My Games\Starfield\SFSE\OutpostResourceMap (settings)
and Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log.

NOTES
- Features switch off by themselves when a check fails for your game version (see the log).
- The plugin never edits game files or saves. It reads game data and hooks the game's rendering to draw its overlay.
- Windows Smart App Control can block unsigned plugins.

CREDITS
Thanks to the SFSE team (Starfield Script Extender), the author of Address Library for SFSE Plugins, and the CommonLibSF community whose
published structure layouts helped. Uses Dear ImGui (MIT) and MinHook by Tsuda Kageyu (BSD 2-Clause), see the Licenses folder.
Source code and bug reports: https://github.com/tuffant21/starfield-outpost-resource-map

Depth selection prefers half-resolution textures from the closest standard output preset: FHD, WQHD/QHD, ultrawide QHD,
Dual QHD, 4K UHD, 5K2K, 5K, 6K and 8K UHD. For example, windowed 5120x1409 prefers 2560x720 depth.
If that texture is unavailable or fails validation, other eligible textures are tried. Actual output/texture dimensions remain
in use for drawing and readback. Preset availability does not mean a mode has been validated; 6K/8K are unverified.

VerboseLogs defaults to 0 when absent. Set VerboseLogs=1 in settings.ini and restart the game to enable texture/preset probes, capture-stage traces, ring visibility diagnostics and five-second redraw summaries. The setting is preserved when settings.ini is rewritten. VerboseLogs=0 skips optional probe-log work; capture selection, validation and retries still run. Startup/resize output dimensions, accepted depth sizes and errors remain logged.

Depth selection prefers observed full-size or padded output textures, then standard half-size candidates and validated fallbacks. Pre-resize and retired creation batches are excluded; untried candidates precede deferred retries. Reconstructed heights are checked before publication, and unchanged stationary captures retain the existing view. These are runtime-tested improvements for the observed modes, not a guarantee for every resolution or terrain.

Follow-up resource colors and coordinates: UseGameResourceColors=0 preserves the plugin palette; set 1 in settings.ini and restart to read the loaded resource-record surface colors for both maps and legends. Invalid/unavailable values fall back per resource. Minimap displays player Cell XYZ (metres); Surface Map displays selected cursor/center Cell XY and depth-derived ground Z, or unavailable until captured. Coordinates are offsets from the current worldcell origin, not latitude/longitude. F4 adds estimated planetary coordinates for the player and selected point on the Surface Map.
Coordinate readouts and current-player biome checks refresh once per second. Native biome membership is cached by 100m exterior grid position within the current worldcell coordinate generation; resource samples populate this cache inline. Reopening, panning, zooming and moving between sublocations reuse successful results. Loading/coordinate-origin changes use the existing map invalidation path; no cache is persisted to disk.

PR7 controls: F1 keeps its existing panel/Surface Map resource behavior; F2 toggles the minimap. F4 toggles the Surface Map latitude/longitude section (XYZ remains displayed), and F5 switches game/plugin resource palettes without restarting or rescanning membership. Rebind coordinates=F4 and resourceColors=F5 in controls.ini. Settings persist mapCoordinates and UseGameResourceColors. coordinateFormat accepts radians (default) or dms; invalid values retain the default/previous valid value. Latitude/longitude is not displayed on the normal HUD; ordering is Lat(Y), then Lon(X). The section displays estimated player and cursor/center coordinates, refreshing once per second. Radians use six decimals in display and nine in verbose logs; DMS uses degrees/minutes/seconds with hemisphere letters. Unavailable or stale samples are labeled unavailable. F3 toggles biomeOverlay (default 0), a native BIOM tint at 25% opacity underneath resource squares on both maps. Rebind biomeOverlay=F3 in controls.ini. The current-player biome name appears below the minimap and near the bottom of the Surface Map. Unknown squares remain untinted. The spatial path is enabled only after its player-position result matches the existing native player-biome query and parent-cell grid coordinates.

Default/reference INI files are supplied as settings.ini and controls.ini in the release Examples folder (source copies under release/). The plugin creates a missing active settings.ini with every base key; it does not overwrite existing files on launch. Active configuration remains in Documents/My Games/Starfield/SFSE/OutpostResourceMap. Defaults keep VerboseLogs, game colors and the map lat/lon section off; diagnostic test runs can enable them explicitly. Saved numeric radii retain float round-trip precision.

PR7 diagnostic workflow: set VerboseLogs=1, enable the minimap and Surface Map, open/close the handscanner, and perform a scan. Look for handscanner menu/snapshot and planet-biome output lines; this captures the existing native lookup's second output, validates BIOM form identity and reports decoded names or exact failure reasons. Also inspect biome path, biome record, biome sample, biome cache, and resource color bytes lines. They report validation results, loaded record IDs/names/colors and bounded sample/cache statistics. Survey counts remain unimplemented. Native marker references, their positions and angular readings now feed the local coordinate calibration. CPS/Geotag/landing-overlay investigation is documented in docs/BIOME_RESEARCH.md in the source tree. Coordinate estimates are explicitly labeled; they use native projection data rather than POI-name parsing or a hardcoded planet radius.

Local PR7 native-color implementation: IRES TINC RGB bytes are loaded by runtime 1.16.244 into normalized RGB floats at resource+0xE0 (the older CommonLib +0xD8 layout is incompatible). BIOM CNAM/BMC3/BMC1/BMC2 are loaded as BGRA at +0x3E8/+0x3EC/+0x3F0/+0x3F4. Colors come from loaded records, including overrides, and are cached once per encountered record. Invalid resource colors fall back to the plugin palette. The new layouts and biome helper are gated to the independently inspected 1.16.244 mapping; other runtimes do not use guessed layouts. The new spatial lookup and colors still require in-game validation of this build.

Biome tint selection uses main Color (CNAM), or Surface Color 1 (BMC1) when main RGB is black. If that chosen RGB duplicates an already assigned biome tint in the current worldcell cache, the newly encountered biome uses its Rock Tint (BMC3). Compare RGB only; display opacity stays 25%. Existing assignments stay stable across sublocation movement and map reopen/pan/zoom. If Rock Tint also collides, retain it and log the unresolved collision; no custom palette is invented. Unreadable optional colors keep the last readable choice. Surface Color 2 is logged for reference but is not part of this fallback order. VerboseLogs=1 reports selected field, reason, initial/unresolved collision FormIDs and read success flags once per encountered biome.

Verbose POI/angle research: while the Surface Map is open, the existing update hook logs bounded snapshots of local marker XYZ/handles/names and available associated form IDs. Position angle probes compare raw reference doubles with the independently traced native100m-grid angular fallback. The raw native readings are quantized to 100m grid centers; F4 uses the continuous estimated conversion described below. No CPS logs, extra detour, fast travel, marker placement or exploration changes are required. Radians display uses six decimals, with nine in verbose logs.

Verbose marker resolution now maps nonzero POI handles through the native retained-reference lookup. Logs check reference RTTI and numeric FormID identity, compare marker/reference XYZ, and pair valid references with raw angular readings and the100m fallback comparison. References remain retained through reads and are released afterward. These native paths remain 1.16.244-only and do not require visiting or fast-traveling to each POI. F4 distinguishes estimated coordinates from the raw grid readings.

Coordinate calibration: the first three distinct, non-collinear resolved marker grid centers on the same native surface face establish a planet/worldcell-specific XYZ-to-surface U/V mapping. Additional POIs independently check the mapping; a maximum angular residual above 5e-7 radians disables that model. The game's native nonlinear surface-to-angle projection then supplies continuous estimated latitude/longitude, without a hardcoded radius. Raw POI XYZ is not treated as an exact angular anchor: native readings describe the center of each 100m cell. Cached four-center interpolation on the sphere provides estimates before calibration is ready, when the fit fails checks, or across unsupported face boundaries.
The game-thread task prepares native grid samples when the resource world context is ready and coordinates or verbose diagnostics are enabled. The POI calibration becomes available when the Surface Map first supplies its marker list; it cannot read that UI list before it exists. Successful model and grid samples are reused across reopening, panning and sublocation movement, and reset with planet/world/coordinate-origin changes. With VerboseLogs=0, functional marker collection stops after the initial independent check; extra probe reporting stays off. Player and selected-point estimates poll once per second; resource/biome membership is not rescanned for coordinates.
VerboseLogs=1 reports coordinate calibration anchor, coordinate formula, coordinate calibration check, coordinate estimate and coordinate cache lines, including control IDs/centers, native U/V, coefficients, residuals, chosen source and nine-decimal Lat(Y)/Lon(X). Estimated accuracy away from checked control points remains to be assessed in-game; six displayed decimals are formatting precision, not an accuracy guarantee. No lat/lon is added to the normal HUD/minimap.
