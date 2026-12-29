#include "Build.h"

#include "LodSettings.h"
#include "ObjectLod.h"
#include "SaveGame.h"
#include "TerrainTile.h"
#include "esp/Format.h"
#include "esp/LoadOrder.h"
#include "util/Files.h"
#include "util/Parallel.h"
#include "util/Text.h"
#include "world/Builder.h"
#include "world/Terrain.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <unordered_map>

namespace lodlite::fo4 {

namespace fs = std::filesystem;

namespace {

constexpr const char* kCanaryTexture = "textures\\terrain\\easylodf4_canary_pink.dds";

// 4x4 uncompressed BGRA8 DDS, one mip, bright pink: the --canary texture.
std::vector<uint8_t> pinkDds()
{
	std::vector<uint8_t> d(128 + 4 * 4 * 4, 0);
	auto u32 = [&](size_t at, uint32_t v) { for (int k = 0; k < 4; ++k) d[at + k] = uint8_t(v >> (8 * k)); };
	u32(0, 0x20534444);  // "DDS "
	u32(4, 124);
	u32(8, 0x1 | 0x2 | 0x4 | 0x1000 | 0x8);  // caps, height, width, pixelformat, pitch
	u32(12, 4);  // height
	u32(16, 4);  // width
	u32(20, 16);  // pitch
	u32(28, 1);  // mips
	u32(76, 32);  // pixel format size
	u32(80, 0x40 | 0x1);  // RGB | alpha pixels
	u32(88, 32);  // bits
	u32(92, 0x00FF0000);
	u32(96, 0x0000FF00);
	u32(100, 0x000000FF);
	u32(104, 0xFF000000);
	u32(108, 0x1000);  // texture
	for (size_t p = 128; p < d.size(); p += 4) {
		d[p] = 0xB4; d[p + 1] = 0x14; d[p + 2] = 0xFF; d[p + 3] = 0xFF;  // B G R A: hot pink
	}
	return d;
}

struct World {
	uint32_t id = 0;
	std::string editorId;
};

// Every WRLD record of the load order, by runtime FormID (the last override's editor ID).
std::vector<World> worldspaces(const esp::LoadOrder& lo)
{
	std::map<uint32_t, std::string> byId;
	for (size_t i = 0; i < lo.size(); ++i)
		lo.entry(i).plugin.walk([](esp::Sig s) { return s == esp::sig("WRLD"); },
			[&](const esp::RecordView& r, const esp::WalkContext&) {
				if (r.type != esp::sig("WRLD"))
					return;
				std::string edid;
				esp::forEachField(r.data(), [&](esp::Sig f, std::span<const uint8_t> d) {
					if (f == esp::sig("EDID"))
						edid.assign(reinterpret_cast<const char*>(d.data()), strnlen(reinterpret_cast<const char*>(d.data()), d.size()));
				});
				if (const uint32_t id = lo.globalize(i, r.formId); id && !edid.empty())
					byId[id] = edid;
			});
	std::vector<World> out;
	for (auto& [id, edid] : byId)
		out.push_back({id, edid});
	return out;
}

struct Node {
	int level, x, y;
};

// The LOD tree's nodes over cells with LAND or water, as lodlite's terrain LOD picks them.
std::vector<Node> landNodes(const world::Terrain& terrain, const lod::LodSettings& tree)
{
	std::vector<Node> nodes;
	const auto& b = terrain.cellBounds();
	if (b[0] > b[2])
		return nodes;
	for (int l = tree.minLevel; l <= tree.maxLevel; l *= 2) {
		const auto first = tree.chunkOf({b[0], b[1]}, l);
		for (int y = first[1]; y <= b[3]; y += l)
			for (int x = first[0]; x <= b[2]; x += l)
				if (tree.covers({x, y}) && (terrain.hasLand(x, y, l) || terrain.hasWater(x, y, l)))
					nodes.push_back({l, x, y});
	}
	return nodes;
}

}

uint64_t settingsDigest(const ToolOptions& opt)
{
	Hasher settings;
	settings.str(kVersion);
	settings.add(opt.lodDetail), settings.add(opt.atlasTile), settings.add(opt.noGenerated), settings.add(opt.noGrass), settings.add(opt.grassDebris);
	settings.add(opt.noCarpet), settings.add(opt.grassSpacing), settings.add(opt.grassFullness), settings.add(opt.grassHeight);
	settings.add(opt.canary), settings.add(opt.canaryGenerated), settings.add(opt.canaryBuilt), settings.add(opt.canaryGrass);
	for (const auto& w : opt.worlds)
		settings.str(w);
	return settings.h;
}

void writeChanged(BuildCache& cache, std::map<std::string, std::vector<uint8_t>>& files, const WriteFile& write)
{
	for (auto& [path, bytes] : files) {
		const uint64_t h = cache.inputDigest(path).value_or(hashBytes(bytes.data(), bytes.size()));
		if (cache.unchanged(path, h))
			continue;
		if (write(path, bytes))
			cache.written(path, h, bytes.size());
		else
			cache.keep(path);  // its record keeps the old inputs, so the next build tries again
	}
	files.clear();
}

BuildResult build(const vfs::AssetSource& data, const std::vector<std::pair<std::string, fs::path>>& plugins, const ToolOptions& opt, BuildCache& cache, const BuildHost& host)
{
	const auto& say = host.say;
	FILE* const log = host.log;
	auto seconds = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - host.started).count(); };

	std::vector<std::string> loadProblems;
	const auto lo = esp::LoadOrder::build(plugins, &loadProblems);
	for (auto& p : loadProblems)
		say("  note: " + p);

	std::optional<world::WorldModel> model;  // objects: built once, for every world
	bool currentState = false;             // its enable states are a save's
	if (!opt.noObjects) {
		world::BuildStats bs{};
		model = world::build(lo, &bs);
		say(std::format("World: {} base objects, {} static collections ({:.1f} s)", model->bases.size(), model->collections.size(), seconds()));
		const fs::path& save = opt.save;
		if (save.empty())
			say(opt.noSave ? "save: not read (--no-save): quest-switched objects as the plugins say"
						   : "save: none found: quest-switched objects as the plugins say (use --save <file.fos> to pick one)");
		else {
			std::string err;
			if (auto sg = readSave(save, &err)) {
				// The save's FormIDs are in its own load order: map them through plugin names.
				auto mapId = [&](uint32_t id) -> uint32_t {
					const bool light = (id >> 24) == 0xFE;
					const size_t index = light ? (id >> 12) & 0xFFF : id >> 24;
					const auto& names = light ? sg->lightPlugins : sg->fullPlugins;
					const int e = index < names.size() ? lo.find(names[index]) : -1;
					if (e < 0)
						return 0;
					const auto& entry = lo.entry(static_cast<size_t>(e));
					const uint32_t local = light ? id & 0xFFF : id & 0xFFFFFF;
					return entry.plugin.isLight() ? 0xFE000000u | (uint32_t(entry.slot) << 12) | (local & 0xFFF) : (uint32_t(entry.slot) << 24) | local;
				};
				std::unordered_map<uint32_t, uint32_t> flags;
				size_t unmapped = 0;
				for (const auto& [id, f] : sg->refFlags) {
					if (const uint32_t g = mapId(id))
						flags[g] = f;
					else
						++unmapped;
				}
				const size_t changed = world::applyCurrentFlags(*model, flags);
				// What the player built: objects made in game, outside, whose base object is one
				// LOD can draw (not dropped items, actors, ...), neither scrapped nor disabled.
				size_t builtObjects = 0;
				if (!opt.noSettlements)
					for (const auto& c : sg->created) {
						const uint32_t world = mapId(c.cell), base = mapId(c.base);
						auto wit = model->worlds.find(world);
						auto bit = model->bases.find(base);
						if (wit == model->worlds.end() || bit == model->bases.end() || (c.flags & (esp::RecFlag::Deleted | esp::RecFlag::InitiallyDisabled)))
							continue;
						world::Placement p;
						p.base = base;
						std::copy(std::begin(c.pos), std::end(c.pos), p.pos.begin());
						std::copy(std::begin(c.rot), std::end(c.rot), p.rot.begin());
						p.flags = c.flags;
						p.built = true;
						wit->second.refs.emplace(c.id, p);
						++builtObjects;
					}
				currentState = true;
				say(std::format("save: {} ({}, save {}, {}): LOD follows its quest state and scrapping ({} placed objects differ from the plugins)", pathU8(save.filename()),
					sg->player, sg->saveNumber, sg->location, changed));
				if (builtObjects)
					say(std::format("save: {} objects built in settlements", builtObjects));
				if (unmapped || sg->unreadable)
					std::fprintf(log, "  save: %zu changes from plugins no longer loaded, %zu unreadable\n", unmapped, sg->unreadable);
			} else
				say("save: " + pathU8(save) + " could not be read (" + err + "): quest-switched objects as the plugins say");
		}
	}

	std::map<std::string, std::vector<uint8_t>> files;  // Data-relative path -> bytes
	std::mutex filesMutex;
	BuildResult result;
	for (const auto& w : worldspaces(lo)) {
		if (!opt.worlds.empty() && std::find(opt.worlds.begin(), opt.worlds.end(), lower(w.editorId)) == opt.worlds.end())
			continue;
		const auto tree = lod::readLodSettings(data, w.editorId);
		if (!tree) {
			std::fprintf(log, "%s: no %s, the game draws no LOD there: skipped\n", w.editorId.c_str(), lod::lodSettingsPath(w.editorId).c_str());
			continue;
		}
		std::fprintf(log, "%s: LOD settings from %s: south-west cell %d,%d, stride %d, levels %d-%d\n", w.editorId.c_str(),
			data.origin(lod::lodSettingsPath(w.editorId)).c_str(), tree->swX, tree->swY, tree->stride, tree->minLevel, tree->maxLevel);
		if (host.world)
			host.world(w.editorId);
		// Heights and water: for terrain LOD and for grass.
		std::optional<world::Terrain> terrainData;
		if (!opt.noTerrain || (model && !opt.noGrass))
			terrainData = world::Terrain::build(lo, w.id);
		if (!opt.noTerrain) {
			const auto& terrain = *terrainData;
			if (terrain.cells()) {
				const auto nodes = landNodes(terrain, *tree);
				// Only nodes whose terrain texture is installed: a tile naming a missing texture would draw wrong.
				std::vector<Node> todo;
				for (const auto& n : nodes)
					if (data.stamp(lod::terrainTexturePath(w.editorId, n.level, n.x, n.y, false, true)))
						todo.push_back(n);
				if (todo.size() < nodes.size())
					result.withoutTerrainTexture.push_back({w.editorId, nodes.size() - todo.size(), nodes.size()});
				size_t worldBuilt = 0;
				parallelFor(todo.size(), opt.threads, [&](size_t i) {
					const auto& n = todo[i];
					auto tile = lod::buildTerrainTile(terrain, n.level, n.x, n.y);
					if (!tile)
						return;
					auto bytes = lod::writeTerrainTile(*tile, w.editorId, n.level, n.x, n.y, true, opt.canary ? kCanaryTexture : "");
					std::lock_guard lock(filesMutex);
					files[lod::terrainTilePath(w.editorId, n.level, n.x, n.y)] = std::move(bytes);
					++worldBuilt;
				});
				result.terrainTiles += worldBuilt;
				say(std::format("{}: terrain: {} cells, {} tiles (levels {}-{}), {} skipped without an installed terrain texture ({:.1f} s)", w.editorId,
					terrain.cells(), worldBuilt, tree->minLevel, tree->maxLevel, nodes.size() - todo.size(), seconds()));
				writeChanged(cache, files, host.write);
			}
		}
		if (model) {
			ObjectLodStats st;
			ObjectLodOptions oo;
			oo.threads = opt.threads;
			oo.currentState = currentState;
			oo.autoLod.enabled = !opt.noGenerated;
			if (opt.canary)
				oo.diffuseOverride = kCanaryTexture;
			if (opt.canaryGenerated)
				oo.generatedDiffuseOverride = kCanaryTexture;
			if (opt.canaryBuilt)
				oo.builtDiffuseOverride = kCanaryTexture;
			oo.settlements = !opt.noSettlements;
			std::optional<world::TerrainLayers> layers;
			if (!opt.noGrass && terrainData && terrainData->cells()) {
				layers = world::TerrainLayers::build(lo, w.id);
				oo.grass.terrain = &*terrainData;
				oo.grass.layers = &*layers;
			}
			oo.grass.enabled = !opt.noGrass;
			oo.grass.spacing = opt.grassSpacing;
			oo.grass.fullness = opt.grassFullness;
			oo.grass.heightScale = opt.grassHeight;
			oo.grass.debris = opt.grassDebris;
			oo.grass.carpet = !opt.noCarpet;
			oo.atlasTile = opt.atlasTile;
			oo.cache = &cache;
			applyLodDetail(oo.autoLod, opt.lodDetail);
			if (!opt.canary)
				std::fprintf(log, "%s: large object detail %s, texture sheet %s\n", w.editorId.c_str(),
					std::array{"normal", "high", "ultra", "maximum"}[std::clamp(opt.lodDetail, 0, 3)],
					opt.atlasTile ? std::format("up to {} pixels", opt.atlasTile).c_str() : "off");
			oo.upgradeLevels = lodDetail(opt.lodDetail).upgradeLevels;
			oo.upgradeMinSize = lodDetail(opt.lodDetail).upgradeMinSize;
			oo.grass.carpetSpacing = std::max(opt.grassSpacing, 192.0f);
			if (opt.canaryGrass)
				oo.grass.diffuseOverride = kCanaryTexture;
			auto objects = buildObjectLod(*model, w.id, w.editorId, *tree, data, oo, st);
			result.missingTextures.insert(st.leftOutTextures.begin(), st.leftOutTextures.end());
			if (st.tiles || st.keptTiles) {
				if (st.keptTiles)
					say(std::format("{}: objects: {} placed statics, {} tiles rebuilt ({} shapes, {} triangles), {} unchanged ({:.1f} s)", w.editorId, st.refs,
						st.tiles, st.shapes, st.triangles, st.keptTiles, seconds()));
				else
					say(std::format("{}: objects: {} placed statics, {} tiles, {} shapes, {} triangles ({:.1f} s)", w.editorId, st.refs, st.tiles, st.shapes,
						st.triangles, seconds()));
				size_t missingPlacements = 0;
				for (auto& [m, n] : st.missingModels)
					missingPlacements += n;
				if (!st.missingModels.empty())
					say(std::format("  {} LOD models are named but not installed ({} placements left out; listed in the log)", st.missingModels.size(), missingPlacements));
				for (auto& [m, n] : st.missingModels)
					std::fprintf(log, "    missing LOD model meshes\\%s (%zu placements)\n", m.c_str(), n);
				if (!st.missingTextures.empty())
					say(std::format("  {} textures are named but not installed (the LOD model parts using them are left out; listed in the log)", st.missingTextures.size()));
				for (auto& [t, n] : st.missingTextures)
					std::fprintf(log, "    missing texture %s (%zu LOD model parts)\n", t.c_str(), n);
				for (auto& [m, n] : st.missingMaterials)
					std::fprintf(log, "    missing material %s (%zu shapes use their own textures instead)\n", m.c_str(), n);
				if (st.builtPlacements)
					say(std::format("  {} pieces you built in settlements drawn with generated LOD models", st.builtPlacements));
				if (st.swappedPlacements)
					say(std::format("  {} placed objects in their swapped materials (recoloured: {} combinations)", st.swappedPlacements, st.swapCombinations));
				if (st.swapRebuiltPlacements)
					say(std::format("  {} of them drawn with models made from their full models (the swap has no colours for their own LOD models)", st.swapRebuiltPlacements));
				if (st.paletteBaked)
					say(std::format("  {} palette-coloured textures (bricks...) baked to their colours", st.paletteBaked));
				if (st.upgradedPlacements)
					say(std::format("  {} large objects drawn with models made from their full models nearby (instead of their own LOD models)", st.upgradedPlacements));
				if (st.atlasPages)
					say(std::format("  texture sheet: {} textures on {} pages ({} MB{}; up to {} pixels each){}", st.atlasTextures, st.atlasPages,
						(st.atlasBytes + 524288) / 1048576, st.atlasKeptPages ? std::format(" painted, {} pages kept as they were", st.atlasKeptPages) : "", opt.atlasTile,
						st.atlasUnreadable ? std::format(", {} unreadable textures kept their own", st.atlasUnreadable) : ""));
				if (st.grassCards)
					say(std::format("  {} grass billboards of {} kinds of grass ({} rubble/debris kinds left out), {} grass carpet patches", st.grassCards, st.grassKinds,
						st.grassDebrisKinds, st.grassCarpet));
				size_t grassLeftOut = 0;
				for (auto& [m, n] : st.grassUnusable) {
					grassLeftOut += n;
					std::fprintf(log, "    grass model meshes\\%s gave no billboard (%zu spots left out)\n", m.c_str(), n);
				}
				if (grassLeftOut)
					say(std::format("  {} kinds of grass gave no billboard (missing, or nothing to draw: {} spots left out; listed in the log)",
						st.grassUnusable.size(), grassLeftOut));
				if (st.generatedPlacements)
					say(std::format("  {} large objects without a LOD model drawn with generated ones ({} models made, {} full models with nothing to keep, listed in the log)",
						st.generatedPlacements, st.generatedModels, st.generatedEmpty));
				for (const auto& m : st.emptyModels)
					std::fprintf(log, "    full model %s: nothing to keep for LOD (only see-through, decal or unreadable surfaces)\n", m.c_str());
				result.objectTiles += st.tiles + st.keptTiles;
				writeChanged(cache, objects, host.write);
			}
		}
	}
	if (!result.terrainTiles && !result.objectTiles)
		throw std::runtime_error("no LOD tiles written (no worldspace with LOD settings and anything to draw)");
	if (opt.canary || opt.canaryGenerated || opt.canaryBuilt || opt.canaryGrass) {
		files[kCanaryTexture] = pinkDds();
		writeChanged(cache, files, host.write);
		say(opt.canary			? "CANARY build: everything distant from this output is drawn pink. Remove it after the test."
			: opt.canaryBuilt	? "CANARY build: what you built in settlements is drawn pink, the rest as normal. Remove it after the test."
			: opt.canaryGrass	? "CANARY build: the grass billboards are drawn pink, the rest as normal. Remove it after the test."
								: "CANARY build: the generated LOD models are drawn pink, the rest as normal. Remove it after the test.");
	}
	return result;
}

}
