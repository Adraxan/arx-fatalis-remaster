/*
 * Arx remaster: objects that are placed often do not all look the same.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#include "graphics/ObjectLook.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

#include "core/Core.h"
#include "game/Entity.h"
#include "game/EntityManager.h"
#include "graphics/data/MeshManipulation.h"
#include "graphics/GraphicsTypes.h"
#include "graphics/ZoneLook.h"
#include "graphics/data/TextureContainer.h"
#include "graphics/opengl/PostProcess.h"

namespace objectlook {

namespace {

/*
 * Where looks are more or less common than the normal one, by the word in the file name. Looks that are not listed
 * are as common as the normal one everywhere. The zone values are 1 in a neutral zone.
 */
struct Habit {
	std::string_view look;
	float damp; //!< how much more common per 1 more dampness, negative for dry places
	float warmth;
	float shine; //!< compared to the normal version
};

const Habit habits[] = {
	{ "damp",  5.f,  0.f, 1.0f },
	{ "rusty", 3.f,  0.f, 0.4f },
	{ "dusty", -4.f, 0.f, 0.3f },
	{ "sooty", -1.f, 15.f, 0.6f },
};

const Habit * habitOf(std::string_view look) {
	for(const Habit & habit : habits) {
		if(habit.look == look) {
			return &habit;
		}
	}
	return nullptr;
}

float weight(std::string_view look) {
	const Habit * habit = habitOf(look);
	if(!habit) {
		return 1.f;
	}
	const ZoneLook & zone = zoneLook();
	float value = 1.f + (zone.damp - 1.f) * habit->damp + (zone.warmth - 1.f) * habit->warmth;
	return std::clamp(value, 0.1f, 3.f);
}

//! Same as in scenery::Rng: well mixed for neighbouring numbers
u64 mix(u64 z) {
	z += 0x9e3779b97f4a7c15ull;
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return z ^ (z >> 31);
}

//! 0 to 1, a different number for each use
float number(u64 seed, u64 use) {
	return float(mix(seed ^ mix(use)) >> 40) * (1.f / 16777216.f);
}

//! Chosen so that the few objects of a kind in one level differ from each other as often as possible
constexpr u64 LookNumber = 2443;
constexpr u64 BrightnessNumber = 2;
constexpr u64 WarmthNumber = 3;

const std::string & setting() {
	static const std::string value = [] {
		const char * text = std::getenv("ARX_OBJECT_LOOKS");
		return std::string(text ? text : "");
	}();
	return value;
}

} // anonymous namespace

Choice::Choice(const Entity * entity) {
	
	if(!entity || !(entity->ioflags & (IO_FIX | IO_NPC)) || (entity->ioflags & IO_ITEM) || entity == entities.player()
	   || postprocess::splitPosition() >= 1.f || setting() == "off") {
		return;
	}
	
	m_entity = entity;
	m_seed = mix(u64(u32(int(g_currentArea))));
	if(entity->ioflags & IO_NPC) {
		m_seed = mix(m_seed ^ u64(u32(entity->instance())));
	} else {
		for(int i = 0; i < 3; i++) {
			m_seed = mix(m_seed ^ u64(u32(s32(std::floor(entity->initpos[i] + 0.5f)))));
		}
	}
	
}

TextureContainer * Choice::choose(TextureContainer & material) const {
	
	if(material.m_looks.empty()) {
		return &material;
	}
	
	// A skin that a script has asked for stays as it is, even if other objects vary it
	for(const TWEAK_INFO & tweak : m_entity->tweaks) {
		if(tweak.type == TWEAK_TYPE_SKIN && tweak.param2.basename() == material.m_texName.filename()) {
			return &material;
		}
	}
	
	const std::string_view model = (m_entity->usemesh.empty() ? m_entity->classPath() : m_entity->usemesh).basename();
	auto fits = [&](const TextureContainer::Look & look) {
		return look.model.empty() || look.model == model;
	};
	
	const std::vector<TextureContainer::Look> & looks = material.m_looks;
	
	if(!setting().empty()) {
		for(size_t i = 0; i < looks.size(); i++) {
			if(fits(looks[i]) && looks[i].name == setting()) {
				return material.look(i);
			}
		}
		return &material;
	}
	
	// All textures of one object have the same looks in the same order, so they get the same one
	float total = 1.f;
	for(const TextureContainer::Look & look : looks) {
		total += fits(look) ? weight(look.name) : 0.f;
	}
	float left = number(m_seed, LookNumber) * total - 1.f;
	for(size_t i = 0; left >= 0.f && i < looks.size(); i++) {
		if(fits(looks[i])) {
			left -= weight(looks[i].name);
			if(left < 0.f) {
				return material.look(i);
			}
		}
	}
	
	return &material;
}

Color3f Choice::tint() const {
	
	if(!m_entity) {
		return Color3f::white;
	}
	
	float brightness = 1.f + 0.04f * (number(m_seed, BrightnessNumber) * 2.f - 1.f);
	float warmth = 0.018f * (number(m_seed, WarmthNumber) * 2.f - 1.f);
	return Color3f(brightness * (1.f + warmth), brightness, brightness * (1.f - warmth));
}

void prepare() {
	for(const Entity & entity : entities) {
		if(entity.obj) {
			Choice choice(&entity);
			for(TextureContainer * material : entity.obj->materials) {
				if(material) {
					choice.of(material);
				}
			}
		}
	}
}

float shine(std::string_view look) {
	const Habit * habit = habitOf(look);
	return habit ? habit->shine : 1.f;
}

} // namespace objectlook
