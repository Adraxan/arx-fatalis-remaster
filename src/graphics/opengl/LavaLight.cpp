/*
 * Arx remaster: warm light from lava.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#include "graphics/opengl/LavaLight.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <map>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "core/GameTime.h"
#include "graphics/GraphicsTypes.h"
#include "graphics/Math.h"
#include "graphics/VertexBuffer.h"
#include "graphics/data/CornerStones.h"
#include "graphics/data/TextureContainer.h"
#include "graphics/opengl/GLVertexBuffer.h"
#include "graphics/opengl/PostProcess.h"
#include "io/log/Logger.h"
#include "platform/Time.h"
#include "scene/Rooms.h"
#include "scene/Tiles.h"

namespace lavalight {

namespace {

constexpr float Reach = 800.f; // the light has faded out completely here
constexpr float CellSize = 100.f; // for characters and objects
constexpr float GroupSize = 300.f; // lava farther away than about this is treated as one piece
const Vec3f LavaColor = Vec3f(1.f, 0.37f, 0.11f) * 6.f;

const PolyType NotInTheWay = POLY_TRANS | POLY_WATER | POLY_LAVA | POLY_IGNORE | POLY_NODRAW | POLY_HIDE;

//! A piece of lava
struct Source {
	
	Vec3f pos = Vec3f(0.f);
	Vec3f normal = Vec3f(0.f);
	float area = 0.f;
	std::vector<Source> parts; //!< for places close to it, each about as large as a tile
	
	void add(const Source & other) {
		pos += other.pos * other.area;
		normal += other.normal * other.area;
		area += other.area;
	}
	
	//! \return false if there is not enough of it or it faces all ways
	bool finish() {
		float length = glm::length(normal);
		if(area < 100.f || length < area * 0.1f) {
			return false;
		}
		pos /= area;
		normal /= length;
		return true;
	}
	
};

bool g_changed = true;
std::vector<Source> g_sources;
Vec3f g_color = Vec3f(0.f);
GLuint g_buffer = 0; // the vectors of all rooms with lava light, not used in other levels

typedef std::tuple<int, int, int> Cell;
std::map<Cell, Vec4f> g_cells; // light for characters and objects, filled where they are

bool enabled() {
	static const bool disabled = [] {
		const char * value = std::getenv("ARX_LAVA_LIGHT");
		return value && std::string_view(value) == "off";
	}();
	return !disabled;
}

Cell cellAt(const Vec3f & pos, float size) {
	Vec3f cell = glm::floor(pos / size);
	return Cell(int(cell.x), int(cell.y), int(cell.z));
}

void findSources() {
	
	std::map<Cell, Source> pieces;
	for(auto tile : g_tiles->tiles()) {
		for(const EERIEPOLY & ep : tile.polygons()) {
			if(!(ep.type & POLY_LAVA) || (ep.type & (POLY_IGNORE | POLY_HIDE | POLY_NODRAW)) || !ep.tex) {
				continue;
			}
			Source source;
			source.pos = ep.center;
			source.area = 0.5f * glm::length(glm::cross(ep.v[1].p - ep.v[0].p, ep.v[2].p - ep.v[0].p));
			if(ep.type & POLY_QUAD) {
				source.area += 0.5f * glm::length(glm::cross(ep.v[1].p - ep.v[3].p, ep.v[2].p - ep.v[3].p));
			}
			source.normal = ep.norm / std::max(glm::length(ep.norm), 0.01f);
			pieces[cellAt(ep.center, CellSize)].add(source);
		}
	}
	
	std::map<Cell, Source> groups;
	for(auto & entry : pieces) {
		if(entry.second.finish()) {
			Source & group = groups[cellAt(entry.second.pos, GroupSize)];
			group.add(entry.second);
			group.parts.push_back(entry.second);
		}
	}
	
	g_sources.clear();
	for(auto & entry : groups) {
		std::vector<Source> parts = entry.second.parts;
		if(entry.second.finish()) {
			g_sources.push_back(std::move(entry.second));
		} else {
			// Falls that face all ways
			g_sources.insert(g_sources.end(), parts.begin(), parts.end());
		}
	}
	
}

//! The parts of the level that stop light, for each tile. Kept in levels with lava, for whoever comes near it.
struct Triangle {
	Vec3f a;
	Vec3f b;
	Vec3f c;
	Vec3f min;
	Vec3f max;
};
std::vector<std::vector<Triangle>> g_walls;

void findWalls() {
	g_walls.assign(size_t(g_tiles->m_size.x) * size_t(g_tiles->m_size.y), { });
	for(auto tile : g_tiles->tiles()) {
		auto & list = g_walls[size_t(tile.x) * size_t(g_tiles->m_size.y) + size_t(tile.y)];
		for(const EERIEPOLY & ep : tile.intersectingPolygons()) {
			if((ep.type & NotInTheWay) || !ep.tex) {
				continue;
			}
			auto add = [&](const Vec3f & a, const Vec3f & b, const Vec3f & c) {
				list.push_back({ a, b, c, glm::min(a, glm::min(b, c)), glm::max(a, glm::max(b, c)) });
			};
			add(ep.v[0].p, ep.v[1].p, ep.v[2].p);
			if(ep.type & POLY_QUAD) {
				add(ep.v[1].p, ep.v[3].p, ep.v[2].p);
			}
		}
	}
}

bool isBlocked(Vec3f start, Vec3f end) {
	
	const float length = glm::distance(start, end);
	if(length < 30.f) {
		return false;
	}
	
	// Whatever touches the corner or the lava itself does not count
	const Vec3f edge = (end - start) * (12.f / length);
	start += edge;
	end -= edge;
	const Vec3f way = end - start;
	
	const int steps = int(length / 40.f) + 1;
	int last = -1;
	for(int i = 0; i < steps; i++) {
		const Vec3f from = start + way * (float(i) / float(steps));
		const Vec3f to = start + way * (float(i + 1) / float(steps));
		const Vec3f middle = (from + to) * 0.5f;
		auto tile = g_tiles->getTile(middle);
		if(!tile.valid()) {
			continue;
		}
		const int index = tile.x * g_tiles->m_size.y + tile.y;
		if(index == last) {
			continue;
		}
		last = index;
		// The whole way through this tile
		const Vec3f far = start + way * std::min(float(i + 4) / float(steps), 1.f);
		const Vec3f near = start + way * std::max(float(i - 1) / float(steps), 0.f);
		const Vec3f min = glm::min(near, far);
		const Vec3f max = glm::max(near, far);
		for(const Triangle & wall : g_walls[size_t(index)]) {
			if(glm::any(glm::greaterThan(wall.min, max)) || glm::any(glm::lessThan(wall.max, min))) {
				continue;
			}
			Vec3f hit;
			if(arx::intersectLineTriangle(start, way, wall.a, wall.b, wall.c, hit) && hit.x >= 0.f && hit.x <= 1.f) {
				return true;
			}
		}
	}
	
	return false;
}

struct Sum {
	Vec3f light = Vec3f(0.f);
	float distances = 0.f;
	float weights = 0.f;
};

void addLight(Sum & sum, const Vec3f & pos, const Vec3f & normal, const Source & source) {
	
	if(!source.parts.empty() && closerThan(pos, source.pos, GroupSize * 1.5f)) {
		for(const Source & part : source.parts) {
			addLight(sum, pos, normal, part);
		}
		return;
	}
	
	// Rock reaches down into the lava: its corners below the surface count as if they were just above it
	Vec3f start = pos + normal * 6.f;
	float height = glm::dot(start - source.pos, source.normal);
	if(height < -100.f) {
		return;
	}
	start += source.normal * std::max(12.f - height, 0.f);
	
	Vec3f end = source.pos + source.normal * 8.f;
	Vec3f to = end - start;
	float distance2 = std::max(glm::dot(to, to), 1.f);
	if(distance2 >= Reach * Reach) {
		return;
	}
	float distance = std::sqrt(distance2);
	to /= distance;
	if(normal != Vec3f(0.f) && glm::dot(normal, to) < -0.3f) {
		return;
	}
	
	// The air above lava glows as well, it is not completely flat
	float facing = 0.2f + 0.8f * std::max(glm::dot(-to, source.normal), 0.f);
	float window = 1.f - distance2 / (Reach * Reach);
	float weight = source.area * facing * window * window / (3.1416f * distance2 + source.area) - 0.001f;
	if(weight <= 0.f || isBlocked(start, end)) {
		return;
	}
	sum.light += to * weight;
	sum.distances += distance * weight;
	sum.weights += weight;
	
}

/*!
 * Direction to the lava, as long as the light that arrives on a surface facing it.
 * w: average distance of the lava
 *
 * \param normal of the surface or zero for a point in the air
 */
Vec4f lightAt(const Vec3f & pos, const Vec3f & normal, const std::vector<const Source *> & sources) {
	Sum sum;
	for(const Source * source : sources) {
		addLight(sum, pos, normal, *source);
	}
	// The renderer adds up light as the screen shows it, there the falloff is flatter than in nature.
	// The limit keeps the colors of the stone in narrow places right above lava.
	float length = glm::length(sum.light);
	if(length <= 0.f) {
		return Vec4f(0.f);
	}
	return Vec4f(sum.light * (std::min(std::sqrt(length), 0.75f) / length), sum.distances / sum.weights);
}

//! Light for each corner of the level's walls
void lightWalls() {
	
	struct Hash {
		size_t operator()(const std::array<int, 6> & key) const {
			size_t hash = 0;
			for(int value : key) {
				hash = hash * 1000003u ^ size_t(value);
			}
			return hash;
		}
	};
	std::unordered_map<std::array<int, 6>, Vec3f, Hash> known; // most corners belong to several polygons
	
	std::vector<Vec3f> light;
	std::vector<const Source *> sources;
	for(RoomHandle index : g_rooms->rooms.handles()) {
		Room & room = g_rooms->rooms[index];
		if(!room.pVertexBuffer) {
			continue;
		}
		
		std::vector<const Source *> nearRoom;
		for(const Source & source : g_sources) {
			if(glm::distance(glm::clamp(source.pos, room.boundsMin, room.boundsMax), source.pos) < Reach) {
				nearRoom.push_back(&source);
			}
		}
		if(nearRoom.empty()) {
			continue;
		}
		
		const size_t start = light.size();
		light.resize(start + room.pVertexBuffer->capacity(), Vec3f(0.f));
		bool lit = false;
		for(const EP_DATA & epd : room.epdata) {
			const EERIEPOLY & ep = g_tiles->get(epd.tile).polygons()[size_t(epd.idx)];
			if((ep.type & (POLY_IGNORE | POLY_HIDE | POLY_TRANS | POLY_GLOW)) || !ep.tex) {
				continue;
			}
			sources.clear();
			for(const Source * source : nearRoom) {
				if(closerThan(source->pos, ep.center, Reach + 120.f)) {
					sources.push_back(source);
				}
			}
			if(sources.empty()) {
				continue;
			}
			const size_t first = start + size_t(ep.tex->m_roomBatches[index].vertexOffset);
			for(size_t k = 0; k < ((ep.type & POLY_QUAD) ? 4u : 3u); k++) {
				const Vec3f & p = ep.v[k].p;
				const Vec3f normal = ep.nrml[k] / std::max(glm::length(ep.nrml[k]), 0.01f);
				auto entry = known.try_emplace({ int(p.x), int(p.y), int(p.z), int(normal.x * 50.f),
				                                 int(normal.y * 50.f), int(normal.z * 50.f) }, Vec3f(0.f));
				if(entry.second) {
					entry.first->second = Vec3f(lightAt(p, normal, sources));
				}
				light[first + ep.uslInd[k]] = entry.first->second;
				lit = lit || entry.first->second != Vec3f(0.f);
			}
			if(const corners::Patch * patch = corners::patchOf(ep)) {
				for(size_t k = 0; k < patch->vertices.size(); k++) {
					const Vec3f & p = patch->vertices[k].lightPos;
					const Vec3f & normal = patch->vertices[k].normal;
					auto entry = known.try_emplace({ int(p.x), int(p.y), int(p.z), int(normal.x * 50.f),
					                                 int(normal.y * 50.f), int(normal.z * 50.f) }, Vec3f(0.f));
					if(entry.second) {
						entry.first->second = Vec3f(lightAt(p, normal, sources));
					}
					light[first + patch->first + k] = entry.first->second;
					lit = lit || entry.first->second != Vec3f(0.f);
				}
			}
		}
		if(lit) {
			room.lavaStart = int(start);
		} else {
			light.resize(start);
		}
		
	}
	
	if(!g_buffer) {
		glGenBuffers(1, &g_buffer);
	}
	bindBuffer(g_buffer);
	glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(light.size() * sizeof(Vec3f)), light.data(), GL_STATIC_DRAW);
	
	LogInfo << "Lava light: " << g_sources.size() << " areas, " << light.size() << " corners";
}

const Vec4f & lightInCell(const Cell & cell) {
	auto entry = g_cells.try_emplace(cell, Vec4f(0.f));
	if(entry.second) {
		Vec3f pos = Vec3f(std::get<0>(cell), std::get<1>(cell), std::get<2>(cell)) * CellSize;
		std::vector<const Source *> sources;
		for(const Source & source : g_sources) {
			if(closerThan(source.pos, pos, Reach)) {
				sources.push_back(&source);
			}
		}
		entry.first->second = lightAt(pos, Vec3f(0.f), sources);
	}
	return entry.first->second;
}

} // anonymous namespace

void levelChanged() {
	g_changed = true;
	g_sources.clear();
	g_walls.clear();
	g_cells.clear();
	g_color = Vec3f(0.f);
}

void update() {
	
	if(!enabled() || postprocess::splitPosition() >= 1.f || !g_tiles || !g_rooms) {
		g_color = Vec3f(0.f);
		return;
	}
	
	if(g_changed) {
		g_changed = false;
		PlatformInstant start = platform::getTime();
		findSources();
		if(!g_sources.empty()) {
			findWalls();
			lightWalls();
			LogInfo << "Lava light took " << toMsf(platform::getTime() - start) << " ms";
		}
	}
	
	if(g_sources.empty()) {
		return;
	}
	
	// Breathes very slowly
	float time = toMsf(g_gameTime.now() - GameInstant(0)) * 0.001f;
	g_color = LavaColor * (1.f + 0.04f * std::sin(time * 0.7f) + 0.03f * std::sin(time * 0.43f + 1.f));
	
}

Vec3f color() {
	return g_color;
}

bool attach(const Room & room, GLuint attribute) {
	if(room.lavaStart < 0 || g_color == Vec3f(0.f)) {
		return false;
	}
	bindBuffer(g_buffer);
	glEnableVertexAttribArray(attribute);
	glVertexAttribPointer(attribute, 3, GL_FLOAT, GL_FALSE, sizeof(Vec3f),
	                      reinterpret_cast<const void *>(size_t(room.lavaStart) * sizeof(Vec3f)));
	return true;
}

bool lampFor(const Vec3f & pos, Lamp & lamp) {
	
	if(g_color == Vec3f(0.f)) {
		return false;
	}
	
	// Blend between the eight points around it, so nothing jumps when it moves
	Vec3f place = pos / CellSize;
	Vec3f low = glm::floor(place);
	Vec3f part = place - low;
	Vec4f light(0.f);
	for(int i = 0; i < 8; i++) {
		Vec3f corner(float(i & 1), float((i >> 1) & 1), float(i >> 2));
		Vec3f share = glm::mix(Vec3f(1.f) - part, part, corner);
		float weight = share.x * share.y * share.z;
		const Vec4f & value = lightInCell(Cell(int(low.x + corner.x), int(low.y + corner.y), int(low.z + corner.z)));
		light += value * weight;
	}
	
	float amount = glm::length(Vec3f(light));
	if(amount < 0.01f) {
		return false;
	}
	float distance = std::max(light.w, 80.f);
	lamp.pos = pos + Vec3f(light) / amount * distance;
	lamp.fallend = distance * 2.f; // half of the light is left at the given place, more below it
	lamp.color = g_color * (amount * 0.3f);
	return true;
}

} // namespace lavalight
