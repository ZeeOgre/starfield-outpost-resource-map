# Biome overlay: evidence and next validation

## Implemented on the local PR7 branch

- Player and selected cursor/center coordinate displays poll once per second. Display caches reset on coordinate-origin generation changes, with a fresh selected-point sample after a map rendering gap. Rendering and scan-interest positions remain live.
- Verbose-only, game-thread worldspace-biome probe follows documented CommonLibSF fields, validates each RTTI class, and guards every memory read. It reads metadata, never calls an unverified game function.
- A successful metadata lookup is cached by parent cell pointer/form ID, worldspace pointer and map generation. Once-second identity checks do not repeat the biome/string lookup for an unchanged cell. Failed reads retry safely and log only when the result changes.

## What the evidence establishes

ObjectReference.psc exposes GetBiomeActors and GetBiomeFlora. Their comments describe actors/flora placed by the reference's biome, filtered by survey percentage. This is a useful native entry-point lead; it does not establish the function address, calling convention, or a public biome-name function.

CommonLibSF revision 9caec209 documents TESObjectREFR.parentCell, TESObjectCELL.cellWorldspace, TESWorldSpace.biome, and BGSBiome editor/display names and color fields. These provide a guarded metadata-read candidate. They do not establish that a single worldspace biome field identifies every point in a multi-biome landing area. Runtime field compatibility also remains to be checked.

## Validation when the user returns

1. Run with VerboseLogs=1 on a location whose biome is known from the game's survey UI.
2. Inspect the biome probe line for CELL/BIOM IDs, editor/display names, or the failed stage. Compare the candidate name to the survey UI.
3. Cross a known biome boundary without reopening the map. Check whether the worldspace/cell/biome identity changes and whether the candidate tracks the survey UI.
4. Reopen, pan and zoom: successful unchanged-cell metadata should remain cached. Coordinate display updates should stay at roughly one second.
5. A successful current-player lookup is enough for a player footer only. Arbitrary-point classification is still required for cursor biome labels and coarse-square tinting.

## Required tint-cache behavior

Store biome identity/color for coarse world-coordinate squares, keyed by planet, cell/world identity and coordinate-origin generation. Preserve it across map open/close, pan and zoom. Reproject cached geometry as the camera moves; do not repeat biome queries for already classified squares. Newly uncovered squares may be queried once when a supported arbitrary-point lookup is available. Cell/planet/origin changes invalidate the applicable cache. Do not classify squares from resource combinations or from a single worldspace default.

Planned UI: rebindable F3 toggle through controls.ini, approximately 20% biome tint, a biome legend, and a current-player biome footer. Leave unknown squares untinted. No toggle or guessed biome results are implemented before a real lookup exists.

## Planetary coordinates

POI editor IDs can contain Lat/Lon tokens, but unnamed Surface cells/locations make this unreliable. Cell XYZ values are metre offsets from the current worldcell origin; a verified planetary anchor, orientation and projection are required for latitude/longitude. POI-name parsing is not a coordinate fallback.
