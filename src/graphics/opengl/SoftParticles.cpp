/*
 * Arx remaster: mist, smoke and flames fade out where they touch walls, floors and water.
 */
#include "graphics/opengl/SoftParticles.h"

#include <array>
#include <cstdlib>
#include <string_view>

#include "graphics/RemasterQuality.h"
#include "graphics/opengl/OpenGLUtil.h"
#include "graphics/opengl/PostProcess.h"
#include "io/log/Logger.h"

namespace softparticles {

namespace {

constexpr GLint DepthUnit = 13; // not used by the renderer or the shadows

// Corners are placed by the fixed pipeline as before, only the colour is computed here
const char * const fragmentSource = R"(#version 130
uniform sampler2D colorTex;
uniform sampler2D depthTex;
uniform vec4 proj; // x: height of the picture in pixels, y: focal scale, z: depth scale, w: depth offset
uniform vec2 texel;
uniform float split;
float viewDepth(float d) {
	return clamp(proj.w / min(d * 2.0 - 1.0 - proj.z, -1e-6), 0.0, 20000.0);
}
void main() {
	vec2 uv = gl_TexCoord[0].xy;
	vec4 c = texture(colorTex, uv);
	c.rgb *= gl_Color.rgb;
	float fog = clamp((gl_Fog.end - 1.0 / gl_FragCoord.w) * gl_Fog.scale, 0.0, 1.0);
	c.rgb = mix(gl_Fog.color.rgb, c.rgb, fog);
	// Large clouds fade slowly, small flames keep their shape
	float here = viewDepth(gl_FragCoord.z);
	vec2 across = vec2(length(dFdx(uv)), length(dFdy(uv)));
	float size = here * 2.0 / (max(max(across.x, across.y), 1e-5) * proj.x * proj.y);
	vec2 at = gl_FragCoord.xy * texel;
	if(at.x >= split) {
		float gap = viewDepth(textureLod(depthTex, at, 0.0).r) - here;
		c.rgb *= smoothstep(0.0, 1.0, gap / clamp(size * 0.3, 0.5, 45.0));
	}
	gl_FragColor = c;
}
)";

struct Resources {
	
	GLuint program = 0;
	GLuint depth = 0;
	Vec2i size = Vec2i(0);
	bool fresh = false;
	
	Resources() {
		const char * version = reinterpret_cast<const char *>(glGetString(GL_VERSION));
		if(!version || std::atoi(version) < 3) {
			return;
		}
		GLuint shader = glCreateShader(GL_FRAGMENT_SHADER);
		glShaderSource(shader, 1, &fragmentSource, nullptr);
		glCompileShader(shader);
		GLuint id = glCreateProgram();
		glAttachShader(id, shader);
		glLinkProgram(id);
		glDeleteShader(shader);
		GLint ok = 0;
		glGetProgramiv(id, GL_LINK_STATUS, &ok);
		if(!ok) {
			std::array<char, 2048> log = { };
			glGetProgramInfoLog(id, GLsizei(log.size()), nullptr, log.data());
			LogError << "Could not build particle shader: " << log.data();
			glDeleteProgram(id);
			return;
		}
		program = id;
		glUseProgram(program);
		glUniform1i(glGetUniformLocation(program, "colorTex"), 0);
		glUniform1i(glGetUniformLocation(program, "depthTex"), DepthUnit);
		glUseProgram(0);
	}
	
};

Resources & resources() {
	static Resources instance;
	return instance;
}

} // anonymous namespace

bool prepare(const Vec2i & size, const glm::mat4x4 & viewToClip) {
	
	static const bool disabled = [] {
		const char * value = std::getenv("ARX_SOFT_PARTICLES");
		return value && std::string_view(value) == "off";
	}();
	// Like the water surface not in the lowest quality level
	if(disabled || postprocess::splitPosition() >= 1.f || remasterQuality().waterSteps <= 0) {
		return false;
	}
	Resources & r = resources();
	if(!r.program) {
		return false;
	}
	
	GLint active = GL_TEXTURE0;
	glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
	glActiveTexture(GLenum(GL_TEXTURE0 + DepthUnit));
	if(size != r.size) {
		glDeleteTextures(1, &r.depth);
		glGenTextures(1, &r.depth);
		glBindTexture(GL_TEXTURE_2D, r.depth);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, size.x, size.y, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
		r.size = size;
	}
	glBindTexture(GL_TEXTURE_2D, r.depth);
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, size.x, size.y);
	glActiveTexture(GLenum(active));
	r.fresh = true;
	
	glUseProgram(r.program);
	glUniform4f(glGetUniformLocation(r.program, "proj"), float(size.y), std::abs(viewToClip[1][1]),
	            viewToClip[2][2], viewToClip[3][2]);
	glUniform2f(glGetUniformLocation(r.program, "texel"), 1.f / float(size.x), 1.f / float(size.y));
	glUniform1f(glGetUniformLocation(r.program, "split"), postprocess::splitPosition());
	glUseProgram(0);
	
	return true;
}

void begin() {
	glUseProgram(resources().program);
}

void end() {
	glUseProgram(0);
}

unsigned takeDepth(const Vec2i & size) {
	Resources & r = resources();
	bool fresh = r.fresh && r.size == size;
	r.fresh = false;
	return fresh ? r.depth : 0;
}

} // namespace softparticles
