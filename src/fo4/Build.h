#pragma once
// Builds the LOD of a load order: the plugins and files it is given, however they were found, into
// files handed to the caller. The program (main.cpp) and other programs that link this share it.
#include "BuildCache.h"
#include "ToolOptions.h"
#include "vfs/AssetSource.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <span>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace lodlite::fo4 {

inline constexpr const char* kVersion = "1.2.3";

// Writes a file of the output (Data-relative, backslashes). False: not now, and the old one stays.
using WriteFile = std::function<bool(const std::string& path, std::span<const uint8_t> bytes)>;

struct BuildHost {
	std::function<void(const std::string&)> say;  // what the user is told
	FILE* log = nullptr;                          // the details
	WriteFile write;
	std::function<void(const std::string&)> world;  // told each worldspace as it begins; may be empty
	std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
};

struct BuildResult {
	size_t terrainTiles = 0, objectTiles = 0;
	struct Skipped {
		std::string world;
		size_t tiles = 0, of = 0;
	};
	std::vector<Skipped> withoutTerrainTexture;  // terrain tiles left out: no terrain LOD texture is installed for them
	std::set<std::string> missingTextures;       // textures no mod or archive has: the LOD model parts using them are left out
};

// The settings that change what any file looks like, for BuildCache.
uint64_t settingsDigest(const ToolOptions& opt);

// Writes the files whose inputs changed since the last build, and empties the list.
void writeChanged(BuildCache& cache, std::map<std::string, std::vector<uint8_t>>& files, const WriteFile& write);

// plugins: (file name, path) in load order. Of the options, those about finding the game, the
// output and the zip are the caller's; save: the one to read, empty for none. The caller ends the
// cache (BuildCache::finish) once it has written what it adds itself.
BuildResult build(const vfs::AssetSource& data, const std::vector<std::pair<std::string, std::filesystem::path>>& plugins, const ToolOptions& opt, BuildCache& cache,
	const BuildHost& host);

}
