// Builds the LOD of a small made-up game with the library: once, again with nothing changed, and
// again with one object moved. Needs no game files.
#include "Build.h"
#include "Nif.h"
#include "esp/Format.h"
#include "util/Files.h"
#include "util/Text.h"

#include <algorithm>
#include <format>
#include <fstream>
#include <set>

using namespace lodlite;
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

namespace {

int failures = 0;
void check(bool ok, const std::string& what)
{
	std::printf("%s  %s\n", ok ? "ok    " : "FAILED", what.c_str());
	failures += !ok;
}

template <class T> void put(Bytes& b, const T& v)
{
	const auto* p = reinterpret_cast<const uint8_t*>(&v);
	b.insert(b.end(), p, p + sizeof v);
}
void append(Bytes& b, const Bytes& more) { b.insert(b.end(), more.begin(), more.end()); }
Bytes text(const std::string& s)
{
	Bytes b(s.begin(), s.end());
	b.push_back(0);
	return b;
}
Bytes field(esp::Sig type, const Bytes& data)
{
	Bytes b;
	put(b, type), put(b, static_cast<uint16_t>(data.size())), append(b, data);
	return b;
}
Bytes record(esp::Sig type, uint32_t id, uint32_t flags, const std::vector<Bytes>& fields)
{
	Bytes data;
	for (const auto& f : fields)
		append(data, f);
	Bytes b;
	put(b, type), put(b, static_cast<uint32_t>(data.size())), put(b, flags), put(b, id), put(b, uint32_t{0}), put(b, uint32_t{131}), append(b, data);
	return b;
}
Bytes group(uint32_t label, int32_t type, const std::vector<Bytes>& children)
{
	Bytes data;
	for (const auto& c : children)
		append(data, c);
	Bytes b;
	put(b, esp::sig("GRUP")), put(b, static_cast<uint32_t>(data.size() + esp::kHeaderSize)), put(b, label), put(b, type), put(b, uint64_t{0}), append(b, data);
	return b;
}

constexpr uint32_t kWorld = 0x800, kRock = 0x801;

// A cell with flat land and one rock.
Bytes cell(uint32_t id, int x, int y, float rockX, float rockY)
{
	Bytes grid, heights, base, place;
	put(grid, x), put(grid, y), put(grid, uint32_t{0});
	put(heights, 10.0f), heights.resize(1096);
	put(base, kRock);
	for (float v : {rockX, rockY, 80.0f, 0.0f, 0.0f, 0.0f})
		put(place, v);
	return [&] {
		Bytes b = record(esp::sig("CELL"), id, 0, {field(esp::sig("DATA"), {0, 0}), field(esp::sig("XCLC"), grid)});
		append(b, group(id, esp::GroupType::CellChildren, {group(id, esp::GroupType::CellTemporary, {
			record(esp::sig("LAND"), id + 1, 0, {field(esp::sig("VHGT"), heights)}),
			record(esp::sig("REFR"), id + 2, esp::RecFlag::VisibleWhenDistant, {field(esp::sig("NAME"), base), field(esp::sig("DATA"), place)})})}));
		return b;
	}();
}

void writePlugin(const fs::path& path, float farRockX)
{
	Bytes lodModels(4 * 260);
	for (size_t level = 0; level < 4; ++level)
		std::ranges::copy(std::string("LOD\\rock_lod.nif"), lodModels.begin() + static_cast<ptrdiff_t>(level * 260));
	Bytes bounds;
	for (int16_t v : {-300, -300, 0, 300, 300, 600})
		put(bounds, v);
	Bytes b = record(esp::sig("TES4"), 0, esp::RecFlag::Master, {});
	append(b, group(esp::sig("STAT"), esp::GroupType::Top, {record(esp::sig("STAT"), kRock, esp::RecFlag::HasDistantLod,
		{field(esp::sig("EDID"), text("Rock")), field(esp::sig("OBND"), bounds), field(esp::sig("MODL"), text("rock.nif")), field(esp::sig("MNAM"), lodModels)})}));
	append(b, group(esp::sig("WRLD"), esp::GroupType::Top, {record(esp::sig("WRLD"), kWorld, 0, {field(esp::sig("EDID"), text("TestWorld"))}),
		group(kWorld, esp::GroupType::WorldChildren, {cell(0x810, 0, 0, 1000, 1000), cell(0x820, 8, 0, farRockX, 1000)})}));
	std::ofstream(path, std::ios::binary | std::ios::trunc).write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

Bytes grayDds()
{
	constexpr uint32_t side = 64;
	Bytes b;
	for (uint32_t v : {0x20534444u, 124u, 0x100Fu, side, side, side * 4, 0u, 1u})
		put(b, v);
	b.resize(b.size() + 11 * 4);
	for (uint32_t v : {32u, 0x41u, 0u, 32u, 0xFF0000u, 0xFF00u, 0xFFu, 0xFF000000u, 0x1000u, 0u, 0u, 0u, 0u})
		put(b, v);
	b.resize(b.size() + size_t{side} * side * 4, 0x80);
	return b;
}

Bytes rockMesh()
{
	nif::LodShape s;
	s.name = "obj";
	s.diffuse = "textures\\lod\\rock_d.dds";
	s.normal = "textures\\lod\\rock_n.dds";
	for (int side = 0; side < 4; ++side) {  // four walls
		const float a = side < 2 ? 300.0f : -300.0f;
		const auto first = static_cast<uint32_t>(s.positions.size());
		for (auto [u, z] : {std::pair{-300.0f, 0.0f}, {300.0f, 0.0f}, {300.0f, 600.0f}, {-300.0f, 600.0f}}) {
			s.positions.push_back(side % 2 ? std::array{u, a, z} : std::array{a, u, z});
			s.normals.push_back(side % 2 ? std::array{0.0f, a / 300, 0.0f} : std::array{a / 300, 0.0f, 0.0f});
			s.uvs.push_back({(u + 300) / 600, 1 - z / 600});
		}
		s.triangles.push_back({first, first + 1, first + 2});
		s.triangles.push_back({first, first + 2, first + 3});
	}
	return nif::writeStaticModel({s}, {0, 0, 0}, "Rock");
}

class MemoryAssets : public vfs::AssetSource {
public:
	std::map<std::string, Bytes> files;

	std::optional<Bytes> read(std::string_view path) const override
	{
		const auto it = files.find(vfs::normalizePath(path));
		return it == files.end() ? std::nullopt : std::optional(it->second);
	}
	std::string origin(std::string_view) const override { return "test"; }
	void listFiles(std::string_view folder, const std::function<void(const std::string&)>& fn) const override
	{
		const std::string prefix = vfs::normalizePath(folder) + "\\";
		for (const auto& [path, bytes] : files)
			if (path.starts_with(prefix))
				fn(path);
	}
	uint64_t stamp(std::string_view path) const override
	{
		const auto it = files.find(vfs::normalizePath(path));
		return it == files.end() ? 0 : fo4::hashBytes(it->second.data(), it->second.size()) | 1;
	}
	uint64_t fingerprint(const std::vector<std::string>&, const std::vector<std::string>&) const override { return 0; }
};

struct Run {
	fo4::BuildResult result;
	std::set<std::string> written;
	size_t kept = 0, removed = 0;
	std::vector<std::string> worlds;
};

}

int main()
{
	const fs::path root = fs::temp_directory_path() / std::format("easylodf4-test-{}", std::chrono::steady_clock::now().time_since_epoch().count());
	const fs::path out = root / "out", plugin = root / "Test.esm";
	fs::create_directories(out);

	MemoryAssets assets;
	Bytes tree;
	put(tree, int16_t{0}), put(tree, int16_t{0}), put(tree, int32_t{16}), put(tree, int32_t{4}), put(tree, int32_t{8});
	assets.files["lodsettings\\testworld.lod"] = tree;
	assets.files["meshes\\lod\\rock_lod.nif"] = rockMesh();
	for (const char* t : {"rock_d.dds", "rock_n.dds", "rock_s.dds"})
		assets.files[std::string("textures\\lod\\") + t] = grayDds();
	// Terrain textures for the near cell's tiles, none for the far one's.
	for (int level : {4, 8})
		for (const char* kind : {"", "_n"})
			assets.files[std::format("textures\\terrain\\testworld\\testworld.{}.0.0{}.dds", level, kind)] = grayDds();

	fo4::ToolOptions opt;
	opt.threads = 2;
	opt.noSave = true;
	auto build = [&] {
		Run run;
		fo4::BuildCache cache(root / "cache", out, fo4::settingsDigest(opt), false);
		if (!cache.incremental())
			cache.adoptAll();
		fo4::BuildHost host;
		host.say = [](const std::string& s) { std::printf("        %s\n", s.c_str()); };
		host.log = stdout;
		host.world = [&](const std::string& w) { run.worlds.push_back(w); };
		host.write = [&](const std::string& path, std::span<const uint8_t> bytes) {
			std::string rel = path;
			std::ranges::replace(rel, '\\', '/');
			auto f = createFile(out / rel, true);
			f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
			finishFile(f, out / rel);
			run.written.insert(path);
			return true;
		};
		run.result = fo4::build(assets, {{"Test.esm", plugin}}, opt, cache, host);
		run.removed = cache.finish();
		run.kept = cache.keptCount();
		return run;
	};
	auto readOut = [&](std::string path) {
		std::ranges::replace(path, '\\', '/');
		std::ifstream f(out / path, std::ios::binary);
		return Bytes(std::istreambuf_iterator<char>(f), {});
	};

	try {
		writePlugin(plugin, 8 * 4096 + 1000);
		const Run first = build();
		for (const auto& f : first.written)
			std::printf("        wrote %s\n", f.c_str());
		check(first.worlds == std::vector<std::string>{"TestWorld"}, "names the world it builds");
		check(first.result.terrainTiles == 2, "makes the terrain tiles that have a texture");
		check(first.result.withoutTerrainTexture.size() == 1 && first.result.withoutTerrainTexture[0].world == "TestWorld" &&
				  first.result.withoutTerrainTexture[0].tiles == 2 && first.result.withoutTerrainTexture[0].of == 4,
			"tells which terrain tiles it left out");
		check(first.result.objectTiles == 4, "makes object tiles for both cells at both levels");
		size_t objects = 0, terrain = 0;
		for (const auto& f : first.written) {
			if (f.ends_with(".bto")) {
				const auto info = nif::inspectObjectLod(readOut(f));
				objects += info && !info->shapes.empty() && info->shapes[0].triangles == 8;
			} else if (f.ends_with(".btr"))
				terrain += nif::terrainLodStructure(readOut(f)).has_value();
		}
		check(objects == 4 && terrain == 2, "writes tiles that read back with the rock in them");

		const Run again = build();
		check(again.written.empty() && again.removed == 0 && again.kept == first.written.size(), "a second build with nothing changed writes nothing");

		writePlugin(plugin, 8 * 4096 + 2000);
		const Run moved = build();
		for (const auto& f : moved.written)
			std::printf("        wrote %s\n", f.c_str());
		check(moved.written.size() == 2 && std::ranges::all_of(moved.written, [](const std::string& f) { return f.ends_with(".8.0.bto"); }) && moved.removed == 0,
			"moving one object writes only the tiles it is in");

		check(first.result.missingTextures.empty(), "tells of no missing texture when all are there");
		assets.files.erase("textures\\lod\\rock_d.dds");
		const std::set<std::string> gone{"textures\\lod\\rock_d.dds"};
		check(build().result.missingTextures == gone, "tells which texture is missing");
		const Run still = build();
		check(still.written.empty() && still.result.missingTextures == gone, "tells it again when nothing changed");
		assets.files["textures\\lod\\rock_d.dds"] = grayDds();
		check(build().result.missingTextures.empty(), "and no longer once it is there");

		opt.atlasTile = 0;
		const Run changed = build();
		check(changed.kept == 0 && changed.removed == 3 && std::ranges::none_of(fs::recursive_directory_iterator(out), [](const auto& f) { return f.path().extension() == ".dds"; }),
			"other settings build everything again and remove what they no longer make");
	} catch (const std::exception& e) {
		check(false, e.what());
	}
	std::error_code ec;
	fs::remove_all(root, ec);
	std::printf(failures ? "%d failed\n" : "all passed\n", failures);
	return failures ? 1 : 0;
}
