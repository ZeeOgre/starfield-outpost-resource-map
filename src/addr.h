#pragma once
#include <cstdint>

// Version-independent access to game addresses.
//
// Code refers to things by Address Library ID. At start-up the file Data\SFSE\Plugins\versionlib-<ver>-0.bin that matches the
// running game is loaded and IDs are translated to addresses. Classes (vtables) can also be found from their RTTI type names,
// which survive game updates and need no library at all.
namespace rs::addr
{
	// The single list of Address Library IDs: X(name, library ID, expected RVA, self-test label).
	// An expected RVA != 0 marks an ID that is independently verified for 1.16.244 only: it resolves on that exact version and only when
	// the library maps it to exactly that RVA (never reuse a format-2 ID). Every other ID resolves from the library alone.
#define RS_ADDR_IDS(X) \
	/* 1.16.244: native graphics recording context */ \
	X(RenderGraphContext,        144161, 0x2A7D600,  "renderGraphContext") \
	/* pass that blends the Scaleform movie over the scene */ \
	X(ScaleformComposite,        145827, 0x2B570F0,  "scaleformComposite") \
	/* read-only render-graph resource lookup used by that pass */ \
	X(FindPassResource,          145523, 0x2B15480,  "findPassResource") \
	/* G, surface output, context, int32 XY */ \
	X(GridSurfaceCoordinate,     51765,  0x78D660,   "gridSurfaceCoordinate") \
	/* double[2] output, surface coordinate */ \
	X(SurfaceCoordinateAngles,   124762, 0x2332410,  "surfaceCoordinateAngles") \
	/* bool(const uint32*, owned-reference*) */ \
	X(ResolveReferenceHandle,    35643,  0x2B6860,   "resolveReferenceHandle") \
	/* release retained handle-reference object */ \
	X(ReleaseReference,          38742,  0x384600,   "releaseOwnedReference") \
	/* planet/angle outputs, reference, optional cell */ \
	X(ReferencePlanetAngles,     56990,  0x910690,   "referencePlanetAngles") \
	/* G, double[2] output, XYZ; floors to 100m grid */ \
	X(PointSurfaceAngles,        51760,  0x78D1F0,   "pointSurfaceAngles(100m)") \
	/* uint32(G*, const int32[2]*) */ \
	X(BiomeAtCell,               51773,  0x78EFA0,   "biomeAtExteriorGrid") \
	/* format 5: SFSE 0.2.21 GetFormByNumericID */ \
	X(LookupForm,                47401,  0x5DE3B0,   "TESForm::GetFormByNumericID") \
	/* resource lookup: queryAt(mgr, pos, out) */ \
	X(QueryAt,                   51930,  0,          "queryAt") \
	/* getPlanet(ref, planetId*, other*) */ \
	X(GetPlanet,                 52188,  0,          "getPlanet") \
	/* engine free(unused, ptr) */ \
	X(Free,                      37286,  0,          "free") \
	/* StarMap::SurfaceMapState per-frame update */ \
	X(SurfaceMapUpdate,          94986,  0,          "SurfaceMapState::Update") \
	/* global: world/planet service pointer */ \
	X(GlobalG,                   937609, 0,          "world global G") \
	/* global: object holding the surface map centre cell */ \
	X(BoundsObject,              883589, 0,          "surface map bounds object") \
	/* global setting (int): half-size of the surface map terrain in 100 m cells */ \
	X(BoundsK,                   916832, 0,          "bounds K") \
	/* global setting (float): inset from that edge in metres */ \
	X(BoundsMargin,              916835, 0,          "bounds margin") \
	X(PlayerVtable,              452447, 0,          "PlayerCharacter vtable") \
	X(SurfaceMapVtable,          447074, 0,          "SurfaceMapState vtable") \
	/* global: pointer to the live PlayerCharacter (null until a game is loaded) */ \
	X(PlayerPointer,             883420, 0,          "player pointer global") \
	X(PlayerCamera,              937788, 0,          "PlayerCamera singleton") \
	/* global: the game UI object (menu stack) */ \
	X(UiGlobal,                  937580, 0,          "UI object global") \
	/* Scaleform GFx::Value::ObjectInterface (the objects of a menu movie); used by menuui.cpp */ \
	X(GfxObjectRelease,          169746, 0,          "GFx ObjectRelease") \
	X(GfxSetText,                169782, 0,          "GFx SetText") \
	X(GfxGetMember,              169748, 0,          "GFx GetMember") \
	X(GfxSetMember,              169749, 0,          "GFx SetMember") \
	X(GfxInvoke,                 169750, 0,          "GFx Invoke")

	// Names for the IDs above. The values are slots of the resolved-address table, not Address Library IDs (see AddressLibraryId).
	enum Id : std::uint32_t
	{
#define RS_ADDR_ENUM(name, id, rva, label) name,
		RS_ADDR_IDS(RS_ADDR_ENUM)
#undef RS_ADDR_ENUM
		kIdCount
	};

	// The Address Library ID behind a name (for diagnostics).
	std::uint32_t AddressLibraryId(Id id);

	// packedRuntime = the runtime version SFSE reports (major<<24 | minor<<16 | build<<4 | sub). Never fails hard.
	// Resolves and gates every ID once; Resolve is then a plain array read.
	void Init(std::uint32_t packedRuntime);

	// Absolute address for an ID, or 0 when unknown for this game version.
	std::uintptr_t Resolve(Id id);

	// Reads one pointer-sized value; false when the address is not readable (guarded, never faults).
	bool ReadPtr(std::uintptr_t address, std::uintptr_t& out);

	// The RTTI class name of a polymorphic object (for example ".?AVNiNode@@") into `out`; "?" and false when it cannot be read.
	bool RttiNameOf(std::uintptr_t object, char* out, int cap);

	// Absolute address of the primary vtable of the class with this RTTI name (e.g. ".?AVPlayerCharacter@@"), or 0. Cached per name.
	std::uintptr_t FindVtableByRtti(const char* rttiName);

	// Every vtable of a class with its subobject offset (offset 0 = the primary one); the others belong to base classes at that offset inside the object. Returns the count. Cached per name.
	struct VtableAt { std::uint32_t offset; std::uintptr_t vtable; };
	int FindAllVtablesByRtti(const char* rttiName, VtableAt* out, int max);

	// Writes one line per ID (and how it was resolved) to the log.
	void LogSelfTest();
}
