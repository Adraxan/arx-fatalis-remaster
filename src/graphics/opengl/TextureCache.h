/*
 * Arx remaster: compressed versions of our large textures, kept on disk.
 *
 * Compressing while loading takes long, so the result of the driver is stored once and then
 * loaded without decoding the image. Folder: ARX_TEXTURE_CACHE, or "cache-textures/<name>"
 * beside the texture folder <name> in use. Without a writable folder nothing is stored.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_GRAPHICS_OPENGL_TEXTURECACHE_H
#define ARX_GRAPHICS_OPENGL_TEXTURECACHE_H

#include <stddef.h>
#include <string>
#include <string_view>

#include "math/Vector.h"
#include "platform/Platform.h"

namespace res { class path; }

namespace texturecache {

//! Bytes of one block of 4x4 pixels
constexpr size_t ColorBlock = 16; // BC7
constexpr size_t HeightBlock = 8; // BC4

struct Entry {
	Vec2i size = Vec2i(0);
	bool alpha = false; //!< the colour has an alpha channel
	bool height = false; //!< there is a height map as well
	std::string data; //!< all colour levels, then all height levels, see levelBytes()
};

int levelCount(const Vec2i & size);
Vec2i levelSize(const Vec2i & size, int level);
size_t levelBytes(const Vec2i & size, int level, size_t block);

/*!
 * \param settings everything apart from the source file that changes the result
 * \return false if there is no usable entry for the current version of the file
 */
bool load(const res::path & source, u32 settings, Entry & entry);

//! \return false if nothing can be stored for this file
bool canStore(const res::path & source);

void store(const res::path & source, u32 settings, const Entry & entry);

} // namespace texturecache

#endif // ARX_GRAPHICS_OPENGL_TEXTURECACHE_H
