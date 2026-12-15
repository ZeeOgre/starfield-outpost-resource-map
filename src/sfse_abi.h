#pragma once
// SFSE plugin ABI as the plugin sees it: the version record SFSE reads before loading, and the interface structs passed to
// SFSEPlugin_Load. Shared by the release plugin (main.cpp), the hot-reload stub and the core.
#include <cstddef>
#include <cstdint>

namespace rs::sfse
{
	constexpr std::uint32_t Pack(std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d)
	{
		return ((a & 0xFF) << 24) | ((b & 0xFF) << 16) | ((c & 0xFFF) << 4) | (d & 0xF);
	}

	constexpr const char*   kAuthor = "tuffant21";
	constexpr std::uint32_t kInterfaceTask = 4;                  // SFSEInterface::QueryInterface id of the task interface

	// Mirrors SFSE::PluginVersionData (size 0x25C).
	struct PluginVersionData
	{
		std::uint32_t dataVersion;
		std::uint32_t pluginVersion;
		char          pluginName[256];
		char          author[256];
		std::uint32_t addressIndependence;
		std::uint32_t structureIndependence;
		std::uint32_t compatibleVersions[16];
		std::uint32_t seVersionRequired;
		std::uint32_t reservedNonBreaking;
		std::uint32_t reservedBreaking;
	};
	static_assert(sizeof(PluginVersionData) == 0x25C);

	// The version of record is the Pack(a, b, c, d) call in src/main.cpp (the release workflow, the pull request version check and scripts/bump-version.ps1 read it there);
	// the hot-reload stub repeats it in src/dev/stub.cpp (bump-version.ps1 keeps the two in step).
	constexpr PluginVersionData MakeVersionData(const char* name, std::uint32_t version)
	{
		PluginVersionData d{};
		d.dataVersion = 1;
		d.pluginVersion = version;
		for (std::size_t i = 0; name[i] && i < sizeof(d.pluginName) - 1; ++i) d.pluginName[i] = name[i];
		for (std::size_t i = 0; kAuthor[i] && i < sizeof(d.author) - 1; ++i) d.author[i] = kAuthor[i];
		d.addressIndependence = 1 << 2;    // kAddressIndependence_AddressLibraryV2: every address comes from the Address Library (1.15.216+) or RTTI
		d.structureIndependence = 1 << 3;  // kStructureIndependence_1_14_70_Layout: structure offsets are validated at run time and features switch off if they fail
		// no fixed version list: SFSE only needs versionlib-<ver>-0.bin to exist
		return d;
	}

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

	// The task interface of an SFSE interface pointer, or null.
	inline SFSETaskInterface* TaskInterface(const void* sfse)
	{
		auto* i = static_cast<const SFSEInterface*>(sfse);
		return (i && i->QueryInterface) ? static_cast<SFSETaskInterface*>(i->QueryInterface(kInterfaceTask)) : nullptr;
	}
}
