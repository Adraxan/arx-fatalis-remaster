/*
 * Copyright 2011-2021 Arx Libertatis Team (see the AUTHORS file)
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

#include "graphics/texture/Texture.h"

#include "core/Config.h"
#include "graphics/Renderer.h"

bool Texture::create(const res::path & filename, TextureFlags flags) {
	
	m_filename = filename;
	m_flags = flags;
	
	return restore();
}

bool Texture::create(const Image & image, TextureFlags flags) {
	
	m_filename.clear();
	m_image = image;
	m_flags = flags;
	
	return restore();
}

bool Texture::create(size_t width, size_t height, Image::Format format) {
	
	m_filename.clear();
	m_image.create(width, height, format);
	m_flags = 0;
	
	m_size = Vec2i(s32(width), s32(height));
	m_format = format;
	
	return create();
}

void Texture::splitHeight() {
	
	const Image::Format format = m_image.getFormat();
	if(format != Image::Format_R8G8B8A8 && format != Image::Format_B8G8R8A8) {
		m_height.reset();
		return;
	}
	
	const size_t width = m_image.getWidth(), height = m_image.getHeight();
	Image color, relief;
	color.create(width, height, format == Image::Format_R8G8B8A8 ? Image::Format_R8G8B8 : Image::Format_B8G8R8);
	relief.create(width, height, Image::Format_L8);
	const unsigned char * in = m_image.getData();
	unsigned char * colorOut = color.getData();
	unsigned char * reliefOut = relief.getData();
	for(size_t i = 0; i < width * height; i++, in += 4) {
		*colorOut++ = in[0];
		*colorOut++ = in[1];
		*colorOut++ = in[2];
		*reliefOut++ = in[3];
	}
	m_image = color;
	
	if(!m_height) {
		m_height.reset(GRenderer->createTexture());
	}
	if(m_height && !m_height->create(relief, m_flags & (TextureFlags(HasMipmaps) | Compress))) {
		m_height.reset();
	}
	if(m_height) {
		m_height->getImage().reset();
	}
	
}

bool Texture::restore() {
	
	bool restored = false;
	
	const bool compress = !getFileName().empty() && (m_flags & Compress);
	if(compress && restoreCached()) {
		return true;
	}
	
	if(!getFileName().empty()) {
		
		m_image.load(getFileName());
		
		if(m_image.isValid() && (m_flags & ApplyColorKey) && !m_image.hasAlpha()) {
			m_image.applyColorKeyToAlpha(Color::black, config.video.colorkeyAntialiasing);
		}
		
		if(m_image.isValid() && isIntensity()) {
			m_image.toGrayscale();
		}
		
		if(m_image.isValid() && (m_flags & AlphaIsHeight)) {
			splitHeight();
		}
		
	}
	
	if(m_image.isValid()) {
		
		m_format = m_image.getFormat();
		m_size = Vec2i(s32(m_image.getWidth()), s32(m_image.getHeight()));
		
		destroy();
		
		if(create()) {
			upload();
			restored = true;
			if(compress) {
				storeCached();
			}
		}
		
	}
	
	if(!getFileName().empty()) {
		m_image.reset();
	}
	
	return restored;
}
