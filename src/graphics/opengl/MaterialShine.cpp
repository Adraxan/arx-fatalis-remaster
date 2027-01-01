/*
 * Arx remaster: how much a material reflects the flames around it.
 */
#include "graphics/opengl/MaterialShine.h"

#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_map>

#include "graphics/RemasterQuality.h"
#include "graphics/ZoneLook.h"

namespace {

struct Entry {
	std::string_view word;
	Vec3f shine;
	bool wet = false; //!< follows how damp the zone is
};

// Dry stone and wood are dull. The first match counts, so rusty metal comes before metal
const Entry table[] = {
	{ "rust",     Vec3f(0.18f, 10.f, 0.8f) },
	{ "[wet]",    Vec3f(0.22f, 34.f, 0.2f), true },
	{ "ice",      Vec3f(0.13f, 60.f, 0.5f) },
	{ "glass",    Vec3f(0.50f, 90.f, 0.0f) },
	{ "metal",    Vec3f(0.85f, 26.f, 0.7f) },
	{ "iron",     Vec3f(0.65f, 20.f, 0.7f) },
	{ "[weapon]", Vec3f(0.85f, 34.f, 0.6f) },
	{ "marble",   Vec3f(0.12f, 46.f, 0.2f) },
	{ "[blood]",  Vec3f(0.35f, 40.f, 0.3f) },
	{ "[mud]",    Vec3f(0.22f, 22.f, 0.3f), true },
	{ "flesh",    Vec3f(0.07f, 12.f, 0.4f) },
};

const Entry * find(const std::string & name) {
	for(const Entry & entry : table) {
		size_t at = name.find(entry.word);
		// Short words must stand alone in brackets, "ice" is also part of other words
		if(at != std::string::npos && (entry.word != "ice" || (at > 0 && name[at - 1] == '['))) {
			return &entry;
		}
	}
	return nullptr;
}

} // anonymous namespace

Vec3f materialShine(const TextureContainer & material) {
	
	static const float strength = [] {
		const char * value = std::getenv("ARX_SHINE");
		return value ? float(std::atof(value)) : 1.f; // 0 to turn it off for tests
	}();
	if(strength <= 0.f || remasterQuality().reliefSteps <= 0) {
		return Vec3f(0.f);
	}
	
	static std::unordered_map<std::string, const Entry *> known;
	const std::string & name = (material.m_lookOf ? *material.m_lookOf : material).m_texName.string();
	auto entry = known.find(name);
	if(entry == known.end()) {
		entry = known.emplace(name, find(name)).first;
	}
	if(!entry->second) {
		return Vec3f(0.f);
	}
	const Vec3f & shine = entry->second->shine;
	return Vec3f(shine.x * strength * material.m_lookShine * (entry->second->wet ? zoneLook().damp : 1.f), shine.y, shine.z);
}

const char * const materialShineSource = R"(
uniform vec3 shine; // see materialShine()
float shineOf(vec3 n, vec3 toLight, vec3 toEye) {
	vec3 between = toLight + toEye;
	return pow(max(dot(n, between / max(length(between), 1e-3)), 0.0), shine.y) * (shine.y + 8.0) / 25.0;
}
vec3 shineColor(vec3 reflected, vec3 surface) {
	// Dirt and pits stay dull, bare spots reflect
	float bright = dot(surface, vec3(0.3, 0.59, 0.11));
	float bare = smoothstep(0.04, 0.45, bright);
	vec3 tint = mix(vec3(1.0), surface / max(bright, 0.02), shine.z);
	vec3 c = reflected * tint * (shine.x * bare);
	return c / (1.0 + dot(c, vec3(1.5))); // never a white disc
}
)";
