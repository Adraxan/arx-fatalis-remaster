/*
 * Arx remaster: worn stones along the outer corners of laid stone walls.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#include "graphics/data/CornerStones.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <map>
#include <string_view>
#include <unordered_map>

#include <glm/glm.hpp>

#include "core/Core.h"
#include "game/Entity.h"
#include "game/EntityManager.h"
#include "game/Player.h"
#include "graphics/FpsTest.h"
#include "graphics/GraphicsTypes.h"
#include "graphics/Math.h"
#include "graphics/RemasterQuality.h"
#include "graphics/data/Mesh.h"
#include "graphics/data/TextureContainer.h"
#include "graphics/opengl/GLTexture.h"
#include "graphics/opengl/PostProcess.h"
#include "graphics/opengl/ShadowMap.h"
#include "io/log/Logger.h"
#include "scene/Rooms.h"
#include "scene/Scene.h"
#include "scene/Tiles.h"

namespace corners {

namespace {

// All lengths in world units (about 1 cm)
constexpr float Reach = 24.f; // how far the changed shape goes into the wall
constexpr float Narrow = 14.f; // walls narrower than this keep their shape, less than twice the reach makes it smaller
constexpr float Knee = 10.f; // how far the joints are cut into it
constexpr float JointWidth = 2.f; // at the bottom, the sides are sloped
constexpr float JointCut = 5.f; // how much is missing from the corner there
constexpr float JointDepth = 2.6f; // how far the joint lies behind the wall
constexpr float JointAlone = 0.3f; // share of that where the other wall has no joint at this height
constexpr float Slope = 1.6f; // height of the sides of a joint
constexpr Vec2f Cut(1.2f, 2.4f); // rounded corner of the stones
constexpr Vec2f Chip(5.f, 8.f); // the same where something has broken off
constexpr float Course = 50.f; // usual height of a stone
// How far the stones stick out, from one course to the next: most hardly move, a few clearly do
constexpr float outs[] = { 0.4f, 3.7f, -0.5f, 1.5f, -2.2f, 0.2f, 2.6f, -0.9f };
constexpr float EndHeight = 0.6f;
constexpr int Rows = 256; // of the height that is read back from the graphics card
constexpr unsigned char Joint = 150; // lower than this

constexpr float NearFixed = 20.f; // corners this close to doors, levers and chests keep their shape
constexpr float NearOther = 8.f; // and to things that lie around or are only there to look at

// Laid stone with courses in its height, see WorldLight.cpp
constexpr std::string_view walls[] = { "l1_prison_[stone]_wall", "l2_gobru_(stone)_wall", "l2_gobel_[stone]_wall", };

// The same names, but without level courses that could be followed
constexpr std::string_view noCourses[] = {
	"l1_prison_[stone]_wall07", // arch
	"l1_prison_[stone]_wall09", // slanted
	"l1_prison_[stone]_wall14", // half plaster
	"l2_gobru_(stone)_wall09", "l2_gobru_(stone)_wall10", "l2_gobru_(stone)_wall11", // changes to rock
	"l2_gobru_(stone)_wall12", "l2_gobru_(stone)_wall13", "l2_gobru_(stone)_wall14", // rubble
	"l2_gobel_[stone]_wall04", "l2_gobel_[stone]_wall05", "l2_gobel_[stone]_wall06", // slanted or one block
};

std::string_view mode() {
	static const char * const value = std::getenv("ARX_CORNERS");
	return value ? value : "";
}

std::unordered_map<const EERIEPOLY *, Patch> g_patches;
bool g_waiting = false; // for the things in a new level

using Key = std::array<int, 3>;

Key keyOf(const Vec3f & p) {
	return { int(std::floor(p.x * 4.f + 0.5f)), int(std::floor(p.y * 4.f + 0.5f)), int(std::floor(p.z * 4.f + 0.5f)) };
}

//! Always the same for the same place
struct Random {
	u32 state;
	explicit Random(const Vec3f & p) {
		const Key key = keyOf(p);
		state = 2166136261u;
		for(int value : key) {
			state = (state ^ u32(value)) * 16777619u;
			state ^= state >> 13;
		}
		(void)get(), (void)get();
	}
	float get() {
		state = state * 1664525u + 1013904223u;
		u32 x = state;
		x = (x ^ (x >> 15)) * 2246822519u;
		x ^= x >> 13;
		return float(x & 0xffffffu) / 16777216.f;
	}
	float get(float a, float b) { return a + (b - a) * get(); }
};

//! One vertical side of a polygon, top is a and c, bottom is b and d (y grows downwards)
struct Edge {
	const EERIEPOLY * poly;
	unsigned char a, b; // corners on this edge
	unsigned char c, d; // corners on the opposite edge
	Vec3f along; // away from the corner
	Vec3f normal;
	float width;
	float reach; // how far the changed shape goes into this wall
};

struct Heights {
	std::vector<unsigned char> data;
	int width = 0;
	int height = 0;
	std::vector<float> across; // for each row: how much of the texture's width has a joint about there
};

std::unordered_map<const Texture *, Heights> g_heights; // only while a level is prepared

const Heights * heightsOf(const TextureContainer & texture) {
	const Texture * color = texture.m_remaster;
	Texture * relief = color ? color->height() : nullptr;
	if(!relief) {
		return nullptr;
	}
	auto entry = g_heights.try_emplace(relief);
	Heights & heights = entry.first->second;
	if(entry.second) {
		static_cast<GLTexture *>(relief)->readGray(Rows, heights.data, heights.width, heights.height);
		if(!heights.data.empty()) {
			const int w = heights.width, h = heights.height;
			const int near = std::max(h / 32, 1);
			heights.across.resize(size_t(h), 0.f);
			for(int x = 0; x < w; x++) {
				int last = -2 * h; // row of the last joint above
				std::vector<bool> low(static_cast<size_t>(h), false);
				for(int y = -near; y < h + near; y++) {
					const int row = (y + h) % h;
					if(heights.data[size_t(row * w + x)] < Joint) {
						last = y;
					}
					if(y - near >= 0 && y - last <= 2 * near) {
						low[size_t(y - near)] = true;
					}
				}
				for(int y = 0; y < h; y++) {
					heights.across[size_t(y)] += low[size_t(y)] ? 1.f / float(w) : 0.f;
				}
			}
		}
	}
	return heights.data.empty() ? nullptr : &heights;
}

//! Weights of the polygon's corners at this place. Follows the two triangles that are drawn.
void weightsAt(const EERIEPOLY & ep, const Vec3f & p, float (&weights)[4]) {
	auto inTriangle = [&](size_t i, size_t j, size_t k) {
		const Vec3f u = ep.v[j].p - ep.v[i].p;
		const Vec3f v = ep.v[k].p - ep.v[i].p;
		const Vec3f w = p - ep.v[i].p;
		const float uu = glm::dot(u, u), uv = glm::dot(u, v), vv = glm::dot(v, v);
		const float wu = glm::dot(w, u), wv = glm::dot(w, v);
		const float det = std::max(uu * vv - uv * uv, 1e-6f);
		const float s = (wu * vv - wv * uv) / det;
		const float t = (wv * uu - wu * uv) / det;
		std::fill(std::begin(weights), std::end(weights), 0.f);
		weights[i] = 1.f - s - t;
		weights[j] = s;
		weights[k] = t;
		return s + t <= 1.f + 1e-4f;
	};
	if(!inTriangle(0, 1, 2) && (ep.type & POLY_QUAD)) {
		inTriangle(3, 2, 1);
	}
}

Vec2f uvAt(const EERIEPOLY & ep, const float (&weights)[4]) {
	Vec2f uv(0.f);
	for(size_t i = 0; i < ((ep.type & POLY_QUAD) ? 4u : 3u); i++) {
		uv += ep.v[i].uv * weights[i];
	}
	return uv;
}

//! Place on the wall, the distance is measured from the corner and the height from 0 (top) to 1 (bottom)
Vec3f placeOn(const Edge & e, float distance, float height) {
	const Vec3f near = glm::mix(e.poly->v[e.a].p, e.poly->v[e.b].p, height);
	const Vec3f far = glm::mix(e.poly->v[e.c].p, e.poly->v[e.d].p, height);
	return near + (far - near) * (distance / std::max(glm::distance(near, far), 0.01f));
}

bool startsWith(std::string_view name, std::string_view start) {
	return name.substr(0, start.size()) == start;
}

bool hasCourses(const EERIEPOLY & ep) {
	const std::string_view name = ep.tex->m_texName.basename();
	return std::none_of(std::begin(noCourses), std::end(noCourses), [&](std::string_view other) {
		return startsWith(name, other);
	});
}

bool isWall(const EERIEPOLY & ep) {
	if((ep.type & (POLY_TRANS | POLY_WATER | POLY_LAVA | POLY_IGNORE | POLY_NODRAW | POLY_HIDE | POLY_GLOW
	               | POLY_DOUBLESIDED | POLY_METAL | POLY_WOOD)) || !ep.tex || !(ep.type & POLY_QUAD)) {
		return false;
	}
	const std::string_view name = ep.tex->m_texName.basename();
	if(std::none_of(std::begin(walls), std::end(walls), [&](std::string_view start) {
		return startsWith(name, start);
	})) {
		return false;
	}
	// Both triangles almost in one plane
	return std::abs(ep.norm.y) < 0.3f && std::abs(glm::dot(ep.norm, ep.v[3].p - ep.v[0].p)) < 4.f;
}

struct Ring {
	float height; // 0 to 1
	float face[2]; // how far the stone sticks out of each wall
	float out[2]; // the same next to the corner, where the joints are cut in
	float cut[2]; // where the rounded corner starts
	float broken; // 0 to 1
	bool joint[2]; // on each wall: the texture has its place here, between two joints it follows the length of the surface
};

struct Segment {
	Edge sides[2];
	Vec3f top;
	Vec3f bottom;
	bool goesOn[2]; // at the top and at the bottom
	//! Directions of the walls at a height. Where another piece goes on both use exactly the same.
	struct Frame {
		Vec3f pos;
		Vec3f along[2];
		Vec3f normal[2];
	};
	Frame ends[2];
	std::vector<Ring> rings;
	
	//! Smaller steps where one of the walls is narrow
	Frame at(float height) const {
		if((height == 0.f && goesOn[0]) || (height == 1.f && goesOn[1])) {
			return ends[height == 0.f ? 0 : 1];
		}
		return { glm::mix(top, bottom, height), { sides[0].along, sides[1].along }, { sides[0].normal, sides[1].normal } };
	}
	float size() const { return std::min({ 1.f, sides[0].reach / 12.f, sides[1].reach / 12.f }); }
};

//! Horizontal joints in the texture next to the corner
std::vector<float> findJoints(const Edge & e, float length) {
	
	std::vector<float> joints;
	const Heights * heights = heightsOf(*e.poly->tex);
	if(!heights) {
		return joints;
	}
	
	const int steps = std::max(int(length), 8);
	int start = -1;
	float across = 0.f;
	float strongest = 0.f; // of the last joint
	for(int i = 0; i <= steps; i++) {
		const float t = float(i) / float(steps);
		float sum = 0.f;
		float rows = 0.f;
		for(int k = 0; k < 6; k++) {
			float weights[4];
			weightsAt(*e.poly, placeOn(e, std::min(3.f + float(k) * 2.f, e.width - 1.f), t), weights);
			const Vec2f uv = uvAt(*e.poly, weights);
			const int x = std::min(int((uv.x - std::floor(uv.x)) * float(heights->width)), heights->width - 1);
			const int y = std::min(int((uv.y - std::floor(uv.y)) * float(heights->height)), heights->height - 1);
			sum += float(heights->data[size_t(y * heights->width + x)]);
			rows += heights->across[size_t(y)] / 6.f;
		}
		const bool low = sum / 6.f < float(Joint) && i < steps;
		if(low) {
			if(start < 0) {
				start = i;
				across = 0.f;
			}
			across = std::max(across, rows);
		} else if(start >= 0) {
			const float width = float(i - start) * length / float(steps);
			const float middle = float(start + i - 1) * 0.5f / float(steps);
			start = -1;
			// Only courses, a crack ends somewhere in the stone
			if(across < 0.6f || width > 12.f || middle * length < 9.f || (1.f - middle) * length < 9.f) {
				continue;
			}
			if(!joints.empty() && (middle - joints.back()) * length < 14.f) {
				if(across > strongest) {
					joints.back() = middle;
					strongest = across;
				}
				continue;
			}
			joints.push_back(middle);
			strongest = across;
		}
	}
	
	return joints;
}

void findRings(Segment & s) {
	
	const float length = glm::distance(s.top, s.bottom);
	const float size = s.size();
	
	Random random(s.top);
	Random line(Vec3f(s.top.x, 0.f, s.top.z)); // the same for all pieces of this corner
	const int first[2] = { int(line.get() * 8.f), int(line.get() * 8.f) };
	const int bigChip = int(line.get() * 5.f);
	const int order[2] = { line.get() < 0.5f ? 1 : 7, line.get() < 0.5f ? 1 : 7 };
	const bool oneBig = line.get() < 0.25f; // most corners have only lost small pieces
	auto courseAt = [&](float height) { return int(std::floor((s.top.y + height) / Course)); };
	
	// Every wall has its own joints and stones, always level. All heights here in world units from the top
	struct Knot {
		float height;
		float face;
		float out;
		float cut;
		bool joint;
	};
	std::vector<Knot> knots[2];
	std::vector<float> joints[2];
	for(size_t side = 0; side < 2; side++) {
		joints[side].push_back(0.f);
		for(float joint : findJoints(s.sides[side], length)) {
			joints[side].push_back(joint * length);
		}
		joints[side].push_back(length);
	}
	
	std::vector<float> heights;
	for(size_t side = 0; side < 2; side++) {
		
		std::vector<Knot> & list = knots[side];
		float before = 0.f;
		for(size_t i = 0; i + 1 < joints[side].size(); i++) {
			
			const float from = joints[side][i];
			const float to = joints[side][i + 1];
			const bool openStart = i == 0 && !s.goesOn[0];
			const bool openEnd = i + 2 == joints[side].size() && !s.goesOn[1];
			const int course = courseAt((from + to) * 0.5f) * order[side] + first[side];
			const float out = outs[size_t(course & 7)] + random.get(-0.25f, 0.25f);
			const float tilt = random.get(-0.3f, 0.3f);
			const float cut = random.get(Cut.x, Cut.y);
			const float startGap = openStart ? EndHeight : JointWidth * 0.5f + Slope * random.get(0.8f, 1.2f);
			const float endGap = openEnd ? EndHeight : JointWidth * 0.5f + Slope * random.get(0.8f, 1.2f);
			
			if(!openStart) {
				// Without a joint on the other wall there is only a shallow groove, no pinch in the solid stone
				const bool alone = std::none_of(joints[1 - side].begin(), joints[1 - side].end(), [&](float other) {
					return std::abs(other - from) < 4.f;
				});
				const float share = alone ? JointAlone : 1.f;
				// Pieces above and below this one do not know its stones: they meet level with the wall
				const float middle = i == 0 ? 0.f : (before + out - tilt) * 0.5f;
				const float depth = i == 0 ? -JointDepth : glm::mix(middle, -JointDepth, share);
				const float open = glm::mix(cut, JointCut, share);
				list.push_back({ i == 0 ? from : from - JointWidth * 0.5f, middle, depth, open, true });
				list.push_back({ from + JointWidth * 0.5f, middle, depth, open, true });
			}
			// The ends of a stone are rounded in small steps
			constexpr float steps[3][3] = { { 0.f, 0.9f, 1.4f }, { 1.2f, 0.3f, 0.5f }, { 3.f, 0.f, 0.f } };
			for(size_t k = 0; k < 3; k++) {
				if(k == 1 && size < 1.f) {
					continue; // too small to see
				}
				const float o = out - tilt - steps[k][1];
				list.push_back({ from + startGap + steps[k][0], o, o, cut + steps[k][2], false });
			}
			for(size_t k = 3; k-- > 0;) {
				if(k == 1 && size < 1.f) {
					continue;
				}
				const float o = out + tilt - steps[k][1];
				list.push_back({ to - endGap - steps[k][0], o, o, cut + steps[k][2], false });
			}
			if(i + 2 == joints[side].size() && !openEnd) {
				list.push_back({ to - JointWidth * 0.5f, 0.f, -JointDepth, JointCut, true });
				list.push_back({ to, 0.f, -JointDepth, JointCut, true });
			}
			before = out + tilt;
		}
		for(const Knot & knot : list) {
			heights.push_back(knot.height);
		}
	}
	
	// Something has broken off, in the same place on both walls and in small steps
	struct Broken {
		float height;
		float deep;
	};
	std::vector<Broken> broken;
	float skew = 1.f;
	for(size_t i = 0; i + 1 < joints[0].size(); i++) {
		const float from = joints[0][i];
		const float tall = joints[0][i + 1] - from;
		const bool big = oneBig && (courseAt(from + tall * 0.5f) + bigChip) % 5 == 0;
		if(tall < 26.f || !(big || random.get() < 0.4f)) {
			continue;
		}
		// Always at the end of a stone, from the joint on less and less is missing
		const float height = big ? random.get(17.f, 21.f) : random.get(8.f, 13.f);
		const float deep = big ? random.get(11.f, 13.f) : random.get(Chip.x, Chip.y);
		const bool atTop = random.get() < 0.5f;
		skew = random.get() < 0.5f ? 0.8f : 1.2f;
		constexpr float shape[6][2] = { { -0.1f, 0.f }, { 0.f, 1.f }, { 0.3f, 0.8f }, { 0.58f, 0.5f },
		                                { 0.82f, 0.2f }, { 1.f, 0.f } };
		std::array<Broken, 6> steps;
		for(size_t k = 0; k < 6; k++) {
			const float way = 2.8f + height * (shape[k][0] + ((k > 1 && k < 5) ? random.get(-0.04f, 0.04f) : 0.f));
			steps[k] = { atTop ? from + way : from + tall - way, deep * shape[k][1] };
		}
		if(!atTop) {
			std::reverse(steps.begin(), steps.end());
		}
		broken.insert(broken.end(), steps.begin(), steps.end());
	}
	for(const Broken & knot : broken) {
		heights.push_back(knot.height);
	}
	
	// Between two knots everything is straight
	auto between = [](const auto & list, float height, auto && value) {
		if(list.empty()) {
			return 0.f;
		}
		if(height <= list.front().height) {
			return value(list.front());
		}
		for(size_t i = 1; i < list.size(); i++) {
			if(height <= list[i].height) {
				const float way = std::max(list[i].height - list[i - 1].height, 0.001f);
				return glm::mix(value(list[i - 1]), value(list[i]), (height - list[i - 1].height) / way);
			}
		}
		return value(list.back());
	};
	auto isJoint = [&](size_t side, float height) {
		return std::any_of(knots[side].begin(), knots[side].end(), [&](const Knot & k) {
			return k.joint && k.height == height;
		});
	};
	
	std::sort(heights.begin(), heights.end());
	for(float height : heights) {
		const bool joint[2] = { isJoint(0, height), isJoint(1, height) };
		if(!s.rings.empty() && height - s.rings.back().height * length < 0.3f) {
			// Close enough to be one row, joints and the end of the piece keep their exact place
			Ring & last = s.rings.back();
			if((!joint[0] && !joint[1] && height < length) || (last.joint[0] || last.joint[1])) {
				last.joint[0] = last.joint[0] || joint[0];
				last.joint[1] = last.joint[1] || joint[1];
				continue;
			}
			s.rings.pop_back();
		}
		Ring ring = { };
		// Exactly 0 and 1 at the ends, a division is not always exact here
		ring.height = height >= length ? 1.f : (height <= 0.f ? 0.f : height / length);
		const float deep = between(broken, height, [](const Broken & k) { return k.deep; });
		ring.broken = std::min(deep / Chip.x, 1.f);
		for(size_t side = 0; side < 2; side++) {
			const std::vector<Knot> & list = knots[side];
			ring.face[side] = size * between(list, height, [](const Knot & k) { return k.face; });
			ring.out[side] = size * (between(list, height, [](const Knot & k) { return k.out; }) - 0.8f * ring.broken);
			const float most = 0.65f * std::min(s.sides[0].reach, s.sides[1].reach);
			ring.cut[side] = std::max(size * between(list, height, [](const Knot & k) { return k.cut; }),
			                          std::min(deep * (side ? skew : 2.f - skew), most));
			ring.joint[side] = joint[side];
		}
		s.rings.push_back(ring);
	}
	
}

//! One wall with one or two changed sides
struct Builder {
	
	Patch & patch;
	
	unsigned short add(const Vec3f & pos, const Edge & e, float distance, float height, const Vec3f & normal,
	                   size_t side, float share, bool moved = false) {
		// distance and height: place on the original wall where texture and light come from
		Vertex vertex;
		vertex.pos = pos;
		weightsAt(*e.poly, placeOn(e, distance, height), vertex.weights);
		vertex.uv = uvAt(*e.poly, vertex.weights);
		vertex.normal = normal;
		for(float & weight : vertex.weights) {
			weight *= 1.f - share;
		}
		vertex.other[0] = share * (1.f - height);
		vertex.other[1] = share * height;
		vertex.moved = moved;
		vertex.lightPos = placeOn(e, 6.f, std::floor(height * 5.f + 0.5f) / 5.f);
		patch.vertices.push_back(vertex);
		patch.side.push_back(static_cast<unsigned char>(side));
		return static_cast<unsigned short>(patch.vertices.size() - 1);
	}
	
	void triangle(std::vector<unsigned short> & list, unsigned short a, unsigned short b, unsigned short c,
	              const Vec3f & front) {
		const Vec3f & p = patch.vertices[a].pos;
		const Vec3f way = glm::cross(patch.vertices[b].pos - p, patch.vertices[c].pos - p);
		if(glm::dot(way, way) < 1e-8f) {
			return;
		}
		// Same order as the original polygons
		if(glm::dot(way, front) < 0.f) {
			std::swap(b, c);
		}
		list.insert(list.end(), { a, b, c });
	}
	
};

//! Half of the corner that belongs to one of the walls. Returns the line where the unchanged wall starts, from the top.
std::vector<std::pair<float, unsigned short>> buildSide(Builder & builder, const Segment & s, size_t which,
                                                        size_t side) {
	
	const Edge & e = s.sides[which];
	const Edge & o = s.sides[1 - which];
	std::vector<std::pair<float, unsigned short>> line;
	std::vector<unsigned short> & list = builder.patch.stones[side];
	
	const float reach = e.reach;
	const Vec3f middle = glm::normalize(e.normal + o.normal);
	const Vec3f front = middle + e.normal;
	
	constexpr size_t Columns = 4; // border to the unchanged wall, knee, shoulder, tip
	struct Row {
		std::array<Vec3f, Columns> pos;
		std::array<float, Columns> distance; // the same places in the texture
		std::array<float, Columns> height;
	};
	std::vector<Row> rows;
	for(const Ring & ring : s.rings) {
		
		// Always calculated in the same way: both walls and the pieces above and below end in the very same places
		const Segment::Frame frame = s.at(ring.height);
		const Vec3f & along = frame.along[which];
		const Vec3f & normal = frame.normal[which];
		const bool end = (ring.height == 0.f && s.goesOn[0]) || (ring.height == 1.f && s.goesOn[1]);
		const float sine = std::max(glm::length(glm::cross(frame.along[0], frame.along[1])), 0.5f);
		const Vec3f base = frame.pos - (frame.along[1] * ring.out[0] + frame.along[0] * ring.out[1]) / sine;
		const float knee = std::clamp(ring.cut[which] - ring.out[1 - which] + 4.f * s.size(),
		                              std::min(Knee, reach * 0.75f), reach * 0.8334f);
		
		Row row;
		row.pos[0] = end ? frame.pos + along * reach : placeOn(e, reach, ring.height);
		row.pos[1] = (end ? frame.pos + along * knee : placeOn(e, knee, ring.height))
		             + normal * (ring.face[which] * (1.f - knee / reach));
		row.pos[2] = base + along * ring.cut[which];
		row.pos[3] = base + (frame.along[0] * ring.cut[0] + frame.along[1] * ring.cut[1]) * 0.293f;
		
		// The texture goes on without stretching
		std::array<float, Columns> way = { };
		for(size_t k = 1; k < Columns; k++) {
			way[k] = way[k - 1] + glm::distance(row.pos[k - 1], row.pos[k]);
		}
		const float fit = std::min(1.f, (reach - 0.15f) / way.back());
		for(size_t k = 0; k < Columns; k++) {
			row.distance[k] = reach - way[k] * fit;
			row.height[k] = ring.height;
		}
		rows.push_back(row);
	}
	
	// The same from top to bottom: the sides of a joint need some of the texture of the stones next to it.
	// Only what goes in or out counts, the distance above already follows the way along the wall.
	for(size_t k = 1; k < Columns; k++) {
		const size_t count = rows.size();
		size_t start = 0;
		while(start + 1 < count) {
			size_t end = start + 1;
			while(end + 1 < count && !s.rings[end].joint[which]) {
				end++;
			}
			std::vector<float> lengths = { 0.f };
			for(size_t i = start + 1; i <= end; i++) {
				const Vec3f way = rows[i].pos[k] - rows[i - 1].pos[k];
				lengths.push_back(lengths.back() + glm::length(Vec2f(way.y, glm::dot(way, e.normal))));
			}
			for(size_t i = start + 1; i < end; i++) {
				rows[i].height[k] = glm::mix(rows[start].height[k], rows[end].height[k],
				                             lengths[i - start] / std::max(lengths.back(), 0.01f));
			}
			start = end;
		}
	}
	
	std::array<unsigned short, Columns> before = { };
	bool first = true;
	if(!s.goesOn[0]) {
		line.emplace_back(0.f, builder.add(placeOn(e, 0.f, 0.f), e, 0.f, 0.f, e.normal, side, 0.f));
	}
	for(size_t i = 0; i < rows.size(); i++) {
		
		const Row & row = rows[i];
		const Vec3f shoulder = glm::normalize(e.normal * 3.f + middle * (1.f + 3.f * s.rings[i].broken));
		const std::array<Vec3f, Columns> normals = { e.normal, e.normal, shoulder, middle };
		std::array<unsigned short, Columns> now;
		for(size_t k = 0; k < Columns; k++) {
			now[k] = builder.add(row.pos[k], e, row.distance[k], row.height[k], normals[k], side,
			                     k + 1 == Columns ? 0.5f : 0.f, k > 0);
		}
		
		if(!first) {
			for(size_t k = 0; k + 1 < Columns; k++) {
				builder.triangle(list, before[k], before[k + 1], now[k], front);
				builder.triangle(list, before[k + 1], now[k + 1], now[k], front);
			}
		} else if(!s.goesOn[0]) {
			for(size_t k = 0; k + 1 < Columns; k++) {
				builder.triangle(list, line[0].second, now[k], now[k + 1], front);
			}
		}
		line.emplace_back(row.height[0], now[0]);
		before = now;
		first = false;
	}
	if(!s.goesOn[1]) {
		const unsigned short end = builder.add(placeOn(e, 0.f, 1.f), e, 0.f, 1.f, e.normal, side, 0.f);
		for(size_t k = 0; k + 1 < Columns; k++) {
			builder.triangle(list, end, before[k], before[k + 1], front);
		}
		line.emplace_back(1.f, end);
	}
	
	return line;
}

//! The wall between two lines from top to bottom
void buildWall(Builder & builder, const std::vector<std::pair<float, unsigned short>> & l,
               const std::vector<std::pair<float, unsigned short>> & r, const Vec3f & front) {
	size_t i = 0;
	size_t j = 0;
	while(i + 1 < l.size() || j + 1 < r.size()) {
		if(j + 1 >= r.size() || (i + 1 < l.size() && l[i + 1].first <= r[j + 1].first)) {
			builder.triangle(builder.patch.wall, l[i].second, l[i + 1].second, r[j].second, front);
			i++;
		} else {
			builder.triangle(builder.patch.wall, l[i].second, r[j + 1].second, r[j].second, front);
			j++;
		}
	}
}

//! A thing that can be used, taken or seen in the level, where it was in the beginning
struct Thing {
	const Entity * entity;
	std::vector<Vec3f> triangles;
	Vec3f min;
	Vec3f max;
	float reach;
};

std::vector<Thing> findThings() {
	std::vector<Thing> things;
	for(const Entity & entity : entities) {
		if(!(entity.ioflags & (IO_ITEM | IO_FIX)) || (entity.ioflags & (IO_NPC | IO_CAMERA | IO_MARKER)) || !entity.obj
		   || entity.show == SHOW_FLAG_IN_INVENTORY || entity.show == SHOW_FLAG_ON_PLAYER) {
			continue;
		}
		Thing thing = { &entity, { }, Vec3f(1e9f), Vec3f(-1e9f), NearOther };
		if((entity.ioflags & IO_FIX) && (entity.gameFlags & (GFLAG_INTERACTIVITY | GFLAG_DOOR))) {
			thing.reach = NearFixed;
		}
		const glm::quat rotation = toQuaternion(entity.initangle);
		for(const EERIE_FACE & face : entity.obj->facelist) {
			for(auto index : face.vid) {
				const Vec3f p = entity.initpos + rotation * (entity.obj->vertexlist[index].v * entity.scale);
				thing.triangles.push_back(p);
				thing.min = glm::min(thing.min, p);
				thing.max = glm::max(thing.max, p);
			}
		}
		if(!thing.triangles.empty()) {
			things.push_back(std::move(thing));
		}
	}
	return things;
}

float distanceTo(const Vec3f & p, const Vec3f & a, const Vec3f & b, const Vec3f & c) {
	const Vec3f normal = glm::cross(b - a, c - a);
	const float size = glm::dot(normal, normal);
	if(size > 1e-6f) {
		const bool inside = glm::dot(glm::cross(b - a, p - a), normal) >= 0.f
		                    && glm::dot(glm::cross(c - b, p - b), normal) >= 0.f
		                    && glm::dot(glm::cross(a - c, p - c), normal) >= 0.f;
		if(inside) {
			return std::abs(glm::dot(p - a, normal)) / std::sqrt(size);
		}
	}
	auto toLine = [&p](const Vec3f & from, const Vec3f & to) {
		const Vec3f way = to - from;
		const float t = glm::clamp(glm::dot(p - from, way) / std::max(glm::dot(way, way), 1e-6f), 0.f, 1.f);
		return glm::distance(p, from + way * t);
	};
	return std::min({ toLine(a, b), toLine(b, c), toLine(c, a) });
}

bool crosses(const Vec3f & from, const Vec3f & to, const Vec3f & a, const Vec3f & b, const Vec3f & c) {
	const Vec3f way = to - from;
	const Vec3f u = b - a;
	const Vec3f v = c - a;
	const Vec3f h = glm::cross(way, v);
	const float det = glm::dot(u, h);
	if(std::abs(det) < 1e-5f) {
		return false;
	}
	const Vec3f s = from - a;
	const Vec3f q = glm::cross(s, u);
	const float x = glm::dot(s, h) / det;
	const float y = glm::dot(way, q) / det;
	const float t = glm::dot(v, q) / det;
	return x >= 0.f && y >= 0.f && x + y <= 1.f && t >= 0.f && t <= 1.f;
}

//! Something is in front of the corner that a stone could reach
const Thing * nearThing(const Segment & s, const std::vector<Thing> & things) {
	const Vec3f min = glm::min(s.top, s.bottom);
	const Vec3f max = glm::max(s.top, s.bottom);
	const int steps = int(glm::distance(s.top, s.bottom) / 5.f) + 1;
	for(const Thing & thing : things) {
		if(glm::any(glm::greaterThan(thing.min - thing.reach, max)) || glm::any(glm::lessThan(thing.max + thing.reach, min))) {
			continue;
		}
		for(size_t i = 0; i + 2 < thing.triangles.size(); i += 3) {
			for(int k = 0; k <= steps; k++) {
				if(distanceTo(glm::mix(s.top, s.bottom, float(k) / float(steps)), thing.triangles[i],
				              thing.triangles[i + 1], thing.triangles[i + 2]) < thing.reach) {
					return &thing;
				}
			}
		}
	}
	return nullptr;
}

//! Another wall is so close in front of the corner or behind it that the new shape could go through
const EERIEPOLY * nearWall(const Segment & s) {
	
	const Edge & e = s.sides[0];
	const Edge & o = s.sides[1];
	std::vector<std::pair<Vec3f, Vec3f>> ways;
	const float length = glm::distance(s.top, s.bottom);
	const int steps = std::max(int((length - 8.f) / 10.f), 1);
	for(int i = 0; i <= steps; i++) {
		const float height = glm::mix(4.f, length - 4.f, float(i) / float(steps)) / length;
		for(const Edge * side : { &e, &o }) {
			for(float distance : { 0.04f, 0.33f, 0.67f }) {
				const Vec3f p = placeOn(*side, distance * side->reach, height);
				ways.emplace_back(p + side->normal * 0.7f, p + side->normal * 4.8f);
			}
			const Vec3f p = placeOn(*side, std::min(Knee, side->reach * 0.75f), height);
			ways.emplace_back(p - side->normal * 0.7f, p - side->normal * 4.f);
		}
		const Vec3f p = placeOn(e, 0.f, height);
		ways.emplace_back(p - (e.along + o.along) * 0.7f, p - (e.along + o.along) * 4.8f);
		ways.emplace_back(p + (e.along + o.along) * 0.7f, p + (e.along + o.along) * 8.f);
	}
	
	const Vec3f min = glm::min(s.top, s.bottom) - 18.f;
	const Vec3f max = glm::max(s.top, s.bottom) + 18.f;
	for(auto tile : g_tiles->tilesAround(g_tiles->getTile(s.top), 2)) {
		for(const EERIEPOLY & ep : tile.polygons()) {
			if((ep.type & (POLY_TRANS | POLY_IGNORE | POLY_NODRAW | POLY_HIDE)) || !ep.tex || &ep == e.poly || &ep == o.poly) {
				continue;
			}
			const bool quad = bool(ep.type & POLY_QUAD);
			Vec3f low = glm::min(glm::min(ep.v[0].p, ep.v[1].p), ep.v[2].p);
			Vec3f high = glm::max(glm::max(ep.v[0].p, ep.v[1].p), ep.v[2].p);
			if(quad) {
				low = glm::min(low, ep.v[3].p);
				high = glm::max(high, ep.v[3].p);
			}
			if(glm::any(glm::greaterThan(low, max)) || glm::any(glm::lessThan(high, min))) {
				continue;
			}
			for(const auto & way : ways) {
				if(crosses(way.first, way.second, ep.v[0].p, ep.v[1].p, ep.v[2].p)
				   || (quad && crosses(way.first, way.second, ep.v[1].p, ep.v[3].p, ep.v[2].p))) {
					return &ep;
				}
			}
		}
	}
	
	return nullptr;
}

//! Counts sides of triangles without a neighbour that are not on the border of the original walls either: gaps
void checkSeams(const std::vector<Segment> & segments) {
	
	std::map<std::pair<Key, Key>, int> sides;
	std::map<Key, Vec3f> known;
	auto keyFor = [&known](const Vec3f & p) {
		const Key key = keyOf(p);
		for(int i = 0; i < 27; i++) {
			const Key near = { key[0] + i % 3 - 1, key[1] + i / 3 % 3 - 1, key[2] + i / 9 - 1 };
			auto found = known.find(near);
			if(found != known.end() && glm::distance(found->second, p) < 0.02f) {
				return near;
			}
		}
		known.try_emplace(key, p);
		return key;
	};
	for(const auto & entry : g_patches) {
		const Patch & patch = entry.second;
		for(const std::vector<unsigned short> * list : { &patch.wall, &patch.stones[0], &patch.stones[1] }) {
			for(size_t i = 0; i + 2 < list->size(); i += 3) {
				for(size_t k = 0; k < 3; k++) {
					Key a = keyFor(patch.vertices[(*list)[i + k]].pos);
					Key b = keyFor(patch.vertices[(*list)[i + (k + 1) % 3]].pos);
					if(a != b) {
						sides[a < b ? std::make_pair(a, b) : std::make_pair(b, a)]++;
					}
				}
			}
		}
	}
	
	size_t open = 0;
	for(const auto & side : sides) {
		if(side.second % 2 == 0) {
			continue;
		}
		const Vec3f a = known[side.first.first];
		const Vec3f b = known[side.first.second];
		if(glm::distance(a, b) < 0.2f) {
			continue;
		}
		bool border = false;
		for(const auto & entry : g_patches) {
			const EERIEPOLY & ep = *entry.first;
			if(glm::distance(ep.center, a) > 400.f) {
				continue;
			}
			constexpr size_t around[5] = { 0, 1, 3, 2, 0 };
			for(size_t i = 0; i < 4 && !border; i++) {
				const Vec3f & from = ep.v[around[i]].p;
				const Vec3f & to = ep.v[around[i + 1]].p;
				border = distanceTo(a, from, to, to) < 0.12f && distanceTo(b, from, to, to) < 0.12f;
			}
			if(border) {
				break;
			}
		}
		if(border) {
			// The old line of a corner must not be left over
			border = std::none_of(segments.begin(), segments.end(), [&](const Segment & s) {
				return distanceTo(a, s.top, s.bottom, s.bottom) < 0.12f && distanceTo(b, s.top, s.bottom, s.bottom) < 0.12f;
			});
		}
		if(!border) {
			open++;
			if(open <= 20) {
				LogInfo << "Corner with a gap " << a.x << "," << a.y << "," << a.z << " to " << b.x << "," << b.y << "," << b.z;
			}
		}
	}
	LogInfo << "Corner stones: " << open << " gaps in " << sides.size() << " sides of triangles";
}

} // anonymous namespace

void waitForThings() {
	g_patches.clear();
	g_waiting = true;
}

void thingsPlaced() {
	if(!g_waiting) {
		return;
	}
	g_waiting = false;
	if(mode() == "off" || !g_tiles || !g_rooms) {
		return;
	}
	bool found = false;
	for(auto tile : g_tiles->tiles()) {
		found = found || std::any_of(tile.polygons().begin(), tile.polygons().end(), isWall);
	}
	if(found) {
		ComputePortalVertexBuffer();
		shadowmap::levelChanged();
	}
}

void levelChanged() {
	
	g_patches.clear();
	if(mode() == "off" || !g_tiles || g_waiting) {
		return;
	}
	const auto startTime = std::chrono::steady_clock::now();
	
	// Upright sides of walls, by their two ends
	std::map<std::array<int, 6>, std::vector<Edge>> edges;
	for(auto tile : g_tiles->tiles()) {
		for(const EERIEPOLY & ep : tile.polygons()) {
			if(!isWall(ep)) {
				continue;
			}
			constexpr unsigned char sides[4][4] = { { 0, 1, 2, 3 }, { 2, 3, 0, 1 }, { 0, 2, 1, 3 }, { 1, 3, 0, 2 } };
			for(const auto & side : sides) {
				Edge e = { &ep, side[0], side[1], side[2], side[3], Vec3f(0.f), glm::normalize(ep.norm + ep.norm2), 0.f, 0.f };
				const Vec3f way = ep.v[e.b].p - ep.v[e.a].p;
				const float length = glm::length(way);
				if(length < 25.f || std::abs(way.y) < 0.97f * length) {
					continue;
				}
				if(way.y < 0.f) {
					std::swap(e.a, e.b);
					std::swap(e.c, e.d);
				}
				e.width = std::min(glm::distance(ep.v[e.a].p, ep.v[e.c].p), glm::distance(ep.v[e.b].p, ep.v[e.d].p));
				// Not the ones that are no real upright wall in between, like two sides of a triangle
				auto level = [](const Vec3f & from, const Vec3f & to) {
					return std::abs(to.y - from.y) < 0.75f * glm::distance(from, to);
				};
				if(e.width < Narrow || !level(ep.v[e.a].p, ep.v[e.c].p) || !level(ep.v[e.b].p, ep.v[e.d].p)) {
					continue;
				}
				e.reach = std::min(Reach, e.width / 2.05f);
				const Vec3f down = glm::normalize(ep.v[e.b].p - ep.v[e.a].p);
				Vec3f along = ep.v[e.c].p - ep.v[e.a].p;
				along -= down * glm::dot(along, down);
				e.along = glm::normalize(along);
				const Key top = keyOf(ep.v[e.a].p);
				const Key bottom = keyOf(ep.v[e.b].p);
				edges[{ top[0], top[1], top[2], bottom[0], bottom[1], bottom[2] }].push_back(e);
			}
		}
	}
	
	const std::vector<Thing> things = edges.empty() ? std::vector<Thing>() : findThings();
	std::vector<Segment> segments;
	size_t otherRoom = 0;
	size_t atThings = 0;
	size_t atWalls = 0;
	size_t withoutCourses = 0;
	std::map<Key, int> tops;
	std::map<Key, int> bottoms;
	for(const auto & entry : edges) {
		const std::vector<Edge> & list = entry.second;
		if(list.size() != 2) {
			continue;
		}
		// 50 to 130 degrees between the walls, and the stone is inside
		const float bend = glm::dot(list[0].normal, list[1].normal);
		if(std::abs(bend) > 0.64f || glm::dot(list[0].normal, list[1].along) > -0.3f
		   || glm::dot(list[1].normal, list[0].along) > -0.3f) {
			continue;
		}
		const Vec3f top = list[0].poly->v[list[0].a].p;
		const Segment s = { { list[0], list[1] }, top, list[0].poly->v[list[0].b].p,
		                    { false, false }, { }, { } };
		auto skipped = [&](size_t & count, std::string_view reason, std::string_view what) {
			count++;
			if(mode() == "list") {
				LogInfo << "Corner left alone " << top.x << "," << top.y << "," << top.z << " to " << s.bottom.y << ": "
				        << reason << " " << what;
			}
		};
		if(!hasCourses(*list[0].poly) || !hasCourses(*list[1].poly)) {
			const EERIEPOLY & ep = hasCourses(*list[0].poly) ? *list[1].poly : *list[0].poly;
			skipped(withoutCourses, "no courses in", ep.tex->m_texName.basename());
			continue;
		}
		if(const Thing * thing = nearThing(s, things)) {
			skipped(atThings, "close to", thing->entity->idString());
			continue;
		}
		if(const EERIEPOLY * wall = nearWall(s)) {
			skipped(atWalls, "thin, at", wall->tex->m_texName.basename());
			continue;
		}
		if(list[0].poly->room != list[1].poly->room) {
			otherRoom++;
		}
		segments.push_back(s);
		tops[keyOf(top)]++;
		bottoms[keyOf(s.bottom)]++;
	}
	
	std::map<const EERIEPOLY *, std::vector<std::pair<const Segment *, size_t>>> parts;
	// Pieces above each other must fit together: the same walls and the same size all the way
	std::vector<std::array<Segment *, 2>> joined;
	{
		std::sort(segments.begin(), segments.end(), [](const Segment & a, const Segment & b) { return a.top.y < b.top.y; });
		std::map<Key, Segment *> starts;
		for(Segment & s : segments) {
			starts[keyOf(s.top)] = &s;
		}
		for(Segment & s : segments) {
			if(bottoms[keyOf(s.bottom)] != 1 || tops[keyOf(s.bottom)] != 1) {
				continue;
			}
			Segment & below = *starts[keyOf(s.bottom)];
			if(glm::dot(s.sides[0].along, below.sides[0].along) < glm::dot(s.sides[0].along, below.sides[1].along)) {
				std::swap(below.sides[0], below.sides[1]);
			}
			// They share the line between the walls
			Segment::Frame frame = { s.bottom, { }, { } };
			bool fits = glm::distance(s.bottom, below.top) < 0.05f;
			for(size_t side = 0; side < 2; side++) {
				const Edge & e = s.sides[side];
				const Edge & f = below.sides[side];
				frame.along[side] = glm::normalize(e.poly->v[e.d].p - e.poly->v[e.b].p);
				frame.normal[side] = glm::normalize(e.normal + f.normal);
				fits = fits && glm::dot(frame.along[side], glm::normalize(f.poly->v[f.c].p - f.poly->v[f.a].p)) > 0.99999f
				       && glm::dot(e.normal, f.normal) > 0.98f;
			}
			if(fits) {
				s.goesOn[1] = below.goesOn[0] = true;
				s.ends[1] = below.ends[0] = frame;
				joined.push_back({ &s, &below });
			}
		}
	}
	for(bool changed = true; changed;) {
		changed = false;
		for(const auto & pair : joined) {
			for(size_t side = 0; side < 2; side++) {
				float & a = pair[0]->sides[side].reach;
				float & b = pair[1]->sides[side].reach;
				if(a != b) {
					a = b = std::min(a, b);
					changed = true;
				}
			}
		}
	}
	
	for(Segment & s : segments) {
		findRings(s);
		parts[s.sides[0].poly].emplace_back(&s, 0);
		parts[s.sides[1].poly].emplace_back(&s, 1);
		if(mode() == "list") {
			LogInfo << "Corner " << s.top.x << "," << s.top.y << "," << s.top.z << " to " << s.bottom.y << " room "
			        << s.sides[0].poly->room << "/" << s.sides[1].poly->room << " walls towards " << s.sides[0].along.x << "," << s.sides[0].along.z
			        << " and " << s.sides[1].along.x << "," << s.sides[1].along.z << " rings " << s.rings.size()
			        << " goes on " << s.goesOn[0] << s.goesOn[1] << " " << s.sides[0].poly->tex->m_texName.basename()
			        << " " << s.sides[1].poly->tex->m_texName.basename();
		}
	}
	
	size_t vertices = 0;
	size_t triangles = 0;
	for(const auto & entry : parts) {
		g_patches[entry.first].poly = entry.first;
	}
	for(const auto & entry : parts) {
		const EERIEPOLY & ep = *entry.first;
		Patch & patch = g_patches[&ep];
		patch.poly = &ep;
		Builder builder = { patch };
		std::vector<std::pair<float, unsigned short>> lines[2];
		for(size_t i = 0; i < entry.second.size(); i++) {
			const Segment & s = *entry.second[i].first;
			const size_t which = entry.second[i].second;
			const Edge & other = s.sides[1 - which];
			patch.other[i] = other.poly;
			patch.otherPatch[i] = &g_patches[other.poly];
			const auto & sides = parts[other.poly];
			patch.otherSide[i] = (sides[0].first == &s) ? 0 : 1;
			patch.otherCorner[i][0] = other.a;
			patch.otherCorner[i][1] = other.b;
			lines[i] = buildSide(builder, s, which, i);
		}
		if(entry.second.size() == 1) {
			const Edge & e = entry.second[0].first->sides[entry.second[0].second];
			for(size_t i = 0; i < 2; i++) {
				const Vec3f & pos = ep.v[i ? e.d : e.c].p;
				lines[1].emplace_back(float(i), builder.add(pos, e, glm::distance(pos, ep.v[i ? e.b : e.a].p), float(i),
				                                            e.normal, 0, 0.f));
			}
		}
		buildWall(builder, lines[0], lines[1], ep.norm);
		vertices += patch.vertices.size();
		triangles += patch.indexCount() / 3;
	}
	
	g_heights.clear();
	
	if(mode() == "list") {
		checkSeams(segments);
		LogInfo << "Player at " << player.pos.x << "," << player.pos.y << "," << player.pos.z;
	}
	
	LogInfo << "Corner stones: " << segments.size() << " pieces, " << g_patches.size() << " walls, " << vertices
	        << " vertices, " << triangles << " triangles, " << otherRoom << " pieces between rooms, left alone: "
	        << atThings << " close to things, " << atWalls << " thin, " << withoutCourses << " without courses, "
	        << std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - startTime).count() << " ms";
}

Patch * patchOf(const EERIEPOLY & poly) {
	if(g_patches.empty()) {
		return nullptr;
	}
	auto found = g_patches.find(&poly);
	return found == g_patches.end() ? nullptr : &found->second;
}

bool enabled() {
	return !g_patches.empty() && postprocess::splitPosition() < 1.f && remasterQuality().reliefSteps > 0
	       && !player.m_improve && !(mode() == "switch" && fpstest::switchedOff());
}

void fill(SMY_VERTEX & vertex, const Patch & patch, size_t index) {
	
	const EERIEPOLY & ep = *patch.poly;
	const Vertex & v = patch.vertices[index];
	const size_t side = patch.side[index];
	
	Vec4f color(0.f);
	Vec4f baked(0.f);
	float share = 0.f;
	auto add = [&](const EERIEPOLY & from, size_t corner, float weight) {
		if(weight == 0.f) {
			return;
		}
		const Color4f now = Color4f::fromRGBA(from.color[corner]);
		const Color4f before = Color4f::fromRGBA(from.v[corner].color);
		color += Vec4f(now.r, now.g, now.b, now.a) * weight;
		baked += Vec4f(before.r, before.g, before.b, before.a) * weight;
		share += float(from.paintedShare[corner]) * weight;
	};
	for(size_t i = 0; i < 4; i++) {
		add(ep, i, v.weights[i]);
	}
	if(patch.other[side]) {
		add(*patch.other[side], patch.otherCorner[side][0], v.other[0]);
		add(*patch.other[side], patch.otherCorner[side][1], v.other[1]);
	}
	
	auto pack = [](const Vec4f & c) {
		const Vec4f d = glm::clamp(c, 0.f, 1.f);
		return Color4f(d.x, d.y, d.z, d.w).toRGBA();
	};
	vertex.p = v.pos;
	vertex.uv = v.uv + ep.tex->hd;
	vertex.color = pack(color);
	vertex.baked = pack(baked);
	// 16 more than any share: without depth in the joints, they are cut into the shape here (see WorldLight.cpp)
	vertex.normal = v.normal * (0.999f + 2.f * (std::floor(std::max(share, 0.f) + 0.5f) + (v.moved ? 16.f : 0.f)));
}

} // namespace corners
