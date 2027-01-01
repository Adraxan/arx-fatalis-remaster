/*
 * Arx remaster: embers above fires and dust where something heavy comes down.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 *
 * Nothing here is told anything by physics, scripts or sounds: it looks at the lights and
 * entities once per frame and changes none of them.
 */

#include "scene/SmallSparks.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "animation/Animation.h"
#include "core/Core.h"
#include "core/GameTime.h"
#include "game/Camera.h"
#include "game/Entity.h"
#include "game/EntityManager.h"
#include "graphics/Math.h"
#include "graphics/RemasterQuality.h"
#include "graphics/RenderBatcher.h"
#include "graphics/ZoneLook.h"
#include "graphics/data/TextureContainer.h"
#include "graphics/image/Image.h"
#include "graphics/opengl/PostProcess.h"
#include "graphics/texture/Texture.h"
#include "io/log/Logger.h"
#include "scene/Scenery.h"

namespace smallsparks {

namespace {

using namespace scenery;

constexpr float Range = 1200.f;
enum Mode { Off, On, Log, Show };

Mode mode() {
	static const Mode value = [] {
		const char * env = std::getenv("ARX_SMALL_SPARKS");
		if(!env) {
			return On;
		}
		return !std::strcmp(env, "off") ? Off : !std::strcmp(env, "log") ? Log
		       : !std::strcmp(env, "show") ? Show : On;
	}();
	return value;
}

struct Mote {
	Vec3f pos;
	Vec3f speed;
	Color3f color;
	float age = 0.f;
	float life = 1.f;
	float size = 1.f;
	float phase = 0.f;
};

//! Every fire has its own temper, decided by where it is
struct Fire {
	Rng rng { 0 };
	float wait = 0.f; //!< seconds until the next ember
	float shortest = 10.f, longest = 30.f; //!< pause between embers, in seconds
	size_t most = 1; //!< embers in the air at once
	std::vector<Mote> embers;
};

//! What an entity was doing when last looked at
struct Watch {
	unsigned long sounds = 0;
	const ANIM_HANDLE * closing = nullptr; //!< a closing door that has not finished yet
};

std::map<size_t, Fire> g_fires; //!< by index in g_staticLights
std::map<const Entity *, Watch> g_watched;
std::map<const TextureContainer *, Color3f> g_colors;
std::vector<Mote> g_dust;
TextureContainer * g_sprite = nullptr; //!< soft smoke, for dust
TextureContainer * g_spark = nullptr;  //!< the small glow of a flare, for embers
Rng g_rng { 0x5eed5ull };
float g_show = 1.f;

//! Average color of a surface's texture, read once
Color3f textureColor(const TextureContainer * texture) {
	auto known = g_colors.find(texture);
	if(known != g_colors.end()) {
		return known->second;
	}
	Color3f color(0.4f, 0.35f, 0.3f);
	Image image;
	if(texture && texture->m_pTexture && !texture->m_pTexture->getFileName().empty()
	   && image.load(texture->m_pTexture->getFileName()) && image.getNumChannels() >= 3) {
		u64 sum[3] = { };
		size_t step = image.getNumChannels(), pixels = image.getWidth() * image.getHeight();
		for(size_t i = 0; i < pixels; i++) {
			for(size_t c = 0; c < 3; c++) {
				sum[c] += image.getData()[i * step + c];
			}
		}
		if(image.getFormat() == Image::Format_B8G8R8 || image.getFormat() == Image::Format_B8G8R8A8) {
			std::swap(sum[0], sum[2]);
		}
		float scale = 1.f / (255.f * float(std::max(pixels, size_t(1))));
		color = Color3f(float(sum[0]) * scale, float(sum[1]) * scale, float(sum[2]) * scale);
	}
	g_colors.emplace(texture, color);
	return color;
}

//! The floor right under a point, unless it is one that stays clean (ice, lava, metal, water)
bool floorAt(const Vec3f & pos, Surface & result) {
	for(float below : { 0.f, 12.f, -12.f }) {
		if(surfaceAt(pos + Vec3f(0.f, below, 0.f), Vec3f(0.f, -1.f, 0.f), result)) {
			return !underLiquid(result.pos);
		}
	}
	return false;
}

//! Dust thrown up along a line on the floor
void puff(const Vec3f & from, const Vec3f & to, int count) {
	for(int i = 0; i < count; i++) {
		Surface floor;
		Vec3f p = glm::mix(from, to, g_rng.get());
		p.x += g_rng.get(-8.f, 8.f), p.z += g_rng.get(-8.f, 8.f);
		if(!floorAt(p, floor)) {
			continue;
		}
		Color3f light = surfaceLight(floor);
		Color3f tone = textureColor(floor.poly->tex);
		Mote mote;
		mote.pos = floor.pos - Vec3f(0.f, 4.f, 0.f);
		mote.speed = Vec3f(g_rng.get(-28.f, 28.f), g_rng.get(-22.f, -4.f), g_rng.get(-28.f, 28.f));
		// A little paler than the floor itself, as dry dust is
		mote.color = Color3f((tone.r * 0.7f + 0.2f) * std::min(light.r / 255.f, 0.85f),
		                     (tone.g * 0.7f + 0.18f) * std::min(light.g / 255.f, 0.85f),
		                     (tone.b * 0.7f + 0.15f) * std::min(light.b / 255.f, 0.85f));
		mote.life = g_rng.get(0.9f, 1.8f);
		mote.size = g_rng.get(7.f, 13.f);
		g_dust.push_back(mote);
	}
}

struct Box {
	Vec3f min = Vec3f(1e9f);
	Vec3f max = Vec3f(-1e9f);
};

Box bounds(const Entity & entity) {
	Box box;
	for(const EERIE_VERTEX & vertex : entity.obj->vertexWorldPositions) {
		box.min = glm::min(box.min, vertex.v);
		box.max = glm::max(box.max, vertex.v);
	}
	return box;
}

//! Look for big things that have just hit something and big doors that have just shut
void watch(const Vec3f & eye) {
	for(const Entity & entity : entities.inScene(IO_ITEM | IO_FIX)) {
		if(!entity.obj || !closerThan(entity.pos, eye, Range)) {
			continue;
		}
		Watch & seen = g_watched.try_emplace(&entity, Watch { entity.soundcount, nullptr }).first->second;
		if(entity.ioflags & IO_ITEM) {
			// The first sound of a fall; only things of some size raise dust
			if(seen.sounds == 0 && entity.soundcount > 0) {
				Box box = bounds(entity);
				Vec3f size = box.max - box.min;
				if(std::max(size.x, std::max(size.y, size.z)) > 45.f) {
					Vec3f middle((box.min.x + box.max.x) * 0.5f, box.max.y, (box.min.z + box.max.z) * 0.5f);
					puff(middle, middle, 9);
					if(mode() != On) {
						LogInfo << "Small sparks: dust under " << entity.idString();
					}
				}
			}
			seen.sounds = entity.soundcount;
			continue;
		}
		const AnimLayer & layer = entity.animlayer[0];
		const ANIM_HANDLE * anim = layer.cur_anim;
		bool shutting = false;
		if(anim && layer.altidx_cur < anim->anims.size()) {
			const std::string & name = anim->path.string();
			if(name.find("door") != std::string::npos && name.find("close") != std::string::npos) {
				const EERIE_ANIM * data = layer.currentAltAnim(); // (variants can be missing)
				shutting = data && layer.ctime < data->anim_time && !(layer.flags & EA_ANIMEND);
				if(!shutting && seen.closing == anim) {
					Box box = bounds(entity);
					Vec3f size = box.max - box.min;
					if(size.y > 150.f) {
						// Along the bottom of the door
						Vec3f a(box.min.x, box.max.y, box.min.z), b(box.max.x, box.max.y, box.max.z);
						if(size.x > size.z) {
							a.z = b.z = (box.min.z + box.max.z) * 0.5f;
						} else {
							a.x = b.x = (box.min.x + box.max.x) * 0.5f;
						}
						puff(a, b, 22);
						if(mode() != On) {
							LogInfo << "Small sparks: dust at door " << entity.idString();
						}
					}
				}
			}
		}
		seen.closing = shutting ? anim : nullptr;
	}
}

Fire kindle(const Vec3f & at, bool hearth) {
	Fire fire;
	fire.rng = seeded(int(std::floor(at.x / 20.f)), int(std::floor(at.z / 20.f)), 500 + int(at.y / 20.f) * 16);
	float temper = fire.rng.get();
	if(hearth) {
		fire.shortest = 1.f, fire.longest = 7.f, fire.most = 4;
	} else if(temper < 0.35f) {
		fire.shortest = 25.f, fire.longest = 80.f; // hardly any
	} else if(temper < 0.8f) {
		fire.shortest = 8.f, fire.longest = 26.f, fire.most = 1;
	} else {
		fire.shortest = 3.f, fire.longest = 14.f, fire.most = 2;
	}
	fire.wait = fire.rng.get(0.f, fire.longest);
	return fire;
}

void updateFires(const Vec3f & eye, float dt) {
	float zone = zoneLook().embers;
	for(size_t i = 0; i < g_staticLights.size(); i++) {
		const EERIE_LIGHT & light = g_staticLights[i];
		if(!(light.extras & EXTRAS_SPAWNFIRE)) {
			continue;
		}
		bool burning = light.m_ignitionStatus && zone > 0.f && closerThan(light.pos, eye, Range);
		bool hearth = (light.extras & EXTRAS_FIREPLACE) != 0;
		auto entry = g_fires.find(i);
		if(entry == g_fires.end()) {
			if(!burning) {
				continue;
			}
			entry = g_fires.emplace(i, kindle(light.pos, hearth)).first;
		}
		Fire & fire = entry->second;
		fire.wait -= dt;
		if(burning && fire.wait <= 0.f && fire.embers.size() < fire.most) {
			// Mostly long pauses, now and then one right after another
			float r = fire.rng.get();
			fire.wait = (r < 0.15f ? fire.rng.get(0.1f, 0.5f) : glm::mix(fire.shortest, fire.longest, r * r)) / zone;
			float spread = hearth ? 14.f : 4.f;
			Mote ember;
			ember.pos = light.pos + Vec3f(fire.rng.get(-spread, spread), fire.rng.get(-22.f, -10.f),
			                              fire.rng.get(-spread, spread));
			ember.speed = Vec3f(fire.rng.get(-16.f, 16.f), fire.rng.get(-75.f, -35.f), fire.rng.get(-16.f, 16.f));
			ember.life = fire.rng.get(0.8f, 2.4f);
			ember.size = fire.rng.get(0.7f, 1.4f);
			ember.phase = fire.rng.get(0.f, 6.28f);
			fire.embers.push_back(ember);
		}
	}
}

void move(std::vector<Mote> & motes, float dt, float drag, float wander) {
	for(Mote & mote : motes) {
		mote.age += dt;
		mote.speed *= std::max(1.f - drag * dt, 0.f);
		mote.speed.x += std::sin(mote.age * 4.3f + mote.phase) * wander * dt;
		mote.speed.z += std::cos(mote.age * 3.1f + mote.phase) * wander * dt;
		mote.pos += mote.speed * dt;
	}
	motes.erase(std::remove_if(motes.begin(), motes.end(), [](const Mote & m) { return m.age >= m.life; }),
	            motes.end());
}

//! One soft round sprite facing the camera
void sprite(const RenderMaterial & material, const Vec3f & pos, float radius, const Color3f & color) {
	Vec3f ahead = pos - g_camera->m_pos;
	float distance = glm::length(ahead);
	if(distance < 20.f) {
		return;
	}
	Vec3f side = glm::cross(ahead / distance, Vec3f(0.f, -1.f, 0.f));
	float length = glm::length(side);
	if(length < 0.05f) {
		return;
	}
	side *= radius / length;
	Vec3f up = glm::cross(side, ahead / distance);
	const Vec3f corners[4] = { pos - side + up, pos + side + up, pos + side - up, pos - side - up };
	const Vec2f uv[4] = { Vec2f(0.f, 0.f), Vec2f(1.f, 0.f), Vec2f(1.f, 1.f), Vec2f(0.f, 1.f) };
	TexturedQuad quad;
	for(int k = 0; k < 4; k++) {
		worldToClipSpace(corners[k], quad.v[k]);
		quad.v[k].color = color.toRGB();
		quad.v[k].uv = uv[k];
	}
	g_renderBatcher.add(material, quad);
}

} // anonymous namespace

void reset() {
	g_fires.clear();
	g_watched.clear();
	g_colors.clear();
	g_dust.clear();
	g_sprite = nullptr;
	g_spark = nullptr;
	g_rng.state = 0x5eed5ull;
	g_show = 1.f;
}

void render() {
	
	// Not with the original look, and not in the lowest quality
	if(mode() == Off || !g_tiles || !g_camera || postprocess::splitPosition() >= 1.f
	   || remasterQuality().shadowLights == 0) {
		g_fires.clear();
		g_watched.clear();
		g_dust.clear();
		return;
	}
	
	auto start = std::chrono::steady_clock::now();
	
	if(!g_sprite) {
		g_sprite = TextureContainer::Load("graph/particles/smoke", TextureContainer::NoColorKey);
		g_spark = TextureContainer::Load("graph/particles/flare", TextureContainer::NoColorKey);
		if(!g_sprite || !g_spark) {
			return;
		}
	}
	
	Vec3f eye = g_camera->m_pos;
	float dt = g_gameTime.isPaused() ? 0.f : std::min(toMsf(g_gameTime.lastFrameDuration()) / 1000.f, 0.1f);
	
	if(dt > 0.f) {
		watch(eye);
		updateFires(eye, dt);
		for(auto & fire : g_fires) {
			move(fire.second.embers, dt, 0.5f, 26.f);
		}
		move(g_dust, dt, 2.2f, 4.f);
		if(mode() == Show && (g_show -= dt) <= 0.f) {
			g_show = 0.7f;
			float yaw = glm::radians(g_camera->angle.getYaw());
			Vec3f ahead(-std::sin(yaw), 0.f, std::cos(yaw));
			Vec3f p = eye + ahead * 220.f;
			// Down to whatever floor is there
			float t = 2.f;
			if(blocked(p, p + Vec3f(0.f, 400.f, 0.f), &t)) {
				p.y += 400.f * t;
				puff(p, p, 10);
			}
		}
	}
	
	RenderMaterial glow;
	glow.setTexture(g_spark);
	glow.setDepthTest(true);
	glow.setBlendType(RenderMaterial::Additive);
	glow.setLayer(RenderMaterial::Effect);
	size_t embers = 0;
	for(const auto & fire : g_fires) {
		for(const Mote & mote : fire.second.embers) {
			float t = mote.age / mote.life;
			// Coming out of the flame, then cooling from orange to a dull red
			float bright = std::min(mote.age * 3.f, 1.f) * (1.f - t * t)
			               * (0.75f + 0.25f * std::sin(mote.age * 17.f + mote.phase));
			Color3f color(0.8f * bright, (0.30f - 0.22f * t) * bright, (0.05f - 0.04f * t) * bright);
			sprite(glow, mote.pos, mote.size * 2.4f, color * 0.35f);
			sprite(glow, mote.pos, mote.size, color);
			embers++;
		}
	}
	
	RenderMaterial dust = glow;
	dust.setTexture(g_sprite);
	dust.setBlendType(RenderMaterial::Screen);
	for(const Mote & mote : g_dust) {
		float t = mote.age / mote.life;
		float fade = std::min(t * 8.f, 1.f) * (1.f - t);
		sprite(dust, mote.pos, mote.size * (1.f + 1.6f * t), mote.color * (fade * 2.0f));
	}
	
	if(mode() != On) {
		static float total = 0.f;
		static int frames = 0;
		total += std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
		if(++frames == 200) {
			LogInfo << "Small sparks: " << total / 200.f << " ms CPU per frame, " << g_fires.size() << " fires, "
			        << embers << " embers, " << g_dust.size() << " dust";
			total = 0.f, frames = 0;
		}
	}
	
}

} // namespace smallsparks
