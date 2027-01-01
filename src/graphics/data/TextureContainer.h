/*
 * Copyright 2011-2022 Arx Libertatis Team (see the AUTHORS file)
 *
 * This file is part of Arx Libertatis.
 *
 * Arx Libertatis is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Arx Libertatis is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Arx Libertatis.  If not, see <http://www.gnu.org/licenses/>.
 */
/* Based on:
===========================================================================
ARX FATALIS GPL Source Code
Copyright (C) 1999-2010 Arkane Studios SA, a ZeniMax Media company.

This file is part of the Arx Fatalis GPL Source Code ('Arx Fatalis Source Code'). 

Arx Fatalis Source Code is free software: you can redistribute it and/or modify it under the terms of the GNU General Public 
License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version.

Arx Fatalis Source Code is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied 
warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with Arx Fatalis Source Code.  If not, see 
<http://www.gnu.org/licenses/>.

In addition, the Arx Fatalis Source Code is also subject to certain additional terms. You should have received a copy of these 
additional terms immediately following the terms and conditions of the GNU General Public License which accompanied the Arx 
Fatalis Source Code. If not, please request a copy in writing from Arkane Studios at the address below.

If you have questions concerning this license or the applicable additional terms, you may contact in writing Arkane Studios, c/o 
ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.
===========================================================================
*/
// Code: Cyril Meynier
//       Sébastien Scieux (JPEG & PNG)
//
// Copyright (c) 1999 ARKANE Studios SA. All rights reserved

/*!
 * Functions to manage textures, including creating (loading from a
 * file), restoring lost surfaces, invalidating, and destroying.
 *
 * Note: the implementation of these fucntions maintain an internal list
 * of loaded textures. After creation, individual textures are referenced
 * via their ASCII names.
 */

#ifndef ARX_GRAPHICS_DATA_TEXTURECONTAINER_H
#define ARX_GRAPHICS_DATA_TEXTURECONTAINER_H

#include <stddef.h>
#include <string>
#include <vector>
#include <map>

#include "graphics/BaseGraphicsTypes.h"
#include "graphics/GraphicsTypes.h"
#include "io/resource/ResourcePath.h"
#include "math/Vector.h"
#include "platform/Platform.h"
#include "util/Flags.h"
#include "util/HandleContainer.h"


class Texture;

extern long GLOBAL_EERIETEXTUREFLAG_LOADSCENE_RELEASE;

enum BatchBucket {
	BatchBucket_Opaque = 0,
	BatchBucket_Blended,
	BatchBucket_Multiplicative,
	BatchBucket_Additive,
	BatchBucket_Subtractive
};

struct SMY_ARXMAT {
	
	u32 vertexOffset;
	u32 vertexCount;
	util::HandleArray<BatchBucket, u32, 5> indexOffsets;
	util::HandleArray<BatchBucket, u32, 5> indexCounts;
	
	// Arx remaster: the last opaque indices in split screen, first the original and then the worn corners
	u32 straightCorners = 0;
	u32 wornCorners = 0;
	
};

/*!
 * Linked list structure to hold info per texture.
 * TODO This class is currently an hybrid between a texture class and a render batch...
 *      We should create a RenderBatch class for all vertex stuff.
 */
class TextureContainer {
	
public:
	
	enum TCFlag {
		NoMipmap   = 1 << 0,
		NoInsert   = 1 << 1,
		Level      = 1 << 2,
		NoColorKey = 1 << 3,
		Intensity  = 1 << 4,
	};
	
	DECLARE_FLAGS(TCFlag, TCFlags)
	
	TextureContainer(const TextureContainer &) = delete;
	TextureContainer & operator=(const TextureContainer &) = delete;
	
	/*!
	 * Constructor.
	 * Only TextureContainer::Load() is allowed to create TextureContainer,
	 * but pieces of code still depend on this constructor being public.
	 * TODO Make this constructor private.
	 */ 
	TextureContainer(res::path strName, TCFlags flags);
	
	~TextureContainer();
	
	//! Load an image into a TextureContainer
	static TextureContainer * Load(const res::path & strName, TCFlags flags = 0);
	
	//! Load an image into a TextureContainer
	static TextureContainer * LoadUI(const res::path & strName, TCFlags flags = 0);
	
	/*!
	 * Find a TextureContainer by its name.
	 * Searches the internal list of textures for a texture specified by
	 * its name. Returns the structure associated with that texture.
	 * \param strTextureName Name of the texture to find.
	 * \return a pointer to a TextureContainer if this texture was already loaded, nullptr otherwise.
	 */
	static TextureContainer * Find(const res::path & strTextureName);
	
	static void DeleteAll(TCFlags flag = TCFlags::all());
	
	//! Load every texture of ours once so that all of them are in the texture cache
	static void FillCache();
	
	/*!
	 * Create a texture to display a glowing halo around a transparent texture
	 * TODO Rewrite this feature using shaders instead of hacking a texture effect
	 */
	bool CreateHalo();

	static const size_t HALO_RADIUS = 5;
	TextureContainer * getHalo() {
		return (TextureHalo ? TextureHalo : (CreateHalo() ? TextureHalo : nullptr));
	}

private:

	TextureContainer * TextureHalo;
	
public:

	bool LoadFile(const res::path & strPathname);
	
	//! Find out which looks there are
	void findLooks();
	
	//! Get a look, loads its image the first time. This texture itself if that fails.
	TextureContainer * look(size_t index);
	
	const res::path m_texName; // Name of texture
	mutable signed char m_lifeless = -1; // Arx remaster: see scenery::lifeless(), -1 = not known yet
	
	Vec2i m_size;
	Vec2i size() const { return m_size; }
	
	TCFlags m_dwFlags;
	u32 userflags;
	
	Texture * m_pTexture; // Diffuse
	Texture * m_remaster = nullptr; // Our detailed version, loaded from "remaster/<name>.png" if there is one
	
	/*!
	 * Other looks of our version, from "remaster/<name>~<look>.png" or, for one model only,
	 * "remaster/<name>~<model>~<look>.png". They are containers of their own so that they are batched like
	 * every texture, but share the original image. Only objectlook::Choice hands them out.
	 */
	struct Look {
		std::string model; //!< empty for all models
		std::string name;
		res::path file;
		TextureContainer * texture; //!< nullptr until an object has this look, see look()
	};
	std::vector<Look> m_looks; // sorted by file name
	TextureContainer * m_lookOf = nullptr; //!< set if this is itself a look: the texture it belongs to
	float m_lookShine = 1.f; //!< looks can be duller than the normal version
	
	//! Set to draw the original textures even though our version is on (split screen)
	static bool s_forceOriginal;
	
	//! The texture to draw with in the current graphics mode
	Texture * currentTexture() const;
	
	/*!
	 * End of the image in texture coordinates (image size divided by stored size).
	 * This is usually Vec2f(1.f) but may differ if only power of two textures are supported.
	 */
	Vec2f uv;
	
	//! Size of half a pixel in normalized texture coordinates.
	Vec2f hd;
	
	TextureContainer * m_pNext; // Linked list ptr
	TCFlags systemflags;
	
	util::HandleVector<RoomHandle, SMY_ARXMAT> m_roomBatches;
	std::vector<TexturedVertex> m_modelBatch[5];
	std::vector<ModelLightVertex> m_modelLight; // belongs to m_modelBatch[BatchBucket_Opaque]
	
};

DECLARE_FLAGS_OPERATORS(TextureContainer::TCFlags)

// Access functions for loaded textures. Note: these functions search
// an internal list of the textures, and use the texture associated with the
// ASCII name.
 
TextureContainer * GetTextureList();

#endif // ARX_GRAPHICS_DATA_TEXTURECONTAINER_H
