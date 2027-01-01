/*
 * Arx remaster: screen-space atmosphere effects.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#include "graphics/RemasterQuality.h"
#include "graphics/opengl/ShadowMap.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "animation/AnimationRender.h"
#include "core/Core.h"
#include "core/GameTime.h"
#include "game/Entity.h"
#include "game/EntityManager.h"
#include "game/NPC.h"
#include "game/Player.h"
#include "game/npc/Dismemberment.h"
#include "graphics/GraphicsTypes.h"
#include "graphics/Math.h"
#include "graphics/Raycast.h"
#include "graphics/data/CornerStones.h"
#include "graphics/data/TextureContainer.h"
#include "graphics/opengl/GLTexture.h"
#include "graphics/opengl/GLVertexBuffer.h"
#include "graphics/opengl/PostProcess.h"
#include "io/log/Logger.h"
#include "scene/Interactive.h"
#include "scene/Light.h"
#include "scene/Rooms.h"
#include "scene/Scene.h"
#include "scene/Tiles.h"

namespace shadowmap {

const char * const shaderSource = R"(
uniform sampler2DShadow thingMap;  // people, objects and furniture
uniform sampler2D thingDepth;
uniform sampler2DShadow levelMap;  // walls and rock, only for flames
uniform sampler2D levelDepth;
uniform vec4 lampPlace[16]; // w: how much of the shadow is shown
uniform vec3 lampRange[16]; // depth = x + y / distance, z: reach of a flame, 0 if painted into the level
uniform vec4 shadowGrid;    // 1 / rows, scale of a face, width of a face in pixels, size of a flame
uniform int shadowTaps;
uniform int lampThings[16];  // one bit for each cube face that has people or objects in it

vec2 shadowDisc(float i, float count, float turn) {
	float angle = i * 2.39996323 + turn;
	return vec2(cos(angle), sin(angle)) * sqrt((i + 0.5) / count);
}

// gap: distance between the surface and what is in front of it
float mapShadow(sampler2DShadow map, sampler2D depths, int faces, float flame,
                int lamp, vec3 position, vec3 normal, vec3 flatNormal, out float gap) {
	gap = 0.0;
	
	vec3 d = position - lampPlace[lamp].xyz;
	vec3 a = abs(d);
	float texel = 2.0 / (shadowGrid.z * shadowGrid.y);
	d += normal * (max(a.x, max(a.y, a.z)) * texel * 1.5 + 1.0);
	a = abs(d);
	
	// Same axes as the matrices in drawFace()
	float face;
	vec3 p; // z: distance along the axis of this face
	vec3 n;
	if(a.x >= a.y && a.x >= a.z) {
		face = d.x > 0.0 ? 0.0 : 1.0;
		p = vec3(d.zy, a.x);
		n = vec3(flatNormal.zy, d.x > 0.0 ? flatNormal.x : -flatNormal.x);
	} else if(a.y >= a.z) {
		face = d.y > 0.0 ? 2.0 : 3.0;
		p = vec3(d.xz, a.y);
		n = vec3(flatNormal.xz, d.y > 0.0 ? flatNormal.y : -flatNormal.y);
	} else {
		face = d.z > 0.0 ? 4.0 : 5.0;
		p = vec3(d.xy, a.z);
		n = vec3(flatNormal.xy, d.z > 0.0 ? flatNormal.z : -flatNormal.z);
	}
	if((faces & (1 << int(face))) == 0) {
		return 1.0;
	}
	p.z = max(p.z, 1.0);
	vec2 center = p.xy / p.z;
	vec2 tile = vec2(face, float(lamp));
	vec2 grid = vec2(1.0 / 6.0, shadowGrid.x);
	vec2 range = lampRange[lamp].xy;
	float plane = dot(n, vec3(center, 1.0)) * p.z;
	
	// Samples stay inside the border that is drawn around each face
	float limit = 1.0 / shadowGrid.y - 1.0 - texel * 1.5;
	float turn = 6.2831853 * fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
	
	// How far away are the things in front of the lamp?
	float searchRadius = min(limit, 2.0 * flame / p.z);
	int searchTaps = max(shadowTaps / 2, 4);
	float blockers = 0.0;
	float blockerSum = 0.0;
	for(int i = 0; i < searchTaps; i++) {
		vec2 at = center + shadowDisc(float(i), float(searchTaps), turn) * searchRadius;
		float slope = dot(n, vec3(at, 1.0));
		float own = plane * slope > 0.0 ? clamp(plane / slope, p.z * 0.9, p.z * 1.1) : p.z;
		float depth = textureLod(depths, (at * shadowGrid.y * 0.5 + 0.5 + tile) * grid, 0.0).r;
		float blocker = range.y / (min(depth, 0.99999) - range.x);
		if(blocker < own - 1.0) {
			blockers += 1.0;
			blockerSum += blocker;
		}
	}
	if(blockers == 0.0) {
		return 1.0;
	}
	float blocker = max(blockerSum / blockers, 1.0);
	
	gap = p.z - blocker;
	
	// Sharp where things touch, soft further away
	float radius = clamp(flame * (p.z - blocker) / (blocker * p.z), texel * 0.8, limit);
	// From the rim inwards: most places are clearly lit or dark, and the first samples already agree on that
	float lit = 0.0;
	for(int i = shadowTaps - 1; i >= 0; i--) {
		if(i == shadowTaps - 5 && (lit < 0.01 || lit > 3.99)) {
			return lit * 0.25;
		}
		vec2 at = center + shadowDisc(float(i), float(shadowTaps), turn) * radius;
		float slope = dot(n, vec3(at, 1.0));
		float own = plane * slope > 0.0 ? clamp(plane / slope, p.z * 0.9, p.z * 1.1) : p.z;
		vec2 uv = (at * shadowGrid.y * 0.5 + 0.5 + tile) * grid;
		lit += textureLod(map, vec3(uv, range.x + range.y / max(own - 0.7, 1.0)), 0.0);
	}
	return lit / float(shadowTaps);
}

vec2 lampShadow(int lamp, vec3 position, vec3 normal, vec3 flatNormal) {
	float gap;
	vec2 visible = vec2(1.0);
	visible.y = mapShadow(thingMap, thingDepth, lampThings[lamp], shadowGrid.w, lamp, position, normal, flatNormal, gap);
	float reach = lampRange[lamp].z;
	if(reach > 0.0) {
		// Tables, pillars and beams of the level block a flame like in real life, softer and fainter further away.
		// Painted light needs no help from walls and rock, it already has their soft darkness.
		float far = length(position - lampPlace[lamp].xyz) / reach;
		visible.x = mapShadow(levelMap, levelDepth, 63, shadowGrid.w * mix(1.0, 2.5, smoothstep(0.5, 1.0, far)),
		                      lamp, position, normal, flatNormal, gap);
		visible.x = mix(1.0, visible.x, mix(0.95, 0.5, smoothstep(0.65, 1.0, far)));
	}
	return mix(vec2(1.0), visible, lampPlace[lamp].w);
}

// A single hard sample for a point in the air, only for flames
float airShadow(int lamp, vec3 position) {
	vec3 d = position - lampPlace[lamp].xyz;
	vec3 a = abs(d);
	float face;
	vec3 p;
	if(a.x >= a.y && a.x >= a.z) {
		face = d.x > 0.0 ? 0.0 : 1.0;
		p = vec3(d.zy, a.x);
	} else if(a.y >= a.z) {
		face = d.y > 0.0 ? 2.0 : 3.0;
		p = vec3(d.xz, a.y);
	} else {
		face = d.z > 0.0 ? 4.0 : 5.0;
		p = vec3(d.xy, a.z);
	}
	p.z = max(p.z, 1.0);
	vec2 at = (p.xy / p.z * shadowGrid.y * 0.5 + 0.5 + vec2(face, float(lamp))) * vec2(1.0 / 6.0, shadowGrid.x);
	vec3 place = vec3(at, lampRange[lamp].x + lampRange[lamp].y / max(p.z - 1.0, 1.0));
	return textureLod(thingMap, place, 0.0) * textureLod(levelMap, place, 0.0);
}
)";

namespace {

constexpr int MapUnit = 8;    // not used by the renderer or the other effects
constexpr int DepthUnit = 9;
constexpr int CutoutUnit = 10;
constexpr int LevelMapUnit = 11;
constexpr int LevelDepthUnit = 12;
constexpr float FaceScale = 0.93f; // leaves a border for soft edges
constexpr float NearPlane = 10.f;
constexpr float FlameSize = 7.f;
constexpr float FadeTime = 0.6f;

const char * const vertexSource = R"(#version 130
in vec3 position;
in vec2 uv;
out vec2 texcoord;
uniform mat4 toClip;
void main() {
	gl_Position = toClip * vec4(position, 1.0);
	texcoord = uv;
}
)";

const char * const fragmentSource = R"(#version 130
in vec2 texcoord;
uniform sampler2D tex;
uniform bool cutout;
void main() {
	// Smaller versions of the texture would close the holes of a grate
	if(cutout && textureLod(tex, texcoord, 0.0).a < 0.5) {
		discard;
	}
	gl_FragColor = vec4(1.0);
}
)";

struct Vertex {
	Vec3f pos;
	Vec2f uv;
};

struct Box {
	
	Vec3f min = Vec3f(std::numeric_limits<float>::max());
	Vec3f max = Vec3f(std::numeric_limits<float>::lowest());
	
	void add(const Vec3f & p) {
		min = glm::min(min, p);
		max = glm::max(max, p);
	}
	
	bool contains(const Vec3f & p, float margin) const {
		return glm::all(glm::greaterThan(p, min - margin)) && glm::all(glm::lessThan(p, max + margin));
	}
	
	bool reaches(const Vec3f & center, float radius) const {
		Vec3f nearest = glm::clamp(center, min, max);
		return glm::dot(nearest - center, nearest - center) < radius * radius;
	}
	
};

//! Consecutive triangles in a vertex buffer
struct Range {
	Box box;
	GLint first = 0;
	GLsizei count = 0;
	TextureContainer * texture = nullptr; // only for textures with holes
};

//! A person or object
struct Caster {
	u64 hash = 0;
	size_t seen = 0;
	bool isPlayer = false;
	bool isSmall = false;
	Box box;
	Thing thing;
	std::vector<Vertex> vertices;
	std::vector<Range> ranges; // relative to vertices
	GLint offset = 0; // in the buffer of moving things
};

constexpr float SwayLimit = 9.f; //!< how far a flame leans to each side in a strong gust

struct Slot {
	int things = 0; // one bit for each cube face with people or objects in it
	Lamp lamp;
	bool wanted = false;
	bool levelDrawn = false;
	float range = 0.f;
	std::array<u64, 6> drawn = { }; // hash of the things in the map
};

struct Statistics {
	size_t frames = 0;
	size_t faces = 0;
	size_t draws = 0;
	size_t lamps = 0;
	size_t swaps = 0;
	size_t fades = 0;
};

ShadowSettings g_settings;
bool g_settingsChanged = true;
bool g_levelChanged = true;
std::array<Slot, MaxLamps> g_slots;
std::vector<Lamp> g_lamps;
std::vector<const EERIE_LIGHT *> g_onScreen; // in the previous frame
std::vector<Range> g_level;
std::unordered_map<const Entity *, Caster> g_casters;
Statistics g_statistics;
std::unordered_map<const EERIE_LIGHT *, float> g_scores; // how much each light adds to the picture
std::unordered_map<const EERIE_LIGHT *, Shine> g_flames; // flickering lights in this frame

GLuint compile(GLenum type, const char * source) {
	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &source, nullptr);
	glCompileShader(shader);
	GLint ok = 0;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if(!ok) {
		std::array<char, 2048> log = { };
		glGetShaderInfoLog(shader, GLsizei(log.size()), nullptr, log.data());
		LogError << "Could not compile shadow shader: " << log.data();
	}
	return shader;
}

struct Resources {
	
	GLuint program = 0;
	GLint toClip = -1;
	GLint cutout = -1;
	
	GLuint levelBuffer = 0;
	GLuint levelArray = 0;
	GLuint thingBuffer = 0;
	GLuint thingArray = 0;
	
	GLuint levelMap = 0; // walls and rock, only for flames
	GLuint levelFramebuffer = 0;
	GLuint map = 0; // people and objects
	GLuint framebuffer = 0;
	
	int size = 0;
	int rows = 0;
	
	Resources() {
		
		if(epoxy_gl_version() < 33) {
			LogWarning << "Shadows need OpenGL 3.3";
			return;
		}
		
		GLuint vertex = compile(GL_VERTEX_SHADER, vertexSource);
		GLuint fragment = compile(GL_FRAGMENT_SHADER, fragmentSource);
		program = glCreateProgram();
		glAttachShader(program, vertex);
		glAttachShader(program, fragment);
		glBindAttribLocation(program, 0, "position");
		glBindAttribLocation(program, 1, "uv");
		glLinkProgram(program);
		glDeleteShader(vertex);
		glDeleteShader(fragment);
		GLint ok = 0;
		glGetProgramiv(program, GL_LINK_STATUS, &ok);
		if(!ok) {
			LogError << "Could not link shadow shader, there will be no shadows";
			glDeleteProgram(program);
			program = 0;
			return;
		}
		toClip = glGetUniformLocation(program, "toClip");
		cutout = glGetUniformLocation(program, "cutout");
		glUseProgram(program);
		glUniform1i(glGetUniformLocation(program, "tex"), CutoutUnit);
		glUseProgram(0);
		
		createArray(levelArray, levelBuffer);
		createArray(thingArray, thingBuffer);
		
		glGenTextures(1, &levelMap);
		glGenTextures(1, &map);
		glGenFramebuffers(1, &levelFramebuffer);
		glGenFramebuffers(1, &framebuffer);
		
		std::array<GLuint, 2> samplers = { };
		glGenSamplers(2, samplers.data());
		for(GLuint sampler : samplers) {
			glSamplerParameteri(sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glSamplerParameteri(sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		}
		glSamplerParameteri(samplers[0], GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glSamplerParameteri(samplers[0], GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glSamplerParameteri(samplers[0], GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
		glSamplerParameteri(samplers[0], GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
		glSamplerParameteri(samplers[1], GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glSamplerParameteri(samplers[1], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glBindSampler(MapUnit, samplers[0]);
		glBindSampler(DepthUnit, samplers[1]);
		glBindSampler(LevelMapUnit, samplers[0]);
		glBindSampler(LevelDepthUnit, samplers[1]);
		
	}
	
	static void createArray(GLuint & array, GLuint & buffer) {
		glGenBuffers(1, &buffer);
		glGenVertexArrays(1, &array);
		glBindVertexArray(array);
		bindBuffer(buffer);
		glEnableVertexAttribArray(0);
		glEnableVertexAttribArray(1);
		glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), nullptr);
		glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex),
		                      reinterpret_cast<const void *>(offsetof(Vertex, uv)));
		glBindVertexArray(0);
	}
	
	static bool createMap(GLuint texture, GLuint target, GLsizei width, GLsizei height) {
		glBindTexture(GL_TEXTURE_2D, texture);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, width, height, 0,
		             GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glBindFramebuffer(GL_FRAMEBUFFER, target);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, texture, 0);
		glDrawBuffer(GL_NONE);
		glReadBuffer(GL_NONE);
		return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
	}
	
	//! Gives the memory of the atlas back while there are no shadows
	void release() {
		g_settingsChanged = false;
		glActiveTexture(GL_TEXTURE0 + CutoutUnit);
		createMap(levelMap, levelFramebuffer, 1, 1);
		createMap(map, framebuffer, 1, 1);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glActiveTexture(GL_TEXTURE0);
	}
	
	//! Bind the atlas to its units, creates it if the settings have changed
	bool prepare() {
		
		bool ok = true;
		if(g_settingsChanged) {
			g_settingsChanged = false;
			GLint max = 4096;
			glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max);
			rows = g_settings.lights;
			size = std::min(g_settings.size, max / std::max(6, rows));
			glActiveTexture(GL_TEXTURE0 + CutoutUnit);
			ok = createMap(levelMap, levelFramebuffer, size * 6, size * rows)
			     && createMap(map, framebuffer, size * 6, size * rows);
			glBindFramebuffer(GL_FRAMEBUFFER, 0);
			glActiveTexture(GL_TEXTURE0);
			g_slots.fill(Slot());
			if(!ok) {
				LogError << "Could not create the shadow maps, there will be no shadows";
				g_settings.lights = 0;
			} else {
				LogInfo << "Shadows ready: " << rows << " lamps, " << size << " pixels, "
				        << g_settings.samples << " samples";
			}
		}
		
		auto bind = [](int unit, GLuint texture) {
			glActiveTexture(GL_TEXTURE0 + GLenum(unit));
			glBindTexture(GL_TEXTURE_2D, texture);
		};
		bind(MapUnit, map);
		bind(DepthUnit, map);
		bind(LevelMapUnit, levelMap);
		bind(LevelDepthUnit, levelMap);
		glActiveTexture(GL_TEXTURE0);
		
		return ok;
	}
	
};

Resources & resources() {
	static Resources instance;
	return instance;
}

bool isCarriedTorch(const EERIE_LIGHT * light) {
	return light == lightHandleGet(torchLightHandle);
}

// --- Level geometry ---

bool hasHoles(const TextureContainer * texture) {
	return texture && texture->m_pTexture && texture->m_pTexture->hasAlpha();
}

/*!
 * Most lights were painted into the level without shadows and can be taken out exactly.
 * For the others find out how much was blocked: what is left after subtracting the exact ones.
 */
void findPaintedShares() {
	
	auto amount = [](const EERIE_LIGHT & light, const Vec3f & pos, const Vec3f & normal) {
		Vec3f to = light.pos - pos;
		float distance = std::max(glm::length(to), 0.001f);
		float fade = glm::clamp((light.fallend - distance) / std::max(light.fallend - light.fallstart, 1.f), 0.f, 1.f);
		return (light.rgb.r + light.rgb.g + light.rgb.b) * light.intensity * 0.85f * fade
		       * std::max(glm::dot(normal, to) / distance, 0.f);
	};
	
	std::vector<const EERIE_LIGHT *> exact;
	std::vector<const EERIE_LIGHT *> shadowed;
	for(const EERIE_LIGHT & light : g_staticLights) {
		if(!(light.extras & EXTRAS_SEMIDYNAMIC)) {
			((light.extras & EXTRAS_NOCASTED) ? exact : shadowed).push_back(&light);
		}
	}
	
	for(auto tile : g_tiles->tiles()) {
		for(EERIEPOLY & ep : tile.polygons()) {
			for(size_t k = 0; k < ((ep.type & POLY_QUAD) ? 4u : 3u); k++) {
				ep.paintedShare[k] = 0;
				auto sum = [&](const std::vector<const EERIE_LIGHT *> & lights) {
					float result = 0.f;
					for(const EERIE_LIGHT * light : lights) {
						if(closerThan(light->pos, ep.v[k].p, light->fallend)) {
							result += amount(*light, ep.v[k].p, ep.nrml[k]);
						}
					}
					return result;
				};
				float full = sum(shadowed);
				if(full >= 0.01f) {
					Color4f color = Color4f::fromRGBA(ep.v[k].color);
					float share = (color.r + color.g + color.b - sum(exact)) / full;
					ep.paintedShare[k] = static_cast<unsigned char>(glm::clamp(share, 0.f, 1.f) * 15.f + 0.5f);
				}
			}
		}
	}
	
}

void loadLevel() {
	
	std::vector<Vertex> vertices;
	std::map<std::pair<TextureContainer *, int>, std::vector<Vertex>> cutouts;
	g_level.clear();
	
	auto add = [](std::vector<Vertex> & list, const EERIEPOLY & ep, size_t a, size_t b, size_t c, const Vec3f & norm) {
		// The side of a polygon that can be seen is always counterclockwise here
		Vec3f side = glm::cross(ep.v[b].p - ep.v[a].p, ep.v[c].p - ep.v[a].p);
		if(glm::dot(side, norm) < 0.f) {
			std::swap(b, c);
		}
		for(size_t i : { a, b, c }) {
			list.push_back({ ep.v[i].p, ep.v[i].uv + (ep.tex ? ep.tex->hd : Vec2f(0.f)) });
		}
		if(ep.type & POLY_DOUBLESIDED) {
			for(size_t i : { a, c, b }) {
				list.push_back({ ep.v[i].p, ep.v[i].uv + (ep.tex ? ep.tex->hd : Vec2f(0.f)) });
			}
		}
	};
	
	auto finish = [&](size_t first, TextureContainer * texture) {
		if(vertices.size() == first) {
			return;
		}
		Range & range = g_level.emplace_back();
		range.first = GLint(first);
		range.count = GLsizei(vertices.size() - first);
		range.texture = texture;
		for(size_t i = first; i < vertices.size(); i++) {
			range.box.add(vertices[i].pos);
		}
	};
	
	int number = 0;
	for(auto tile : g_tiles->tiles()) {
		size_t first = vertices.size();
		for(const EERIEPOLY & ep : tile.polygons()) {
			if((ep.type & (POLY_TRANS | POLY_WATER | POLY_LAVA | POLY_IGNORE | POLY_NODRAW | POLY_HIDE)) || !ep.tex) {
				continue;
			}
			std::vector<Vertex> & list = hasHoles(ep.tex) ? cutouts[{ ep.tex, number }] : vertices;
			if(const corners::Patch * patch = corners::patchOf(ep)) {
				for(const std::vector<unsigned short> * part : { &patch->wall, &patch->stones[0], &patch->stones[1] }) {
					for(size_t i = 0; i + 2 < part->size(); i += 3) {
						for(size_t k = 0; k < 3; k++) {
							list.push_back({ patch->vertices[(*part)[i + k]].pos, Vec2f(0.f) });
						}
					}
				}
				continue;
			}
			add(list, ep, 0, 1, 2, ep.norm);
			if(ep.type & POLY_QUAD) {
				add(list, ep, 1, 3, 2, ep.norm2);
			}
		}
		finish(first, nullptr);
		number++;
	}
	for(const auto & entry : cutouts) {
		size_t first = vertices.size();
		vertices.insert(vertices.end(), entry.second.begin(), entry.second.end());
		finish(first, entry.first.first);
	}
	
	findPaintedShares();
	
	bindBuffer(resources().levelBuffer);
	glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(vertices.size() * sizeof(Vertex)), vertices.data(), GL_STATIC_DRAW);
	
	LogInfo << "Shadow geometry: " << vertices.size() / 3 << " triangles in " << g_level.size() << " parts";
}

// --- People and objects ---

u64 hashBytes(u64 hash, const void * data, size_t size) {
	const char * bytes = static_cast<const char *>(data);
	for(size_t i = 0; i + 4 <= size; i += 4) {
		u32 word;
		std::memcpy(&word, bytes + i, 4);
		hash = (hash ^ word) * 0x100000001b3ull;
	}
	return hash;
}

template <typename T>
u64 hashValue(u64 hash, const T & value) {
	return hashBytes(hash, &value, sizeof(value));
}

template <typename Position>
void addObject(std::map<TextureContainer *, std::vector<Vertex>> & parts, const EERIE_3DOBJ & object,
               bool showHidden, MaterialId gore, Position && position) {
	for(const EERIE_FACE & face : object.facelist) {
		if(!face.material || (face.facetype & POLY_TRANS)) {
			continue;
		}
		if((face.facetype & POLY_HIDE) && (!showHidden || face.material == gore)) {
			continue;
		}
		TextureContainer * texture = object.materials[face.material];
		if(!texture) {
			continue;
		}
		std::vector<Vertex> & list = parts[hasHoles(texture) ? texture : nullptr];
		for(size_t i = 0; i < 3; i++) {
			list.push_back({ position(face.vid[i]), Vec2f(face.u[i], face.v[i]) });
		}
	}
}

//! The box around it, for people without raised arms and weapons
void findThing(Caster & caster, const Entity & entity) {
	
	if(caster.vertices.empty()) {
		return;
	}
	
	const float yaw = glm::radians(-entity.angle.getYaw());
	Thing & thing = caster.thing;
	thing.turn = Vec2f(std::cos(yaw), std::sin(yaw));
	Box box;
	Vec3f sum(0.f);
	Vec3f squares(0.f);
	const Vec3f origin = caster.vertices[0].pos;
	for(const Vertex & vertex : caster.vertices) {
		const Vec3f p = vertex.pos - origin;
		const Vec3f turned(p.x * thing.turn.x + p.z * thing.turn.y, p.y, p.z * thing.turn.x - p.x * thing.turn.y);
		box.add(turned);
		sum += turned;
		squares += turned * turned;
	}
	
	thing.half = (box.max - box.min) * 0.5f;
	Vec3f center = (box.max + box.min) * 0.5f;
	if(entity.ioflags & IO_NPC) {
		const float count = float(caster.vertices.size());
		center = sum / count;
		const Vec3f spread = glm::sqrt(glm::max(squares / count - center * center, Vec3f(0.f)));
		thing.half = glm::min(thing.half, spread * 1.7f);
	}
	thing.center = origin + Vec3f(center.x * thing.turn.x - center.z * thing.turn.y, center.y,
	                              center.x * thing.turn.y + center.z * thing.turn.x);
	
}

void updateCaster(Caster & caster, const Entity & entity) {
	
	const EERIE_3DOBJ & object = *entity.obj;
	const bool animated = entity.animlayer[0].cur_anim != nullptr;
	
	TransformInfo place;
	u64 hash = hashValue(0xcbf29ce484222325ull, object.facelist.size());
	if(animated) {
		hash = hashBytes(hash, object.vertexWorldPositions.data(),
		                 object.vertexWorldPositions.size() * sizeof(EERIE_VERTEX));
		for(const EERIE_LINKED & link : object.linked) {
			hash = hashValue(hash, link.obj);
		}
	} else {
		Anglef angle = entity.angle;
		angle.setYaw(MAKEANGLE(270.f - angle.getYaw()));
		place = TransformInfo(entity.pos, toQuaternion(angle), entity.scale);
		hash = hashValue(hashValue(hashValue(hash, place.pos), place.rotation), place.scale);
	}
	if(hash == caster.hash) {
		return;
	}
	caster.hash = hash;
	
	std::map<TextureContainer *, std::vector<Vertex>> parts;
	if(animated) {
		// The head is hidden in first person view but still has a shadow
		bool showHidden = caster.isPlayer;
		addObject(parts, object, showHidden, showHidden ? getGoreMaterial(object) : MaterialId(),
		          [&](VertexId vertex) { return object.vertexWorldPositions[vertex].v; });
		for(const EERIE_LINKED & link : object.linked) {
			if(!link.lgroup || !link.obj || !object.m_skeleton) {
				continue;
			}
			TransformInfo t(object.vertexWorldPositions[link.lidx].v, object.m_skeleton->bones[link.lgroup].anim.quat,
			                link.io ? link.io->scale : 1.f);
			t.pos = t(link.obj->vertexlist[link.obj->origin].v - link.obj->vertexlist[link.lidx2].v);
			addObject(parts, *link.obj, false, { }, [&](VertexId vertex) { return t(link.obj->vertexlist[vertex].v); });
		}
	} else {
		addObject(parts, object, false, { }, [&](VertexId vertex) { return place(object.vertexlist[vertex].v); });
	}
	
	caster.vertices.clear();
	caster.ranges.clear();
	caster.box = Box();
	for(const auto & part : parts) {
		Range & range = caster.ranges.emplace_back();
		range.texture = part.first;
		range.first = GLint(caster.vertices.size());
		range.count = GLsizei(part.second.size());
		caster.vertices.insert(caster.vertices.end(), part.second.begin(), part.second.end());
		for(const Vertex & vertex : part.second) {
			caster.box.add(vertex.pos);
		}
	}
	Vec3f extent = caster.box.max - caster.box.min;
	findThing(caster, entity);
	caster.isSmall = (entity.ioflags & IO_NPC) || std::max(extent.x, std::max(extent.y, extent.z)) < 150.f;
	
}

void updateCasters() {
	
	static size_t frame = 0;
	frame++;
	
	for(const Entity & entity : entities.inScene()) {
		
		if((entity.ioflags & (IO_CAMERA | IO_MARKER)) || !entity.obj || &entity == g_draggedEntity
		   || entity.invisibility > 0.5f) {
			continue;
		}
		const bool isPlayer = (&entity == entities.player());
		if(!isPlayer && !(entity.gameFlags & GFLAG_ISINTREATZONE)) {
			continue;
		}
		
		bool reached = false;
		for(const Slot & slot : g_slots) {
			reached = reached || (slot.lamp.light && closerThan(entity.pos, slot.lamp.pos, slot.range + 300.f));
		}
		if(!reached) {
			continue;
		}
		
		// Animated things are not updated while they are far out of view
		if(entity.animlayer[0].cur_anim) {
			const EERIE_3DOBJ & object = *entity.obj;
			if(object.vertexWorldPositions.empty()
			   || fartherThan(object.vertexWorldPositions[object.origin].v, entity.pos, 300.f)) {
				continue;
			}
		}
		
		Caster & caster = g_casters[&entity];
		caster.isPlayer = isPlayer;
		caster.seen = frame;
		updateCaster(caster, entity);
		
	}
	
	for(auto i = g_casters.begin(); i != g_casters.end(); ) {
		i = (i->second.seen == frame) ? std::next(i) : g_casters.erase(i);
	}
	
}

// --- Choosing lamps ---

struct Candidate {
	const EERIE_LIGHT * light;
	bool baked;
	bool visible;
	float score;
};

/*!
 * Find out which lights matter in the picture: how much do they add to surfaces that can be seen or are near?
 * Only looks at a few surfaces per frame, the result is a moving average.
 */
void rateLights(const std::vector<Candidate> & lights) {
	
	static size_t next = 0;
	static Vec3f lastPos = Vec3f(0.f);
	
	if(!g_rooms) {
		return;
	}
	size_t total = 0;
	for(RoomHandle room : g_rooms->visibleRooms) {
		total += g_rooms->rooms[room].epdata.size();
	}
	if(!total) {
		return;
	}
	
	size_t samples = 96;
	if(g_scores.empty() || fartherThan(lastPos, g_camera->m_pos, 500.f)) {
		g_scores.clear();
		samples = 1500;
	}
	lastPos = g_camera->m_pos;
	for(auto & entry : g_scores) {
		entry.second *= 0.96f;
	}
	
	for(size_t i = 0; i < samples; i++) {
		
		next += 7919;
		size_t index = next % total;
		const EERIEPOLY * ep = nullptr;
		for(RoomHandle room : g_rooms->visibleRooms) {
			const std::vector<EP_DATA> & list = g_rooms->rooms[room].epdata;
			if(index < list.size()) {
				ep = &g_tiles->get(list[index].tile).polygons()[size_t(list[index].idx)];
				break;
			}
			index -= list.size();
		}
		if(!ep || (ep->type & (POLY_TRANS | POLY_IGNORE | POLY_NODRAW | POLY_HIDE | POLY_WATER | POLY_LAVA))) {
			continue;
		}
		
		Vec3f view = ep->center - g_camera->m_pos;
		float distance2 = glm::dot(view, view);
		float weight = std::min(10000.f / (distance2 + 10000.f), 0.5f);
		if(glm::dot(ep->norm, view) > 0.f || !isSphereOnScreen(ep->center, 50.f)) {
			if(distance2 > 700.f * 700.f) {
				continue;
			}
			weight *= 0.2f;
		}
		
		for(const Candidate & candidate : lights) {
			const EERIE_LIGHT & light = *candidate.light;
			Vec3f to = light.pos - ep->center;
			float distance = glm::length(to);
			if(distance >= light.fallend) {
				continue;
			}
			float angle = glm::dot(to, ep->norm) / std::max(distance, 1.f);
			if(angle > 0.f) {
				float fade = std::min((light.fallend - distance) / (light.fallend - light.fallstart), 1.f);
				float color = (light.rgb.r + light.rgb.g + light.rgb.b) * light.intensity;
				g_scores[&light] += weight * angle * fade * color * (candidate.baked ? 1.f : 0.5f);
			}
		}
		
	}
	
}

void chooseLamps() {
	
	static std::vector<Candidate> candidates;
	candidates.clear();
	
	auto add = [](const EERIE_LIGHT & light, bool baked) {
		if(light.fallend < 60.f || light.fallend <= light.fallstart
		   || fartherThan(light.pos, g_camera->m_pos, light.fallend + 0.5f * g_camera->cdepth)) {
			return;
		}
		candidates.push_back({ &light, baked, isSphereOnScreen(light.pos, light.fallend), 0.f });
	};
	for(const EERIE_LIGHT & light : g_staticLights) {
		// Lights that can be put out are not painted in but have a dynamic light while they burn
		if(!(light.extras & EXTRAS_SEMIDYNAMIC)) {
			add(light, true);
		}
	}
	for(size_t i = 0; i < g_culledDynamicLightsCount; i++) {
		add(*g_culledDynamicLights[i], false);
	}
	
	rateLights(candidates);
	float best = 0.f;
	for(Candidate & candidate : candidates) {
		auto score = g_scores.find(candidate.light);
		// Shadows are most obvious if you can see the flame
		candidate.score = (score == g_scores.end()) ? 0.f : score->second * (candidate.baked ? 1.f : 1.5f);
		best = std::max(best, candidate.score);
	}
	for(Candidate & candidate : candidates) {
		if(isCarriedTorch(candidate.light) && candidate.light->fallend > 400.f) {
			candidate.score = 1e30f; // always has a shadow
		}
	}
	
	// Do not switch back and forth between equally important lamps
	for(Candidate & candidate : candidates) {
		for(const Slot & slot : g_slots) {
			if(slot.lamp.light == candidate.light && slot.wanted) {
				candidate.score *= 1.6f;
			}
		}
	}
	size_t useful = size_t(std::count_if(candidates.begin(), candidates.end(), [&](const Candidate & candidate) {
		return candidate.score > best * 0.01f;
	}));
	size_t count = std::min(useful, size_t(g_settings.lights));
	std::partial_sort(candidates.begin(), candidates.begin() + std::ptrdiff_t(count), candidates.end(),
	                  [](const Candidate & a, const Candidate & b) { return a.score > b.score; });
	
	float step = std::min((g_platformTime.lastFrameDuration() / 1s) / FadeTime, 0.2f);
	
	auto find = [&](const EERIE_LIGHT * light) {
		return std::find_if(candidates.begin(), candidates.end(), [&](const Candidate & c) { return c.light == light; });
	};
	for(Slot & slot : g_slots) {
		if(!slot.lamp.light) {
			continue;
		}
		auto candidate = find(slot.lamp.light);
		slot.wanted = candidate != candidates.end() && size_t(candidate - candidates.begin()) < count;
		g_statistics.fades += (!slot.wanted && candidate != candidates.end() && candidate->visible) ? 1 : 0;
		slot.lamp.weight = glm::clamp(slot.lamp.weight + (slot.wanted ? step : -step), 0.f, 1.f);
		if(!slot.wanted && (candidate == candidates.end() || !candidate->visible || slot.lamp.weight <= 0.f)) {
			g_statistics.swaps++;
			slot = Slot();
		}
	}
	for(size_t i = 0; i < count; i++) {
		const Candidate & candidate = candidates[i];
		Slot * free = nullptr;
		bool known = false;
		for(int k = 0; k < g_settings.lights; k++) {
			Slot & slot = g_slots[size_t(k)];
			known = known || slot.lamp.light == candidate.light;
			if(!slot.lamp.light && !free) {
				free = &slot;
			}
		}
		if(!known && !free && isCarriedTorch(candidate.light)) {
			free = &*std::min_element(g_slots.begin(), g_slots.begin() + g_settings.lights,
				[](const Slot & a, const Slot & b) { return a.lamp.weight < b.lamp.weight; });
		}
		if(known || !free) {
			continue;
		}
		*free = Slot();
		free->lamp.light = candidate.light;
		free->lamp.baked = candidate.baked;
		free->wanted = true;
		// No need to fade in if nobody has seen this light yet
		bool seen = std::find(g_onScreen.begin(), g_onScreen.end(), candidate.light) != g_onScreen.end();
		free->lamp.weight = seen ? 0.f : 1.f;
	}
	
	g_onScreen.clear();
	for(const Candidate & candidate : candidates) {
		if(candidate.visible) {
			g_onScreen.push_back(candidate.light);
		}
	}
	
	// All shadows of swaying flames would be too much for one frame: the closest flame always, the others in turns
	const Slot * closest = nullptr;
	std::array<const Slot *, MaxLamps> others;
	size_t otherCount = 0;
	for(const Slot & slot : g_slots) {
		if(slot.lamp.light && !slot.lamp.baked && !isCarriedTorch(slot.lamp.light)) {
			if(!closest || glm::distance(slot.lamp.light->pos, g_camera->m_pos)
			               < glm::distance(closest->lamp.light->pos, g_camera->m_pos)) {
				closest = &slot;
			}
			others[otherCount++] = &slot;
		}
	}
	static size_t turn = 0;
	const Slot * next = otherCount ? others[++turn % otherCount] : nullptr;
	
	for(Slot & slot : g_slots) {
		if(!slot.lamp.light) {
			continue;
		}
		const EERIE_LIGHT & light = *slot.lamp.light;
		Vec3f pos = shine(light).pos;
		if(&slot != closest && &slot != next && slot.levelDrawn && !isCarriedTorch(&light)
		   && glm::distance(pos, slot.lamp.pos) < 2.f * SwayLimit) {
			pos = slot.lamp.pos;
		}
		if(pos != slot.lamp.pos || light.fallend > slot.range || light.fallend < slot.range * 0.5f) {
			if(light.fallend > slot.range || light.fallend < slot.range * 0.5f) {
				slot.range = light.fallend * 1.2f;
			}
			slot.lamp.pos = pos;
			slot.levelDrawn = false;
		}
	}
	
}

// --- Flames ---

//! What makes a flame different from the others: when, how fast and how much it moves
struct Temper {
	float time;
	float strength; //!< of the draft at this moment, 0.35 to 1: calm for a while, then a gust
};

Temper flameTemper(const Vec3f & seed) {
	float a = glm::fract(std::sin(seed.x * 0.129f + seed.z * 0.783f) * 437.58f);
	float b = glm::fract(std::sin(seed.x * 0.417f - seed.z * 0.291f + seed.y * 0.173f) * 219.17f);
	float t = float(toMsi(g_gameTime.now()) % 1000000) * 0.001f;
	float draft = 0.5f + 0.3f * std::sin(t * (0.41f + 0.2f * b) + a * 6.28f) + 0.2f * std::sin(t * 1.13f + b * 6.28f);
	return { t * (0.8f + 0.4f * a) + b * 100.f, 0.35f + 0.65f * draft * draft * (0.7f + 0.3f * b) };
}

/*!
 * How flames live: how much their light moves, how much they sway, and how much of it is as in real fire (0 to 1).
 * The middle of three strengths that were compared, and the natural rhythm.
 * ARX_TEST_FLICKER=light,sway,real changes them for comparisons.
 */
Vec3f flameLife() {
	static const Vec3f life = [] {
		Vec3f value(2.f, 1.5f, 1.f);
		if(const char * test = std::getenv("ARX_TEST_FLICKER")) {
			std::sscanf(test, "%f,%f,%f", &value.x, &value.y, &value.z);
		}
		return value;
	}();
	return life;
}

/*!
 * Slow and fast waves that never repeat visibly, -1 to 1.
 *
 * Real flames puff: about 1.5 / sqrt(width in meters) times a second, 5 for a torch 9 cm wide, and the faster a
 * change is the weaker it is. Most of what one sees is the slow leaning in the draft.
 */
float flameNoise(const Vec3f & seed) {
	Temper temper = flameTemper(seed);
	float t = temper.time;
	float calm = 0.45f * std::sin(t * 5.3f) + 0.3f * std::sin(t * 9.1f + 1.7f) + 0.25f * std::sin(t * 17.7f + 0.6f);
	// the puffs are never quite as fast or as strong as the ones before
	float puff = std::sin(t * 31.4f + 2.2f * std::sin(t * 1.9f) + 1.1f * std::sin(t * 4.3f + 0.8f)) * (0.65f + 0.35f * std::sin(t * 2.6f + 1.2f));
	float real = 0.46f * std::sin(t * 2.9f) + 0.27f * std::sin(t * 6.7f + 1.7f) + 0.12f * std::sin(t * 14.9f + 0.6f) + 0.15f * puff;
	return (calm + (real - calm) * flameLife().z) * (0.5f + 0.5f * temper.strength);
}

//! A flame leans to and fro by a few centimeters, all shadows around it move along
Vec3f flameSway(const Vec3f & seed) {
	static const bool still = std::getenv("ARX_FLAMES") && std::string_view(std::getenv("ARX_FLAMES")) == "still";
	if(still) {
		return Vec3f(0.f);
	}
	Temper temper = flameTemper(seed);
	float t = temper.time;
	return Vec3f(0.6f * std::sin(t * 3.1f) + 0.4f * std::sin(t * 7.3f + 0.9f),
	             0.5f * std::sin(t * 4.7f + 2.1f),
	             0.6f * std::sin(t * 2.7f + 1.3f) + 0.4f * std::sin(t * 6.1f + 2.9f)) * (SwayLimit * temper.strength * flameLife().y);
}

/*!
 * The original picks a new random color for each frame, separately for red, green and blue.
 * Keep the average color and let only the brightness change, smoothly.
 */
void updateFlames() {
	
	g_flames.clear();
	for(const EERIE_LIGHT & light : g_staticLights) {
		if(!(light.extras & EXTRAS_SEMIDYNAMIC) || !light.m_ignitionStatus) {
			continue;
		}
		if(const EERIE_LIGHT * dynamicLight = lightHandleGet(light.m_ignitionLightHandle)) {
			const Color3f & flicker = light.ex_flicker;
			float amount = glm::clamp(std::max(flicker.r, std::max(flicker.g, flicker.b)) * 0.4f, 0.12f, 0.24f);
			Color3f color = componentwise_max(light.rgb - light.rgb * flicker * 0.25f, Color3f::black);
			float change = amount * flameLife().x * flameNoise(light.pos);
			color = color * std::max(1.f + change, 0.3f);
			// a flame that sinks is less hot: a little redder
			color.g *= 1.f + 0.2f * change * flameLife().z;
			color.b *= 1.f + 0.5f * change * flameLife().z;
			g_flames.emplace(dynamicLight, Shine{ light.pos + flameSway(light.pos), color, light.fallstart, light.fallend });
		}
	}
	
	// See ManageTorch()
	const EERIE_LIGHT * torch = lightHandleGet(torchLightHandle);
	if(torch && torch->m_exists && torch->fallstart >= 280.f && torch->fallstart <= 300.f) {
		
		// In the left hand, y points down. It follows a quick turn a little later and stays out of walls.
		static Vec3f hand = Vec3f(0.f);
		Vec3f right = Vec3f(g_preparedCamera.m_viewToWorld[0]);
		Vec3f target = glm::normalize(Vec3f(right.x, 0.f, right.z) + Vec3f(1e-6f, 0.f, 0.f)) * -42.f;
		target.y = 22.f;
		if(RaycastResult wall = raycastScene(torch->pos, torch->pos + target * 1.35f, POLY_TRANS | POLY_WATER)) {
			target *= glm::clamp(glm::distance(wall.pos, torch->pos) / glm::length(target * 1.35f), 0.1f, 1.f);
		}
		float follow = 1.f - std::exp(-(g_platformTime.lastFrameDuration() / 1s) / 0.1f);
		hand = (hand == Vec3f(0.f)) ? target : hand + (target - hand) * follow;
		
		Color3f color = player.m_torchColor - Color3f::gray(0.07f + 0.10f * flameLife().x * flameNoise(Vec3f(0.f)));
		g_flames.emplace(torch, Shine{ torch->pos + hand + flameSway(Vec3f(0.f)) * 0.45f, color, 290.f, 570.f });
	}
	
}

// --- Drawing ---

//! Axes of a cube face, the last one is the direction it looks in
void faceAxes(int face, int & u, int & v, int & w, float & sign) {
	w = face / 2;
	u = (w == 0) ? 2 : 0;
	v = (w == 1) ? 2 : 1;
	sign = (face % 2) ? -1.f : 1.f;
}

Vec2f depthRange(float range) {
	return Vec2f(range / (range - NearPlane), -range * NearPlane / (range - NearPlane));
}

bool faceSees(int face, const Slot & slot, const Box & box) {
	if(!box.reaches(slot.lamp.pos, slot.range)) {
		return false;
	}
	int u, v, w;
	float sign;
	faceAxes(face, u, v, w, sign);
	Vec3f min = box.min - slot.lamp.pos;
	Vec3f max = box.max - slot.lamp.pos;
	float depth = (sign > 0.f) ? max[w] : -min[w];
	auto nearest = [&](int axis) { return std::max(0.f, std::max(min[axis], -max[axis])); };
	return depth > 0.f && nearest(u) * FaceScale <= depth && nearest(v) * FaceScale <= depth;
}

class Batch {
	
	std::vector<GLint> m_first;
	std::vector<GLsizei> m_count;
	TextureContainer * m_texture = nullptr;
	
public:
	
	void add(const Range & range, GLint offset) {
		if(range.texture != m_texture) {
			flush();
			m_texture = range.texture;
		}
		GLint first = range.first + offset;
		if(!m_first.empty() && m_first.back() + m_count.back() == first) {
			m_count.back() += range.count;
		} else {
			m_first.push_back(first);
			m_count.push_back(range.count);
		}
	}
	
	void flush() {
		if(!m_first.empty()) {
			glUniform1i(resources().cutout, m_texture ? 1 : 0);
			if(m_texture) {
				glBindTexture(GL_TEXTURE_2D, static_cast<GLTexture *>(m_texture->m_pTexture)->id());
			}
			glMultiDrawArrays(GL_TRIANGLES, m_first.data(), m_count.data(), GLsizei(m_first.size()));
			g_statistics.draws++;
		}
		m_first.clear();
		m_count.clear();
		m_texture = nullptr;
	}
	
};

void setFace(const Slot & slot, int row, int face) {
	
	int u, v, w;
	float sign;
	faceAxes(face, u, v, w, sign);
	const Vec2f depth = depthRange(slot.range) * 2.f;
	
	glm::mat4x4 matrix(0.f);
	matrix[u][0] = FaceScale;
	matrix[v][1] = FaceScale;
	matrix[w][2] = sign * (depth.x - 1.f);
	matrix[w][3] = sign;
	const Vec3f & pos = slot.lamp.pos;
	matrix[3][0] = -pos[u] * FaceScale;
	matrix[3][1] = -pos[v] * FaceScale;
	matrix[3][2] = -pos[w] * sign * (depth.x - 1.f) + depth.y;
	matrix[3][3] = -pos[w] * sign;
	glUniformMatrix4fv(resources().toClip, 1, GL_FALSE, &matrix[0][0]);
	
	const int size = resources().size;
	glViewport(face * size, row * size, size, size);
	glScissor(face * size, row * size, size, size);
	
	// Half of the faces are mirrored
	glFrontFace((face == 0 || face == 2 || face == 5) ? GL_CCW : GL_CW);
	
}

void drawMaps() {
	
	const Resources & r = resources();
	static Batch batch;
	
	// What has to be drawn?
	struct Job {
		int row;
		int face;
		bool level;
	};
	static std::vector<Job> jobs;
	jobs.clear();
	auto throwsShadow = [](const Caster & caster, const Slot & slot) {
		if(isCarriedTorch(slot.lamp.light) && caster.isPlayer) {
			return false; // the light is held in front of the body
		}
		return !(caster.isSmall && caster.box.contains(slot.lamp.pos, 12.f)); // candle holders and the like
	};
	for(int row = 0; row < r.rows; row++) {
		Slot & slot = g_slots[size_t(row)];
		if(!slot.lamp.light) {
			continue;
		}
		for(int face = 0; face < 6; face++) {
			u64 hash = 1;
			for(const auto & entry : g_casters) {
				if(faceSees(face, slot, entry.second.box) && throwsShadow(entry.second, slot)) {
					hash += entry.second.hash * 0x9e3779b97f4a7c15ull; // the order does not matter
				}
			}
			slot.things = (hash != 1) ? (slot.things | (1 << face)) : (slot.things & ~(1 << face));
			if(!slot.levelDrawn || slot.drawn[size_t(face)] != hash) {
				slot.drawn[size_t(face)] = hash;
				jobs.push_back({ row, face, !slot.levelDrawn });
			}
		}
		slot.levelDrawn = true;
	}
	if(jobs.empty()) {
		return;
	}
	g_statistics.faces += jobs.size();
	
	static std::vector<Vertex> things;
	things.clear();
	for(auto & entry : g_casters) {
		entry.second.offset = GLint(things.size());
		things.insert(things.end(), entry.second.vertices.begin(), entry.second.vertices.end());
	}
	
	glPushAttrib(GL_ENABLE_BIT | GL_DEPTH_BUFFER_BIT | GL_COLOR_BUFFER_BIT | GL_VIEWPORT_BIT | GL_POLYGON_BIT
	             | GL_SCISSOR_BIT);
	glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
	glDepthMask(GL_TRUE);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LEQUAL);
	glClearDepth(1.0);
	glEnable(GL_SCISSOR_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_ALPHA_TEST);
	glDisable(GL_FOG);
	glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
	glEnable(GL_POLYGON_OFFSET_FILL);
	glPolygonOffset(1.5f, 2.f);
	glCullFace(GL_BACK);
	glUseProgram(r.program);
	glActiveTexture(GL_TEXTURE0 + CutoutUnit);
	
	// The level, only the side of a wall that can be seen throws a shadow: lamps inside of walls still work
	glBindFramebuffer(GL_FRAMEBUFFER, r.levelFramebuffer);
	glBindVertexArray(r.levelArray);
	glEnable(GL_CULL_FACE);
	for(const Job & job : jobs) {
		// Painted light already has the soft darkness of corners and walls
		if(job.level && !g_slots[size_t(job.row)].lamp.baked) {
			const Slot & slot = g_slots[size_t(job.row)];
			setFace(slot, job.row, job.face);
			glClear(GL_DEPTH_BUFFER_BIT);
			for(const Range & range : g_level) {
				if(faceSees(job.face, slot, range.box)) {
					batch.add(range, 0);
				}
			}
			batch.flush();
		}
	}
	glDisable(GL_CULL_FACE);
	
	// People and objects
	glBindFramebuffer(GL_FRAMEBUFFER, r.framebuffer);
	glBindVertexArray(r.thingArray);
	bindBuffer(r.thingBuffer);
	glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(things.size() * sizeof(Vertex)), things.data(), GL_STREAM_DRAW);
	for(const Job & job : jobs) {
		const Slot & slot = g_slots[size_t(job.row)];
		setFace(slot, job.row, job.face);
		glClear(GL_DEPTH_BUFFER_BIT);
		for(const auto & entry : g_casters) {
			const Caster & caster = entry.second;
			if(faceSees(job.face, slot, caster.box) && throwsShadow(caster, slot)) {
				for(const Range & range : caster.ranges) {
					batch.add(range, caster.offset);
				}
			}
		}
		batch.flush();
	}
	
	glBindVertexArray(0);
	glActiveTexture(GL_TEXTURE0);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glUseProgram(0);
	glPopAttrib();
	
}

bool readEnvironment() {
	const char * value = std::getenv("ARX_SHADOWS");
	if(const char * text = std::getenv("ARX_SHADOW_PARAMS")) {
		ShadowSettings settings;
		if(std::sscanf(text, "%d,%d,%d", &settings.lights, &settings.size, &settings.samples) == 3) {
			setSettings(settings);
		}
	}
	return !(value && std::string_view(value) == "off");
}

std::string toText(const Vec3f & v) {
	return std::to_string(int(v.x)) + "," + std::to_string(int(v.y)) + "," + std::to_string(int(v.z));
}

} // anonymous namespace

void setSettings(const ShadowSettings & settings) {
	g_settings.lights = glm::clamp(settings.lights, 0, int(MaxLamps));
	g_settings.size = glm::clamp(settings.size, 64, 2048);
	g_settings.samples = glm::clamp(settings.samples, 1, 64);
	g_settingsChanged = true;
}

const ShadowSettings & settings() {
	return g_settings;
}

void levelChanged() {
	g_levelChanged = true;
	g_slots.fill(Slot());
	g_lamps.clear();
	g_onScreen.clear();
	g_casters.clear();
	g_scores.clear();
	g_flames.clear();
}

void update() {
	
	static const bool allowed = readEnvironment();
	
	// The quality can be changed in the menu at any time, ARX_SHADOW_PARAMS wins for tests
	static const bool fixed = std::getenv("ARX_SHADOW_PARAMS") != nullptr;
	static const RemasterQuality * applied = nullptr;
	const RemasterQuality & quality = remasterQuality();
	if(!fixed && applied != &quality) {
		applied = &quality;
		setSettings({ quality.shadowLights, quality.shadowSize, quality.shadowSamples });
	}
	
	g_lamps.clear();
	if(postprocess::splitPosition() < 1.f) {
		updateFlames();
	}
	if(!allowed || g_settings.lights <= 0 || postprocess::splitPosition() >= 1.f || player.m_improve
	   || !g_tiles || !resources().program || !resources().prepare()) {
		// Things may be destroyed before the next look at them
		g_casters.clear();
		if(g_settingsChanged && g_settings.lights <= 0 && resources().program) {
			resources().release();
		}
		return;
	}
	
	if(g_levelChanged) {
		loadLevel();
		g_levelChanged = false;
	}
	
	chooseLamps();
	updateCasters();
	drawMaps();
	
	for(int i = 0; i < g_settings.lights; i++) {
		g_lamps.push_back(g_slots[size_t(i)].lamp);
		g_statistics.lamps += g_lamps.back().light ? 1 : 0;
	}
	
	static const bool test = std::getenv("ARX_SHADOWS") && std::string_view(std::getenv("ARX_SHADOWS")) == "show";
	if(++g_statistics.frames == 60 || (test && g_statistics.frames % 60 == 0)) {
		LogInfo << "Shadows, average of 60 frames: " << float(g_statistics.lamps) / 60.f << " lamps, "
		        << float(g_statistics.faces) / 60.f << " cube faces, " << float(g_statistics.draws) / 60.f << " draws, "
		        << g_casters.size() << " things, " << g_statistics.swaps << " lamps replaced, "
		        << float(g_statistics.fades) / 60.f << " fading out";
		if(test) {
			LogInfo << "Player at " << toText(player.pos);
			for(const Lamp & lamp : g_lamps) {
				if(lamp.light) {
					LogInfo << (lamp.baked ? "Painted lamp " : "Flame ") << toText(lamp.pos) << " reach " << lamp.light->fallend
					        << " strength " << lamp.light->intensity << " color "
					        << toText(Vec3f(lamp.light->rgb.r, lamp.light->rgb.g, lamp.light->rgb.b) * 100.f);
				}
			}
			for(const auto & entry : g_casters) {
				Vec3f size = entry.second.box.max - entry.second.box.min;
				if(size.x + size.y + size.z > 100.f) {
					LogInfo << "Thing " << entry.first->idString() << " " << toText(entry.second.box.min) << " size "
					        << toText(size);
				}
			}
		}
		g_statistics.faces = g_statistics.draws = g_statistics.lamps = g_statistics.swaps = g_statistics.fades = 0;
	}
	
}

const std::vector<Lamp> & lamps() {
	return g_lamps;
}

std::vector<std::pair<const Entity *, Thing>> things() {
	std::vector<std::pair<const Entity *, Thing>> result;
	for(const auto & entry : g_casters) {
		if(!entry.second.vertices.empty()) {
			result.emplace_back(entry.first, entry.second.thing);
		}
	}
	return result;
}

Shine shine(const EERIE_LIGHT & light) {
	auto flame = g_flames.find(&light);
	return (flame != g_flames.end()) ? flame->second : Shine{ light.pos, light.rgb, light.fallstart, light.fallend };
}

void Uniforms::locate(GLuint program) {
	m_place = glGetUniformLocation(program, "lampPlace");
	m_range = glGetUniformLocation(program, "lampRange");
	m_grid = glGetUniformLocation(program, "shadowGrid");
	m_taps = glGetUniformLocation(program, "shadowTaps");
	m_things = glGetUniformLocation(program, "lampThings");
	glUniform1i(glGetUniformLocation(program, "thingMap"), MapUnit);
	glUniform1i(glGetUniformLocation(program, "thingDepth"), DepthUnit);
	glUniform1i(glGetUniformLocation(program, "levelMap"), LevelMapUnit);
	glUniform1i(glGetUniformLocation(program, "levelDepth"), LevelDepthUnit);
}

void Uniforms::set() const {
	
	if(g_lamps.empty()) {
		return;
	}
	
	std::array<Vec4f, MaxLamps> place;
	std::array<Vec3f, MaxLamps> range;
	std::array<GLint, MaxLamps> things;
	for(size_t i = 0; i < g_lamps.size(); i++) {
		place[i] = Vec4f(g_lamps[i].pos, g_lamps[i].weight);
		things[i] = g_slots[i].things;
		float reach = 0.f;
		if(g_lamps[i].light && !g_lamps[i].baked) {
			reach = shine(*g_lamps[i].light).fallend;
		}
		range[i] = Vec3f(g_lamps[i].light ? depthRange(g_slots[i].range) : Vec2f(1.f, -1.f), reach);
	}
	glUniform4fv(m_place, GLsizei(g_lamps.size()), &place[0].x);
	glUniform3fv(m_range, GLsizei(g_lamps.size()), &range[0].x);
	glUniform4f(m_grid, 1.f / float(resources().rows), FaceScale, float(resources().size), FlameSize);
	glUniform1i(m_taps, g_settings.samples);
	glUniform1iv(m_things, GLsizei(g_lamps.size()), things.data());
	
}

} // namespace shadowmap
