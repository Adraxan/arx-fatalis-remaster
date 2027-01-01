/*
 * Arx remaster: small life (moths, spiders, beetles).
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#include "scene/SmallLife.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "animation/Animation.h"
#include "animation/AnimationRender.h"
#include "core/Core.h"
#include "core/GameTime.h"
#include "game/Camera.h"
#include "game/Player.h"
#include "graphics/Draw.h"
#include "graphics/Math.h"
#include "graphics/GraphicsTypes.h"
#include "graphics/Renderer.h"
#include "graphics/ZoneLook.h"
#include "graphics/data/Mesh.h"
#include "graphics/data/TextureContainer.h"
#include "graphics/opengl/PostProcess.h"
#include "io/log/Logger.h"
#include "scene/Light.h"
#include "scene/Object.h"
#include "scene/Scenery.h"
#include "scene/Tiles.h"

namespace smalllife {

namespace {

using namespace scenery;

constexpr float Range = 1500.f; //!< creatures are only handled this close to the camera
constexpr float DrawRange = 650.f;
constexpr float GrowRange = 150.f; //!< over this last part creatures shrink to nothing instead of popping
constexpr size_t MaxMothTorches = 4;
constexpr float SpiderChance = 0.07f; //!< per tile
constexpr float BeetleChance = 0.06f;

enum Mode { Off, On, Log, Show };

Mode mode() {
	static const Mode value = [] {
		const char * env = std::getenv("ARX_SMALL_LIFE");
		if(!env) {
			return On;
		}
		return !std::strcmp(env, "off") ? Off : !std::strcmp(env, "show") ? Show
		       : !std::strcmp(env, "log") ? Log : On;
	}();
	return value;
}

enum Kind { Spider, Beetle };

struct Creature {
	Kind kind;
	Surface at;
	Vec3f dir; //!< heading, tangent to the surface
	Rng rng;
	float wait; //!< seconds until the next walk
	float walk = 0.f; //!< distance left to go
	float speed = 0.f;
	float gait = 0.f; //!< distance walked, drives the legs
	float fade = 1.f; //!< shrinks to 0 while slipping into a crack
	bool fleeing = false;
	bool leaving = false;
};

//! One moth's own looks, temper and times
struct Moth {
	float size = 1.f;
	Color3f tint = Color3f::black;
	float pace = 1.f; //!< how fast it wanders
	float reach = 85.f; //!< how far it usually strays
	float a = 0.f, b = 0.f, c = 0.f; //!< phases of its wandering
	float cycle = 60.f, start = 0.f; //!< seconds: flying, sitting, flying, gone, again
	float sitFrom = 0.f, sitFor = 0.f, away = 0.f;
	bool canSit = false;
	Surface seat;
	Vec3f perch = Vec3f(0.f); //!< the seat as angle, radius and distance from the wall
};

struct Torch {
	size_t light; //!< index in g_staticLights
	Rng rng;
	int moths;
	int planes;
	Vec4f plane[4]; //!< nearby walls the moths stay out of: normal and distance
	int wall; //!< the plane behind the flame, or -1
	std::array<Moth, 2> moth;
};

std::vector<Creature> g_creatures;
std::vector<Torch> g_torches;
std::bitset<MAX_BKGX * MAX_BKGZ> g_visited;
//! Triangles collected for one texture, drawn in one call
struct Batch {
	TextureContainer * texture = nullptr;
	std::vector<TexturedVertex> vertices;
};

/*!
 * Borrowed from the installed game at run time: the spider model (our own copy, never an
 * entity) and two textures. A creature whose pieces are missing is left out.
 */
struct Assets {
	bool loaded = false;
	std::unique_ptr<EERIE_3DOBJ> spider;
	ANIM_HANDLE * wait = nullptr;
	ANIM_HANDLE * walk = nullptr;
	TextureContainer * fur = nullptr;   //!< the bat's fur, for moth wings
	TextureContainer * plate = nullptr; //!< black armor plate, for beetle shells
	Vec3f middle = Vec3f(0.f); //!< center of the spider model, at foot height
	Vec3f ahead = Vec3f(0.f, 0.f, 1.f); //!< where its eyes look
	float scale = 1.f;
	// The current pose, shared by all spiders that are in the same one
	const ANIM_HANDLE * posed = nullptr;
	float posedPhase = 0.f;
	std::vector<Vec3f> points;
	std::vector<Vec3f> normals;
};

enum { Plain, Fur, Plate, Skin, Batches };

Assets g_assets;
Batch g_batches[Batches];

/*!
 * Pose our copy of the spider at some point (0 to 1) of an animation. The frame is set by
 * hand: no entity, no sounds, no timers, and nothing shared with the game's spiders.
 */
void pose(EERIE_3DOBJ & object, const ANIM_HANDLE * anim, float phase) {
	AnimLayer layers[MAX_ANIM_LAYERS];
	layers[0].cur_anim = anim;
	const EERIE_ANIM * data = layers[0].currentAltAnim();
	if(data && data->frames.size() > 1) {
		float frame = (phase - std::floor(phase)) * float(data->frames.size() - 1);
		layers[0].currentFrame = std::min(long(frame), long(data->frames.size()) - 2);
		layers[0].currentInterpolation = frame - float(layers[0].currentFrame);
	}
	EERIEDrawAnimQuatUpdate(&object, layers, Anglef(), Vec3f(0.f), 0, nullptr, false);
}
Vec3f g_refreshPos(-1e9f);
float g_time = 0.f;

void loadAssets() {
	
	g_assets.loaded = true;
	g_assets.fur = TextureContainer::Load("graph/obj3d/textures/npc_bat", TextureContainer::Level);
	g_assets.plate = TextureContainer::Load("graph/obj3d/textures/npc_ylside_body", TextureContainer::Level);
	
	auto object = loadObject("graph/obj3d/interactive/npc/spider_base/spider_base.teo", false);
	if(!object || !object->m_skeleton || object->vertexlist.empty() || object->facelist.empty()) {
		return;
	}
	g_assets.wait = EERIE_ANIMMANAGER_Load("graph/obj3d/anims/npc/spider_wait.tea");
	g_assets.walk = EERIE_ANIMMANAGER_Load("graph/obj3d/anims/npc/spider_walk.tea");
	if(!g_assets.wait || !g_assets.walk) {
		return;
	}
	pose(*object, g_assets.wait, 0.f);
	
	Vec3f origin = object->vertexWorldPositions[object->origin].v;
	Vec3f min(1e9f), max(-1e9f);
	for(const EERIE_VERTEX & vertex : object->vertexWorldPositions) {
		min = glm::min(min, vertex.v - origin);
		max = glm::max(max, vertex.v - origin);
	}
	g_assets.middle = Vec3f((min.x + max.x) * 0.5f, max.y, (min.z + max.z) * 0.5f); // y points down
	float span = std::max(max.x - min.x, max.z - min.z);
	if(span < 1.f) {
		return;
	}
	g_assets.scale = 7.5f / span;
	
	// The eyes are a small region of the skin: that side of the model is its front
	Vec3f eyes(0.f);
	int count = 0;
	for(const EERIE_FACE & face : object->facelist) {
		float u = (face.u[0] + face.u[1] + face.u[2]) / 3.f, v = (face.v[0] + face.v[1] + face.v[2]) / 3.f;
		if(u > 0.52f && u < 0.78f && v > 0.66f && v < 0.84f) {
			for(VertexId id : face.vid) {
				eyes += object->vertexWorldPositions[id].v - origin - g_assets.middle;
				count++;
			}
		}
	}
	eyes.y = 0.f;
	if(count && glm::length(eyes) > 0.01f) {
		// The model is built along one of its axes
		g_assets.ahead = std::abs(eyes.x) > std::abs(eyes.z) ? Vec3f(eyes.x > 0.f ? 1.f : -1.f, 0.f, 0.f)
		                                                     : Vec3f(0.f, 0.f, eyes.z > 0.f ? 1.f : -1.f);
	}
	
	if(mode() == Log) {
		LogInfo << "Small life: spider model " << object->facelist.size() << " faces, size "
		        << (max.x - min.x) << ' ' << (max.y - min.y) << ' ' << (max.z - min.z) << " front "
		        << g_assets.ahead.x << ' ' << g_assets.ahead.z << " from " << count;
	}
	
	g_assets.spider = std::move(object);
}

bool nearLamp(const Vec3f & pos) {
	for(const EERIE_LIGHT & light : g_staticLights) {
		if(light.m_exists && closerThan(light.pos, pos, 420.f)) {
			return true;
		}
	}
	return false;
}

/*!
 * Pick a resting place among the polygons of one tile: walls and ceilings for spiders,
 * floors for beetles. Spiders prefer corners, beetles the dark.
 */
bool findHome(Vec2s index, Kind kind, Rng & rng, Surface & result) {
	const auto & polygons = g_tiles->get(index).polygons();
	if(polygons.empty()) {
		return false;
	}
	for(int attempt = 0; attempt < 16; attempt++) {
		const EERIEPOLY & poly = polygons[rng.next() % polygons.size()];
		if(!solid(poly)) {
			continue;
		}
		int k = int(rng.next() % u32(triangleCount(poly)));
		Vec3f n = faceNormal(poly, k);
		if(kind == Beetle ? n.y > -0.9f : n.y < -0.4f) {
			continue;
		}
		int i[3];
		triangle(k, i);
		Vec3f w(rng.get(0.05f, 1.f), rng.get(0.05f, 1.f), rng.get(0.05f, 1.f));
		if(kind == Spider) {
			w[rng.next() % 3] += 3.f; // towards a vertex, where corners usually are
		}
		w /= w.x + w.y + w.z;
		Vec3f p = poly.v[i[0]].p * w.x + poly.v[i[1]].p * w.y + poly.v[i[2]].p * w.z;
		Surface at { &poly, p, n, w, k };
		// Where somebody walking by can see it, near a place that has a light
		if(!passedBy(p, 130.f, 210.f) || !nearLamp(p)) {
			continue;
		}
		// Must have open air above it
		if(blocked(p + n * 1.5f, p + n * 30.f) || underLiquid(p)) {
			continue;
		}
		float light = brightness(surfaceLight(at));
		if(kind == Beetle) {
			// At the foot of a wall
			Vec3f from = p + n * 5.f;
			if(light > 120.f || (!blocked(from, from + Vec3f(45.f, 0.f, 0.f)) && !blocked(from, from - Vec3f(45.f, 0.f, 0.f))
			   && !blocked(from, from + Vec3f(0.f, 0.f, 45.f)) && !blocked(from, from - Vec3f(0.f, 0.f, 45.f)))) {
				continue;
			}
		} else if(attempt < 12) {
			Vec3f side = anyTangent(n, rng), other = glm::cross(n, side);
			Vec3f from = p + n * 3.f;
			if(!blocked(from, from + side * 30.f) && !blocked(from, from - side * 30.f)
			   && !blocked(from, from + other * 30.f) && !blocked(from, from - other * 30.f)) {
				continue;
			}
		}
		result = at;
		return true;
	}
	return false;
}

std::string onScreen(const Vec3f & pos) {
	Vec4f p = worldToClipSpace(pos);
	if(p.w <= 0.f) {
		return " behind";
	}
	return " screen " + std::to_string(int(p.x / p.w)) + ' ' + std::to_string(int(p.y / p.w));
}

void addCreature(Kind kind, const Surface & at, Rng rng) {
	for(const Creature & other : g_creatures) {
		if(!fartherThan(other.at.pos, at.pos, 250.f)) {
			return;
		}
	}
	Creature creature { kind, at, anyTangent(at.normal, rng), rng, rng.get(2.f, 20.f) };
	g_creatures.push_back(creature);
	if(mode() == Log) {
		LogInfo << "Small life: " << (kind == Spider ? "spider" : "beetle") << " at " << at.pos.x
		        << ' ' << at.pos.y << ' ' << at.pos.z << " normal y " << at.normal.y
		        << " light " << brightness(surfaceLight(at))
		        << " distance " << glm::distance(at.pos, g_camera->m_pos) << onScreen(at.pos);
	}
}

// The whole visible flame, measured on screen: a tall shape from the light upwards
constexpr float FlameHeight = 85.f;
constexpr float FlameWidth = 25.f; //!< to each side
constexpr float FlameGap = 40.f;   //!< what moths usually keep clear around it, at the least 30

//! The nearest point of the flame's middle line (y points down)
Vec3f flameAxis(const Vec3f & pos, const Vec3f & flame) {
	return Vec3f(flame.x, glm::clamp(pos.y, flame.y - FlameHeight, flame.y), flame.z);
}

float fromFlame(const Vec3f & pos, const Vec3f & flame) {
	return glm::distance(pos, flameAxis(pos, flame)) - FlameWidth;
}

/*!
 * Loose fluttering, never a steady circle: beside the flame and below it, close to the lit wall,
 * so that it is rarely between the flame and somebody in the room.
 *
 * 
eturn angle (0 to one side, a quarter turn straight down), radius and distance from the wall
 */
Vec3f wander(const Moth & moth, float time) {
	// Speeding up and nearly stopping again
	float t = time * moth.pace + 0.9f * std::sin(time * moth.pace * 0.9f + moth.a) + 0.35f * std::sin(time * 2.3f + moth.b);
	float swing = 0.65f * std::sin(t * 0.31f + moth.a) + 0.25f * std::sin(t * 0.83f + moth.b)
	              + 0.1f * std::sin(t * 2.1f + moth.c);
	float angle = glm::radians(90.f + 115.f * swing);
	float radius = moth.reach + 16.f * std::sin(t * 0.47f + moth.b) + 9.f * std::sin(t * 1.19f + moth.c)
	               + 3.f * std::sin(time * 9.f + moth.b) * std::sin(time * 2.7f + moth.a);
	float depth = 17.f + 11.f * std::sin(t * 0.71f + moth.c) + 3.f * std::sin(time * 7.f + moth.c);
	return Vec3f(angle, radius, depth);
}

float ease(float t) {
	t = glm::clamp(t, 0.f, 1.f);
	return t * t * (3.f - 2.f * t);
}

struct MothState {
	Vec3f pos;
	float there; //!< 0 while it is gone
	float sitting; //!< 1 on the wall
};

MothState mothState(const Torch & torch, const Moth & moth, float time) {
	float u = std::fmod(time + moth.start, moth.cycle);
	MothState state;
	state.there = ease(u / 2.5f) * ease((moth.cycle - moth.away - u) / 2.5f);
	state.sitting = moth.canSit ? ease((u - moth.sitFrom) / 1.8f) * ease((moth.sitFrom + moth.sitFor - u) / 0.7f) : 0.f;
	Vec3f flame = g_staticLights[torch.light].pos;
	// Mixed as angle and radius, so that the way to the wall never leads through the flame
	Vec3f at = glm::mix(wander(moth, time), moth.perch, state.sitting);
	// Comes from further off and leaves the same way
	at.y *= 1.f + 1.2f * (1.f - state.there);
	float twitch = 2.f * (1.f - state.sitting) * std::sin(time * 13.f + moth.a);
	Vec3f down(0.f, std::sin(at.x) * at.y + twitch, 0.f);
	Vec3f p;
	if(torch.wall >= 0) {
		Vec3f n(torch.plane[torch.wall]);
		Vec3f along = glm::normalize(glm::cross(n, Vec3f(0.f, -1.f, 0.f)));
		Vec3f foot = flame - n * (glm::dot(flame, n) - torch.plane[torch.wall].w);
		p = foot + along * (std::cos(at.x) * at.y) + down + n * at.z;
	} else {
		// Free standing: all around, level with the flame and below
		float around = at.x * 2.f + moth.c;
		p = flame + Vec3f(std::cos(around), 0.f, std::sin(around)) * (at.y * (1.f - 0.3f * std::sin(at.x))) + down * 0.7f;
	}
	if(state.sitting < 1.f) {
		for(int i = 0; i < torch.planes; i++) {
			Vec3f n(torch.plane[i]);
			float depth = 3.f - (glm::dot(p, n) - torch.plane[i].w);
			if(depth > 0.f) {
				p += n * depth;
			}
		}
		// Keep the distance
		Vec3f out = p - flameAxis(p, flame);
		float length = glm::length(out);
		float least = FlameWidth + FlameGap - 4.f + 4.f * std::sin(time * 1.7f + moth.a);
		if(length > 1.f && length < least) {
			p += out * (least / length - 1.f) * (1.f - state.sitting);
		}
	}
	state.pos = p;
	return state;
}

void addTorch(size_t index) {
	const EERIE_LIGHT & light = g_staticLights[index];
	Vec3f p = light.pos;
	Rng rng = seeded(int(std::floor(p.x / 20.f)), int(std::floor(p.z / 20.f)), 10 + int(p.y / 20.f) * 16);
	Torch torch { index, rng, 0, 0, { }, -1, { } };
	// About one torch in five, mostly with one
	if(torch.rng.get() < 0.2f * zoneLook().moths) {
		torch.moths = torch.rng.get() < 0.85f ? 1 : 2;
	}
	auto tile = g_tiles->getTile(p);
	if(torch.moths && tile) {
		for(const EERIEPOLY & poly : tile.intersectingPolygons()) {
			if(!solid(poly) || torch.planes == 4) {
				continue;
			}
			Vec3f n = faceNormal(poly, 0);
			float distance = glm::dot(p - poly.v[0].p, n);
			if(distance < 8.f || distance > 60.f
			   || p.x < poly.min.x - 40.f || p.x > poly.max.x + 40.f
			   || p.y < poly.min.y - 40.f || p.y > poly.max.y + 40.f
			   || p.z < poly.min.z - 40.f || p.z > poly.max.z + 40.f) {
				continue;
			}
			Vec4f plane(n, glm::dot(poly.v[0].p, n));
			bool known = false;
			for(int k = 0; k < torch.planes; k++) {
				known = known || glm::dot(Vec3f(torch.plane[k]), n) > 0.9f;
			}
			if(!known) {
				torch.plane[torch.planes++] = plane;
			}
		}
	}
	float closest = 1e9f;
	for(int k = 0; k < torch.planes; k++) {
		float distance = std::abs(glm::dot(p, Vec3f(torch.plane[k])) - torch.plane[k].w);
		if(std::abs(torch.plane[k].y) < 0.5f && distance < closest) {
			closest = distance, torch.wall = k;
		}
	}
	for(int i = 0; i < torch.moths; i++) {
		Moth & moth = torch.moth[size_t(i)];
		Rng & own = torch.rng;
		moth.size = own.get(0.95f, 1.35f);
		float shade = own.get(0.75f, 1.1f);
		moth.tint = Color3f(0.62f, own.get(0.44f, 0.50f), own.get(0.28f, 0.35f)) * shade;
		moth.pace = own.get(0.55f, 1.25f);
		moth.reach = own.get(80.f, 96.f);
		moth.a = own.get(0.f, 6.28f), moth.b = own.get(0.f, 6.28f), moth.c = own.get(0.f, 6.28f);
		moth.cycle = own.get(40.f, 90.f);
		moth.start = own.get(0.f, moth.cycle);
		moth.sitFrom = moth.cycle * own.get(0.15f, 0.35f);
		moth.sitFor = moth.cycle * own.get(0.15f, 0.35f);
		moth.away = moth.cycle * own.get(0.08f, 0.3f);
		// A place on the wall beside the flame or below it
		for(int attempt = 0; attempt < 8 && !moth.canSit && torch.wall >= 0; attempt++) {
			const Vec4f & plane = torch.plane[torch.wall];
			Vec3f n(plane);
			Vec3f along = glm::normalize(glm::cross(n, Vec3f(0.f, -1.f, 0.f)));
			float angle = own.get(-0.1f, 1.f) * (glm::pi<float>() * 0.5f);
			if(own.get() < 0.5f) {
				angle = glm::pi<float>() - angle;
			}
			float radius = own.get(75.f, 105.f);
			Vec3f spot = p - n * (glm::dot(p, n) - plane.w)
			             + along * (std::cos(angle) * radius) + Vec3f(0.f, std::sin(angle) * radius, 0.f);
			moth.canSit = surfaceAt(spot, n, moth.seat)
			              && !blocked(moth.seat.pos + n * 1.f, moth.seat.pos + n * 8.f);
			moth.perch = Vec3f(angle, radius, 0.7f);
		}
	}
	g_torches.push_back(torch);
	if(mode() == Log && torch.moths) {
		// How close to the flame do they come in ten minutes?
		float nearest = 1e9f;
		for(int i = 0; i < torch.moths; i++) {
			for(float time = 0.f; time < 600.f; time += 0.05f) {
				MothState state = mothState(torch, torch.moth[size_t(i)], time);
				if(state.there > 0.5f) {
					nearest = std::min(nearest, fromFlame(state.pos, p));
				}
			}
		}
		LogInfo << "Small life: moths stay " << nearest << " from the flame's edge";
	}
	if(mode() == Log) {
		LogInfo << "Small life: " << torch.moths << " moths at " << p.x << ' ' << p.y << ' ' << p.z
		        << " eye " << g_camera->m_pos.x << ' ' << g_camera->m_pos.y << ' ' << g_camera->m_pos.z << " planes " << torch.planes;
	}
}

/*!
 * With ARX_SMALL_LIFE=log: fill the whole level once and count what somebody sees from the places
 * where people walk. Works on its own list; the game's small life is not touched.
 */
void census() {
	std::vector<Creature> kept;
	kept.swap(g_creatures);
	for(int x = 0; x < MAX_BKGX; x++) {
		for(int y = 0; y < MAX_BKGZ; y++) {
			Vec2s index { s16(x), s16(y) };
			if(!TileData::isTileValid(index)) {
				continue;
			}
			for(Kind kind : { Spider, Beetle }) {
				Rng rng = seeded(x, y, kind);
				Surface at;
				float chance = kind == Spider ? SpiderChance * zoneLook().spiders : BeetleChance * zoneLook().beetles;
				if(rng.get() < chance && findHome(index, kind, rng, at)) {
					addCreature(kind, at, rng);
				}
			}
		}
	}
	std::vector<Vec3f> found[2];
	for(const Creature & creature : g_creatures) {
		found[creature.kind].push_back(creature.at.pos + creature.at.normal * 4.f);
	}
	LogInfo << "Small life census: level " << int(u32(g_currentArea)) << ", " << g_creatures.size()
	        << " creatures, in sight all around from a walked place: spiders "
	        << inSight(found[Spider], DrawRange - GrowRange * 0.5f) << " beetles "
	        << inSight(found[Beetle], DrawRange - GrowRange * 0.5f);
	g_creatures.swap(kept);
}

//! Populate the surroundings. Only runs when the camera has moved a good step.
void refresh(const Vec3f & center) {
	
	g_refreshPos = center;
	
	Vec2s middle = g_tiles->getTile(center);
	int reach = int(Range / g_backgroundTileSize.x);
	for(int x = middle.x - reach; x <= middle.x + reach; x++) {
		for(int y = middle.y - reach; y <= middle.y + reach; y++) {
			Vec2s index { s16(x), s16(y) };
			if(!TileData::isTileValid(index) || g_visited.test(size_t(x) * MAX_BKGZ + size_t(y))) {
				continue;
			}
			g_visited.set(size_t(x) * MAX_BKGZ + size_t(y));
			for(Kind kind : { Spider, Beetle }) {
				Rng rng = seeded(x, y, kind);
				Surface at;
				float chance = kind == Spider ? SpiderChance * zoneLook().spiders : BeetleChance * zoneLook().beetles;
				if(rng.get() < chance && findHome(index, kind, rng, at)) {
					addCreature(kind, at, rng);
				}
			}
		}
	}
	
	g_torches.clear();
	std::vector<std::pair<float, size_t>> flames;
	for(size_t i = 0; i < g_staticLights.size(); i++) {
		const EERIE_LIGHT & light = g_staticLights[i];
		if((light.extras & EXTRAS_SPAWNFIRE) && !(light.extras & EXTRAS_FIREPLACE)
		   && closerThan(light.pos, center, Range)) {
			flames.emplace_back(glm::distance(light.pos, center), i);
		}
	}
	std::sort(flames.begin(), flames.end());
	for(const auto & flame : flames) {
		addTorch(flame.second);
		if(!g_torches.back().moths) {
			g_torches.pop_back();
		}
		if(g_torches.size() == MaxMothTorches) {
			break;
		}
	}
	
}

// ------------------------------------------------------------------------------------------------
// Drawing: a few flat triangles each

struct Corner {
	Vec3f pos;
	Color3f color;
	Vec2f uv = Vec2f(0.f);
};

void emit(const Corner & a, const Corner & b, const Corner & c, int batch = Plain) {
	for(const Corner & corner : { a, b, c }) {
		TexturedVertex vertex;
		worldToClipSpace(corner.pos, vertex);
		vertex.color = corner.color.toRGB();
		vertex.uv = corner.uv;
		g_batches[batch].vertices.push_back(vertex);
	}
}

//! A rounded body part, shaded per vertex so that no facets show
void dome(const Vec3f & center, const Vec3f & forward, const Vec3f & side, const Vec3f & up,
          float length, float width, float height, const Color3f & color, const Color3f & sheen,
          int batch = Plain) {
	constexpr int Segments = 10;
	Vec3f lit = glm::normalize(up + forward * 0.45f + side * 0.55f);
	Vec3f half = glm::normalize(lit + glm::normalize(g_camera->m_pos - center));
	auto corner = [&](int i, float radius, float rise) {
		float angle = float(i % Segments) * (2.f * glm::pi<float>() / float(Segments));
		float x = std::cos(angle) * radius, y = std::sin(angle) * radius;
		Vec3f normal = glm::normalize(forward * (x / length) + side * (y / width) + up * (rise / height));
		float gloss = std::pow(std::max(glm::dot(normal, half), 0.f), 14.f);
		Color3f c = color * (0.45f + 0.8f * std::max(glm::dot(normal, lit), 0.f));
		c.r += sheen.r * gloss, c.g += sheen.g * gloss, c.b += sheen.b * gloss;
		Vec2f uv(0.19f + y * 0.11f, 0.69f - x * 0.11f);
		return Corner { center + forward * (x * length) + side * (y * width) + up * (rise * height), c, uv };
	};
	Corner top = corner(0, 0.f, 1.f);
	for(int i = 0; i < Segments; i++) {
		Corner a = corner(i, 1.f, 0.05f), b = corner(i + 1, 1.f, 0.05f);
		Corner c = corner(i, 0.72f, 0.7f), d = corner(i + 1, 0.72f, 0.7f);
		emit(a, b, c, batch);
		emit(b, d, c, batch);
		emit(c, d, top, batch);
	}
}

//! A thin strip tapering from one width to another
void limb(const Vec3f & a, const Vec3f & b, const Vec3f & up, float widthA, float widthB,
          const Color3f & color) {
	Vec3f across = glm::cross(b - a, up);
	float length = glm::length(across);
	if(length < 0.001f) {
		return;
	}
	across *= 0.5f / length;
	Corner p { a + across * widthA, color }, q { a - across * widthA, color };
	Corner r { b - across * widthB, color }, t { b + across * widthB, color };
	emit(p, q, r);
	emit(p, r, t);
}

//! Model space points and smooth normals of one pose, x to the side, y up, z ahead
void poseSpider(const ANIM_HANDLE * anim, float phase) {
	
	phase = std::floor((phase - std::floor(phase)) * 32.f) / 32.f;
	if(anim == g_assets.posed && phase == g_assets.posedPhase) {
		return;
	}
	g_assets.posed = anim;
	g_assets.posedPhase = phase;
	
	EERIE_3DOBJ & object = *g_assets.spider;
	pose(object, anim, phase);
	
	Vec3f ahead = g_assets.ahead, across(ahead.z, 0.f, -ahead.x);
	Vec3f origin = object.vertexWorldPositions[object.origin].v;
	g_assets.points.clear();
	for(const EERIE_VERTEX & vertex : object.vertexWorldPositions) {
		Vec3f p = vertex.v - origin - g_assets.middle;
		g_assets.points.emplace_back(glm::dot(p, across), -p.y, glm::dot(p, ahead));
	}
	
	// Normals of the posed shape, shared between faces so that it looks rounded
	g_assets.normals.assign(g_assets.points.size(), Vec3f(0.f));
	for(const EERIE_FACE & face : object.facelist) {
		Vec3f a = g_assets.points[size_t(face.vid[0].handleData())];
		Vec3f n = glm::cross(g_assets.points[size_t(face.vid[1].handleData())] - a,
		                     g_assets.points[size_t(face.vid[2].handleData())] - a);
		for(VertexId id : face.vid) {
			g_assets.normals[size_t(id.handleData())] += n;
		}
	}
	for(Vec3f & n : g_assets.normals) {
		float length = glm::length(n);
		n = length > 0.f ? n / length : Vec3f(0.f, 1.f, 0.f);
	}
	
}

//! The game's spider, shrunk, in its own walking and waiting poses
void drawSpider(const Creature & creature, const Color3f & light) {
	
	if(!g_assets.spider) {
		return;
	}
	
	if(creature.walk > 0.f) {
		poseSpider(g_assets.walk, creature.gait / 9.f);
	} else {
		poseSpider(g_assets.wait, g_time * 0.12f);
	}
	
	Vec3f up = creature.at.normal;
	Vec3f forward = creature.dir;
	Vec3f side = glm::cross(up, forward);
	Vec3f base = creature.at.pos + up * 0.15f;
	Vec3f lit = glm::normalize(up + forward * 0.45f + side * 0.55f);
	Vec3f local(glm::dot(lit, side), glm::dot(lit, up), glm::dot(lit, forward));
	float scale = g_assets.scale * creature.fade;
	Color3f tint = shade(Color3f(0.50f, 0.37f, 0.27f), light);
	
	// Transform every vertex only once
	static std::vector<TexturedVertex> vertices;
	vertices.clear();
	for(size_t i = 0; i < g_assets.points.size(); i++) {
		Vec3f p = g_assets.points[i] * scale;
		TexturedVertex vertex;
		worldToClipSpace(base + side * p.x + up * p.y + forward * p.z, vertex);
		float facing = std::abs(glm::dot(g_assets.normals[i], local));
		vertex.color = (tint * (0.55f + 0.65f * facing)).toRGB();
		vertices.push_back(vertex);
	}
	
	const EERIE_3DOBJ & object = *g_assets.spider;
	for(const EERIE_FACE & face : object.facelist) {
		if((face.facetype & (POLY_TRANS | POLY_HIDE)) || face.material == MaterialId()
		   || !object.materials[face.material]) {
			continue;
		}
		g_batches[Skin].texture = object.materials[face.material];
		for(int k = 0; k < 3; k++) {
			TexturedVertex vertex = vertices[size_t(face.vid[k].handleData())];
			vertex.uv = Vec2f(face.u[k], face.v[k]);
			g_batches[Skin].vertices.push_back(vertex);
		}
	}
	
}

void drawBeetle(const Creature & creature, const Color3f & light) {
	
	if(!g_assets.plate) {
		return;
	}
	
	float size = creature.fade * 1.3f;
	Vec3f up = creature.at.normal;
	Vec3f forward = creature.dir;
	Vec3f side = glm::cross(up, forward);
	Vec3f base = creature.at.pos + up * (0.4f * size);
	
	auto at = [&](float f, float s, float h) {
		return base + (forward * f + side * s + up * h) * size;
	};
	
	// The plate is dark by itself; the glint brings out its metal
	Color3f body = shade(Color3f(0.36f, 0.27f, 0.20f), light);
	Color3f sheen = shade(Color3f(0.55f, 0.50f, 0.42f), light);
	Color3f legs = shade(Color3f(0.070f, 0.047f, 0.030f), light);
	
	for(int leg = 0; leg < 3; leg++) {
		for(float s : { -1.f, 1.f }) {
			// Neighbouring legs move in opposite phase
			bool odd = (leg % 2 == 0) == (s > 0.f);
			float swing = std::sin(creature.gait * 2.5f + (odd ? 0.f : glm::pi<float>())) * 0.45f
			              * (creature.walk > 0.f ? 1.f : 0.f);
			float spread = float(leg - 1); // back to front
			Vec3f hip = at(spread * 0.6f, s * 0.4f, 0.5f);
			Vec3f knee = at(spread * 1.2f + swing * 0.3f, s * 1.25f, 0.6f);
			Vec3f foot = at(spread * 2.0f + swing * 0.5f, s * 1.65f, -0.2f);
			limb(hip, knee, up, 0.30f * size, 0.20f * size, legs);
			limb(knee, foot, up, 0.20f * size, 0.06f * size, legs);
		}
	}
	
	dome(at(-0.25f, 0.f, 0.2f), forward, side, up, 1.45f * size, 0.95f * size, 0.85f * size, body, sheen, Plate);
	dome(at(1.3f, 0.f, 0.2f), forward, side, up, 0.55f * size, 0.6f * size, 0.45f * size, body, sheen, Plate);
	limb(at(-1.45f, 0.f, 0.75f), at(0.8f, 0.f, 1.07f), up, 0.04f * size, 0.1f * size, legs * 0.6f);
	for(float s : { -1.f, 1.f }) {
		limb(at(1.7f, s * 0.25f, 0.4f), at(2.6f, s * 0.9f, 0.3f), up, 0.13f * size, 0.04f * size, legs);
	}
	
}

void drawCrawler(const Creature & creature, const Color3f & light) {
	if(creature.kind == Spider) {
		drawSpider(creature, light);
	} else {
		drawBeetle(creature, light);
	}
}

void drawMoth(const Vec3f & pos, const Vec3f & forward, const Vec3f & above, float flap,
              float fold, float size, const Color3f & tint, const Color3f & light) {
	Vec3f side = glm::cross(above, forward);
	float length = glm::length(side);
	if(length < 0.01f) {
		return;
	}
	side /= length;
	Vec3f up = glm::cross(forward, side);
	if(glm::dot(up, above) < 0.f) {
		up = -up;
	}
	if(!g_assets.fur) {
		return;
	}
	// The fur is mid grey: tinted towards dusty brown
	Color3f wing = shade(tint, light);
	// Outline of one wing: distance out and along the body, with a ragged edge
	static const Vec2f outline[] = {
		{ 0.15f, 0.55f }, { 0.9f, 1.05f }, { 1.7f, 1.22f }, { 2.3f, 1.05f }, { 2.52f, 0.66f },
		{ 2.33f, 0.42f }, { 2.36f, 0.05f }, { 1.98f, -0.14f }, { 2.0f, -0.55f }, { 1.62f, -0.92f },
		{ 1.3f, -0.93f }, { 1.05f, -1.3f }, { 0.62f, -1.22f }, { 0.4f, -1.0f }, { 0.1f, -0.6f }
	};
	constexpr int Points = int(sizeof(outline) / sizeof(outline[0]));
	for(float s : { -1.f, 1.f }) {
		Vec3f out = side * (s * std::cos(flap)) + up * std::sin(flap);
		auto corner = [&](int i, float scale, float tone) {
			Vec2f p = outline[i] * scale;
			Vec2f uv(0.08f + p.x * 0.14f, 0.83f - p.y * 0.055f);
			// Folded wings lie narrow and swept back over the body
			Vec2f lies(p.x * (1.f - 0.6f * fold), p.y * (1.f - 0.1f * fold) - p.x * 0.55f * fold);
			return Corner { pos + (out * lies.x + forward * lies.y) * size, wing * tone, uv };
		};
		Corner root { pos, wing * 0.55f, Vec2f(0.08f, 0.83f) };
		for(int i = 0; i + 1 < Points; i++) {
			// Pale at the middle, a darker band, then a thinner dusty fringe
			float blotch = (i % 3 == 1) ? 0.75f : 1.f;
			Corner a = corner(i, 0.45f, 1.05f * blotch), b = corner(i + 1, 0.45f, 1.05f);
			Corner c = corner(i, 0.73f, 0.45f), d = corner(i + 1, 0.73f, 0.5f * blotch);
			Corner e = corner(i, 1.f, 0.85f * blotch), f = corner(i + 1, 1.f, 0.8f);
			emit(root, a, b, Fur);
			emit(a, c, d, Fur);
			emit(a, d, b, Fur);
			emit(c, e, f, Fur);
			emit(c, f, d, Fur);
		}
		limb(pos + forward * (0.8f * size), pos + (forward * 1.8f + side * (s * 0.65f) + up * 0.3f) * size, up,
		     0.1f * size, 0.05f * size, wing * 0.5f);
	}
	dome(pos, forward, side, up, size, 0.3f * size, 0.35f * size, wing * 0.28f, Color3f::black);
}

//! Light on something in the air: the level lights around it, facing the brightest side
Color3f airLight(const Vec3f & pos, const Vec3f & towards) {
	ShaderLight lights[llightsSize];
	size_t count;
	UpdateLlights(lights, count, pos, false);
	ColorMod mod;
	mod.ambientColor = Color3f::black;
	mod.factor = Color3f::white;
	mod.term = Color3f::black;
	Color c = Color::fromRGBA(ApplyLight(lights, count, pos, towards, mod, 0.7f));
	return Color3f(c.r, c.g, c.b);
}

//! A moth would only be a dot against the blaze: none in front of the flame's core or inside it
float clearOfFlame(const Vec3f & pos, const Vec3f & flame) {
	Vec3f core = flame - Vec3f(0.f, 0.45f * FlameHeight, 0.f);
	Vec3f to = core - g_camera->m_pos, ray = pos - g_camera->m_pos;
	float along = glm::dot(ray, to);
	if(along <= 0.f) {
		return 1.f;
	}
	Vec3f off = g_camera->m_pos + ray * (glm::dot(to, to) / along) - core;
	float wide = FlameWidth + 14.f, tall = 0.65f * FlameHeight + 10.f; // with some dark wall between
	float inside = std::sqrt((off.x * off.x + off.z * off.z) / (wide * wide) + off.y * off.y / (tall * tall));
	return ease((inside - 0.9f) / 0.3f);
}

//! Dusty wings never light up, however close the flame is
Color3f dim(const Color3f & light) {
	float most = std::max(light.r, std::max(light.g, light.b));
	return most > 120.f ? light * (120.f / most) : light;
}

void drawMoths(const Torch & torch, float time) {
	Vec3f flame = g_staticLights[torch.light].pos;
	for(int i = 0; i < torch.moths; i++) {
		const Moth & moth = torch.moth[size_t(i)];
		MothState state = mothState(torch, moth, time);
		float size = moth.size * state.there * glm::mix(clearOfFlame(state.pos, flame), 1.f, state.sitting);
		if(size < 0.05f) {
			continue;
		}
		if(state.sitting >= 1.f) {
			Vec3f n = moth.seat.normal;
			Vec3f head = Vec3f(0.3f * std::sin(moth.a), -1.f, 0.3f * std::sin(moth.b));
			head = glm::normalize(head - n * glm::dot(head, n));
			drawMoth(state.pos, head, n, 0.12f, 1.f, size, moth.tint, dim(surfaceLight(moth.seat)));
			continue;
		}
		Vec3f forward = mothState(torch, moth, time + 0.06f).pos - state.pos;
		if(glm::length(forward) < 0.01f) {
			continue;
		}
		float flap = 0.15f + 0.75f * std::sin(time * (44.f + 9.f * moth.pace) + moth.a);
		drawMoth(state.pos, glm::normalize(forward), Vec3f(0.f, -1.f, 0.f), flap, 0.f, size, moth.tint,
		         dim(airLight(state.pos, glm::normalize(flame - state.pos))));
	}
}

void moveCrawler(Creature & creature, float dt) {
	
	bool spider = creature.kind == Spider;
	
	if(creature.leaving) {
		creature.fade -= dt * 3.f;
		return;
	}
	
	// Flee from the player, further if they carry a torch
	Vec3f feet = player.basePosition();
	float near = std::min(glm::distance(creature.at.pos, feet), glm::distance(creature.at.pos, g_camera->m_pos));
	float reach = (spider ? 170.f : 230.f) + (player.torch ? 110.f : 0.f);
	if(!creature.fleeing && near < reach && mode() != Show) {
		creature.fleeing = true;
		creature.speed = spider ? 85.f : 110.f;
		creature.walk = creature.rng.get(120.f, 220.f);
		Vec3f n = creature.at.normal;
		Vec3f away = creature.at.pos - feet;
		away -= n * glm::dot(away, n);
		away = glm::length(away) > 1.f ? glm::normalize(away) : creature.dir;
		float best = -1e9f;
		Vec3f side = glm::cross(n, away);
		for(int i = 0; i < 8; i++) {
			float angle = float(i) * (glm::pi<float>() / 4.f);
			Vec3f dir = away * std::cos(angle) + side * std::sin(angle);
			float wall = 1.f;
			Vec3f from = creature.at.pos + n * 2.f;
			blocked(from, from + dir * 180.f, &wall);
			// Away from the threat, and beetles towards the nearest cover
			float score = std::cos(angle) * 2.f - (spider ? 0.f : std::min(wall, 1.f));
			if(spider) {
				score -= dir.y; // up the wall (y points down)
			}
			if(score > best) {
				best = score;
				creature.dir = dir;
			}
		}
	}
	
	if(creature.walk <= 0.f) {
		if(creature.fleeing) {
			creature.leaving = !spider || near < reach;
			creature.fleeing = false;
		}
		creature.wait -= dt;
		if(creature.wait <= 0.f) {
			creature.wait = creature.rng.get(6.f, 25.f);
			// Beetles only start running when disturbed, apart from a short creep
			creature.walk = creature.rng.get(8.f, spider ? 40.f : 18.f);
			creature.speed = spider ? 14.f : 9.f;
			creature.dir = anyTangent(creature.at.normal, creature.rng);
		}
		return;
	}
	
	float step = std::min(creature.speed * dt, creature.walk);
	Vec3f n = creature.at.normal;
	Vec3f next = creature.at.pos + creature.dir * step;
	Surface to;
	if(blocked(creature.at.pos + n * 2.f, next + creature.dir * 4.f + n * 2.f)
	   || !surfaceAt(next, n, to) || underLiquid(to.pos)) {
		// A wall or an edge: into the crack, or give up this walk
		creature.walk = 0.f;
		creature.leaving = creature.fleeing;
		creature.dir = -creature.dir;
		return;
	}
	creature.dir -= to.normal * glm::dot(creature.dir, to.normal);
	creature.dir = glm::normalize(creature.dir);
	creature.at = to;
	creature.walk -= step;
	creature.gait += step;
	
}

//! Test view: one of each, floating large enough to see in front of the camera
void showSamples() {
	Vec3f eye = g_camera->m_pos;
	float yaw = glm::radians(g_camera->angle.getYaw());
	Vec3f ahead(-std::sin(yaw), 0.f, std::cos(yaw));
	Vec3f right = glm::cross(Vec3f(0.f, -1.f, 0.f), ahead);
	Color3f light(210.f, 190.f, 170.f);
	Vec3f middle = eye + ahead * 30.f - Vec3f(0.f, -8.f, 0.f);
	EERIEPOLY dummy;
	for(int i = 0; i < 2; i++) {
		Creature creature { i ? Beetle : Spider, { }, Vec3f(0.f, -1.f, 0.f), Rng { 1 }, 1.f };
		creature.at.poly = &dummy;
		creature.at.pos = middle + right * (i ? 0.f : -10.f);
		creature.at.normal = -ahead;
		drawCrawler(creature, light);
	}
	drawMoth(middle + right * 10.f, Vec3f(0.f, -1.f, 0.f), -ahead, 0.25f, 0.f, 1.f, Color3f(0.52f, 0.39f, 0.26f), light);
}

} // anonymous namespace

void reset() {
	g_creatures.clear();
	g_torches.clear();
	g_visited.reset();
	g_refreshPos = Vec3f(-1e9f);
	// Level textures are freed next: drop everything that points at them
	for(ANIM_HANDLE * anim : { g_assets.wait, g_assets.walk }) {
		if(anim) {
			EERIE_ANIMMANAGER_ReleaseHandle(anim);
		}
	}
	g_assets = Assets();
	for(Batch & batch : g_batches) {
		batch.texture = nullptr;
	}
}

void render() {
	
	if(mode() == Off || !g_tiles || !g_camera || postprocess::splitPosition() >= 1.f) {
		return;
	}
	
	float dt = g_gameTime.isPaused() ? 0.f : toMsf(g_gameTime.lastFrameDuration()) / 1000.f;
	g_time = std::fmod(g_time + dt, 3600.f);
	
	Vec3f eye = g_camera->m_pos;
	static int counted = -1;
	if(mode() == Log && counted != int(u32(g_currentArea))) {
		counted = int(u32(g_currentArea));
		census();
	}
	if(!closerThan(eye, g_refreshPos, 200.f)) {
		refresh(eye);
	}
	
	auto start = std::chrono::steady_clock::now();
	
	if(!g_assets.loaded) {
		loadAssets();
	}
	for(Batch & batch : g_batches) {
		batch.vertices.clear();
	}
	g_batches[Fur].texture = g_assets.fur;
	g_batches[Plate].texture = g_assets.plate;
	
	for(Creature & creature : g_creatures) {
		if(creature.fade <= 0.f || !closerThan(creature.at.pos, eye, Range)) {
			continue;
		}
		if(dt > 0.f) {
			moveCrawler(creature, dt);
		}
		// Too small to see further away, and nothing to do behind the camera
		Vec4f clip = worldToClipSpace(creature.at.pos);
		if(creature.fade > 0.f && closerThan(creature.at.pos, eye, DrawRange) && clip.w > 0.f
		   && clip.x > -50.f * clip.w && clip.x < float(g_size.width() + 50) * clip.w
		   && clip.y > -50.f * clip.w && clip.y < float(g_size.height() + 50) * clip.w) {
			Creature seen = creature;
			seen.fade *= std::min((DrawRange - glm::distance(creature.at.pos, eye)) / GrowRange, 1.f);
			drawCrawler(seen, surfaceLight(creature.at));
		}
	}
	
	for(const Torch & torch : g_torches) {
		if(torch.light >= g_staticLights.size() || !g_staticLights[torch.light].m_ignitionStatus) {
			continue;
		}
		drawMoths(torch, g_time);
	}
	
	if(mode() == Show) {
		showSamples();
	}
	
	size_t triangles = 0;
	for(const Batch & batch : g_batches) {
		triangles += batch.vertices.size() / 3;
	}
	
	if(mode() == Log) {
		static float total = 0.f;
		static int frames = 0;
		total += std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
		if(++frames == 100) {
			LogInfo << "Small life: " << total / 100.f << " ms per frame, " << triangles << " triangles";
			total = 0.f, frames = 0;
		}
	}
	
	if(!triangles) {
		return;
	}
	
	// Opaque with depth, whatever was drawn before
	UseRenderState state(render3D());
	for(Batch & batch : g_batches) {
		if(batch.vertices.empty()) {
			continue;
		}
		if(batch.texture) {
			GRenderer->SetTexture(0, batch.texture);
		} else {
			GRenderer->ResetTexture(0);
		}
		EERIEDRAWPRIM(Renderer::TriangleList, batch.vertices.data(), batch.vertices.size(), true);
	}
	
}

} // namespace smalllife
