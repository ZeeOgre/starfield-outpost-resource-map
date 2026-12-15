#pragma once
// Game structure offsets.
//
// Functions, globals and class tables are never fixed: they come from the Address Library (addr.h) or from RTTI names. What the Address
// Library cannot translate is the layout of game structures, so the byte offsets of the fields this mod reads are collected here, each with
// where it comes from. All reads are done through SEH-guarded helpers and validated at run time (a feature switches itself off when a check
// fails), and the self-test in the log shows which checks passed.
namespace rs::off
{
	// --- TESForm / TESObjectREFR / PlayerCharacter
	// Source: CommonLibSF TESForm.h `formID // 28`. Run-time check: the player's form id must read 0x14.
	constexpr int kFormId = 0x28;
	// Source: CommonLibSF TESObjectREFR.h `OBJ_REFR data // 80` = { NiPoint3 angle // 00, NiPoint3 location // 0C }.
	// Run-time check: the position must be finite and sane (Prepare); the rotation must be within +/- 7 rad.
	constexpr int kRefAngleZ = 0x88;     // rotation about the vertical axis: 0x80 + 8
	constexpr int kRefLocationX = 0x8C;  // x, then y (+4), z (+8): 0x80 + 0x0C

	// --- BGSResource (the "resource" form returned by the vein lookup)
	// Source: CommonLibSF BGSResource.h `BGSEditorID formEditorID // A8`; the editor id string pointer is the second qword of that object.
	// Run-time check: the string must start with "Res" to be treated as a resource (ParseEdid).
	constexpr int kResourceEditorIdStr = 0xB0;
	// 1.16.244 native IRES loader: TINC branch 9E7C65 converts RGB bytes /255
	// into floats E0/E4/E8 (stores 9E7D04/22/3C). Older CommonLib D8 is stale.
	// Use only with the independently runtime-gated BiomeAtCell mapping; RTTI/range checks also apply.
	constexpr int kResourceSurfaceColor = 0xE0;
	// Native BIOM loader: CNAM switch -> 9E0E58 writes raw BGRA at 3E8;
	// BMC3 -> 9DFCAF writes 3EC, BMC1 -> 9DFBAA writes 3F0, BMC2 -> 9DF9E1 writes 3F4.
	constexpr int kBiomeColor = 0x3E8, kBiomeRockTint = 0x3EC, kBiomeSurface1 = 0x3F0, kBiomeSurface2 = 0x3F4;
	// Native player-biome fallback 7BCCB8 reads exterior XY via parentCell+58.
	constexpr int kCellData = 0x58, kCellFlagsCurrent = 0x48; // native fallback tests exterior bit at +48
	// 1.16.244 RTTI TESFullName base is 38, localized string +8 (older layout 30 is stale).
	constexpr int kBiomeFullNameCurrent = 0x40;

	// Current-worldspace biome diagnostic only; source CommonLibSF revision 9caec209:
	// TESObjectREFR parentCell B0, TESObjectCELL cellWorldspace 118, TESWorldSpace biome 2B0.
	// BGSBiome BGSEditorID 70 (string pointer +8), TESFullName 30 (localized string +8).
	// Each object is RTTI-checked; no arbitrary-point biome lookup is implied.
	constexpr int kRefParentCell = 0xB0, kCellWorldspace = 0x118, kWorldspaceBiome = 0x2B0;
	constexpr int kBiomeEditorIdStr = 0x78, kBiomeFullNameStr = 0x38;

	// --- BSFixedString pool entry (engine string pool): flags, indirection pointer, characters
	// Found by reverse engineering (not in CommonLibSF). Run-time check: bounded reads, empty string on any failure.
	constexpr int kPoolFlags = 0x14, kPoolIndirect = 0x08, kPoolChars = 0x18;

	// --- world service global "G" (planet and resource manager)
	// Found by reverse engineering (not in CommonLibSF). Run-time check: planet id must match getPlanet(), manager must be non-null (Prepare).
	constexpr int kWorldPlanetId = 0x80, kWorldResourceMgr = 0x130;
	// Native 78D282..295 / 78EFAA..FD1: select surface context at C8, or 1C0 for mode3.
	constexpr int kWorldSurfaceMode = 0x20, kWorldSurfaceContext = 0xC8, kWorldSurfaceContextAlt = 0x1C0;

	// --- Surface Map (StarMap::SurfaceMapState) controller, camera parameter object and NiCamera
	// Found by reverse engineering (not in CommonLibSF). Run-time checks: finite values, camera distance in range, projection rows
	// normalised (see GetSurfaceMapCamera).
	// 1.16.244 SurfaceMapState: native producers 16DD370 / 16DE1B0 append 0x80-byte
	// marker records at +8B8(begin), +8C0(end), +8C8(capacity). General builder copies
	// reference XYZ(+8C/+90/+94) to record+0/4/8 at 16DD799..7A8, handle to +40
	// at 16DDD0C, strings at +28/+30/+38, associated form-ID vector at +48.
	// Diagnostics only, guarded and gated to this runtime; no angular fields assumed.
	constexpr int kSmMarkers = 0x8B8, kSmMarkersEnd = 0x8C0, kSmMarkersCapacity = 0x8C8;
	constexpr int kSmParams = 0x78;          // controller -> camera parameter object
	constexpr int kSmTarget = 0x30;          // params: target x,y,z
	constexpr int kSmCameraPos = 0x50;       // params: camera x,y,z
	constexpr int kSmDistance = 0x64;        // params: camera distance
	constexpr int kSmNiCamera = 0x20;        // params -> NiCamera
	constexpr int kNiCameraProj = 0x180;     // NiCamera: four view-projection rows (x, y, depth, w)
	constexpr int kSmBoundsCellX = 0x130, kSmBoundsCellY = 0x134;   // bounds object: centre cell (fallback +0xC4 / +0xC8 when unset)
	constexpr int kSmBoundsCellXAlt = 0xC4, kSmBoundsCellYAlt = 0xC8;

	// --- NiAVObject (all scene nodes, including NiCamera): world transform = 3 rotation rows then the translation, 16 bytes each
	// Run-time check: rotation rows must be unit length (camera.cpp).
	constexpr int kNiWorldTransform = 0x80;

	// --- The game's live camera: PlayerCamera (a TESCamera) -> cameraRoot (NiNode) -> NiCamera child
	// Layouts from CommonLibSF (TESCamera.h, NiAVObject.h); the same chain is used by other Starfield plugins. Run-time checks in camera.cpp:
	// the child must have the NiCamera vtable and its parent pointer must be the root.
	constexpr int kCameraRoot = 0x08;        // TESCamera: cameraRoot (NiNode*)
	constexpr int kNiParent = 0x38;          // NiAVObject: parent node
}
