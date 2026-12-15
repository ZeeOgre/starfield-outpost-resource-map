#pragma once
// The plugin version. The number is written once, in the VERSION file at the repository root; CMakeLists.txt reads it and defines RS_VERSION_MAJOR, RS_VERSION_MINOR and
// RS_VERSION_PATCH for every target. Nothing else in the repository repeats it.
#include "sfse_abi.h"

#if !defined(RS_VERSION_MAJOR) || !defined(RS_VERSION_MINOR) || !defined(RS_VERSION_PATCH)
#error "The version comes from the VERSION file through CMake (RS_VERSION_MAJOR/MINOR/PATCH). Build with CMake, not by compiling this file on its own."
#endif

#define RS_VERSION_STR2(x) #x
#define RS_VERSION_STR(x) RS_VERSION_STR2(x)
// "1.2.0"
#define RS_VERSION_STRING RS_VERSION_STR(RS_VERSION_MAJOR) "." RS_VERSION_STR(RS_VERSION_MINOR) "." RS_VERSION_STR(RS_VERSION_PATCH)

namespace rs
{
	// The version as SFSE reads it from SFSEPlugin_Version (the last part, the build number, is not used).
	constexpr std::uint32_t kPluginVersion = sfse::Pack(RS_VERSION_MAJOR, RS_VERSION_MINOR, RS_VERSION_PATCH, 0);
}
