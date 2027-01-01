/*
 * Arx remaster: small plants (hanging roots, mushrooms, moss and grass tufts).
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 *
 * The level is split into cells of a few tiles. What grows in a cell follows only from the
 * level and the cell's own random numbers, so it is the same every time and in every order.
 */

#include "scene/SmallPlants.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

#include "core/Core.h"
#include "core/GameTime.h"
#include "game/Camera.h"
#include "game/Entity.h"
#include "game/EntityManager.h"
#include "graphics/Draw.h"
#include "graphics/Math.h"
#include "graphics/Renderer.h"
#include "graphics/ZoneLook.h"
#include "graphics/data/TextureContainer.h"
#include "graphics/texture/Texture.h"
#include "graphics/effects/Fog.h"
#include "graphics/opengl/PostProcess.h"
#include "io/log/Logger.h"
#include "scene/Scenery.h"

extern util::HandleVector<FogHandle, FOG_DEF> g_fogs;

namespace smallplants {

namespace {

using namespace scenery;

constexpr float Range = 1100.f;     //!< cells are grown this close to the camera
constexpr float DrawRange = 900.f;
constexpr int CellTiles = 3;

enum Mode { Off, On, Log };

Mode mode() {
	static const Mode value = [] {
		const char * env = std::getenv("ARX_SMALL_PLANTS");
		if(!env) {
			return On;
		}
		return !std::strcmp(env, "off") ? Off : !std::strcmp(env, "log") ? Log : On;
	}();
	return value;
}

enum Kind { Root, Mushroom, Tuft, Kinds };

//! Textures borrowed from the installed game at run time
enum Skin { Rope, Cap, Stalk, Grass, Moss, Skins };
constexpr const char * SkinPath[Skins] = {
	"graph/obj3d/textures/l2_troll_[fabric]_rope01",
	"graph/obj3d/textures/item_bread",
	"graph/obj3d/textures/item_bones",
	"graph/obj3d/textures/l1_prison_[grass]_grass1nocol",
	"graph/obj3d/textures/[organic]_mud"
};

struct Point {
	Vec3f pos;
	Vec2f uv;
	Color3f albedo;
	float sway; //!< how far it moves in a draught
};

struct Plant {
	Kind kind;
	Surface at;
	Vec3f middle;
	float phase;
	std::vector<Point> points[Skins]; //!< triangles, built once
};

std::vector<Plant> g_plants;
std::unordered_set<u32> g_grown; //!< cells already handled
std::vector<Vec2s> g_waiting;    //!< cells still to grow, nearest last
std::vector<Vec3f> g_things;     //!< where items, levers, doors and people are
std::vector<TexturedVertex> g_batches[Skins];
TextureContainer * g_skins[Skins] = { };
bool g_loaded = false;
Vec3f g_refreshPos(-1e9f);
float g_time = 0.f;

// ------------------------------------------------------------------------------------------------
// Where things may grow

bool contains(const std::string & name, const char * part) {
	return name.find(part) != std::string::npos;
}

//! How well plants like this kind of surface: below zero for none at all
float ground(const EERIEPOLY & poly) {
	if(!poly.tex) {
		return -1.f;
	}
	const std::string & name = poly.tex->m_texName.string();
	for(const char * part : { "wood", "metal", "fabric", "iron", "brick", "floor", "pavement", "marble",
	                          "lava", "ice", "door", "window", "carpet" }) {
		if(contains(name, part)) {
			return -1.f;
		}
	}
	float liking = 0.f;
	if(contains(name, "moss")) {
		liking = 0.6f;
	} else if(contains(name, "mud") || contains(name, "earth") || contains(name, "ground")
	          || contains(name, "sand") || contains(name, "rock") || contains(name, "cave")) {
		liking = 0.4f;
	} else if(contains(name, "gobru") || contains(name, "troll") || contains(name, "mines")) {
		liking = 0.3f; // rough hewn rock
	}
	if(contains(name, "prison")) {
		liking -= 0.3f; // dry
	}
	return liking;
}

//! Distance to the nearest water or fog generator decides how damp a place is
float dampness(const Vec3f & pos) {
	Vec2s middle = g_tiles->getTile(pos);
	float water = 1000.f;
	for(int x = middle.x - 3; x <= middle.x + 3; x++) {
		for(int y = middle.y - 3; y <= middle.y + 3; y++) {
			Vec2s index { s16(x), s16(y) };
			if(!TileData::isTileValid(index)) {
				continue;
			}
			for(const EERIEPOLY & poly : g_tiles->get(index).polygons()) {
				if((poly.type & POLY_WATER) && std::abs(poly.center.y - pos.y) < 350.f) {
					water = std::min(water, glm::distance(Vec2f(poly.center.x, poly.center.z), Vec2f(pos.x, pos.z)));
				}
			}
		}
	}
	float damp = water < 220.f ? 0.8f : water < 380.f ? 0.45f : 0.f;
	for(FogHandle fog : g_fogs.handles()) {
		if(g_fogs[fog].exist && closerThan(g_fogs[fog].pos, pos, 550.f)) {
			damp += 0.6f;
			break;
		}
	}
	return damp;
}

//! How damp a place on a surface is: water, fog, the kind of ground and the lack of light
float damp(const Surface & at) {
	float liking = ground(*at.poly);
	if(liking < 0.f) {
		return 0.f;
	}
	float dark = brightness(paintedLight(at)) < 45.f && liking > 0.f ? 0.2f : 0.f;
	return dampness(at.pos) + liking + dark;
}

//! Never around anything that can be picked up, pulled, opened or read
bool nearThings(const Vec3f & pos) {
	for(const Vec3f & thing : g_things) {
		if(std::abs(thing.y - pos.y) < 260.f
		   && glm::distance(Vec2f(thing.x, thing.z), Vec2f(pos.x, pos.z)) < 130.f) {
			return true;
		}
	}
	return false;
}

bool pickSurface(Vec2s cell, Rng & rng, bool ceiling, Surface & result) {
	Vec2s index { s16(cell.x * CellTiles + int(rng.next() % CellTiles)),
	              s16(cell.y * CellTiles + int(rng.next() % CellTiles)) };
	if(!TileData::isTileValid(index)) {
		return false;
	}
	const auto & polygons = g_tiles->get(index).polygons();
	if(polygons.empty()) {
		return false;
	}
	const EERIEPOLY & poly = polygons[rng.next() % polygons.size()];
	if(!solid(poly)) {
		return false;
	}
	int k = int(rng.next() % u32(triangleCount(poly)));
	Vec3f n = faceNormal(poly, k);
	if(ceiling ? n.y < 0.75f : n.y > -0.96f) { // y points down
		return false;
	}
	int i[3];
	triangle(k, i);
	Vec3f w(rng.get(0.05f, 1.f), rng.get(0.05f, 1.f), rng.get(0.05f, 1.f));
	w[rng.next() % 3] += 3.f; // towards a vertex: edges and cracks
	w /= w.x + w.y + w.z;
	result = { &poly, poly.v[i[0]].p * w.x + poly.v[i[1]].p * w.y + poly.v[i[2]].p * w.z, n, w, k };
	return true;
}

//! Distance to a wall (not merely a step) in one of eight directions
float wallDistance(const Vec3f & floor, int direction, float reach, Vec3f & dir) {
	float angle = float(direction) * (glm::pi<float>() / 4.f);
	dir = Vec3f(std::cos(angle), 0.f, std::sin(angle));
	float distance = 2.f;
	for(float height : { 8.f, 55.f }) {
		Vec3f from = floor - Vec3f(0.f, height, 0.f);
		float t = 2.f;
		if(!blocked(from, from + dir * reach, &t)) {
			return -1.f;
		}
		distance = std::min(distance, t);
	}
	return distance * reach;
}

//! Flat floor all around: no stairs, ramps or ledges
bool level(const Surface & at, float around) {
	for(Vec3f offset : { Vec3f(1.f, 0.f, 0.f), Vec3f(-1.f, 0.f, 0.f),
	                     Vec3f(0.f, 0.f, 1.f), Vec3f(0.f, 0.f, -1.f) }) {
		Surface other;
		Vec3f p = at.pos + offset * around;
		if(!blocked(at.pos - Vec3f(0.f, 8.f, 0.f), p - Vec3f(0.f, 8.f, 0.f))
		   && (!surfaceAt(p, at.normal, other) || std::abs(other.pos.y - at.pos.y) > 6.f)) {
			return false;
		}
	}
	return true;
}

// ------------------------------------------------------------------------------------------------
// Shapes

void add(Plant & plant, Skin skin, const Point & a, const Point & b, const Point & c) {
	plant.points[skin].push_back(a);
	plant.points[skin].push_back(b);
	plant.points[skin].push_back(c);
}

void quad(Plant & plant, Skin skin, const Point & a, const Point & b, const Point & c, const Point & d) {
	add(plant, skin, a, b, c);
	add(plant, skin, a, c, d);
}

//! A round tapering stretch between two points, the sides lit unevenly so that it looks round
void tube(Plant & plant, Skin skin, const Vec3f & a, const Vec3f & b, float radiusA, float radiusB,
          const Color3f & colorA, const Color3f & colorB, Vec2f uvA, Vec2f uvB, float swayA, float swayB,
          int sides) {
	Vec3f axis = b - a;
	if(glm::length(axis) < 0.01f) {
		return;
	}
	axis = glm::normalize(axis);
	Vec3f u = glm::normalize(glm::cross(axis, std::abs(axis.x) < 0.8f ? Vec3f(1.f, 0.f, 0.f) : Vec3f(0.f, 0.f, 1.f)));
	Vec3f v = glm::cross(axis, u);
	for(int i = 0; i < sides; i++) {
		auto at = [&](int k, bool end) {
			float angle = float(k) * (2.f * glm::pi<float>() / float(sides));
			Vec3f out = u * std::cos(angle) + v * std::sin(angle);
			float lit = 0.8f + 0.25f * out.x - 0.2f * out.y;
			Vec2f uv = end ? uvB : uvA;
			uv.x += 0.3f * float(k) / float(sides);
			return Point { (end ? b : a) + out * (end ? radiusB : radiusA), uv,
			               (end ? colorB : colorA) * lit, end ? swayB : swayA };
		};
		quad(plant, skin, at(i, false), at(i + 1, false), at(i + 1, true), at(i, true));
	}
}

//! A flat card standing on (or hanging from) a line, cut out by its texture
void card(Plant & plant, Skin skin, const Vec3f & base, const Vec3f & across, const Vec3f & rise,
          Vec2f uvBase, Vec2f uvTip, const Color3f & color, float swayTip) {
	Color3f dark = color * 0.65f;
	Point a { base - across, Vec2f(uvBase.x, uvBase.y), dark, 0.f };
	Point b { base + across, Vec2f(uvTip.x, uvBase.y), dark, 0.f };
	Point c { base + across + rise, Vec2f(uvTip.x, uvTip.y), color, swayTip };
	Point d { base - across + rise, Vec2f(uvBase.x, uvTip.y), color, swayTip };
	quad(plant, skin, a, b, c, d);
}

//! A thin crooked root: a few stretches, sometimes with a side shoot
void root(Plant & plant, Rng & rng, Vec3f pos, float length, float radius, Vec3f drift, bool shoot) {
	constexpr int Steps = 7;
	Color3f color = Color3f(1.7f, 1.45f, 1.1f) * rng.get(0.7f, 1.05f);
	float v = rng.get(0.f, 1.f), u = rng.get(0.f, 0.6f);
	for(int i = 0; i < Steps; i++) {
		float from = float(i) / Steps, to = float(i + 1) / Steps;
		drift = drift * 0.6f + Vec3f(rng.get(-0.45f, 0.45f), 0.f, rng.get(-0.45f, 0.45f));
		Vec3f next = pos + (Vec3f(0.f, rng.get(0.8f, 1.2f), 0.f) + drift) * (length / Steps);
		float a = radius * (1.f - 0.93f * from), b = radius * (1.f - 0.93f * to);
		tube(plant, Rope, pos, next, a, b, color * std::min(0.3f + 1.4f * from, 1.f),
		     color * std::min(0.3f + 1.4f * to, 1.f), Vec2f(u, v), Vec2f(u, v + length / (Steps * 30.f)),
		     from * from, to * to, i < 4 ? 4 : 3);
		v += length / (Steps * 30.f);
		if(shoot && i == 2) {
			Vec3f side(rng.get(-1.f, 1.f), 0.f, rng.get(-1.f, 1.f));
			root(plant, rng, next, length * rng.get(0.25f, 0.45f), b * 0.7f, side * 0.8f, false);
		}
		pos = next;
	}
}

//! Is this edge of the triangle a joint between slabs? (Not the diagonal across a quad.)
void joint(const Surface & at, Rng & rng, Vec3f & a, Vec3f & b) {
	int i[3];
	triangle(at.second, i);
	int skip = !(at.poly->type & POLY_QUAD) ? int(rng.next() % 3) : at.second ? 1 : 0;
	int edge = (at.poly->type & POLY_QUAD) ? (skip + 1 + int(rng.next() % 2)) % 3 : skip;
	a = at.poly->v[i[(edge + 1) % 3]].p;
	b = at.poly->v[i[(edge + 2) % 3]].p;
}

//! Move a ceiling place to where the ceiling meets the nearest wall, if there is one close by
bool ceilingCorner(Surface & at, Vec3f & along) {
	Vec3f from = at.pos + Vec3f(0.f, 7.f, 0.f);
	float best = 2.f;
	Vec3f towards(0.f);
	for(int i = 0; i < 8; i++) {
		float angle = float(i) * (glm::pi<float>() / 4.f);
		Vec3f dir(std::cos(angle), 0.f, std::sin(angle));
		float t = 2.f;
		if(blocked(from, from + dir * 90.f, &t) && t < best) {
			best = t, towards = dir;
		}
	}
	Surface moved;
	if(best > 1.f || !surfaceAt(at.pos + towards * std::max(best * 90.f - 5.f, 0.f), at.normal, moved)) {
		return false;
	}
	at = moved;
	along = Vec3f(-towards.z, 0.f, towards.x);
	return true;
}

bool growRoots(Vec2s cell, Rng & rng, Plant & plant) {
	Surface at;
	if(!pickSurface(cell, rng, true, at) || damp(at) < 0.38f || nearThings(at.pos)) {
		return false;
	}
	// Never out of the middle of a slab
	Vec3f along;
	bool corner = ceilingCorner(at, along);
	if(!corner) {
		Vec3f a, b;
		joint(at, rng, a, b);
		Surface on;
		float length = glm::distance(a, b);
		if(length < 30.f || !surfaceAt(glm::mix(a, b, rng.get(0.3f, 0.7f)), at.normal, on)) {
			return false;
		}
		at = on;
		along = (b - a) / length;
	}
	float height = 2.f;
	Vec3f from = at.pos + Vec3f(0.f, 4.f, 0.f);
	if(blocked(from, from + Vec3f(0.f, 600.f, 0.f), &height)) {
		height *= 600.f;
	} else {
		height = 600.f;
	}
	// Well above the head, or else hanging down a wall and clear of the floor
	float length = std::min(rng.get(40.f, 60.f), height - 180.f);
	if(length < 28.f) {
		length = std::min(rng.get(35.f, 50.f), height - 90.f);
		if(!corner || length < 28.f) {
			return false;
		}
	}
	int count = 7 + int(rng.next() % 6);
	for(int i = 0; i < count; i++) {
		// Crowded in the middle of the crack, the longest there
		float spread = (rng.get(-1.f, 1.f) + rng.get(-1.f, 1.f)) * 13.f;
		Vec3f p = at.pos + along * spread + Vec3f(rng.get(-2.f, 2.f), 0.f, rng.get(-2.f, 2.f));
		Surface start;
		if(!surfaceAt(p, at.normal, start)) {
			continue;
		}
		float share = i ? rng.get(0.2f, 0.85f) * (1.f - std::abs(spread) / 45.f) : 1.f;
		float l = std::max(length * share, 8.f);
		root(plant, rng, start.pos - Vec3f(0.f, 1.f, 0.f), l, rng.get(0.6f, 1.2f) * (0.5f + l / 45.f),
		     Vec3f(0.f), l > 30.f);
	}
	// The fine fibres where they break out of the crack
	for(float spread : { -9.f, 0.f, 9.f }) {
		Vec3f across = along * rng.get(8.f, 11.f);
		float u = rng.get(0.05f, 0.5f);
		card(plant, Grass, at.pos + along * spread - Vec3f(0.f, 1.f, 0.f), across, Vec3f(0.f, rng.get(8.f, 16.f), 0.f),
		     Vec2f(u, 0.03f), Vec2f(u + 0.45f, 0.48f), Color3f(1.5f, 1.2f, 0.9f), 0.3f);
	}
	plant.at = at;
	plant.middle = at.pos + Vec3f(0.f, length * 0.5f, 0.f);
	return !plant.points[Rope].empty();
}

//! Light on a rounded surface: from above and a little from the side, smooth over the whole shape
float rounded(const Vec3f & normal) {
	static const Vec3f from = glm::normalize(Vec3f(0.45f, -0.8f, 0.25f)); // y points down
	return 0.7f + 0.55f * std::max(glm::dot(normal, from), 0.f);
}

//! A thin bent stem and a domed cap with an uneven rim and pale gills
void mushroom(Plant & plant, Rng & rng, const Vec3f & base, float height) {
	Color3f stem = Color3f(1.25f, 1.15f, 0.95f) * rng.get(0.85f, 1.1f);
	Color3f cap = Color3f(0.68f, 0.82f, 1.35f) * rng.get(0.75f, 1.1f);
	float radius = height * rng.get(0.46f, 0.68f);
	float dome = radius * rng.get(0.34f, 0.62f);
	Vec3f lean(rng.get(-0.22f, 0.22f), 0.f, rng.get(-0.22f, 0.22f));
	Vec3f bend(rng.get(-0.12f, 0.12f), 0.f, rng.get(-0.12f, 0.12f));
	float rise = std::max(height - dome, height * 0.5f);
	auto spine = [&](float t) {
		return base + Vec3f(0.f, -rise * t, 0.f) + (lean * t + bend * std::sin(t * glm::pi<float>())) * height;
	};
	
	constexpr int StemSides = 7, StemSteps = 4;
	float thick = std::max(radius * 0.17f, 0.35f);
	for(int k = 0; k < StemSteps; k++) {
		auto at = [&](int i, int step) {
			float t = float(step) / StemSteps;
			float angle = float(i % StemSides) * (2.f * glm::pi<float>() / StemSides);
			Vec3f out(std::cos(angle), 0.f, std::sin(angle));
			float wide = thick * (step == 0 ? 1.55f : 1.f - 0.12f * t);
			Vec3f pos = spine(t) + out * wide + Vec3f(0.f, step == 0 ? 0.6f : 0.f, 0.f);
			Vec2f uv(0.135f + 0.03f * float(i) / StemSides, 0.3f + 0.22f * t);
			return Point { pos, uv, stem * (rounded(out) * (0.6f + 0.4f * std::min(t * 2.f, 1.f))), 0.f };
		};
		for(int i = 0; i < StemSides; i++) {
			quad(plant, Stalk, at(i, k), at(i + 1, k), at(i + 1, k + 1), at(i, k + 1));
		}
	}
	
	constexpr int Sides = 18, Rings = 4;
	Vec3f top = spine(1.f);
	Vec3f up = glm::normalize(Vec3f(lean.x, -1.f, lean.z));
	Vec3f u = glm::normalize(glm::cross(up, Vec3f(0.f, 0.f, 1.f)));
	Vec3f v = glm::cross(up, u);
	float phase = rng.get(0.f, 6.28f), other = rng.get(0.f, 6.28f);
	auto wobble = [&](float angle) {
		return 1.f + 0.07f * std::sin(angle * 2.f + phase) + 0.045f * std::sin(angle * 3.f + other);
	};
	// Ring 0 is the rim, the last one the peak
	auto surface = [&](int i, int ring) {
		float angle = float(i % Sides) * (2.f * glm::pi<float>() / Sides);
		float t = float(ring) / Rings;
		float round = t * (glm::pi<float>() * 0.5f);
		float size = radius * std::cos(round) * (1.f + (wobble(angle) - 1.f) * (1.f - t));
		Vec3f out = u * std::cos(angle) + v * std::sin(angle);
		float droop = (1.f - t) * (1.f - t) * radius * 0.07f * std::sin(angle * 2.f + other);
		Vec3f pos = top + out * size + up * (dome * std::sin(round) + droop);
		Vec3f normal = glm::normalize(out * (std::cos(round) / radius) + up * (std::sin(round) / dome));
		Vec2f uv = Vec2f(0.17f, 0.2f) + Vec2f(std::cos(angle + other), std::sin(angle + other)) * (0.1f * std::cos(round));
		// Darker towards the rim
		return Point { pos, uv, cap * (rounded(normal) * (0.62f + 0.55f * std::sin(round))), 0.f };
	};
	for(int ring = 0; ring < Rings; ring++) {
		for(int i = 0; i < Sides; i++) {
			if(ring + 1 < Rings) {
				quad(plant, Cap, surface(i, ring), surface(i + 1, ring), surface(i + 1, ring + 1), surface(i, ring + 1));
			} else {
				add(plant, Cap, surface(i, ring), surface(i + 1, ring), surface(0, Rings));
			}
		}
	}
	// Gills: pale, with darker folds running to the stem
	Vec3f throat = top + up * (dome * 0.25f);
	for(int i = 0; i < Sides; i++) {
		Point a = surface(i, 0), b = surface(i + 1, 0);
		float mid = (float(i) + 0.5f) * (2.f * glm::pi<float>() / Sides);
		Vec3f fold = top + (u * std::cos(mid) + v * std::sin(mid)) * (radius * 0.55f) + up * (dome * 0.22f);
		a.albedo = stem * 0.85f, b.albedo = stem * 0.85f;
		Vec2f pale(0.15f, 0.4f);
		a.uv = pale + Vec2f(-0.015f, 0.f), b.uv = pale + Vec2f(0.015f, 0.f);
		Point centre { throat, pale + Vec2f(0.f, 0.06f), stem * 0.5f, 0.f };
		Point crease { fold, pale, stem * 0.4f, 0.f };
		add(plant, Stalk, a, crease, centre);
		add(plant, Stalk, crease, b, centre);
		add(plant, Stalk, a, b, crease);
	}
}

bool growMushrooms(Vec2s cell, Rng & rng, Plant & plant) {
	Surface at;
	if(!pickSurface(cell, rng, false, at) || ground(*at.poly) < 0.f) {
		return false;
	}
	// Walk from here to the foot of a wall
	Vec3f dir;
	float wall = -1.f;
	for(int i = 0, first = int(rng.next() % 8); i < 8 && wall < 0.f; i++) {
		wall = wallDistance(at.pos, first + i, 90.f, dir);
	}
	if(wall < 0.f || !surfaceAt(at.pos + dir * std::max(wall - 8.f, 0.f), at.normal, at)) {
		return false;
	}
	if(damp(at) < 0.5f || nearThings(at.pos) || underLiquid(at.pos) || brightness(paintedLight(at)) > 80.f
	   || !level(at, 6.f) || blocked(at.pos - Vec3f(0.f, 1.f, 0.f), at.pos - Vec3f(0.f, 40.f, 0.f))) {
		return false;
	}
	// A few big ones or many small ones
	int count = 2 + int(rng.next() % 6);
	float biggest = rng.get(6.f, 12.f);
	Vec3f along(-dir.z, 0.f, dir.x);
	for(int i = 0; i < count; i++) {
		Surface foot;
		Vec3f p = at.pos + along * ((rng.get(-1.f, 1.f) + rng.get(-1.f, 1.f)) * 9.f) + dir * rng.get(-5.f, 3.f);
		if(surfaceAt(p, at.normal, foot)) {
			mushroom(plant, rng, foot.pos, i ? std::max(biggest * rng.get(0.3f, 0.75f), 3.f) : biggest);
		}
	}
	plant.at = at;
	plant.middle = at.pos;
	return !plant.points[Cap].empty();
}

bool growTuft(Vec2s cell, Rng & rng, Plant & plant) {
	Surface at;
	if(!pickSurface(cell, rng, false, at) || ground(*at.poly) < 0.f) {
		return false;
	}
	if(damp(at) < 0.38f) { // bare rock or earth is enough for a little grass
		return false;
	}
	// Into a corner or against a wall, never out on open ground
	Vec3f dir, best(0.f);
	float nearest = 1e9f;
	for(int i = 0; i < 8; i++) {
		float distance = wallDistance(at.pos, i, 90.f, dir);
		if(distance >= 0.f) {
			if(distance < nearest) {
				nearest = distance, best = dir;
			}
		}
	}
	if(nearest > 1e8f || !surfaceAt(at.pos + best * std::max(nearest - 10.f, 0.f), at.normal, at)) {
		return false;
	}
	if(nearThings(at.pos) || underLiquid(at.pos) || !level(at, 10.f)) {
		return false;
	}
	int count = 11 + int(rng.next() % 6);
	Color3f tone = Color3f(2.6f, 2.5f, 1.8f) * rng.get(0.8f, 1.1f);
	for(int i = 0; i < count; i++) {
		Surface foot;
		Vec3f p = at.pos + Vec3f(rng.get(-11.f, 11.f), 0.f, rng.get(-11.f, 11.f));
		if(!surfaceAt(p, at.normal, foot)) {
			continue;
		}
		float angle = rng.get(0.f, 6.28f);
		Vec3f across(std::cos(angle), 0.f, std::sin(angle));
		Vec3f lean = Vec3f(-across.z, 0.f, across.x) * rng.get(-0.6f, 0.6f);
		float tall = rng.get(8.f, 18.f);
		static const float left[3] = { 0.01f, 0.40f, 0.66f };
		float u = left[rng.next() % 3];
		card(plant, Grass, foot.pos + Vec3f(0.f, 0.5f, 0.f), across * (tall * 0.6f),
		     (Vec3f(0.f, -1.f, 0.f) + lean) * tall, Vec2f(u, 0.995f), Vec2f(u + 0.32f, 0.54f), tone, 0.15f);
		if(i < 6) {
			// Low moss around the roots of the grass
			float u2 = rng.get(0.56f, 0.72f);
			card(plant, Moss, foot.pos + Vec3f(0.f, 0.6f, 0.f), across * rng.get(5.f, 8.f),
			     (Vec3f(0.f, -0.5f, 0.f) + lean) * rng.get(4.f, 7.f), Vec2f(u2, 0.93f), Vec2f(u2 + 0.24f, 0.72f),
			     Color3f(0.8f, 0.75f, 0.45f), 0.f);
		}
	}
	plant.at = at;
	plant.middle = at.pos;
	return !plant.points[Grass].empty();
}

// ------------------------------------------------------------------------------------------------

//! The cell being grown, a few attempts per frame so that it never causes a stutter
struct Job {
	Vec2s cell = Vec2s(0);
	int kind = Kinds; //!< Kinds: no cell in work
	int attempt = 0;
	Rng rng { 0 };
};

Job g_job;

void startKind(int kind) {
	static const float chance[Kinds] = { 0.35f, 0.25f, 0.55f };
	for(; kind < Kinds; kind++) {
		g_job.rng = seeded(g_job.cell.x, g_job.cell.y, 100 + kind);
		if(g_job.rng.get() < chance[kind] * zoneLook().plants) {
			break;
		}
	}
	g_job.kind = kind;
	g_job.attempt = 0;
}

void attempt() {
	using Grow = bool (*)(Vec2s, Rng &, Plant &);
	static const Grow grow[Kinds] = { growRoots, growMushrooms, growTuft };
	Plant plant;
	plant.kind = Kind(g_job.kind);
	// Only where somebody walking by can notice it
	if(!grow[g_job.kind](g_job.cell, g_job.rng, plant)
	   || !passedBy(plant.at.pos, 180.f, g_job.kind == Root ? 380.f : 120.f)) {
		if(++g_job.attempt == 48) {
			startKind(g_job.kind + 1);
		}
		return;
	}
	plant.phase = g_job.rng.get(0.f, 6.28f);
	if(mode() == Log) {
		static const char * const names[Kinds] = { "roots", "mushrooms", "tuft" };
		Vec4f p = worldToClipSpace(plant.middle);
		LogInfo << "Small plants: " << names[plant.kind] << " at " << plant.middle.x << ' ' << plant.middle.y
		        << ' ' << plant.middle.z << " light " << brightness(surfaceLight(plant.at))
		        << " screen " << (p.w > 0.f ? int(p.x / p.w) : -1) << ' ' << (p.w > 0.f ? int(p.y / p.w) : -1)
		        << " on " << (plant.at.poly->tex ? plant.at.poly->tex->m_texName.string() : "nothing");
	}
	g_plants.push_back(std::move(plant));
	startKind(g_job.kind + 1);
}

//! Spend a fraction of a millisecond growing
void growSome(std::chrono::steady_clock::time_point start) {
	do {
		if(g_job.kind == Kinds) {
			if(g_waiting.empty()) {
				return;
			}
			g_job.cell = g_waiting.back();
			g_waiting.pop_back();
			g_grown.insert((u32(g_job.cell.x) << 16) | u32(g_job.cell.y));
			startKind(0);
		} else {
			attempt();
		}
	} while(std::chrono::steady_clock::now() - start < std::chrono::microseconds(100));
}

/*!
 * With ARX_SMALL_PLANTS=log: grow the whole level once and count what somebody sees from the places
 * where people walk, then forget it all again.
 */
void census() {
	for(int x = 0; x < MAX_BKGX / CellTiles; x++) {
		for(int y = 0; y < MAX_BKGZ / CellTiles; y++) {
			g_job.cell = Vec2s(s16(x), s16(y));
			startKind(0);
			while(g_job.kind != Kinds) {
				attempt();
			}
		}
	}
	std::vector<Vec3f> found[Kinds];
	for(const Plant & plant : g_plants) {
		found[plant.kind].push_back(plant.middle - Vec3f(0.f, 4.f, 0.f));
	}
	LogInfo << "Small plants census: level " << int(u32(g_currentArea)) << ", " << found[Root].size() << " roots, "
	        << found[Tuft].size() << " tufts, " << found[Mushroom].size()
	        << " mushroom places, in sight all around from a walked place: roots " << inSight(found[Root], 575.f)
	        << " tufts " << inSight(found[Tuft], 575.f) << " mushrooms " << inSight(found[Mushroom], 575.f);
	g_plants.clear();
}

//! Queue the cells around the camera that have not been grown yet
void refresh(const Vec3f & center) {
	
	g_refreshPos = center;
	
	g_things.clear();
	for(const Entity & entity : entities.inScene(IO_ITEM | IO_FIX | IO_NPC)) {
		g_things.push_back(entity.initpos);
	}
	
	Vec2s middle = g_tiles->getTile(center);
	int reach = int(Range / (g_backgroundTileSize.x * CellTiles)) + 1;
	std::vector<std::pair<int, Vec2s>> cells;
	for(int x = -reach; x <= reach; x++) {
		for(int y = -reach; y <= reach; y++) {
			Vec2s cell { s16(middle.x / CellTiles + x), s16(middle.y / CellTiles + y) };
			if(cell.x < 0 || cell.y < 0 || g_grown.count((u32(cell.x) << 16) | u32(cell.y))) {
				continue;
			}
			cells.emplace_back(x * x + y * y, cell);
		}
	}
	std::sort(cells.begin(), cells.end(), [](const auto & a, const auto & b) { return a.first > b.first; });
	g_waiting.clear();
	for(const auto & cell : cells) {
		g_waiting.push_back(cell.second);
	}
}

} // anonymous namespace

void reset() {
	g_plants.clear();
	g_grown.clear();
	g_job = Job();
	g_waiting.clear();
	g_things.clear();
	g_refreshPos = Vec3f(-1e9f);
	// Level textures are freed next
	g_loaded = false;
	std::fill(g_skins, g_skins + Skins, nullptr);
}

void render() {
	
	if(mode() == Off || !g_tiles || !g_camera || postprocess::splitPosition() >= 1.f) {
		return;
	}
	
	g_time = std::fmod(g_time + (g_gameTime.isPaused() ? 0.f : toMsf(g_gameTime.lastFrameDuration()) / 1000.f),
	                   3600.f);
	
	auto start = std::chrono::steady_clock::now();
	
	if(!g_loaded) {
		g_loaded = true;
		for(int i = 0; i < Skins; i++) {
			g_skins[i] = TextureContainer::Load(SkinPath[i], TextureContainer::Level);
		}
	}
	
	Vec3f eye = g_camera->m_pos;
	if(!closerThan(eye, g_refreshPos, 200.f)) {
		static int counted = -1;
		if(mode() == Log && counted != int(u32(g_currentArea))) {
			counted = int(u32(g_currentArea));
			refresh(eye); // the things to keep away from
			census();
			g_refreshPos = Vec3f(-1e9f);
			g_grown.clear();
		}
		refresh(eye);
	}
	growSome(std::chrono::steady_clock::now());
	
	for(auto & batch : g_batches) {
		batch.clear();
	}
	
	for(const Plant & plant : g_plants) {
		if(!closerThan(plant.middle, eye, DrawRange)) {
			continue;
		}
		Vec4f clip = worldToClipSpace(plant.middle);
		float margin = 200.f;
		if(clip.w < -100.f || (clip.w > 100.f && (clip.x < -margin * clip.w
		   || clip.x > (float(g_size.width()) + margin) * clip.w))) {
			continue;
		}
		Color3f light = surfaceLight(plant.at);
		float sway = std::sin(g_time * 0.8f + plant.phase);
		float sway2 = std::sin(g_time * 0.53f + plant.phase * 2.f);
		for(int skin = 0; skin < Skins; skin++) {
			for(const Point & point : plant.points[skin]) {
				Vec3f p = point.pos + Vec3f(sway, 0.f, sway2) * (point.sway * 0.9f);
				TexturedVertex vertex;
				worldToClipSpace(p, vertex);
				vertex.color = shade(point.albedo, light).toRGB();
				vertex.uv = point.uv;
				g_batches[skin].push_back(vertex);
			}
		}
	}
	
	size_t triangles = 0;
	for(const auto & batch : g_batches) {
		triangles += batch.size() / 3;
	}
	
	if(mode() == Log) {
		static float total = 0.f, worst = 0.f;
		static int frames = 0;
		float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
		total += ms, worst = std::max(worst, ms);
		if(++frames == 100) {
			LogInfo << "Small plants: " << total / 100.f << " ms CPU per frame without the draw calls, worst " << worst << ", "
			        << triangles << " triangles, " << g_plants.size() << " grown, " << g_waiting.size() << " cells waiting";
			total = 0.f, worst = 0.f, frames = 0;
		}
	}
	
	for(int skin = 0; skin < Skins; skin++) {
		if(g_batches[skin].empty() || !g_skins[skin]) {
			continue;
		}
		UseRenderState state(render3D().alphaCutout(g_skins[skin]->m_pTexture && g_skins[skin]->m_pTexture->hasAlpha()));
		GRenderer->SetTexture(0, g_skins[skin]);
		EERIEDRAWPRIM(Renderer::TriangleList, g_batches[skin].data(), g_batches[skin].size(), true);
	}
	
}

} // namespace smallplants
