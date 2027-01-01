/*
 * Arx remaster: what the purely decorative scenery (small life, small plants) shares:
 * its own random numbers, places on the level's surfaces and the light there.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_SCENE_SCENERY_H
#define ARX_SCENE_SCENERY_H

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

#include "ai/Anchors.h"
#include "core/Core.h"
#include "graphics/GraphicsTypes.h"
#include "graphics/data/Mesh.h"
#include "graphics/data/TextureContainer.h"
#include "scene/Light.h"
#include "scene/Tiles.h"

namespace scenery {

//! Own random numbers: the game's generator must not be touched
struct Rng {
	
	u64 state;
	
	u32 next() {
		u64 z = (state += 0x9e3779b97f4a7c15ull);
		z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
		z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
		return u32((z ^ (z >> 31)) >> 16);
	}
	
	float get(float min = 0.f, float max = 1.f) {
		return min + (max - min) * (float(next() >> 8) * (1.f / 16777216.f));
	}
	
};

inline Rng seeded(int x, int y, int what) {
	Rng rng { (u64(static_cast<u32>(g_currentArea)) << 40) ^ (u64(u32(x)) << 24)
	          ^ (u64(u32(y)) << 8) ^ u64(u32(what)) };
	rng.next();
	return rng;
}

struct Surface {
	const EERIEPOLY * poly = nullptr;
	Vec3f pos = Vec3f(0.f);
	Vec3f normal = Vec3f(0.f, -1.f, 0.f); //!< points away from the surface, into the air
	Vec3f weights = Vec3f(0.f); //!< barycentric weights in the triangle
	int second = 0; //!< which triangle of a quad
};

//! Nothing lives or grows on ice, lava and metal
inline bool lifeless(const TextureContainer & material) {
	if(material.m_lifeless < 0) {
		const std::string & name = material.m_texName.string();
		auto has = [&](std::string_view word) { return name.find(word) != std::string::npos; };
		material.m_lifeless = has("[ice") || has("(ice") || has("_ice") || has("lava") || has("metal") || has("[iron");
	}
	return material.m_lifeless > 0;
}

inline bool solid(const EERIEPOLY & poly) {
	return !(poly.tex && lifeless(*poly.tex)) && !(poly.type & (POLY_WATER | POLY_LAVA | POLY_TRANS | POLY_NODRAW | POLY_HIDE | POLY_NOCOL));
}

inline int triangleCount(const EERIEPOLY & poly) {
	return (poly.type & POLY_QUAD) ? 2 : 1;
}

inline void triangle(int second, int (&index)[3]) {
	index[0] = second ? 1 : 0;
	index[1] = second ? 3 : 1;
	index[2] = 2;
}

inline Vec3f faceNormal(const EERIEPOLY & poly, int second) {
	Vec3f n = second ? poly.norm2 : poly.norm;
	float length = glm::length(n);
	return length > 0.001f ? n / length : Vec3f(0.f, -1.f, 0.f);
}

inline Vec3f weightsOf(const Vec3f & p, const Vec3f & a, const Vec3f & b, const Vec3f & c) {
	Vec3f u = b - a, v = c - a, w = p - a;
	float uu = glm::dot(u, u), uv = glm::dot(u, v), vv = glm::dot(v, v);
	float wu = glm::dot(w, u), wv = glm::dot(w, v);
	float d = uu * vv - uv * uv;
	if(std::abs(d) < 0.0001f) {
		return Vec3f(-1.f);
	}
	float s = (vv * wu - uv * wv) / d;
	float t = (uu * wv - uv * wu) / d;
	return Vec3f(1.f - s - t, s, t);
}

//! Does the segment pass through any surface near its start?
inline bool blocked(const Vec3f & from, const Vec3f & to, float * where = nullptr) {
	auto tile = g_tiles->getTile(from);
	if(!tile) {
		return true;
	}
	Vec3f d = to - from;
	float best = 2.f;
	for(const EERIEPOLY & poly : tile.intersectingPolygons()) {
		if(!solid(poly)) {
			continue;
		}
		for(int k = 0; k < triangleCount(poly); k++) {
			int i[3];
			triangle(k, i);
			Vec3f a = poly.v[i[0]].p, e1 = poly.v[i[1]].p - a, e2 = poly.v[i[2]].p - a;
			Vec3f h = glm::cross(d, e2);
			float det = glm::dot(e1, h);
			if(std::abs(det) < 0.00001f) {
				continue;
			}
			Vec3f s = from - a;
			float u = glm::dot(s, h) / det;
			Vec3f q = glm::cross(s, e1);
			float v = glm::dot(d, q) / det;
			float t = glm::dot(e2, q) / det;
			if(u >= 0.f && v >= 0.f && u + v <= 1.f && t >= 0.f && t <= 1.f && t < best) {
				best = t;
			}
		}
	}
	if(where) {
		*where = best;
	}
	return best <= 1.f;
}

//! Find the surface next to `pos` that continues one with the given normal
inline bool surfaceAt(const Vec3f & pos, const Vec3f & normal, Surface & result) {
	auto tile = g_tiles->getTile(pos);
	if(!tile) {
		return false;
	}
	float best = 7.f;
	for(const EERIEPOLY & poly : tile.intersectingPolygons()) {
		if(!solid(poly)) {
			continue;
		}
		for(int k = 0; k < triangleCount(poly); k++) {
			int i[3];
			triangle(k, i);
			Vec3f n = faceNormal(poly, k);
			if(glm::dot(n, normal) < 0.8f) {
				continue;
			}
			Vec3f a = poly.v[i[0]].p;
			float height = glm::dot(pos - a, n);
			if(std::abs(height) >= best) {
				continue;
			}
			Vec3f p = pos - n * height;
			Vec3f w = weightsOf(p, a, poly.v[i[1]].p, poly.v[i[2]].p);
			if(w.x < -0.001f || w.y < -0.001f || w.z < -0.001f) {
				continue;
			}
			best = std::abs(height);
			result = { &poly, p, n, w, k };
		}
	}
	return best < 7.f;
}

//! The light painted into the level at a point on a surface, the same from run to run
inline Color3f paintedLight(const Surface & at) {
	int i[3];
	triangle(at.second, i);
	Color3f light(0.f, 0.f, 0.f);
	for(int k = 0; k < 3; k++) {
		Color c = Color::fromRGBA(at.poly->v[i[k]].color);
		light += Color3f(c.r, c.g, c.b) * at.weights[k];
	}
	return light;
}

//! Light arriving at a point on a surface, 0 to 255: the level's painted light and the live lights
inline Color3f surfaceLight(const Surface & at) {
	Color3f light = paintedLight(at);
	for(size_t l = 0; l < g_culledDynamicLightsCount; l++) {
		const EERIE_LIGHT & source = *g_culledDynamicLights[l];
		Vec3f to = source.pos - at.pos;
		float distance = glm::length(to);
		if(distance >= source.fallend || distance < 0.1f) {
			continue;
		}
		float amount = glm::dot(at.normal, to / distance) * source.intensity * 0.85f * 0.5f;
		if(distance > source.fallstart) {
			amount *= (source.fallend - distance) * source.falldiffmul;
		}
		if(amount > 0.f) {
			light += source.rgb255 * amount;
		}
	}
	return light;
}

inline float brightness(const Color3f & light) {
	return (light.r + light.g + light.b) * (1.f / 3.f);
}

inline bool underLiquid(const Vec3f & pos) {
	auto tile = g_tiles->getTile(pos);
	if(!tile) {
		return true;
	}
	for(const EERIEPOLY & poly : tile.intersectingPolygons()) {
		if((poly.type & (POLY_WATER | POLY_LAVA))
		   && pos.x >= poly.min.x - 10.f && pos.x <= poly.max.x + 10.f
		   && pos.z >= poly.min.z - 10.f && pos.z <= poly.max.z + 10.f
		   && poly.min.y < pos.y + 10.f && poly.max.y > pos.y - 150.f) {
			return true;
		}
	}
	return false;
}

inline Vec3f anyTangent(const Vec3f & n, Rng & rng) {
	for(;;) {
		Vec3f v(rng.get(-1.f, 1.f), rng.get(-1.f, 1.f), rng.get(-1.f, 1.f));
		v -= n * glm::dot(v, n);
		float length = glm::length(v);
		if(length > 0.2f) {
			return v / length;
		}
	}
}

inline Color3f shade(const Color3f & albedo, const Color3f & light, float factor = 1.f) {
	// Capped so that nothing this small ever glows next to a flame
	return Color3f(albedo.r * std::min(light.r / 255.f, 0.85f) * factor,
	               albedo.g * std::min(light.g / 255.f, 0.85f) * factor,
	               albedo.b * std::min(light.b / 255.f, 0.85f) * factor);
}

//! Is this close to where people walk, no higher above their floor than `high`?
inline bool passedBy(const Vec3f & pos, float aside, float high) {
	if(g_anchors.empty()) {
		return true;
	}
	for(const ANCHOR_DATA & anchor : g_anchors) {
		float height = anchor.pos.y - pos.y; // y points down
		if(height > -20.f && height < high && std::abs(anchor.pos.x - pos.x) < aside
		   && std::abs(anchor.pos.z - pos.z) < aside) {
			return true;
		}
	}
	return false;
}

//! For test counts: how many of the places are in sight from a walked place, on average, all around
inline float inSight(const std::vector<Vec3f> & things, float range) {
	size_t places = 0, seen = 0;
	for(size_t a = 0; a < g_anchors.size(); a += 7) {
		Vec3f eye = g_anchors[a].pos - Vec3f(0.f, 150.f, 0.f);
		places++;
		for(const Vec3f & thing : things) {
			Vec3f to = thing - eye;
			float distance = glm::length(to);
			if(distance > range) {
				continue;
			}
			int steps = 1 + int(distance / 90.f);
			bool hidden = false;
			for(int i = 0; i < steps && !hidden; i++) {
				hidden = blocked(eye + to * (float(i) / float(steps)), eye + to * (float(i + 1) / float(steps)));
			}
			seen += hidden ? 0 : 1;
		}
	}
	return float(seen) / float(std::max(places, size_t(1)));
}

} // namespace scenery

#endif // ARX_SCENE_SCENERY_H
