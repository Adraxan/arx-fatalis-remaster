/*
 * Arx remaster: light from flames that comes back from the walls.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#include "graphics/opengl/BounceLight.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <limits>
#include <map>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "core/Core.h"
#include "core/GameTime.h"
#include "game/Camera.h"
#include "game/Entity.h"
#include "game/EntityManager.h"
#include "graphics/FpsTest.h"
#include "graphics/GraphicsTypes.h"
#include "graphics/Math.h"
#include "graphics/RemasterQuality.h"
#include "graphics/VertexBuffer.h"
#include "graphics/data/CornerStones.h"
#include "graphics/data/TextureContainer.h"
#include "graphics/opengl/GLTexture.h"
#include "graphics/opengl/GLVertexBuffer.h"
#include "graphics/opengl/PostProcess.h"
#include "graphics/opengl/ShadowMap.h"
#include "io/log/Logger.h"
#include "platform/Time.h"
#include "scene/Light.h"
#include "scene/Rooms.h"
#include "scene/Tiles.h"

namespace bouncelight {

const char * const vertexSource = R"(
attribute vec4 bounceFirst;  // rgb: light, w: number of the flame
attribute vec4 bounceSecond;
attribute vec4 bounceFirstWay; // xyz: where it comes from
attribute vec4 bounceSecondWay;
uniform float flames[128];
vec3 bounceLight(out vec3 way) {
	vec3 first = bounceFirst.rgb * flames[int(bounceFirst.w * 255.0 + 0.5)];
	vec3 second = bounceSecond.rgb * flames[int(bounceSecond.w * 255.0 + 0.5)];
	way = bounceFirstWay.xyz * dot(first, vec3(1.0 / 3.0)) + bounceSecondWay.xyz * dot(second, vec3(1.0 / 3.0));
	return first + second;
}
)";

const char * const shareSource = R"(
float bounceShare(float bounce, float light) {
	// The light painted into the level already holds some of it: never add it twice
	float share = 1.0 - smoothstep(0.12, 0.75, light);
	// Faint light far away from the flame fades out sooner, and what was almost black stays dark.
	// Right next to the flame there is a limit.
	share *= min(1.0, 0.32 / bounce);
	return share * bounce / (bounce + 0.07) * mix(0.5, 1.0, smoothstep(0.05, 0.22, light));
}
)";

const char * const thingsSource = R"(
uniform int thingCount;
uniform vec4 thingPlace[12]; // w: how much it counts
uniform vec4 thingHalf[12];  // w: average size
uniform vec4 thingTurn[12];  // xy: cosine and sine, z: square of the distance where it ends, w: radius
float bounceOpen(vec3 position, vec3 way) {
	float total = 1.0;
	float even = length(way);
	if(even < 1e-4) {
		return total;
	}
	vec3 dir = way / even;
	for(int i = 0; i < thingCount; i++) {
		vec3 to = thingPlace[i].xyz - position;
		vec4 turn = thingTurn[i];
		if(dot(to, to) > turn.z) {
			continue;
		}
		// Look at the place where the way to the lit wall comes closest to it, the farther away the wider
		float t = max(dot(to, dir), 0.0);
		float wide = 8.0 + 0.7 * t;
		vec3 past = dir * t - to;
		if(dot(past, past) > (turn.w + wide) * (turn.w + wide)) {
			continue;
		}
		// Seen from the thing, its box is straight
		vec3 half_ = thingHalf[i].xyz;
		vec3 p = -vec3(to.x * turn.x + to.z * turn.y, to.y, to.z * turn.x - to.x * turn.y);
		vec3 q = vec3(past.x * turn.x + past.z * turn.y, past.y, past.z * turn.x - past.x * turn.y);
		float away = length(max(abs(p) - half_, 0.0));
		float hit = 1.0 - smoothstep(0.0, wide, length(max(abs(q) - half_, 0.0)));
		float near = max(1.0 - away / (4.0 * thingHalf[i].w), 0.0);
		total *= 1.0 - thingPlace[i].w * hit * near;
	}
	return mix(1.0, total, 0.95);
}
)";

namespace {

constexpr GLuint FirstAttribute = 1; // these do not overlap any built-in attribute, 7 is used for lava
constexpr GLuint SecondAttribute = 6;
constexpr GLuint FirstWayAttribute = 9; // texture coordinates 1 and 2, the level has only one
constexpr GLuint SecondWayAttribute = 10;
constexpr int TextureUnit = 13; // only used for a moment, the wall light sets its own before drawing

constexpr int Rays = 384; // from each flame
constexpr float PatchSize = 130.f; // walls hit by rays are put together in pieces of this size
constexpr size_t MaxPatches = 24; // per flame, the strongest
constexpr float Skin = 8.f; // whatever is this close to the ends of a ray does not block it
constexpr float CellSize = 100.f; // for characters and objects
constexpr float Strength = 4.f; // 1 is what the flame's own light would give, too faint to be seen
constexpr float Colorfulness = 0.75f; // keeps the average color of the picture as it is
constexpr float Limit = 0.25f; // brightest value that can be stored

const PolyType NotInTheWay = POLY_TRANS | POLY_WATER | POLY_LAVA | POLY_IGNORE | POLY_NODRAW | POLY_HIDE;

// --- Rays through the level, usable from several threads ---

struct Triangle {
	Vec3f a;
	Vec3f ab;
	Vec3f ac;
	Vec3f normal; //!< towards the side that can be seen
	const TextureContainer * texture;
	bool doubleSided;
};

struct Hit {
	float distance;
	const Triangle * triangle = nullptr;
};

class Walls {
	
	struct Node {
		Vec3f min;
		Vec3f max;
		u32 first; //!< first triangle, or second child, the first one is the next node
		u32 count; //!< 0 if there are children
	};
	
	std::vector<Triangle> m_triangles;
	std::vector<Node> m_nodes;
	
	void split(size_t first, size_t last) {
		
		const size_t index = m_nodes.size();
		m_nodes.push_back({ Vec3f(std::numeric_limits<float>::max()), Vec3f(std::numeric_limits<float>::lowest()),
		                    u32(first), u32(last - first) });
		Vec3f low = m_nodes[index].min;
		Vec3f high = m_nodes[index].max;
		for(size_t i = first; i < last; i++) {
			const Triangle & t = m_triangles[i];
			const Vec3f b = t.a + t.ab;
			const Vec3f c = t.a + t.ac;
			m_nodes[index].min = glm::min(m_nodes[index].min, glm::min(t.a, glm::min(b, c)));
			m_nodes[index].max = glm::max(m_nodes[index].max, glm::max(t.a, glm::max(b, c)));
			low = glm::min(low, t.a + (t.ab + t.ac) / 3.f);
			high = glm::max(high, t.a + (t.ab + t.ac) / 3.f);
		}
		if(last - first <= 4) {
			return;
		}
		
		const Vec3f size = high - low;
		const int axis = (size.x >= size.y && size.x >= size.z) ? 0 : (size.y >= size.z ? 1 : 2);
		const size_t middle = (first + last) / 2;
		std::nth_element(m_triangles.begin() + std::ptrdiff_t(first), m_triangles.begin() + std::ptrdiff_t(middle),
		                 m_triangles.begin() + std::ptrdiff_t(last), [axis](const Triangle & s, const Triangle & t) {
			return s.a[axis] * 3.f + s.ab[axis] + s.ac[axis] < t.a[axis] * 3.f + t.ab[axis] + t.ac[axis];
		});
		m_nodes[index].count = 0;
		split(first, middle);
		m_nodes[index].first = u32(m_nodes.size());
		split(middle, last);
		
	}
	
public:
	
	void clear() {
		m_triangles = { };
		m_nodes = { };
	}
	
	void load() {
		clear();
		for(auto tile : g_tiles->tiles()) {
			for(const EERIEPOLY & ep : tile.polygons()) {
				// Light passes through bars and grates
				if((ep.type & NotInTheWay) || !ep.tex || !ep.tex->m_pTexture || ep.tex->m_pTexture->hasAlpha()) {
					continue;
				}
				auto add = [&](const Vec3f & a, const Vec3f & b, const Vec3f & c, const Vec3f & normal) {
					m_triangles.push_back({ a, b - a, c - a, normal / std::max(glm::length(normal), 0.01f), ep.tex,
					                        (ep.type & POLY_DOUBLESIDED) != 0 });
				};
				add(ep.v[0].p, ep.v[1].p, ep.v[2].p, ep.norm);
				if(ep.type & POLY_QUAD) {
					add(ep.v[1].p, ep.v[3].p, ep.v[2].p, ep.norm2);
				}
			}
		}
		if(!m_triangles.empty()) {
			split(0, m_triangles.size());
			m_triangles.shrink_to_fit();
			m_nodes.shrink_to_fit();
		}
	}
	
	const std::vector<Triangle> & triangles() const {
		return m_triangles;
	}
	
	size_t memory() const {
		return m_triangles.capacity() * sizeof(Triangle) + m_nodes.capacity() * sizeof(Node);
	}
	
	/*!
	 * \param way must have a length of 1
	 * \param any return the first triangle that is found, not the closest one
	 */
	Hit trace(const Vec3f & start, const Vec3f & way, float from, float to, bool any) const {
		
		Hit hit;
		hit.distance = to;
		if(m_nodes.empty()) {
			return hit;
		}
		
		const Vec3f inverse(1.f / (std::abs(way.x) > 1e-6f ? way.x : 1e-6f),
		                    1.f / (std::abs(way.y) > 1e-6f ? way.y : 1e-6f),
		                    1.f / (std::abs(way.z) > 1e-6f ? way.z : 1e-6f));
		std::array<u32, 64> todo;
		size_t count = 0;
		todo[count++] = 0;
		while(count) {
			const u32 index = todo[--count];
			const Node & node = m_nodes[index];
			const Vec3f s = (node.min - start) * inverse;
			const Vec3f t = (node.max - start) * inverse;
			const Vec3f low = glm::min(s, t);
			const Vec3f high = glm::max(s, t);
			if(std::max(std::max(low.x, low.y), std::max(low.z, from))
			   > std::min(std::min(high.x, high.y), std::min(high.z, hit.distance))) {
				continue;
			}
			if(!node.count) {
				todo[count++] = node.first;
				todo[count++] = index + 1;
				continue;
			}
			for(u32 i = node.first; i < node.first + node.count; i++) {
				const Triangle & triangle = m_triangles[i];
				const Vec3f p = glm::cross(way, triangle.ac);
				const float det = glm::dot(triangle.ab, p);
				if(std::abs(det) < 1e-6f) {
					continue;
				}
				const Vec3f offset = start - triangle.a;
				const float u = glm::dot(offset, p) / det;
				if(u < 0.f || u > 1.f) {
					continue;
				}
				const Vec3f q = glm::cross(offset, triangle.ab);
				const float v = glm::dot(way, q) / det;
				if(v < 0.f || u + v > 1.f) {
					continue;
				}
				const float distance = glm::dot(triangle.ac, q) / det;
				if(distance > from && distance < hit.distance) {
					hit.distance = distance;
					hit.triangle = &triangle;
					if(any) {
						return hit;
					}
				}
			}
		}
		
		return hit;
	}
	
	bool isBlocked(const Vec3f & start, const Vec3f & way, float distance) const {
		return distance > 2.f * Skin && trace(start, way, Skin, distance - Skin, true).triangle;
	}
	
};

// --- Flames and the walls lit by them ---

//! A piece of wall that is lit by a flame
struct Patch {
	Vec3f pos = Vec3f(0.f);
	Vec3f normal = Vec3f(0.f);
	Vec3f color = Vec3f(0.f); //!< what it throws back, multiplied by its area
	float area = 0.f;
};

struct Flame {
	size_t light; //!< in g_staticLights
	Vec3f pos;
	float reach; //!< no light is left at this distance from the flame
	float usual; //!< average brightness when it burns, compared to the color of the light
	std::vector<Patch> patches;
};

//! Light from one flame at one place
struct Share {
	size_t flame = 0;
	Vec3f color = Vec3f(0.f);
	Vec3f direction = Vec3f(0.f); //!< multiplied by the brightness
};

struct Corner {
	std::array<u8, 4> first = { };
	std::array<u8, 4> second = { };
	std::array<s8, 4> firstWay = { };
	std::array<s8, 4> secondWay = { };
};

typedef std::tuple<int, int, int> Cell;

bool g_changed = true;
Walls g_walls;
std::vector<Flame> g_flames;
std::array<float, MaxFlames> g_brightness = { };
bool g_burning = false; //!< any of them
GLuint g_buffer = 0;
std::map<Cell, std::vector<Share>> g_cells; // light for characters and objects, filled where they are

std::string_view mode() {
	static const std::string_view value = [] {
		const char * text = std::getenv("ARX_BOUNCE");
		return std::string_view(text ? text : "");
	}();
	return value;
}

//! See ARX_BOUNCE=compare
bool skipped(int picture) {
	return (mode() == "compare" || (mode() == "show" && picture == 1)) && fpstest::sequenceIndex() == picture;
}

float brightnessOf(const Vec3f & color) {
	return (color.x + color.y + color.z) / 3.f;
}

//! Average color of the textures, read from their smallest version
std::unordered_map<const TextureContainer *, Vec3f> averageColors() {
	std::unordered_map<const TextureContainer *, Vec3f> result;
	glActiveTexture(GL_TEXTURE0 + TextureUnit);
	for(const Triangle & triangle : g_walls.triangles()) {
		auto entry = result.try_emplace(triangle.texture, Vec3f(0.3f));
		const Texture * texture = triangle.texture->m_pTexture;
		if(!entry.second || !texture->hasMipmaps()) {
			continue;
		}
		glBindTexture(GL_TEXTURE_2D, static_cast<const GLTexture *>(texture)->id());
		int size = std::max(texture->getStoredSize().x, texture->getStoredSize().y);
		GLint level = 0;
		while(size > 1) {
			size /= 2;
			level++;
		}
		GLint width = 0;
		glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_WIDTH, &width);
		if(width == 1) {
			std::array<float, 4> color = { };
			glGetTexImage(GL_TEXTURE_2D, level, GL_RGBA, GL_FLOAT, color.data());
			entry.first->second = Vec3f(color[0], color[1], color[2]);
		}
	}
	glBindTexture(GL_TEXTURE_2D, 0);
	glActiveTexture(GL_TEXTURE0);
	return result;
}

template <typename Function>
void inParallel(size_t count, size_t step, Function function) {
	std::atomic<size_t> next(0);
	auto work = [&] {
		for(size_t first = next.fetch_add(step); first < count; first = next.fetch_add(step)) {
			for(size_t i = first; i < std::min(first + step, count); i++) {
				function(i);
			}
		}
	};
	std::vector<std::thread> threads;
	const size_t helpers = std::min<size_t>(std::max(std::thread::hardware_concurrency(), 2u) - 1, 11);
	for(size_t i = 0; i < helpers && i * step < count; i++) {
		threads.emplace_back(work);
	}
	work();
	for(std::thread & thread : threads) {
		thread.join();
	}
}

void findFlames() {
	for(size_t i = 0; i < g_staticLights.size(); i++) {
		const EERIE_LIGHT & light = g_staticLights[i];
		if(!(light.extras & EXTRAS_SEMIDYNAMIC) || light.fallend < 50.f || brightnessOf(Vec3f(light.rgb.r, light.rgb.g, light.rgb.b)) <= 0.f) {
			continue;
		}
		if(g_flames.size() == size_t(MaxFlames)) {
			LogWarning << "Too many flames for light from the walls";
			break;
		}
		Flame & flame = g_flames.emplace_back();
		flame.light = i;
		flame.pos = light.pos;
		flame.reach = glm::clamp(light.fallend * 1.8f, 300.f, 1000.f);
		// See updateFlames() in ShadowMap.cpp
		const Color3f color = componentwise_max(light.rgb - light.rgb * light.ex_flicker * 0.25f, Color3f::black);
		flame.usual = (color.r + color.g + color.b) / (light.rgb.r + light.rgb.g + light.rgb.b);
	}
}

void lightPatches(Flame & flame, const std::unordered_map<const TextureContainer *, Vec3f> & colors) {
	
	const EERIE_LIGHT & light = g_staticLights[flame.light];
	// Same strength as the flame itself has on walls, see WorldLight.cpp
	const Vec3f shine = Vec3f(light.rgb.r, light.rgb.g, light.rgb.b) * (light.intensity * 0.85f * 0.5f);
	
	std::map<std::tuple<int, int, int, int>, Patch> patches;
	for(int i = 0; i < Rays; i++) {
		
		// Even in all directions
		const float y = 1.f - (2.f * float(i) + 1.f) / float(Rays);
		const float turn = float(i) * 2.39996323f;
		const float side = std::sqrt(1.f - y * y);
		const Vec3f way(std::cos(turn) * side, y, std::sin(turn) * side);
		
		const Hit hit = g_walls.trace(flame.pos, way, 0.f, light.fallend, false);
		if(!hit.triangle) {
			continue;
		}
		Vec3f normal = hit.triangle->normal;
		const float facing = -glm::dot(way, normal);
		if(facing < 0.f && !hit.triangle->doubleSided) {
			continue;
		}
		if(facing < 0.f) {
			normal = -normal;
		}
		
		float fade = glm::clamp((light.fallend - hit.distance) / std::max(light.fallend - light.fallstart, 1.f), 0.f, 1.f);
		fade = fade * fade * (3.f - 2.f * fade);
		// The piece of wall a ray stands for: larger if it is farther away or seen from the side, where less light arrives
		const float area = 4.f * glm::pi<float>() / float(Rays) * hit.distance * hit.distance;
		const Vec3f color = shine * colors.at(hit.triangle->texture) * (fade * area);
		const float weight = std::max(brightnessOf(color), 1e-6f);
		
		const Vec3f pos = flame.pos + way * hit.distance;
		const Vec3f cell = glm::floor(pos / PatchSize);
		const Vec3f sides = glm::abs(normal);
		const int axis = (sides.x > sides.y && sides.x > sides.z) ? 0 : (sides.y > sides.z ? 1 : 2);
		Patch & patch = patches[{ int(cell.x), int(cell.y), int(cell.z), axis * 2 + (normal[axis] > 0.f ? 1 : 0) }];
		patch.pos += pos * weight;
		patch.normal += normal * weight;
		patch.color += color;
		patch.area += area / std::max(std::abs(facing), 0.2f);
		
	}
	
	for(auto & entry : patches) {
		Patch & patch = entry.second;
		patch.pos /= std::max(brightnessOf(patch.color), 1e-6f);
		patch.normal /= std::max(glm::length(patch.normal), 1e-6f);
		patch.pos += patch.normal * 4.f;
		flame.patches.push_back(patch);
	}
	std::sort(flame.patches.begin(), flame.patches.end(), [](const Patch & a, const Patch & b) {
		return brightnessOf(a.color) > brightnessOf(b.color);
	});
	if(flame.patches.size() > MaxPatches) {
		// Keep the sum
		float all = 0.f;
		float kept = 0.f;
		for(size_t i = 0; i < flame.patches.size(); i++) {
			all += brightnessOf(flame.patches[i].color);
			kept += (i < MaxPatches) ? brightnessOf(flame.patches[i].color) : 0.f;
		}
		flame.patches.resize(MaxPatches);
		for(Patch & patch : flame.patches) {
			patch.color *= all / std::max(kept, 1e-6f);
		}
	}
	
}

/*!
 * Light from the walls around one flame
 *
 * \param normal of the surface or zero for a point in the air
 */
Share lightFrom(size_t index, const Vec3f & pos, const Vec3f & normal) {
	
	const Flame & flame = g_flames[index];
	Share share;
	share.flame = index;
	const float far = glm::distance(flame.pos, pos) / flame.reach;
	if(far >= 1.f) {
		return share;
	}
	const float window = (1.f - far * far) * (1.f - far * far);
	
	for(const Patch & patch : flame.patches) {
		const Vec3f to = patch.pos - pos;
		const float distance2 = std::max(glm::dot(to, to), 1.f);
		const float distance = std::sqrt(distance2);
		const Vec3f way = to / distance;
		const float leaving = -glm::dot(way, patch.normal);
		const float arriving = (normal == Vec3f(0.f)) ? 0.5f : glm::dot(way, normal);
		if(leaving <= 0.f || arriving <= 0.f) {
			continue;
		}
		const Vec3f color = patch.color * (window * leaving * arriving / (glm::pi<float>() * distance2 + patch.area));
		if(brightnessOf(color) < 0.0002f || g_walls.isBlocked(pos, way, distance)) {
			continue;
		}
		share.color += color;
		share.direction += way * brightnessOf(color);
	}
	
	share.color = glm::mix(Vec3f(brightnessOf(share.color)), share.color, Colorfulness);
	
	return share;
}

std::array<u8, 4> pack(const Share & share) {
	const Vec3f color = glm::clamp(share.color / Limit, 0.f, 1.f) * 255.f + 0.5f;
	return { u8(color.x), u8(color.y), u8(color.z), u8(share.flame) };
}

std::array<s8, 4> packWay(const Share & share) {
	const Vec3f way = share.direction / std::max(brightnessOf(share.color), 1e-6f) * 127.f;
	return { s8(way.x), s8(way.y), s8(way.z), 0 };
}

//! Light for each corner of the level's walls
void lightWalls() {
	
	struct Place {
		Vec3f pos;
		Vec3f normal;
	};
	struct Hash {
		size_t operator()(const std::array<int, 6> & key) const {
			size_t hash = 0;
			for(int value : key) {
				hash = hash * 1000003u ^ size_t(value);
			}
			return hash;
		}
	};
	std::unordered_map<std::array<int, 6>, u32, Hash> known; // most corners belong to several polygons
	std::vector<Place> places;
	std::vector<std::pair<size_t, u32>> uses; // corner in the buffer, place
	
	size_t total = 0;
	for(RoomHandle index : g_rooms->rooms.handles()) {
		Room & room = g_rooms->rooms[index];
		room.bounceStart = -1;
		if(!room.pVertexBuffer) {
			continue;
		}
		const bool near = std::any_of(g_flames.begin(), g_flames.end(), [&](const Flame & flame) {
			return glm::distance(glm::clamp(flame.pos, room.boundsMin, room.boundsMax), flame.pos) < flame.reach;
		});
		if(!near) {
			continue;
		}
		room.bounceStart = int(total);
		for(const EP_DATA & epd : room.epdata) {
			const EERIEPOLY & ep = g_tiles->get(epd.tile).polygons()[size_t(epd.idx)];
			if((ep.type & (POLY_IGNORE | POLY_HIDE | POLY_TRANS | POLY_GLOW)) || !ep.tex) {
				continue;
			}
			const size_t first = total + size_t(ep.tex->m_roomBatches[index].vertexOffset);
			for(size_t k = 0; k < ((ep.type & POLY_QUAD) ? 4u : 3u); k++) {
				const Vec3f & p = ep.v[k].p;
				const Vec3f normal = ep.nrml[k] / std::max(glm::length(ep.nrml[k]), 0.01f);
				auto entry = known.try_emplace({ int(p.x), int(p.y), int(p.z), int(normal.x * 20.f),
				                                 int(normal.y * 20.f), int(normal.z * 20.f) }, u32(places.size()));
				if(entry.second) {
					places.push_back({ p + normal * 6.f, normal });
				}
				uses.emplace_back(first + ep.uslInd[k], entry.first->second);
			}
			if(const corners::Patch * patch = corners::patchOf(ep)) {
				for(size_t k = 0; k < patch->vertices.size(); k++) {
					const Vec3f & p = patch->vertices[k].lightPos;
					const Vec3f & normal = patch->vertices[k].normal;
					auto entry = known.try_emplace({ int(p.x), int(p.y), int(p.z), int(normal.x * 20.f),
					                                 int(normal.y * 20.f), int(normal.z * 20.f) }, u32(places.size()));
					if(entry.second) {
						places.push_back({ p + normal * 6.f, normal });
					}
					uses.emplace_back(first + patch->first + k, entry.first->second);
				}
			}
		}
		total += room.pVertexBuffer->capacity();
	}
	
	std::vector<Corner> light(places.size());
	inParallel(places.size(), 64, [&](size_t i) {
		Share first;
		Share second;
		for(size_t k = 0; k < g_flames.size(); k++) {
			Share share = lightFrom(k, places[i].pos, places[i].normal);
			if(brightnessOf(share.color) > brightnessOf(first.color)) {
				std::swap(share, first);
			}
			if(brightnessOf(share.color) > brightnessOf(second.color)) {
				std::swap(share, second);
			}
		}
		light[i] = { pack(first), pack(second), packWay(first), packWay(second) };
	});
	
	std::vector<Corner> corners(total);
	for(const auto & use : uses) {
		corners[use.first] = light[use.second];
	}
	
	if(!g_buffer) {
		glGenBuffers(1, &g_buffer);
	}
	bindBuffer(g_buffer);
	glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(corners.size() * sizeof(Corner)), corners.data(), GL_STATIC_DRAW);
	
	LogInfo << "Light from walls: " << g_flames.size() << " flames, " << places.size() << " places, "
	        << corners.size() * sizeof(Corner) / 1024 << " KiB for corners, " << g_walls.memory() / 1024 << " KiB for rays";
}

// --- People and objects in the way ---

struct Blocker {
	const Entity * entity = nullptr; //!< only to recognize it, may be gone already
	bool isPerson = false;
	bool isPlayer = false;
	float weight = 0.f; //!< fades in and out, so nothing jumps when others become more important
	shadowmap::Thing thing;
};
std::array<Blocker, MaxThings> g_blockers;

//! The player is always close to the camera, a dark spot that follows everywhere would be strange
float amountOf(const Blocker & blocker) {
	return blocker.isPlayer ? blocker.weight * 0.5f : blocker.weight;
}

float sizeOf(const shadowmap::Thing & thing) {
	return (thing.half.x + thing.half.y + thing.half.z) / 3.f;
}

void updateBlockers(bool first) {
	
	const size_t limit = size_t(std::min(remasterQuality().bounceThings, MaxThings));
	
	struct Candidate {
		float score;
		const Entity * entity;
		const shadowmap::Thing * thing;
	};
	std::vector<Candidate> candidates;
	const auto things = shadowmap::things();
	if(limit > 0 && g_burning) {
		for(const auto & entry : things) {
			const shadowmap::Thing & thing = entry.second;
			const float size = sizeOf(thing);
			const float largest = std::max(thing.half.x, std::max(thing.half.y, thing.half.z));
			if(size < 9.f || largest > 250.f) {
				continue;
			}
			const bool isPerson = (entry.first->ioflags & IO_NPC) || entry.first == entities.player();
			bool lit = false;
			bool isTorch = false;
			for(size_t i = 0; i < g_flames.size(); i++) {
				lit = lit || (g_brightness[i] > 0.f && closerThan(g_flames[i].pos, thing.center, g_flames[i].reach));
				isTorch = isTorch || (!isPerson && closerThan(g_flames[i].pos, thing.center, largest + 25.f));
			}
			if(!lit || isTorch) {
				continue;
			}
			// How large it looks
			const Vec3f to = thing.center - g_camera->m_pos;
			float score = size * size / (glm::dot(to, to) + 100.f * 100.f);
			if(glm::dot(to, angleToVector(g_camera->angle)) < -3.f * size) {
				score *= 0.1f;
			}
			for(const Blocker & blocker : g_blockers) {
				if(blocker.entity == entry.first && blocker.weight > 0.f) {
					score *= 1.4f; // no changing back and forth
				}
			}
			if(score < 0.002f) {
				continue; // too small or too far away to be noticed
			}
			candidates.push_back({ score, entry.first, &thing });
		}
		std::sort(candidates.begin(), candidates.end(), [](const Candidate & a, const Candidate & b) {
			return a.score > b.score;
		});
		if(candidates.size() > limit) {
			candidates.resize(limit);
		}
	}
	
	const float step = first ? 1.f : float(g_platformTime.lastFrameDuration() / 1s) / 0.35f;
	for(Blocker & blocker : g_blockers) {
		auto wanted = std::find_if(candidates.begin(), candidates.end(), [&](const Candidate & candidate) {
			return candidate.entity == blocker.entity;
		});
		const bool chosen = (blocker.entity && wanted != candidates.end());
		for(const auto & entry : things) {
			if(entry.first == blocker.entity) {
				blocker.thing = entry.second;
			}
		}
		blocker.weight = glm::clamp(blocker.weight + (chosen ? step : -step), 0.f, 1.f);
		if(blocker.weight <= 0.f) {
			blocker = Blocker();
		}
	}
	for(const Candidate & candidate : candidates) {
		auto isIt = [&](const Blocker & blocker) { return blocker.entity == candidate.entity; };
		if(std::any_of(g_blockers.begin(), g_blockers.end(), isIt)) {
			continue;
		}
		auto place = std::find_if(g_blockers.begin(), g_blockers.end(), [](const Blocker & b) { return !b.entity; });
		if(place == g_blockers.end()) {
			break;
		}
		place->entity = candidate.entity;
		place->isPerson = (candidate.entity->ioflags & IO_NPC) || candidate.entity == entities.player();
		place->isPlayer = (candidate.entity == entities.player());
		place->weight = std::min(step, 1.f);
		place->thing = *candidate.thing;
	}
	
}

//! The same as bounceOpen() in the shader
float openTowards(const Vec3f & pos, const Vec3f & way, const Entity * self) {
	
	const float even = glm::length(way);
	if(even < 0.0001f || skipped(1)) {
		return 1.f;
	}
	
	float total = 1.f;
	for(const Blocker & blocker : g_blockers) {
		if(blocker.weight <= 0.f || blocker.entity == self) {
			continue;
		}
		const shadowmap::Thing & thing = blocker.thing;
		const float size = sizeOf(thing);
		auto turned = [&](const Vec3f & v) {
			return Vec3f(v.x * thing.turn.x + v.z * thing.turn.y, v.y, v.z * thing.turn.x - v.x * thing.turn.y);
		};
		const Vec3f p = turned(pos - thing.center);
		const Vec3f d = turned(way / even);
		const float away = glm::length(glm::max(glm::abs(p) - thing.half, Vec3f(0.f)));
		// What a person wears or holds is a part of them
		if(away > 4.f * size || (blocker.isPerson && away < 30.f)) {
			continue;
		}
		const float t = std::max(-glm::dot(p, d), 0.f);
		const float beside = glm::length(glm::max(glm::abs(p + d * t) - thing.half, Vec3f(0.f)));
		const float hit = 1.f - glm::smoothstep(0.f, 8.f + 0.7f * t, beside);
		const float near = 1.f - away / (4.f * size);
		total *= 1.f - amountOf(blocker) * hit * near;
	}
	
	return glm::mix(1.f, total, 0.95f);
}

const std::vector<Share> & lightInCell(const Cell & cell) {
	auto entry = g_cells.try_emplace(cell);
	if(entry.second) {
		const Vec3f pos = Vec3f(std::get<0>(cell), std::get<1>(cell), std::get<2>(cell)) * CellSize;
		for(size_t i = 0; i < g_flames.size(); i++) {
			Share share = lightFrom(i, pos, Vec3f(0.f));
			if(brightnessOf(share.color) > 0.001f) {
				entry.first->second.push_back(share);
			}
		}
	}
	return entry.first->second;
}

} // anonymous namespace

void levelChanged() {
	g_changed = true;
	g_burning = false;
	g_flames.clear();
	g_cells.clear();
	g_walls.clear();
	g_blockers.fill(Blocker());
}

void update() {
	
	g_burning = false;
	if(mode() == "off" || (mode() == "switch" && fpstest::switchedOff()) || !remasterQuality().bounce || postprocess::splitPosition() >= 1.f || !g_tiles || !g_rooms) {
		return;
	}
	
	const bool first = g_changed;
	if(g_changed) {
		g_changed = false;
		PlatformInstant start = platform::getTime();
		findFlames();
		if(!g_flames.empty()) {
			g_walls.load();
			const auto colors = averageColors();
			inParallel(g_flames.size(), 1, [&](size_t i) { lightPatches(g_flames[i], colors); });
			lightWalls();
			LogInfo << "Light from walls took " << toMsf(platform::getTime() - start) << " ms";
		}
	}
	
	// Follows the flame softly, also when it is lit or put out
	const float follow = first ? 1.f : 1.f - std::exp(-(g_platformTime.lastFrameDuration() / 1s) / 0.12f);
	for(size_t i = 0; i < g_flames.size(); i++) {
		float brightness = 0.f;
		const EERIE_LIGHT & light = g_staticLights[g_flames[i].light];
		const EERIE_LIGHT * burning = light.m_ignitionStatus ? lightHandleGet(light.m_ignitionLightHandle) : nullptr;
		if(burning) {
			const Color3f color = shadowmap::shine(*burning).color;
			const float now = (color.r + color.g + color.b) / std::max(light.rgb.r + light.rgb.g + light.rgb.b, 0.01f);
			brightness = glm::mix(g_flames[i].usual, now, 0.6f);
		}
		g_brightness[i] += (brightness - g_brightness[i]) * follow;
		if(g_brightness[i] < 0.002f) {
			g_brightness[i] = 0.f;
		} else {
			g_burning = true;
		}
	}
	
	updateBlockers(first);
	}

bool isShown() {
	return mode() == "show";
}

void attach(const Room & room) {
	if(room.bounceStart < 0 || !g_burning) {
		detach();
		return;
	}
	bindBuffer(g_buffer);
	const size_t start = size_t(room.bounceStart) * sizeof(Corner);
	glEnableVertexAttribArray(FirstAttribute);
	glEnableVertexAttribArray(SecondAttribute);
	glVertexAttribPointer(FirstAttribute, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Corner),
	                      reinterpret_cast<const void *>(start + offsetof(Corner, first)));
	glVertexAttribPointer(SecondAttribute, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Corner),
	                      reinterpret_cast<const void *>(start + offsetof(Corner, second)));
	glEnableVertexAttribArray(FirstWayAttribute);
	glEnableVertexAttribArray(SecondWayAttribute);
	glVertexAttribPointer(FirstWayAttribute, 4, GL_BYTE, GL_TRUE, sizeof(Corner),
	                      reinterpret_cast<const void *>(start + offsetof(Corner, firstWay)));
	glVertexAttribPointer(SecondWayAttribute, 4, GL_BYTE, GL_TRUE, sizeof(Corner),
	                      reinterpret_cast<const void *>(start + offsetof(Corner, secondWay)));
}

void detach() {
	glDisableVertexAttribArray(FirstAttribute);
	glDisableVertexAttribArray(SecondAttribute);
	glDisableVertexAttribArray(FirstWayAttribute);
	glDisableVertexAttribArray(SecondWayAttribute);
	glVertexAttrib4f(FirstAttribute, 0.f, 0.f, 0.f, 0.f);
	glVertexAttrib4f(SecondAttribute, 0.f, 0.f, 0.f, 0.f);
}

void bindAttributes(GLuint program) {
	glBindAttribLocation(program, FirstAttribute, "bounceFirst");
	glBindAttribLocation(program, SecondAttribute, "bounceSecond");
	glBindAttribLocation(program, FirstWayAttribute, "bounceFirstWay");
	glBindAttribLocation(program, SecondWayAttribute, "bounceSecondWay");
}

void Uniforms::locate(GLuint program) {
	m_flames = glGetUniformLocation(program, "flames");
	m_count = glGetUniformLocation(program, "thingCount");
	m_place = glGetUniformLocation(program, "thingPlace");
	m_half = glGetUniformLocation(program, "thingHalf");
	m_turn = glGetUniformLocation(program, "thingTurn");
}

void Uniforms::set(const Vec3f & low, const Vec3f & high) const {
	
	std::array<float, MaxFlames> values = { };
	if(g_burning && !skipped(0)) {
		for(size_t i = 0; i < g_flames.size(); i++) {
			values[i] = g_brightness[i] * Strength * Limit;
		}
	}
	glUniform1fv(m_flames, GLsizei(values.size()), values.data());
	
	std::array<Vec4f, MaxThings> place;
	std::array<Vec4f, MaxThings> half;
	std::array<Vec4f, MaxThings> turn;
	GLsizei count = 0;
	if(g_burning && !skipped(1)) {
		for(const Blocker & blocker : g_blockers) {
			const float reach = 4.f * sizeOf(blocker.thing) + glm::length(blocker.thing.half);
			const Vec3f & center = blocker.thing.center;
			if(blocker.weight > 0.f && closerThan(glm::clamp(center, low, high), center, reach)) {
				place[size_t(count)] = Vec4f(blocker.thing.center, amountOf(blocker));
				half[size_t(count)] = Vec4f(blocker.thing.half, sizeOf(blocker.thing));
				turn[size_t(count)] = Vec4f(blocker.thing.turn, reach * reach, glm::length(blocker.thing.half));
				count++;
			}
		}
	}
	glUniform1i(m_count, count);
	if(count) {
		glUniform4fv(m_place, count, &place[0].x);
		glUniform4fv(m_half, count, &half[0].x);
		glUniform4fv(m_turn, count, &turn[0].x);
	}
	
}

Glow glowAt(const Vec3f & pos, const Entity * self) {
	
	Glow glow;
	if(!g_burning || skipped(0)) {
		return glow;
	}
	
	// Blend between the eight points around it, so nothing jumps when it moves
	const Vec3f place = pos / CellSize;
	const Vec3f low = glm::floor(place);
	const Vec3f part = place - low;
	for(int i = 0; i < 8; i++) {
		const Vec3f corner(float(i & 1), float((i >> 1) & 1), float(i >> 2));
		const Vec3f share = glm::mix(Vec3f(1.f) - part, part, corner);
		const float weight = share.x * share.y * share.z;
		for(const Share & light : lightInCell(Cell(int(low.x + corner.x), int(low.y + corner.y), int(low.z + corner.z)))) {
			glow.color += light.color * (weight * g_brightness[light.flame]);
			glow.direction += light.direction * (weight * g_brightness[light.flame]);
		}
	}
	glow.direction /= std::max(brightnessOf(glow.color), 1e-5f);
	glow.color *= Strength * openTowards(pos, glow.direction, self);
	
	return glow;
}

} // namespace bouncelight
