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

#include "graphics/opengl/GLTexture.h"

#include <cstdlib>
#include <string_view>

#include "core/Config.h"
#include "graphics/Math.h"
#include "graphics/opengl/GLTextureStage.h"
#include "graphics/opengl/OpenGLRenderer.h"
#include "graphics/opengl/OpenGLUtil.h"
#include "graphics/opengl/TextureCache.h"
#include "io/fs/FilePath.h" // TODO remove


GLTexture::GLTexture(OpenGLRenderer * _renderer)
	: renderer(_renderer)
	, tex(GL_NONE)
	, wrapMode(TextureStage::WrapRepeat)
	, minFilter(TextureStage::FilterLinear)
	, magFilter(TextureStage::FilterNearest)
	, isNPOT(false)
{ }

GLTexture::~GLTexture() {
	destroy();
}

bool GLTexture::create() {
	
	arx_assert_msg(tex == GL_NONE, "leaking OpenGL texture");
	
	glGenTextures(1, &tex);
	
	// Set our state to the default OpenGL state
	wrapMode = TextureStage::WrapRepeat;
	minFilter = TextureStage::FilterNearest;
	magFilter = TextureStage::FilterLinear;
	
	Vec2i nextPowerOfTwo(GetNextPowerOf2(unsigned(getSize().x)), GetNextPowerOf2(unsigned(getSize().y)));
	m_storedSize = renderer->hasTextureNPOT() ? getSize() : nextPowerOfTwo;
	isNPOT = (getSize() != nextPowerOfTwo);
	
	return (tex != GL_NONE);
}

//! ARX_TEXTURE_COMPRESSION: bc7 (the default), dxt or off
static std::string_view compressionMode() {
	static const std::string_view mode = [] {
		const char * value = std::getenv("ARX_TEXTURE_COMPRESSION");
		return std::string_view(value && *value ? value : "bc7");
	}();
	return mode;
}

//! BC7 colour and BC4 height, which is what the texture cache holds
static bool hasBlockCompression() {
	static const bool available = epoxy_has_gl_extension("GL_ARB_texture_compression_bptc")
	                              && epoxy_has_gl_extension("GL_ARB_texture_compression_rgtc");
	return compressionMode() == "bc7" && available;
}

//! Our large textures take a quarter of the memory or less, the others stay as they are
static GLint compressedFormat(GLenum format, GLint uncompressed) {
	
	static const bool s3tc = epoxy_has_gl_extension("GL_EXT_texture_compression_s3tc");
	static const bool rgtc = epoxy_has_gl_extension("GL_ARB_texture_compression_rgtc");
	
	const std::string_view mode = compressionMode();
	if(mode == "off" || (mode == "bc7" && !hasBlockCompression())) {
		return uncompressed;
	}
	
	if(format == GL_RGB || format == GL_BGR || format == GL_RGBA || format == GL_BGRA) {
		if(mode == "bc7") {
			return GL_COMPRESSED_RGBA_BPTC_UNORM_ARB;
		}
		if(s3tc) {
			return (format == GL_RGB || format == GL_BGR) ? GL_COMPRESSED_RGB_S3TC_DXT1_EXT
			                                              : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
		}
	} else if(format == GL_LUMINANCE && rgtc) {
		return GL_COMPRESSED_RED_RGTC1;
	}
	
	return uncompressed;
}

u32 GLTexture::cacheSettings() const {
	return u32(m_flags & (TextureFlags(HasMipmaps) | ApplyColorKey | Intensity | AlphaIsHeight))
	       | u32(config.video.colorkeyAntialiasing ? 1u << 8 : 0u);
}

bool GLTexture::restoreCached() {
	
	if(!hasBlockCompression() || !hasMipmaps() || !renderer->hasTextureNPOT()) {
		return false;
	}
	
	texturecache::Entry entry;
	if(!texturecache::load(m_filename, cacheSettings(), entry)) {
		return false;
	}
	const char * data = entry.data.data();
	
	m_size = entry.size;
	m_format = entry.alpha ? Image::Format_R8G8B8A8 : Image::Format_R8G8B8;
	destroy();
	if(!create()) {
		return false;
	}
	uploadCompressed(GL_COMPRESSED_RGBA_BPTC_UNORM_ARB, texturecache::ColorBlock, data);
	
	if(!entry.height) {
		m_height.reset();
		return true;
	}
	if(!m_height) {
		m_height.reset(renderer->createTexture());
	}
	GLTexture * relief = static_cast<GLTexture *>(m_height.get());
	relief->m_filename.clear();
	relief->m_flags = m_flags & (TextureFlags(HasMipmaps) | Compress);
	relief->m_size = entry.size;
	relief->m_format = Image::Format_L8;
	relief->destroy();
	if(!relief->create()) {
		m_height.reset();
		return true;
	}
	relief->uploadCompressed(GL_COMPRESSED_RED_RGTC1, texturecache::HeightBlock, data);
	
	return true;
}

void GLTexture::uploadCompressed(GLint internal, size_t block, const char * & data) {
	
	glBindTexture(GL_TEXTURE_2D, tex);
	renderer->GetTextureStage(0)->current = this;
	
	if(renderer->getMaxAnisotropy() > 1.f) {
		glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, renderer->getMaxAnisotropy());
	}
	
	for(int level = 0; level < texturecache::levelCount(m_size); level++) {
		Vec2i size = texturecache::levelSize(m_size, level);
		size_t bytes = texturecache::levelBytes(m_size, level, block);
		glCompressedTexImage2D(GL_TEXTURE_2D, level, GLenum(internal), size.x, size.y, 0, GLsizei(bytes), data);
		data += bytes;
	}
	
}

bool GLTexture::readCompressed(GLint internal, size_t block, std::string & data) const {
	
	glBindTexture(GL_TEXTURE_2D, tex);
	renderer->GetTextureStage(0)->current = const_cast<GLTexture *>(this);
	
	for(int level = 0; level < texturecache::levelCount(m_size); level++) {
		Vec2i size = texturecache::levelSize(m_size, level);
		size_t bytes = texturecache::levelBytes(m_size, level, block);
		GLint width = 0, height = 0, format = 0, stored = 0;
		glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_WIDTH, &width);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_HEIGHT, &height);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_INTERNAL_FORMAT, &format);
		if(width != size.x || height != size.y || format != internal) {
			return false;
		}
		glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_COMPRESSED_IMAGE_SIZE, &stored);
		if(stored < 0 || size_t(stored) != bytes) {
			return false;
		}
		size_t end = data.size();
		data.resize(end + bytes);
		glGetCompressedTexImage(GL_TEXTURE_2D, level, data.data() + end);
	}
	
	return true;
}

void GLTexture::readGray(int limit, std::vector<unsigned char> & data, int & width, int & height) const {
	
	data.clear();
	if(tex == GL_NONE) {
		return;
	}
	glBindTexture(GL_TEXTURE_2D, tex);
	renderer->GetTextureStage(0)->current = const_cast<GLTexture *>(this);
	
	for(int level = 0; level < 16; level++) {
		GLint w = 0, h = 0;
		glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_WIDTH, &w);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_HEIGHT, &h);
		if(w <= 0 || h <= 0) {
			return;
		}
		if(w <= limit && h <= limit) {
			width = w;
			height = h;
			data.resize(size_t(w) * size_t(h));
			glPixelStorei(GL_PACK_ALIGNMENT, 1);
			glGetTexImage(GL_TEXTURE_2D, level, GL_RED, GL_UNSIGNED_BYTE, data.data());
			return;
		}
	}
	
}

void GLTexture::storeCached() {
	
	if(!hasBlockCompression() || !hasMipmaps() || getStoredSize() != getSize()
	   || getSize().x < 512 || getSize().y < 512 || !texturecache::canStore(m_filename)) {
		return;
	}
	
	texturecache::Entry entry;
	entry.size = getSize();
	entry.alpha = hasAlpha();
	entry.height = m_height != nullptr;
	
	if(!readCompressed(GL_COMPRESSED_RGBA_BPTC_UNORM_ARB, texturecache::ColorBlock, entry.data)) {
		return;
	}
	if(m_height && !static_cast<const GLTexture *>(m_height.get())
	                ->readCompressed(GL_COMPRESSED_RED_RGTC1, texturecache::HeightBlock, entry.data)) {
		return;
	}
	
	texturecache::store(m_filename, cacheSettings(), entry);
	
}

void GLTexture::upload() {
	
	arx_assert(tex != GL_NONE);
	
	glBindTexture(GL_TEXTURE_2D, tex);
	renderer->GetTextureStage(0)->current = this;
	
	// I8 to L8A8
	if(!renderer->hasIntensityTextures() && isIntensity()) {
		arx_assert(getFormat() == Image::Format_L8);
		Image converted;
		converted.create(size_t(getStoredSize().x), size_t(getStoredSize().y), Image::Format_L8A8);
		unsigned char * input = m_image.getData();
		unsigned char * end = input + getStoredSize().x * getStoredSize().y;
		unsigned char * output = converted.getData();
		for(; input != end; input++) {
			*output++ = *input;
			*output++ = *input;
		}
		m_image = converted;
		m_format = Image::Format_L8A8;
		m_flags &= ~Intensity;
	}
	
	if(!renderer->hasBGRTextureTransfer()
	   && (getFormat() == Image::Format_B8G8R8 || getFormat() == Image::Format_B8G8R8A8)) {
		Image::Format rgbFormat = getFormat() == Image::Format_B8G8R8 ? Image::Format_R8G8B8 : Image::Format_R8G8B8A8;
		m_image.convertTo(rgbFormat);
		m_format = rgbFormat;
	}
	
	GLint internalUnsized, internalSized;
	GLenum format;
	if(isIntensity()) {
		internalUnsized = GL_INTENSITY, internalSized = GL_INTENSITY8, format = GL_RED;
	} else if(getFormat() == Image::Format_L8) {
		internalUnsized = GL_LUMINANCE, internalSized = GL_LUMINANCE8, format = GL_LUMINANCE;
	} else if(getFormat() == Image::Format_A8) {
		internalUnsized = GL_ALPHA, internalSized = GL_ALPHA8, format = GL_ALPHA;
	} else if(getFormat() == Image::Format_L8A8) {
		internalUnsized = GL_LUMINANCE_ALPHA, internalSized = GL_LUMINANCE8_ALPHA8, format = GL_LUMINANCE_ALPHA;
	} else if(getFormat() == Image::Format_R8G8B8) {
		internalUnsized = GL_RGB, internalSized = GL_RGB8, format = GL_RGB;
	} else if(getFormat() == Image::Format_B8G8R8) {
		internalUnsized = GL_RGB, internalSized = GL_RGB8, format = GL_BGR;
	} else if(getFormat() == Image::Format_R8G8B8A8) {
		internalUnsized = GL_RGBA, internalSized = GL_RGBA8, format = GL_RGBA;
	} else if(getFormat() == Image::Format_B8G8R8A8) {
		internalUnsized = GL_RGBA, internalSized = GL_RGBA8, format = GL_BGRA;
	} else {
		arx_assert_msg(false, "Unsupported image format: %ld", long(getFormat()));
		return;
	}
	GLint internal = renderer->hasSizedTextureFormats() ? internalSized : internalUnsized;
	
	if(getStoredSize() != getSize()) {
		m_flags &= ~HasMipmaps;
	}
	
	if((m_flags & Compress) && hasMipmaps() && getSize().x >= 512 && getSize().y >= 512) {
		internal = compressedFormat(format, internal);
	}
	
	if(hasMipmaps()) {
		glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_TRUE);
		if(renderer->getMaxAnisotropy() > 1.f) {
			glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, renderer->getMaxAnisotropy());
		}
	} else {
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	}
	
	// TODO handle GL_MAX_TEXTURE_SIZE
	
	if(getStoredSize() != getSize()) {
		Image extended;
		extended.create(size_t(getStoredSize().x), size_t(getStoredSize().y), m_image.getFormat());
		extended.extendClampToEdgeBorder(m_image);
		glTexImage2D(GL_TEXTURE_2D, 0, internal, getStoredSize().x, getStoredSize().y, 0, format,
		             GL_UNSIGNED_BYTE, extended.getData());
	} else {
		glTexImage2D(GL_TEXTURE_2D, 0, internal, getSize().x, getSize().y, 0, format,
		             GL_UNSIGNED_BYTE, m_image.getData());
	}
	
}

void GLTexture::destroy() {
	
	if(tex) {
		glDeleteTextures(1, &tex), tex = GL_NONE;
	}
	
	for(size_t i = 0; i < renderer->getTextureStageCount(); i++) {
		GLTextureStage * stage = renderer->GetTextureStage(i);
		if(stage->tex == this) {
			stage->tex = nullptr;
		}
		if(stage->current == this) {
			stage->current = nullptr;
		}
	}
	
}

static const GLint arxToGlWrapMode[] = {
	GL_REPEAT, // WrapRepeat,
	GL_MIRRORED_REPEAT, // WrapMirror
	GL_CLAMP_TO_EDGE // WrapClamp
};

static const GLint arxToGlFilter[][2] = {
	// no mipmap
	{
		GL_NEAREST, // FilterNearest
		GL_LINEAR   // FilterLinear
	},
	// mipmap
	{
		GL_NEAREST_MIPMAP_LINEAR, // FilterNearest TODO does GL_NEAREST_MIPMAP_NEAREST make more sense?
		GL_LINEAR_MIPMAP_LINEAR   // FilterLinear
	}
};

void GLTexture::apply(GLTextureStage * stage) {
	
	arx_assert(stage != nullptr);
	arx_assert(stage->tex == this);
	
	// TODO: Fix callers and change this into an assert/error/warning.
	TextureStage::WrapMode newWrapMode = (!isNPOT) ? stage->getWrapMode()
	                                               : TextureStage::WrapClamp;
	if(newWrapMode != wrapMode) {
		wrapMode = newWrapMode;
		GLint glwrap = arxToGlWrapMode[wrapMode];
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, glwrap);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, glwrap);
	}
	
	if(stage->getMinFilter() != minFilter) {
		minFilter = stage->getMinFilter();
		int mipFilter = hasMipmaps() ? 1 : 0;
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, arxToGlFilter[mipFilter][minFilter]);
	}
	
	if(stage->getMagFilter() != magFilter) {
		magFilter = stage->getMagFilter();
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, arxToGlFilter[0][magFilter]);
	}
	
}

void GLTexture::updateMaxAnisotropy() {
	
	if(hasMipmaps()) {
		glBindTexture(GL_TEXTURE_2D, tex);
		renderer->GetTextureStage(0)->current = this;
		glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, renderer->getMaxAnisotropy());
	}
	
}
