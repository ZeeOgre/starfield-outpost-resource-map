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

Follow-up resource colors and coordinates: UseGameResourceColors=0 preserves the plugin palette; set 1 in settings.ini and restart to read the loaded resource-record surface colors for both maps and legends. Invalid/unavailable values fall back per resource. Minimap displays player Cell XYZ (metres); Surface Map displays selected cursor/center Cell XY and depth-derived ground Z, or unavailable until captured. Coordinates are offsets from the current worldcell origin, not latitude/longitude. Biome tint and planetary coordinates are pending verified lookup/conversion paths.
Coordinate readouts refresh once per second; map movement and drawing remain responsive. With VerboseLogs=1, a cached worldspace-biome diagnostic reports candidate biome names/IDs or why they are unavailable. This is research metadata, not yet a verified current-biome display or per-square tint.
