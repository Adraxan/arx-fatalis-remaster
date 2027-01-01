/*
 * Arx remaster: screen-space atmosphere effects.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#include "graphics/opengl/ModelLight.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <string>
#include <string_view>

#include "core/Core.h"
#include "game/Camera.h"
#include "game/Entity.h"
#include "game/Player.h"
#include "graphics/Renderer.h"
#include "graphics/opengl/GLVertexBuffer.h"
#include "graphics/opengl/BounceLight.h"
#include "graphics/opengl/LavaLight.h"
#include "graphics/opengl/MaterialShine.h"
#include "graphics/opengl/OpenGLRenderer.h"
#include "graphics/opengl/OpenGLUtil.h"
#include "graphics/opengl/PostProcess.h"
#include "graphics/opengl/ShadowMap.h"
#include "io/log/Logger.h"
#include "scene/Light.h"

namespace modellight {

namespace {

// One row per model: ambient + light count, factor, term, light from walls and its direction,
// then two texels per light and for lava
constexpr size_t RowSize = 5 + 2 * (llightsSize + 1);
constexpr size_t MaxModels = 512;
constexpr GLuint PositionAttribute = 6; // 6 and 7 do not overlap any built-in attribute
constexpr GLuint NormalAttribute = 7;
constexpr int DataUnit = 7;

const char * const vertexSource = R"(#version 130
in vec4 worldPosition;
in vec3 worldNormal;
out vec3 position;
out vec3 normal;
out vec4 original;
out vec2 uv;
out float depth;
flat out int row;
void main() {
	gl_Position = ftransform();
	position = worldPosition.xyz;
	row = int(worldPosition.w + 0.5);
	normal = worldNormal;
	original = gl_Color;
	uv = gl_MultiTexCoord0.xy;
	depth = gl_Vertex.w;
}
)";

const char * const fragmentSource = R"(
in vec3 position;
in vec3 normal;
in vec4 original;
in vec2 uv;
in float depth;
flat in int row;
uniform sampler2D tex;
uniform sampler2D data;
uniform float splitX;
uniform bool fogged;
uniform vec3 eye;
void main() {
	vec3 light = original.rgb;
	vec3 reflected = vec3(0.0);
	if(row > 0 && gl_FragCoord.x >= splitX) {
		vec4 ambient = texelFetch(data, ivec2(0, row), 0);
		int count = int(ambient.w + 0.5);
		light = ambient.rgb;
		vec3 n = normal / max(length(normal), 1e-4);
		vec3 flatNormal = cross(dFdx(position), dFdy(position));
		flatNormal /= max(length(flatNormal), 1e-8);
		for(int i = 0; i < count; i++) {
			vec4 place = texelFetch(data, ivec2(5 + i * 2, row), 0); // w: distance where the light ends
			vec4 color = texelFetch(data, ivec2(6 + i * 2, row), 0); // w: 1 / length of the falloff + lamp + 1
			vec3 to = place.xyz - position;
			float dist = max(length(to), 1e-3);
			int lamp = int(floor(color.w)) - 1; // row of the shadow map
			float fade = clamp((place.w - dist) * fract(color.w), 0.0, 1.0);
			fade = fade * fade * (3.0 - 2.0 * fade);
			vec3 add = color.rgb * (max(dot(n, to / dist), 0.0) * fade);
			if(max(add.r, max(add.g, add.b)) < 0.002) {
				continue;
			}
			if(lamp >= 0) {
				vec2 shadow = lampShadow(lamp, position + n * 1.5, n, flatNormal);
				float visible = shadow.x * shadow.y;
				// Things in the shadow can still just be seen
				add *= mix(0.16, 1.0, visible);
			}
			light += add;
			if(shine.x > 0.0) {
				reflected += add * shineOf(n, to / dist, (eye - position) / max(length(eye - position), 1e-3));
			}
		}
		vec3 back = texelFetch(data, ivec2(3, row), 0).rgb;
		light += back * (1.0 + dot(n, texelFetch(data, ivec2(4, row), 0).xyz))
		         * bounceShare(dot(back, vec3(1.0 / 3.0)) + 1e-4, dot(light, vec3(1.0 / 3.0)));
		// Bright spots roll off softly instead of losing all shape
		float m = max(max(light.r, light.g), max(light.b, 1e-4));
		if(m > 0.7) {
			light *= (0.7 + 0.3 * (1.0 - exp((0.7 - m) / 0.3))) / m;
		}
		vec4 term = texelFetch(data, ivec2(2, row), 0); // w: marked by the mouse
		light = clamp(light * texelFetch(data, ivec2(1, row), 0).rgb + term.rgb, 0.0, 1.0);
		// Not limited to 1, that would change the color. Can still be seen in complete darkness.
		light = light * (1.0 + 0.45 * term.w) + 0.04 * term.w * (1.0 - dot(light, vec3(1.0 / 3.0)));
	}
	vec4 color = texture(tex, uv);
	color.rgb = min(color.rgb * light + shineColor(reflected, color.rgb), 1.0);
	color.a *= original.a;
	if(fogged) {
		color.rgb = mix(gl_Fog.color.rgb, color.rgb, clamp((gl_Fog.end - depth) * gl_Fog.scale, 0.0, 1.0));
	}
	gl_FragColor = color;
}
)";

struct Vertex {
	TexturedVertex base;
	ModelLightVertex light;
};

bool g_active = false;
bool g_dirty = false;
size_t g_models = 1; // row 0 means no light list
std::vector<Vec4f> g_data;

GLuint compile(GLenum type, const char * source) {
	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &source, nullptr);
	glCompileShader(shader);
	GLint ok = 0;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if(!ok) {
		std::array<char, 2048> log = { };
		glGetShaderInfoLog(shader, GLsizei(log.size()), nullptr, log.data());
		LogError << "Could not compile model light shader: " << log.data();
	}
	return shader;
}

struct Resources {
	
	GLuint program = 0;
	GLuint texture = 0;
	GLuint buffer = 0;
	GLint splitX = -1;
	GLint fogged = -1;
	GLint shine = -1;
	GLint eye = -1;
	shadowmap::Uniforms shadows;
	
	Resources() {
		GLuint vertex = compile(GL_VERTEX_SHADER, vertexSource);
		std::string source = std::string("#version 130\n") + shadowmap::shaderSource + materialShineSource + bouncelight::shareSource
		                     + fragmentSource;
		GLuint fragment = compile(GL_FRAGMENT_SHADER, source.c_str());
		program = glCreateProgram();
		glAttachShader(program, vertex);
		glAttachShader(program, fragment);
		glBindAttribLocation(program, PositionAttribute, "worldPosition");
		glBindAttribLocation(program, NormalAttribute, "worldNormal");
		glLinkProgram(program);
		glDeleteShader(vertex);
		glDeleteShader(fragment);
		GLint ok = 0;
		glGetProgramiv(program, GL_LINK_STATUS, &ok);
		if(!ok) {
			LogError << "Could not link model light shader, using the original light";
			glDeleteProgram(program);
			program = 0;
			return;
		}
		splitX = glGetUniformLocation(program, "splitX");
		fogged = glGetUniformLocation(program, "fogged");
		shine = glGetUniformLocation(program, "shine");
		eye = glGetUniformLocation(program, "eye");
		glUseProgram(program);
		glUniform1i(glGetUniformLocation(program, "tex"), 0);
		glUniform1i(glGetUniformLocation(program, "data"), DataUnit);
		shadows.locate(program);
		glUseProgram(0);
		
		glActiveTexture(GL_TEXTURE0 + DataUnit);
		glGenTextures(1, &texture);
		glBindTexture(GL_TEXTURE_2D, texture);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, GLsizei(RowSize), GLsizei(MaxModels), 0,
		             GL_RGBA, GL_FLOAT, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glActiveTexture(GL_TEXTURE0);
		
		glGenBuffers(1, &buffer);
		LogInfo << "Per-pixel model light ready";
	}
	
};

const Resources & resources() {
	static const Resources instance;
	return instance;
}

Vec3f toVec(const Color3f & color, float scale) {
	return Vec3f(color.r, color.g, color.b) * scale;
}

} // anonymous namespace

void setActive(bool active) {
	static const bool disabled = [] {
		const char * value = std::getenv("ARX_MODEL_LIGHT");
		return value && std::string_view(value) == "off";
	}();
	// The improved vision spell paints its own colors
	g_active = active && !disabled && !player.m_improve && postprocess::splitPosition() < 1.f && resources().program;
}

size_t addModel(const Vec3f & center, const ShaderLight * lights, size_t count, const ColorMod & colorMod, float diffuse,
                const Entity * self) {
	
	if(!g_active || g_models >= MaxModels) {
		return 0;
	}
	
	count = std::min(count, llightsSize);
	g_data.resize((g_models + 1) * RowSize);
	Vec4f * row = &g_data[g_models * RowSize];
	row[0] = Vec4f(toVec(colorMod.ambientColor, 1.f / 255.f), float(count));
	row[1] = Vec4f(toVec(colorMod.factor, 1.f), 0.f);
	// The original marks what the mouse points at with a white glow of its own, too much for a dark place.
	// Here the light that falls on it becomes stronger instead. The red of dying creatures stays.
	Vec3f term = toVec(colorMod.term, 1.f / 255.f);
	float marked = 0.f;
	if(self) {
		const Color3f & glow = self->highlightColor;
		marked = std::max(std::min(glow.r, std::min(glow.g, glow.b)), 0.f) / 255.f;
		term = glm::max(term - Vec3f(marked), Vec3f(0.f));
	}
	row[2] = Vec4f(term, marked * 2.55f); // 0 to 1, see iHighLight
	const bouncelight::Glow glow = bouncelight::glowAt(center, self);
	row[3] = Vec4f(glow.color * diffuse, 0.f);
	row[4] = Vec4f(glow.direction, 0.f);
	for(size_t i = 0; i < count; i++) {
		// Same strength as ApplyLight()
		Vec3f pos = lights[i].pos;
		float falloff = std::min(lights[i].falldiffmul, 0.9f);
		Color3f color = lights[i].rgb255;
		float fallend = lights[i].fallend;
		const std::vector<shadowmap::Lamp> & lamps = shadowmap::lamps();
		for(size_t k = 0; k < lamps.size(); k++) {
			if(lamps[k].light && lamps[k].light->pos == pos && lamps[k].light->fallend == lights[i].fallend) {
				const shadowmap::Shine shine = shadowmap::shine(*lamps[k].light);
				pos = shine.pos;
				fallend = shine.fallend;
				falloff = std::min(1.f / std::max(shine.fallend - shine.fallstart, 1.f), 0.9f);
				falloff += float(k + 1);
				color = shine.color * 255.f;
				break;
			}
		}
		row[5 + i * 2] = Vec4f(pos, fallend);
		row[6 + i * 2] = Vec4f(toVec(color, lights[i].intensity * 0.85f * diffuse / 255.f),
		                       falloff);
	}
	
	lavalight::Lamp lava;
	if(lavalight::lampFor(center, lava)) {
		row[5 + count * 2] = Vec4f(lava.pos, lava.fallend);
		row[6 + count * 2] = Vec4f(lava.color * diffuse, 1.f / lava.fallend);
		row[0].w += 1.f;
	}
	
	g_dirty = true;
	return g_models++;
}

bool draw(const std::vector<TexturedVertex> & vertices, std::vector<ModelLightVertex> & light, bool fog,
          const TextureContainer & material) {
	
	if(!g_active || light.empty() || !resources().program) {
		return false;
	}
	light.resize(vertices.size());
	
	static std::vector<Vertex> merged;
	merged.resize(vertices.size());
	for(size_t i = 0; i < vertices.size(); i++) {
		merged[i].base = vertices[i];
		merged[i].light = light[i];
	}
	
	OpenGLRenderer * renderer = static_cast<OpenGLRenderer *>(GRenderer);
	renderer->beforeDraw<TexturedVertex>();
	
	glActiveTexture(GL_TEXTURE0 + DataUnit);
	glBindTexture(GL_TEXTURE_2D, resources().texture);
	if(g_dirty) {
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, GLsizei(RowSize), GLsizei(g_data.size() / RowSize),
		                GL_RGBA, GL_FLOAT, g_data.data());
		g_dirty = false;
	}
	glActiveTexture(GL_TEXTURE0);
	
	const GLsizei stride = sizeof(Vertex);
	auto offset = [](size_t value) { return reinterpret_cast<const void *>(value); };
	
	bindBuffer(resources().buffer);
	glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(merged.size() * sizeof(Vertex)), merged.data(), GL_STREAM_DRAW);
	if(switchVertexArray(GL_TexturedVertex, &resources(), 1)) {
		glDisableClientState(GL_NORMAL_ARRAY);
		glDisableClientState(GL_SECONDARY_COLOR_ARRAY);
		glVertexPointer(4, GL_FLOAT, stride, offset(offsetof(TexturedVertex, p)));
		if(renderer->hasVertexFogCoordinate()) {
			glEnableClientState(GL_FOG_COORDINATE_ARRAY);
			glFogCoordPointer(GL_FLOAT, stride, offset(offsetof(TexturedVertex, w)));
		}
		glColorPointer(4, GL_UNSIGNED_BYTE, stride, offset(offsetof(TexturedVertex, color)));
		setVertexArrayTexCoord(0, offset(offsetof(TexturedVertex, uv)), stride);
	}
	const size_t extra = offsetof(Vertex, light);
	glEnableVertexAttribArray(PositionAttribute);
	glEnableVertexAttribArray(NormalAttribute);
	glVertexAttribPointer(PositionAttribute, 4, GL_FLOAT, GL_FALSE, stride,
	                      offset(extra + offsetof(ModelLightVertex, position)));
	glVertexAttribPointer(NormalAttribute, 3, GL_FLOAT, GL_FALSE, stride,
	                      offset(extra + offsetof(ModelLightVertex, normal)));
	
	glUseProgram(resources().program);
	glUniform1f(resources().splitX, postprocess::splitPosition() * float(g_size.width()));
	glUniform1i(resources().fogged, fog ? 1 : 0);
	const Vec3f shine = materialShine(material);
	glUniform3fv(resources().shine, 1, &shine.x);
	glUniform3fv(resources().eye, 1, &g_camera->m_pos.x);
	resources().shadows.set();
	glDrawArrays(GL_TRIANGLES, 0, GLsizei(merged.size()));
	glUseProgram(0);
	
	glDisableVertexAttribArray(PositionAttribute);
	glDisableVertexAttribArray(NormalAttribute);
	
	return true;
}

void reset() {
	g_models = 1;
	g_data.clear();
}

} // namespace modellight
