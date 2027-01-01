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

#ifndef ARX_GRAPHICS_OPENGL_GLTEXTURE_H
#define ARX_GRAPHICS_OPENGL_GLTEXTURE_H

#include <string>
#include <vector>

#include <boost/intrusive/list_hook.hpp>

#include "graphics/opengl/OpenGLUtil.h"
#include "graphics/texture/Texture.h"
#include "graphics/texture/TextureStage.h"
#include "platform/Platform.h"

class OpenGLRenderer;
class GLTextureStage;

typedef boost::intrusive::list_base_hook<boost::intrusive::link_mode<boost::intrusive::auto_unlink>> GLTextureListHook;

class GLTexture final : public Texture, public GLTextureListHook {
	
public:
	
	explicit GLTexture(OpenGLRenderer * renderer);
	~GLTexture() override;
	
	bool create() override;
	void upload() override;
	void destroy() override;
	
	void apply(GLTextureStage * stage);
	
	GLuint id() const { return tex; }
	
	//! Reads a small version with one channel back, at most this large. Slow, only for loading.
	void readGray(int limit, std::vector<unsigned char> & data, int & width, int & height) const;
	
	void updateMaxAnisotropy();
	
protected:
	
	bool restoreCached() override;
	void storeCached() override;
	
private:
	
	//! Settings for the texture cache
	u32 cacheSettings() const;
	
	//! \return false if this is not one complete chain of compressed levels
	bool readCompressed(GLint internal, size_t block, std::string & data) const;
	
	void uploadCompressed(GLint internal, size_t block, const char * & data);
	
	OpenGLRenderer * renderer;
	
	GLuint tex;
	
	TextureStage::WrapMode wrapMode;
	TextureStage::FilterMode minFilter;
	TextureStage::FilterMode magFilter;
	
	bool isNPOT;
	
	friend class GLTextureStage;
};

#endif // ARX_GRAPHICS_OPENGL_GLTEXTURE_H
