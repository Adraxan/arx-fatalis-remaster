/*
 * Arx remaster: water with small waves, reflections and glints instead of a flat pattern.
 */
#include "graphics/opengl/WaterSurface.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>

#include "game/Player.h"
#include "graphics/RemasterQuality.h"
#include "graphics/opengl/GLTexture.h"
#include "graphics/opengl/GLVertexBuffer.h"
#include "graphics/opengl/OpenGLUtil.h"
#include "graphics/opengl/PostProcess.h"
#include "graphics/opengl/ShadowMap.h"
#include "io/log/Logger.h"
#include "scene/Light.h"

namespace watersurface {

namespace {

const char * const vertexSource = R"(#version 130
in vec3 corner;
uniform mat4 worldToView;
uniform mat4 viewToClip;
out vec3 world;
out vec3 view;
void main() {
	world = corner;
	view = (worldToView * vec4(corner, 1.0)).xyz;
	gl_Position = viewToClip * vec4(view, 1.0);
}
)";

// Follows shadowmap::shaderSource
const char * const fragmentSource = R"(
in vec3 world;
in vec3 view;
out vec4 result;
uniform mat4 worldToView;
uniform sampler2D colorTex;
uniform sampler2D depthTex;
uniform sampler2D patternTex; // the light pattern of the original water
uniform float pattern;        // 0 where the original pass draws it itself
uniform vec2 fog;             // start and end
uniform vec4 proj;   // xy: focal scale, z: depth scale, w: depth offset
uniform vec2 center;
uniform vec2 texel;
uniform float range; // fog hides everything at this distance
uniform float split;
uniform float time;
uniform int steps;
uniform int lampCount;
uniform vec3 lampColor[16];

float sceneDepth(vec2 p) {
	float ndc = textureLod(depthTex, p, 0.0).r * 2.0 - 1.0;
	return clamp(proj.w / min(ndc - proj.z, -1e-6), 0.0, 20000.0);
}
vec2 project(vec3 p) {
	return (p.xy * proj.xy / p.z + center) * 0.5 + 0.5;
}
vec3 linear(vec3 c) {
	return pow(c, vec3(2.2));
}
// The pattern of the original water: three drifting copies that multiply what lies below
float lightPattern(vec2 p, float shift, vec2 sign, float strength) {
	vec2 q = p + shift;
	vec2 at = q * 0.001 + sign * vec2(sin(q.x * 0.005 + time), cos(q.y * 0.005 + time)) / strength;
	return textureLod(patternTex, at, 0.0).r;
}
// Slope of a wave, long waves carry short ones
vec2 wave(vec2 p, vec2 direction, float size, float speed) {
	return direction * cos(dot(p, direction) / size + time * speed);
}
vec2 slope(vec2 p) {
	p += 9.0 * vec2(sin(p.y * 0.021 + time * 0.31), sin(p.x * 0.017 - time * 0.27));
	return wave(p, vec2(0.80, 0.60), 17.0, 0.9) * 0.35 + wave(p, vec2(-0.45, 0.89), 11.0, 1.2) * 0.30
	     + wave(p, vec2(0.97, -0.26), 6.3, 1.7) * 0.22 + wave(p, vec2(-0.74, -0.67), 3.9, 2.3) * 0.16;
}

void main() {
	vec2 uv = gl_FragCoord.xy * texel;
	if(uv.x < split) {
		discard;
	}
	vec3 toEye = normalize(-view);
	
	// Calm water: waves are low and disappear in the distance where they would only flicker
	vec2 s = slope(world.xz) * 0.055 / (1.0 + view.z * 0.0016);
	vec3 up = normalize(vec3(s.x, -1.0, s.y)); // y points down
	vec3 n = normalize(mat3(worldToView) * up);
	
	// The ground below, slightly bent by the waves
	float ground = sceneDepth(uv) - view.z;
	float shore = smoothstep(0.0, 14.0, ground);
	vec2 bent = uv + s * 0.35 * shore / (1.0 + view.z * 0.004);
	if(sceneDepth(bent) < view.z) {
		bent = uv;
	}
	vec3 seen = textureLod(colorTex, bent, 0.0).rgb;
	// The light pattern brightens what shines through, as much as in the original
	if(pattern > 0.0) {
		vec3 light = vec3(lightPattern(world.xz, 0.0, vec2(1.0, 1.0), 32.0),
		                  lightPattern(world.xz, 30.0, vec2(1.0, -1.0), 28.0),
		                  lightPattern(world.xz, 60.0, vec2(-1.0, -1.0), 40.0));
		float faded = clamp((fog.y - view.z) / max(fog.y - fog.x, 1.0), 0.0, 1.0);
		seen = min(seen * (1.0 + min(light.x * light.y * 4.0 * 0.314, 1.0) * light.z * faded * pattern), 1.0);
	}
	vec3 below = linear(seen);
	// Deep water swallows light, red first. Shallow water stays clear.
	float depth = dot(view, mat3(worldToView) * vec3(0.0, 1.0, 0.0)) * ground / max(view.z, 1.0);
	below *= mix(vec3(1.0), exp(-min(max(ground, 0.0), 250.0) * vec3(0.0018, 0.0008, 0.0011)),
	             shore * smoothstep(40.0, 130.0, depth));
	
	// Reflection of what can be seen in the picture, everything else is dark rock
	vec3 ray = reflect(-toEye, n);
	vec3 mirrored = vec3(0.0);
	float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
	float grow = pow(range / 6.0, 1.0 / float(max(steps, 1)));
	float last = 0.0, now = 6.0 * mix(1.0, grow, noise);
	for(int i = 0; i < steps; i++) {
		vec3 p = view + ray * now;
		if(p.z < 2.0) {
			break;
		}
		vec2 at = project(p);
		if(at != clamp(at, vec2(0.0), vec2(1.0))) {
			break;
		}
		float behind = p.z - sceneDepth(at);
		if(behind > 0.5 && behind < 60.0 + (now - last) * 2.0) {
			for(int k = 0; k < 5; k++) {
				float middle = 0.5 * (last + now);
				p = view + ray * middle;
				if(p.z > sceneDepth(project(p))) {
					now = middle;
				} else {
					last = middle;
				}
			}
			at = project(view + ray * now);
			vec2 border = smoothstep(vec2(0.0), vec2(0.15), at) * smoothstep(vec2(0.0), vec2(0.15), 1.0 - at);
			mirrored = linear(textureLod(colorTex, at, 0.0).rgb) * border.x * border.y;
			break;
		}
		last = now;
		now *= grow;
	}
	float facing = clamp(dot(n, toEye), 0.0, 1.0);
	float mirror = 0.05 + 0.80 * pow(1.0 - facing, 3.0);
	
	// Flames glitter on the waves
	vec3 glint = vec3(0.0);
	for(int i = 0; i < lampCount; i++) {
		float reach = lampRange[i].z;
		vec3 to = lampPlace[i].xyz - world;
		float distance = length(to);
		if(reach <= 0.0 || distance > reach * 1.5 || distance < 0.01) {
			continue;
		}
		vec3 direction = mat3(worldToView) * (to / distance);
		float shine = pow(max(dot(ray, direction), 0.0), 220.0);
		if(shine > 0.001) {
			float fade = 1.0 - distance / (reach * 1.5);
			glint += lampColor[i] * (shine * fade * airShadow(i, world + up * 2.0) * lampPlace[i].w);
		}
	}
	
	float clear = shore * (1.0 - smoothstep(range * 0.45, range, view.z));
	// Dark rock doesn't blacken the water: only what has light in it replaces what lies below
	vec3 c = mix(below, mirrored, mirror * clear * smoothstep(0.0, 0.03, dot(mirrored, vec3(0.3333)))) + glint * (0.25 + mirror) * clear;
	result = vec4(pow(max(c, 0.0), vec3(1.0 / 2.2)), 1.0);
}
)";

class Surface {
	
	GLuint m_program = 0;
	shadowmap::Uniforms m_lamps;
	GLuint m_color = 0;
	GLuint m_depth = 0;
	Vec2i m_size = Vec2i(0);
	
	static GLuint compile(GLenum type, const std::string & source) {
		GLuint shader = glCreateShader(type);
		const char * text = source.c_str();
		glShaderSource(shader, 1, &text, nullptr);
		glCompileShader(shader);
		GLint ok = 0;
		glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
		if(!ok) {
			std::array<char, 2048> log = { };
			glGetShaderInfoLog(shader, GLsizei(log.size()), nullptr, log.data());
			LogError << "Could not compile water shader: " << log.data();
		}
		return shader;
	}
	
	static GLuint createTexture(const Vec2i & size, GLint internal, GLenum format, GLenum type, GLint filter) {
		GLuint texture = 0;
		glGenTextures(1, &texture);
		glBindTexture(GL_TEXTURE_2D, texture);
		glTexImage2D(GL_TEXTURE_2D, 0, internal, size.x, size.y, 0, format, type, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		return texture;
	}
	
	GLint uniform(const char * name) const {
		return glGetUniformLocation(m_program, name);
	}
	
public:
	
	Surface() {
		const char * version = reinterpret_cast<const char *>(glGetString(GL_VERSION));
		if(!version || std::atoi(version) < 3) {
			return;
		}
		GLuint vertex = compile(GL_VERTEX_SHADER, vertexSource);
		GLuint fragment = compile(GL_FRAGMENT_SHADER, std::string("#version 130\n") + shadowmap::shaderSource + fragmentSource);
		GLuint program = glCreateProgram();
		glAttachShader(program, vertex);
		glAttachShader(program, fragment);
		glBindAttribLocation(program, 0, "corner");
		glBindFragDataLocation(program, 0, "result");
		glLinkProgram(program);
		glDeleteShader(vertex);
		glDeleteShader(fragment);
		GLint ok = 0;
		glGetProgramiv(program, GL_LINK_STATUS, &ok);
		if(!ok) {
			LogError << "Could not link water shader";
			glDeleteProgram(program);
			return;
		}
		m_program = program;
		glUseProgram(m_program);
		m_lamps.locate(m_program);
		glUseProgram(0);
	}
	
	bool usable() const { return m_program != 0; }
	
	void draw(const std::vector<Vec3f> & triangles, const Vec2i & size, const glm::mat4x4 & worldToView,
	          const glm::mat4x4 & viewToClip, float time, GLuint pattern) {
		
		// The renderer caches the OpenGL state, so everything changed here must be restored
		glPushAttrib(GL_ALL_ATTRIB_BITS);
		glPushClientAttrib(GL_CLIENT_ALL_ATTRIB_BITS);
		
		GLfloat fogStart = 0.f, fogEnd = 0.f;
		glGetFloatv(GL_FOG_START, &fogStart);
		glGetFloatv(GL_FOG_END, &fogEnd);
		
		// The pattern has no mipmaps and may never have been used by the renderer yet
		static const std::array<std::pair<GLenum, GLint>, 4> how = { {
			{ GL_TEXTURE_MIN_FILTER, GL_LINEAR }, { GL_TEXTURE_MAG_FILTER, GL_LINEAR },
			{ GL_TEXTURE_WRAP_S, GL_REPEAT }, { GL_TEXTURE_WRAP_T, GL_REPEAT }
		} };
		std::array<GLint, 4> before = { };
		glActiveTexture(GL_TEXTURE2);
		glBindTexture(GL_TEXTURE_2D, pattern);
		for(size_t i = 0; pattern && i < how.size(); i++) {
			glGetTexParameteriv(GL_TEXTURE_2D, how[i].first, &before[i]);
			glTexParameteri(GL_TEXTURE_2D, how[i].first, how[i].second);
		}
		
		glActiveTexture(GL_TEXTURE1);
		if(size != m_size) {
			glDeleteTextures(1, &m_color);
			glDeleteTextures(1, &m_depth);
			m_color = createTexture(size, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, GL_LINEAR);
			m_depth = createTexture(size, GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
			m_size = size;
		}
		glBindTexture(GL_TEXTURE_2D, m_depth);
		glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, size.x, size.y);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, m_color);
		glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, size.x, size.y);
		
		glDisable(GL_BLEND);
		glDisable(GL_ALPHA_TEST);
		glDisable(GL_CULL_FACE);
		glEnable(GL_DEPTH_TEST);
		glDepthFunc(GL_LEQUAL);
		glDepthMask(GL_FALSE);
		glEnable(GL_POLYGON_OFFSET_FILL);
		glPolygonOffset(-1.f, -8.f);
		
		const glm::mat4x4 & m = viewToClip;
		float range = m[3][2] / (1.f - m[2][2] - 1e-6f) * 0.5f;
		if(!(range > 100.f && range < 10000.f)) {
			range = 1000.f;
		}
		
		const std::vector<shadowmap::Lamp> & lamps = shadowmap::lamps();
		std::array<Vec3f, shadowmap::MaxLamps> colors;
		colors.fill(Vec3f(0.f));
		for(size_t i = 0; i < lamps.size(); i++) {
			if(lamps[i].light && !lamps[i].baked) {
				const shadowmap::Shine shine = shadowmap::shine(*lamps[i].light);
				colors[i] = glm::pow(glm::max(Vec3f(shine.color.r, shine.color.g, shine.color.b), Vec3f(0.f)), Vec3f(2.2f));
			}
		}
		
		glUseProgram(m_program);
		m_lamps.set();
		glUniformMatrix4fv(uniform("worldToView"), 1, GL_FALSE, &worldToView[0][0]);
		glUniformMatrix4fv(uniform("viewToClip"), 1, GL_FALSE, &viewToClip[0][0]);
		glUniform1i(uniform("colorTex"), 0);
		glUniform1i(uniform("depthTex"), 1);
		glUniform1i(uniform("patternTex"), 2);
		// In the split view the original pass is drawn over both halves
		glUniform1f(uniform("pattern"), pattern && postprocess::splitPosition() <= 0.f ? 1.f : 0.f);
		glUniform2f(uniform("fog"), fogStart, fogEnd);
		glUniform4f(uniform("proj"), m[0][0], m[1][1], m[2][2], m[3][2]);
		glUniform2f(uniform("center"), m[3][0], m[3][1]);
		glUniform2f(uniform("texel"), 1.f / float(size.x), 1.f / float(size.y));
		glUniform1f(uniform("range"), range);
		glUniform1f(uniform("split"), postprocess::splitPosition());
		glUniform1f(uniform("time"), time);
		static const bool matte = std::getenv("ARX_WATER") && std::string_view(std::getenv("ARX_WATER")) == "matte";
		glUniform1i(uniform("steps"), matte ? 0 : remasterQuality().waterSteps); // matte: without reflections, for tests
		glUniform1i(uniform("lampCount"), GLint(lamps.size()));
		glUniform3fv(uniform("lampColor"), GLsizei(colors.size()), &colors[0].x);
		
		bindBuffer(0); // the renderer remembers which one is bound
		glEnableVertexAttribArray(0);
		glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vec3f), triangles.data());
		glDrawArrays(GL_TRIANGLES, 0, GLsizei(triangles.size()));
		glDisableVertexAttribArray(0);
		
		// The renderer remembers these as well
		glActiveTexture(GL_TEXTURE2);
		for(size_t i = 0; pattern && i < how.size(); i++) {
			glTexParameteri(GL_TEXTURE_2D, how[i].first, before[i]);
		}
		
		glUseProgram(0);
		glPopClientAttrib();
		glPopAttrib();
		
	}
	
};

Surface & surface() {
	static Surface instance;
	return instance;
}

} // anonymous namespace

bool available() {
	static const bool disabled = [] {
		const char * value = std::getenv("ARX_WATER");
		return value && std::string_view(value) == "off";
	}();
	return !disabled && postprocess::splitPosition() < 1.f && !player.m_improve
	       && remasterQuality().waterSteps > 0 && surface().usable();
}

void draw(const std::vector<Vec3f> & triangles, const Vec2i & size, const glm::mat4x4 & worldToView,
          const glm::mat4x4 & viewToClip, float time, const Texture * pattern) {
	if(!triangles.empty()) {
		GLuint id = pattern ? static_cast<const GLTexture *>(pattern)->id() : 0;
		surface().draw(triangles, size, worldToView, viewToClip, time, id);
	}
}

} // namespace watersurface
