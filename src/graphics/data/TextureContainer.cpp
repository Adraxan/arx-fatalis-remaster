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

#include "graphics/data/TextureContainer.h"

#include <stddef.h>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>

#include <boost/algorithm/string/predicate.hpp>

#include "graphics/ObjectLook.h"
#include "graphics/Renderer.h"
#include "graphics/opengl/PostProcess.h"
#include "graphics/texture/Texture.h"

#include "io/resource/ResourcePath.h"
#include "io/resource/PakReader.h"
#include "io/log/Logger.h"
#include "io/fs/FilePath.h"
#include "io/fs/Filesystem.h"

#include "platform/Platform.h"

#include "scene/Object.h"

long GLOBAL_EERIETEXTUREFLAG_LOADSCENE_RELEASE = 0;

/*-----------------------------------------------------------------------------*/
// Local list of textures
//-----------------------------------------------------------------------------

static TextureContainer * g_ptcTextureList = nullptr;

TextureContainer * GetTextureList() {
	return g_ptcTextureList;
}

TextureContainer::TextureContainer(res::path strName, TCFlags flags)
	: TextureHalo(nullptr)
	, m_texName(std::move(strName))
	, m_size(0)
	, m_dwFlags(flags)
	, userflags(0)
	, m_pTexture(nullptr)
	, uv(0.f)
	, hd(0.f)
	, m_pNext(nullptr)
	, systemflags(0)
{
	
	arx_assert_msg(!strName.has_ext("bmp") && !strName.has_ext("tga"),
	               "bad texture name: \"%s\"", strName.string().c_str());
	
	// Add the texture to the head of the global texture list
	if(!(flags & NoInsert)) {
		m_pNext = g_ptcTextureList;
		g_ptcTextureList = this;
	}
	
}

TextureContainer::~TextureContainer() {
	
	// In either order: all textures of a level are deleted one by one
	for(Look & look : m_looks) {
		if(look.texture) {
			look.texture->m_pTexture = nullptr;
			look.texture->m_lookOf = nullptr;
		}
	}
	if(m_lookOf) {
		for(Look & look : m_lookOf->m_looks) {
			if(look.texture == this) {
				look.texture = nullptr;
			}
		}
		m_pTexture = nullptr; // not ours
	}
	
	delete m_pTexture;
	delete m_remaster;
	delete TextureHalo;
		
	// Remove the texture container from the global list
	if(g_ptcTextureList == this) {
		g_ptcTextureList = m_pNext;
	} else {
		for(TextureContainer * ptc = g_ptcTextureList; ptc; ptc = ptc->m_pNext) {
			if(ptc->m_pNext == this) {
				ptc->m_pNext = m_pNext;
			}
		}
	}
	
}

bool TextureContainer::s_forceOriginal = false;

Texture * TextureContainer::currentTexture() const {
	return (m_remaster && !s_forceOriginal && postprocess::splitPosition() < 1.f) ? m_remaster : m_pTexture;
}

bool TextureContainer::LoadFile(const res::path & strPathname) {
	
	res::path tempPath = strPathname;
	bool foundPath = g_resources->getFile(tempPath.append(".png")) != nullptr;
	foundPath = foundPath || g_resources->getFile(tempPath.set_ext("jpg"));
	foundPath = foundPath || g_resources->getFile(tempPath.set_ext("jpeg"));
	foundPath = foundPath || g_resources->getFile(tempPath.set_ext("bmp"));
	foundPath = foundPath || g_resources->getFile(tempPath.set_ext("tga"));

	if(!foundPath) {
		LogError << strPathname << " not found";
		return false;
	}
	
	delete m_pTexture, m_pTexture = nullptr;
	m_pTexture = GRenderer->createTexture();
	if(!m_pTexture) {
		return false;
	}
	
	Texture::TextureFlags flags = 0;
	
	if(!(m_dwFlags & NoColorKey) && tempPath.ext() == ".bmp") {
		flags |= Texture::ApplyColorKey;
	}
	
	if(!(m_dwFlags & NoMipmap)) {
		flags |= Texture::HasMipmaps;
	}
	
	if(m_dwFlags & Intensity) {
		flags |= Texture::Intensity;
	}
	
	if(!m_pTexture->create(tempPath, flags)) {
		LogError << "Error creating texture " << tempPath;
		return false;
	}
	
	delete m_remaster, m_remaster = nullptr;
	res::path remasterPath = res::path("remaster") / strPathname;
	if(g_resources->getFile(remasterPath.append(".png"))) {
		// The original decides what is see-through: only there alpha means holes, otherwise the relief of the surface
		Texture::TextureFlags ours = flags & ~Texture::TextureFlags(Texture::ApplyColorKey);
		// Interface pictures and item icons are flat, and compressing them would bring back the blocks we took out
		bool flat = strPathname.string().rfind("graph/interface/", 0) == 0
		            || strPathname.string().find("[icon]") != std::string::npos;
		if(!flat) {
			ours |= Texture::Compress;
			if(!m_pTexture->hasAlpha()) {
				ours |= Texture::AlphaIsHeight;
			}
		} else {
			ours |= Texture::HasMipmaps; // they are finer than they are drawn
		}
		m_remaster = GRenderer->createTexture();
		if(m_remaster && !m_remaster->create(remasterPath, ours)) {
			LogWarning << "Could not load " << remasterPath << ", using the original";
			delete m_remaster, m_remaster = nullptr;
		}
	}
	
	for(Look & look : m_looks) {
		if(look.texture) {
			look.texture->m_pTexture = m_pTexture;
		}
	}
	
	m_size = m_pTexture->getSize();
	
	Vec2f storedSize = Vec2f(m_pTexture->getStoredSize());
	uv = Vec2f(m_size) / storedSize;
	hd = Vec2f(.5f, .5f) / storedSize;
	
	return true;
}

void TextureContainer::findLooks() {
	
	const res::path path = res::path("remaster") / m_texName;
	PakDirectory * directory = m_remaster ? g_resources->getDirectory(path.parent()) : nullptr;
	if(!directory) {
		return;
	}
	
	const std::string prefix = std::string(path.filename()) + '~';
	for(const auto & file : directory->files()) {
		std::string_view name = file.name;
		if(!boost::starts_with(name, prefix) || !boost::ends_with(name, ".png")) {
			continue;
		}
		name = name.substr(prefix.size(), name.size() - prefix.size() - 4);
		Look look;
		if(size_t split = name.find('~'); split != std::string_view::npos) {
			look.model = name.substr(0, split);
			name = name.substr(split + 1);
		}
		look.name = name;
		look.file = path.parent() / file.name;
		look.texture = nullptr;
		m_looks.push_back(std::move(look));
	}
	
}

TextureContainer * TextureContainer::look(size_t index) {
	
	Look & look = m_looks[index];
	if(look.texture) {
		return look.texture;
	}
	if(look.file.empty()) {
		return this;
	}
	
	// Same rules as for the normal version in LoadFile()
	Texture::TextureFlags flags = Texture::Compress;
	if(!(m_dwFlags & NoMipmap)) {
		flags |= Texture::HasMipmaps;
	}
	if(!m_pTexture->hasAlpha()) {
		flags |= Texture::AlphaIsHeight;
	}
	std::unique_ptr<Texture> image(GRenderer->createTexture());
	if(!image || !image->create(look.file, flags)) {
		LogWarning << "Could not load " << look.file << ", using the normal look";
		look.file.clear(); // try only once
		return this;
	}
	
	look.texture = new TextureContainer(m_texName.string() + '~' + look.model + '~' + look.name, m_dwFlags);
	look.texture->systemflags = systemflags;
	look.texture->userflags = userflags;
	look.texture->m_pTexture = m_pTexture;
	look.texture->m_remaster = image.release();
	look.texture->m_size = m_size;
	look.texture->uv = uv;
	look.texture->hd = hd;
	look.texture->m_lookOf = this;
	look.texture->m_lookShine = objectlook::shine(look.name);
	
	return look.texture;
}

TextureContainer * TextureContainer::Load(const res::path & name, TCFlags flags) {
	
	// Check first to see if the texture is already loaded
	TextureContainer * newTexture = Find(name);
	if(newTexture) {
		// TODO don't we need to check the texture's systemflags?
		return newTexture;
	}
	
	// Allocate and add the texture to the linked list of textures;
	newTexture = new TextureContainer(name, flags);
	if(!newTexture) {
		return nullptr;
	}
	
	newTexture->systemflags = flags;
	
	if(GLOBAL_EERIETEXTUREFLAG_LOADSCENE_RELEASE == -1) {
		newTexture->systemflags &= ~Level;
	}
	
	// Create a bitmap and load the texture file into it,
	if(!newTexture->LoadFile(name)) {
		delete newTexture;
		return nullptr;
	}
	
	MakeUserFlag(newTexture);
	
	newTexture->findLooks();
	
	return newTexture;
}

TextureContainer * TextureContainer::LoadUI(const res::path & strName, TCFlags flags) {
	return Load(strName, flags | TextureContainer::NoMipmap);
}

bool TextureContainer::CreateHalo() {
	
	Image srcImage;
	if(!srcImage.load(m_pTexture->getFileName())) {
		return false;
	}
	
	// Allocate and add the texture to the linked list of textures;
	res::path haloName = m_texName.string();
	haloName.append("_halo");
	TextureHalo = new TextureContainer(haloName, NoMipmap | NoColorKey);
	
	TextureHalo->m_pTexture = GRenderer->createTexture();
	
	Image im;
	
	size_t width = size_t(m_size.x) + HALO_RADIUS * 2;
	size_t height = size_t(m_size.y) + HALO_RADIUS * 2;
	im.create(width, height, srcImage.getFormat());
	
	// Center the image, offset by radius to contain the edges of the blur
	im.clear();
	im.copy(srcImage, HALO_RADIUS, HALO_RADIUS);
	
	// Convert image to grayscale, and turn it to black & white
	im.toGrayscale(Image::Format_L8);
	im.applyThreshold(0, ~0);

	// Blur the image
	im.blur(HALO_RADIUS);

	// Increase the gamma of the blur outline
	im.applyGamma(10.0f);
	
	TextureHalo->m_pTexture->create(im, 0);
	
	TextureHalo->m_size = TextureHalo->m_pTexture->getSize();
	
	Vec2i storedSize = TextureHalo->m_pTexture->getStoredSize();
	TextureHalo->uv = Vec2f(
		float(TextureHalo->m_size.x) / storedSize.x,
		float(TextureHalo->m_size.y) / storedSize.y
	);
	TextureHalo->hd = Vec2f(.5f / storedSize.x, .5f / storedSize.y);
	
	return true;
}

TextureContainer * TextureContainer::Find(const res::path & strTextureName) {
	
	TextureContainer * ptcTexture = g_ptcTextureList;
	
	while(ptcTexture) {
		
		if(strTextureName == ptcTexture->m_texName) {
			return ptcTexture;
		}
		
		ptcTexture = ptcTexture->m_pNext;
	}
	
	return nullptr;
}

void TextureContainer::DeleteAll(TCFlags flag) {
	
	TextureContainer * pCurrentTexture = g_ptcTextureList;
	TextureContainer * pNextTexture = nullptr;
	
	while(pCurrentTexture) {
		pNextTexture = pCurrentTexture->m_pNext;
		if(pCurrentTexture->systemflags & flag) {
			delete pCurrentTexture;
		}
		pCurrentTexture = pNextTexture;
	}
	
}

static void findOurTextures(PakDirectory & directory, const res::path & path, std::vector<res::path> & result) {
	for(const auto & file : directory.files()) {
		std::string_view name = file.name;
		if(boost::ends_with(name, ".png") && name.find('~') == std::string_view::npos) {
			result.push_back(path / std::string(name.substr(0, name.size() - 4)));
		}
	}
	for(auto dir : directory.dirs()) {
		findOurTextures(dir.entry, path / dir.name, result);
	}
}

void TextureContainer::FillCache() {
	
	std::vector<res::path> names;
	if(PakDirectory * directory = g_resources->getDirectory("remaster")) {
		findOurTextures(*directory, res::path(), names);
	}
	
	size_t done = 0;
	for(const res::path & name : names) {
		const bool loaded = Find(name) != nullptr;
		TextureContainer * texture = Load(name);
		if(!texture) {
			continue;
		}
		done++;
		for(size_t i = 0; i < texture->m_looks.size(); i++) {
			TextureContainer * look = texture->look(i);
			if(look != texture && !loaded) {
				delete look;
			}
		}
		if(!loaded) {
			delete texture;
		}
	}
	
	LogInfo << "Texture cache: loaded " << done << " of " << names.size() << " textures";
	
}
