/*
 * Arx remaster: compressed versions of our large textures, kept on disk.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#include "graphics/opengl/TextureCache.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>

#include "io/fs/FilePath.h"
#include "io/fs/Filesystem.h"
#include "io/log/Logger.h"
#include "io/resource/PakEntry.h"
#include "io/resource/PakReader.h"
#include "io/resource/ResourcePath.h"

namespace texturecache {

namespace {

constexpr u32 Version = 1;

struct Header {
	char magic[8];
	u32 version;
	u32 settings;
	u64 sourceSize;
	u64 sourceTime;
	u32 width;
	u32 height;
	u32 alpha;
	u32 relief;
	u64 dataSize;
	u64 checksum; //!< of the header (with this set to 0) and the data
};
static_assert(sizeof(Header) == 64, "no padding allowed");

constexpr char Magic[8] = { 'A', 'R', 'X', 'T', 'E', 'X', 'C', '\n' };

u64 hash(u64 value, const char * data, size_t size) {
	// Four streams side by side, this has to keep up with the disk
	u64 lane[4] = { value, value ^ 0x9e3779b97f4a7c15ull, value ^ 0xbf58476d1ce4e5b9ull, value ^ 0x94d049bb133111ebull };
	const u64 prime = 0x100000001b3ull;
	size_t i = 0;
	for(; i + 32 <= size; i += 32) {
		u64 word[4];
		std::memcpy(word, data + i, sizeof(word));
		for(int k = 0; k < 4; k++) {
			lane[k] = (lane[k] ^ word[k]) * prime;
		}
	}
	for(; i < size; i++) {
		lane[0] = (lane[0] ^ static_cast<unsigned char>(data[i])) * prime;
	}
	for(int k = 1; k < 4; k++) {
		lane[0] = (lane[0] ^ (lane[k] >> 29) ^ lane[k]) * prime;
	}
	return lane[0];
}

u64 checksum(Header header, const std::string & data) {
	header.checksum = 0;
	u64 value = hash(0xcbf29ce484222325ull, reinterpret_cast<const char *>(&header), sizeof(header));
	return hash(value, data.data(), data.size());
}

size_t dataSize(const Vec2i & size, bool relief) {
	size_t bytes = 0;
	for(int level = 0; level < levelCount(size); level++) {
		bytes += levelBytes(size, level, ColorBlock) + (relief ? levelBytes(size, level, HeightBlock) : 0);
	}
	return bytes;
}

struct Source {
	fs::path file; //!< of the cache
	u64 size = 0;
	u64 time = 0;
};

//! Where the cache file of a resource belongs, only for resources that are plain files
bool find(const res::path & name, Source & result) {
	
	const PakFile * resource = g_resources->getFile(name);
	fs::path path;
	if(!resource || !resource->source(path)) {
		return false;
	}
	result.size = fs::file_size(path);
	result.time = u64(fs::last_write_time(path));
	if(result.size == u64(-1) || result.time == 0) {
		return false;
	}
	
	static const char * const chosen = std::getenv("ARX_TEXTURE_CACHE");
	fs::path folder;
	if(chosen && *chosen) {
		folder = chosen;
	} else {
		// The texture folder is as many steps up as the resource name has parts
		fs::path root = path;
		const std::string & parts = name.string();
		for(auto i = std::count(parts.begin(), parts.end(), '/'); i >= 0; i--) {
			root = root.parent();
		}
		folder = root.parent() / "cache-textures" / root.filename();
	}
	result.file = folder / (name.string() + ".tc");
	
	return true;
}

bool g_readOnly = false;

} // anonymous namespace

int levelCount(const Vec2i & size) {
	int count = 1;
	for(int side = std::max(size.x, size.y); side > 1; side /= 2) {
		count++;
	}
	return count;
}

Vec2i levelSize(const Vec2i & size, int level) {
	return Vec2i(std::max(size.x >> level, 1), std::max(size.y >> level, 1));
}

size_t levelBytes(const Vec2i & size, int level, size_t block) {
	Vec2i pixels = levelSize(size, level);
	return size_t((pixels.x + 3) / 4) * size_t((pixels.y + 3) / 4) * block;
}

bool load(const res::path & source, u32 settings, Entry & entry) {
	
	Source where;
	if(!find(source, where) || !fs::is_regular_file(where.file)) {
		return false;
	}
	
	fs::ifstream in(where.file, fs::fstream::in | fs::fstream::binary);
	Header header;
	if(!in.is_open() || fs::read(in, &header, sizeof(header)).gcount() != std::streamsize(sizeof(header))) {
		return false;
	}
	if(std::memcmp(header.magic, Magic, sizeof(Magic)) != 0 || header.version != Version
	   || header.settings != settings || header.sourceSize != where.size || header.sourceTime != where.time) {
		return false;
	}
	
	const Vec2i size(s32(header.width), s32(header.height));
	if(header.width < 1 || header.width > 16384 || header.height < 1 || header.height > 16384
	   || header.dataSize != dataSize(size, header.relief != 0)
	   || fs::file_size(where.file) != sizeof(header) + header.dataSize) {
		LogWarning << "Ignoring damaged texture cache file " << where.file;
		return false;
	}
	
	entry.data.resize(size_t(header.dataSize));
	if(fs::read(in, entry.data.data(), entry.data.size()).gcount() != std::streamsize(entry.data.size())
	   || checksum(header, entry.data) != header.checksum) {
		LogWarning << "Ignoring damaged texture cache file " << where.file;
		return false;
	}
	
	entry.size = size;
	entry.alpha = header.alpha != 0;
	entry.height = header.relief != 0;
	
	return true;
}

bool canStore(const res::path & source) {
	Source where;
	return !g_readOnly && find(source, where);
}

void store(const res::path & source, u32 settings, const Entry & entry) {
	
	Source where;
	if(g_readOnly || !find(source, where) || entry.data.size() != dataSize(entry.size, entry.height)) {
		return;
	}
	
	Header header = { };
	std::memcpy(header.magic, Magic, sizeof(Magic));
	header.version = Version;
	header.settings = settings;
	header.sourceSize = where.size;
	header.sourceTime = where.time;
	header.width = u32(entry.size.x);
	header.height = u32(entry.size.y);
	header.alpha = entry.alpha;
	header.relief = entry.height;
	header.dataSize = entry.data.size();
	header.checksum = checksum(header, entry.data);
	
	// Written under another name first: other games may be reading or writing the same file
	fs::path temporary = where.file;
	temporary.append('.' + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".tmp");
	
	bool written = false;
	if(fs::create_directories(where.file.parent())) {
		fs::ofstream out(temporary, fs::fstream::out | fs::fstream::binary | fs::fstream::trunc);
		if(out.is_open()) {
			out.write(reinterpret_cast<const char *>(&header), sizeof(header));
			out.write(entry.data.data(), std::streamsize(entry.data.size()));
			out.close();
			written = !out.fail() && fs::rename(temporary, where.file, true);
			if(!written) {
				fs::remove(temporary);
			}
		}
	}
	if(!written) {
		LogWarning << "Cannot write texture cache file " << where.file << ", not caching textures";
		g_readOnly = true;
	}
	
}

} // namespace texturecache
