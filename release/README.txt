OUTPOST RESOURCE MAP

Resources drawn over Starfield's Surface Map, an outpost resource panel and a rotating mini map.

REQUIREMENTS AND INSTALL
Starfield (Steam), SFSE and the matching Address Library for SFSE Plugins.
Copy Data into the Starfield folder (or install with a mod manager), then launch sfse_loader.exe.
Installed plugin: Data\SFSE\Plugins\OutpostResourceMap.dll

DEFAULT KEYS
F1          Outpost panel; on the Surface Map, hold to toggle resource squares
F2          Mini map
F3          Biome tint on both maps
F4          Estimated latitude/longitude on the Surface Map (XYZ stays visible)
F5          Switch native game/plugin resource colors
Numpad -/+  Mini map zoom out/in
Numpad .    Cycle individual resources

CONFIGURATION
Active files are in Documents\My Games\Starfield\SFSE\OutpostResourceMap.
controls.ini contains key bindings; settings.ini contains behavior and remembered visibility.
Restart after editing. Examples/settings.ini and Examples/controls.ini list reference defaults.
Missing files are created; existing settings are honored. Toggled options and listed settings persist.
CONTROLLER (Xbox-style pads through XInput; other pads need Steam Input or DS4Windows)
Scanner open:  LT Outpost Resources panel, RT mini map, D-pad up/down mini map zoom, R3 cycle the resource shown
Surface Map:   LB tap = cycle the resource, LB hold = resource squares on/off
The triggers also fire your weapons, so they only act while the scanner is open.
The scanner and the Surface Map list these keys in the game's own button bars, and the Surface Map has a game-style RESOURCES button
on its info panel (hold it with the mouse or LB) that switches the resource squares.


Default settings:
panel=0
miniMap=0
surfaceMap=1
miniMapZoom=-1
miniMapInnerRing=-1
miniMapOuterRing=250
overlayInnerRing=-1
overlayOuterRing=250
VerboseLogs=0
UseGameResourceColors=0
biomeOverlay=0
mapCoordinates=0
coordinateFormat=radians

RINGS
Positive finite radii are metres. Inner -1 uses the verified vanilla 150m baseline.
Outer -1 reads the loaded OutpostBeaconActivator base record's OutpostBuildAreaRadius, including
loaded overrides, without placing an outpost. Failure uses 250m and yellow. Any radius matching
a successful read is green; other radii are yellow. Green wins on overlap. This reads the base
record, not placed-reference modifiers; curve properties are unsupported. WRBR is not used.
Both rings surround the player on the mini map and cursor-ground point (or map center) on the
Surface Map. Surface Map rings and center marker share one flat map-target plane.
The resource panel/scan remains 150m. With miniMapZoom=-1 or the key omitted, the minimap half-width is the resolved outer minimap ring plus 100m, capped at 600m. The default 250m ring gives a 350m half-width (700m across). A saved numeric zoom takes precedence. Invalid values retain defaults or the previous valid value.

COLORS AND BIOMES
UseGameResourceColors=0 keeps the plugin palette; 1 uses loaded native resource colors with
per-resource fallback. F5 changes the palette without rescanning.
F3 enables native biome tints at approximately 25% opacity beneath resources. Black main colors
use Surface Color 1; collisions try Rock Tint. Unknown squares stay untinted. The player biome
name appears below the mini map and near the bottom of the Surface Map. Membership is cached
on the native 100m grid across map reopen/pan/zoom and sublocation movement, then invalidated
on planet/loading/coordinate-origin changes.

COORDINATES
Cell XYZ uses metre offsets from the current worldcell origin. Player readings update once
per second. The Surface Map shows selected XY and ground Z, or unavailable until captured.
Moving the cursor sends the latest point to the next game update for estimated angles.
F4 adds estimated player and cursor/center Lat(Y), then Lon(X), on the Surface Map only.
coordinateFormat=radians displays six decimals; dms shows degrees/minutes/seconds and hemispheres.
Native doubles are retained. Stale/missing values are labeled unavailable.
A checked POI-derived local formula and the game's native projection provide continuous estimates;
cached native grid-center interpolation is the fallback. Calibration waits for the first Surface Map
marker list. Six displayed decimals do not establish geographic accuracy.
The new native color, spatial biome and coordinate paths are gated to verified Starfield 1.16.244
mappings. Runtime observations cover Bessel III-b and Kreet; face seams, other planets and DMS
remain unvalidated in-game.

LOGGING AND DEPTH CAPTURE
VerboseLogs=0 is the default, also when absent. VerboseLogs=1 enables detailed depth, redraw,
scanner, color, biome, POI and coordinate diagnostics after restart. Essential startup/resize,
accepted depth sources and errors remain logged in Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log.
Capture uses observed texture dimensions, excludes retired resource batches and tries untried
candidates before cooldown retries. Fullscreen 5120x1440 and nonstandard windowed captures were
observed working; preset support is not a guarantee for every mode. 6K/8K remain unverified.

UNINSTALL
Delete Data\SFSE\Plugins\OutpostResourceMap.dll. Optionally remove the settings folder and log.
Windows Smart App Control can block unsigned plugins.

CREDITS AND SOURCE
SFSE team, Address Library author and CommonLibSF community. Dear ImGui (MIT) and MinHook
(BSD 2-Clause); see Licenses. Source and bug reports:
https://github.com/tuffant21/starfield-outpost-resource-map
