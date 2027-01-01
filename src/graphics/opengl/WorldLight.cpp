/*
 * Arx remaster: screen-space atmosphere effects.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#include "graphics/opengl/WorldLight.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/Application.h"
#include "core/Core.h"
#include "game/Player.h"
#include "graphics/RemasterQuality.h"
#include "graphics/data/TextureContainer.h"
#include "graphics/opengl/GLTexture.h"
#include "graphics/opengl/BounceLight.h"
#include "graphics/opengl/LavaLight.h"
#include "graphics/opengl/MaterialShine.h"
#include "graphics/opengl/OpenGLUtil.h"
#include "graphics/opengl/PostProcess.h"
#include "graphics/opengl/ShadowMap.h"
#include "io/log/Logger.h"
#include "scene/Light.h"
#include "scene/Rooms.h"

namespace worldlight {

namespace {

constexpr size_t MaxLights = 32;

constexpr GLuint LavaAttribute = 7; // does not overlap any built-in attribute
constexpr int HeightUnit = 13; // not used by the renderer or the other effects

//! Relief of the stone, in world units (about 1 cm)
struct Relief {
	std::string_view name; // the name of the texture
	float depth; // how far joints lie behind the blocks, at most
	float slope; // the same for the light: rounded edges instead of hard cuts
	float reach; // distance where the joints have become flat
	bool shaded; // stones cast shadows into the joints
};

// Walls that were rebuilt with their real height, see remaster/tools/rebuild_surfaces.py: only list a wall here together
// with its new texture. All others are the last entry. The first match counts, a star at the end stands for the rest
constexpr Relief reliefs[] = {
	{ "l1_prison_[stone]_wall*",       4.5f, 3.2f, 1100.f, true },
	{ "l2_gobru_(stone)_wall*",        4.5f, 3.2f, 1100.f, true },
	{ "*",                             2.f, 1.3f, 500.f, false },
};

const Relief & reliefOf(const TextureContainer & material) {
	static std::unordered_map<std::string, const Relief *> known;
	const std::string & name = material.m_texName.string();
	auto found = known.find(name);
	if(found == known.end()) {
		const std::string_view file = material.m_texName.basename();
		found = known.emplace(name, std::find_if(std::begin(reliefs), std::end(reliefs) - 1, [&](const Relief & relief) {
			const std::string_view start = relief.name.substr(0, relief.name.find('*'));
			return start.size() < relief.name.size() ? file.substr(0, start.size()) == start : file == start;
		})).first;
	}
	return *found->second;
}

// The level's light was calculated when the game was made: for each corner the sum of all lights that
// cannot be put out, never darker than this
constexpr float BakedMinimum = 23.f / 255.f;

const char * const vertexSource = R"(
varying vec3 position;
varying vec3 normal;
varying vec3 baked;
varying vec3 rest; // baked light without the lamps that are drawn per pixel
varying vec4 original;
varying vec2 uv;
varying float depth;
varying vec3 bounced; // light of flames that comes back from the walls
varying vec3 bounceWay;
varying float worn; // 1 on the stones of worn corners, see CornerStones.h
#ifdef LAVA
attribute vec3 lavaLight;
varying vec3 lava; // direction and amount of light from lava
#endif
uniform int takenCount;
uniform vec4 takenPos[16];   // w: distance where the light ends
uniform vec4 takenColor[16]; // w: 1 / length of the falloff, negative if it was painted in with shadows
void main() {
	gl_Position = ftransform(); // must match the depth of fixed-function passes exactly
	position = gl_Vertex.xyz;
	float size = length(gl_Normal);
	float share = floor(size * 0.5);
	normal = gl_Normal * ((size - share * 2.0) / max(size, 1e-4));
	worn = step(15.5, share);
	share -= 16.0 * worn;
	baked = gl_SecondaryColor.rgb;
	rest = baked;
	for(int i = 0; i < takenCount; i++) {
		// The formula that was used to paint them in
		vec3 to = takenPos[i].xyz - position;
		float dist = max(length(to), 1e-3);
		rest -= takenColor[i].rgb * (max(dot(normal, to / dist), 0.0) * clamp((takenPos[i].w - dist) * abs(takenColor[i].w), 0.0, 1.0)
		                               * (takenColor[i].w < 0.0 ? share / 15.0 : 1.0));
	}
	rest = max(rest, 0.0);
	original = gl_Color;
	uv = gl_MultiTexCoord0.xy;
	depth = gl_Position.w;
	bounced = bounceLight(bounceWay);
	#ifdef LAVA
	lava = lavaLight;
	#endif
}
)";

const char * const fragmentSource = R"(
varying vec3 position;
varying vec3 normal;
varying vec3 baked;
varying vec3 rest;
varying vec4 original;
varying vec2 uv;
varying float depth;
varying vec3 bounced;
varying vec3 bounceWay;
varying float worn; // 1 on the stones of worn corners, see CornerStones.h
#ifdef LAVA
varying vec3 lava;
uniform vec3 lavaColor;
#endif
uniform sampler2D tex;
uniform float splitX;
uniform float scale;
uniform float minimum;
uniform int count;
uniform vec4 lightPos[32];   // w: distance where the light ends
uniform vec4 lightColor[32]; // w: 1 / length of the falloff
uniform vec2 lightLamp[32];  // row of the shadow map or -1, 1 = part of the baked light
uniform sampler2D heightMap;
uniform float slope;    // strength of the relief in the light, 0 for flat materials
uniform float recess;   // depth of the joints
uniform float reach;    // distance where they have become flat
uniform float shaded;   // 1: stones cast shadows into the joints
uniform int depthSteps;
uniform vec3 eye;

// Moves the texture coordinate to what is seen of the relief and bends the normal along it
#ifdef RELIEF
vec3 alongU = vec3(0.0); // direction in which the texture coordinates grow, and how fast
vec3 alongV = vec3(0.0);
float reliefLod = 0.0;

// How much light from this direction gets past the stones around, 0..1
float reliefShadow(vec2 coord, vec3 n, vec3 to) {
	vec2 size = vec2(textureSize(heightMap, 0));
	vec2 low = min(floor(uv) + 0.5 / size, uv);
	vec2 high = max(ceil(uv) - 0.5 / size, uv);
	float here = textureLod(heightMap, coord, reliefLod).r;
	if(here > 0.6) {
		return 1.0; // only joints and edges lie in shadow, never a whole stone
	}
	vec2 way = vec2(dot(to, alongU), dot(to, alongV)) * (recess * (1.0 - here) / max(dot(to, n), 0.12));
	way *= min(1.0, 0.09 / max(length(way), 1e-4));
	float hidden = 0.0;
	for(int i = 1; i <= 4; i++) {
		float t = float(i) * 0.22;
		float above = textureLod(heightMap, clamp(coord + way * t, low, high), reliefLod).r - mix(here, 1.0, t);
		hidden = max(hidden, above * (1.3 - t));
	}
	return 1.0 - 0.6 * smoothstep(0.6, 0.45, here) * smoothstep(0.05, 0.28, hidden);
}

void applyRelief(inout vec2 coord, inout vec3 n, vec3 flatNormal, vec2 coordX, vec2 coordY) {
	
	// How the texture coordinates change along the surface
	vec3 px = dFdx(position);
	vec3 py = dFdy(position);
	vec3 rx = cross(py, flatNormal);
	vec3 ry = cross(flatNormal, px);
	float det = dot(px, rx);
	if(abs(det) < 1e-12) {
		return;
	}
	alongU = (rx * coordX.x + ry * coordY.x) / det;
	alongV = (rx * coordX.y + ry * coordY.y) / det;
	
	vec2 size = vec2(textureSize(heightMap, 0));
	float lod = max(log2(max(max(length(coordX * size), length(coordY * size)), 1e-6)) - 0.5 + 0.8 * shaded, 1.5 * shaded);
	reliefLod = lod;
	
	// The next tile can be another texture: stay on this one
	vec2 low = min(floor(uv) + 0.5 / size, uv);
	vec2 high = max(ceil(uv) - 0.5 / size, uv);
	
	float near = 1.0 - smoothstep(reach * 0.5, reach, depth);
	// Nothing moves at the border of a tile, so a stone goes on in the next one without a step
	vec2 inside = min(uv - floor(uv), ceil(uv) - uv);
	near *= mix(1.0, smoothstep(0.0, 0.07, min(inside.x, inside.y)), shaded) * (1.0 - smoothstep(0.0, 0.4, worn));
	if(depthSteps > 0 && near > 0.01) {
		vec3 view = eye - position;
		view /= max(length(view), 1e-3);
		float facing = abs(dot(view, flatNormal));
		near *= smoothstep(0.15, 0.6, facing);
		if(near > 0.0) {
			vec2 way = -vec2(dot(view, alongU), dot(view, alongV)) * (recess * near / max(facing, 0.35));
			// Never further than the relief fades out towards the border, or the picture would be stretched there
			way *= mix(1.0, min(1.0, 0.025 * near / max(length(way), 1e-5)), shaded);
			#define SEEN(t) clamp(coord + way * (t), low, high)
			// Far away fewer steps are enough
			float part = 1.0 / max(float(depthSteps) * (1.0 - 0.65 * shaded * min(depth / reach, 1.0)), 3.0);
			float before = 0.0; // how far the view was above the relief one step ago
			float t = 0.0;
			for(int i = 0; i <= depthSteps; i++) {
				t = min(float(i) * part, 1.0);
				float above = 1.0 - t - textureLod(heightMap, SEEN(t), lod).r;
				if(above <= 0.0 || t >= 1.0) {
					t -= i > 0 && above < 0.0 ? part * above / min(above - before, -1e-4) : 0.0;
					break;
				}
				before = above;
			}
			coord = SEEN(min(t, 1.0));
		}
	}
	
	vec2 texel = exp2(lod) * 1.5 / size;
	vec2 before = max(coord - texel, min(low, coord));
	vec2 behind = min(coord + texel, max(high, coord));
	vec2 rise = vec2(textureLod(heightMap, vec2(behind.x, coord.y), lod).r
	                 - textureLod(heightMap, vec2(before.x, coord.y), lod).r,
	                 textureLod(heightMap, vec2(coord.x, behind.y), lod).r
	                 - textureLod(heightMap, vec2(coord.x, before.y), lod).r) / max(behind - before, texel * 0.5);
	vec3 steep = (alongU * rise.x + alongV * rise.y) * slope;
	steep *= (1.0 - smoothstep(900.0, 1400.0, depth)) / (1.0 + 0.5 * length(steep));
	n = normalize(n - steep);
	
}
#endif

void main() {
	vec3 shown = vec3(0.0);
	vec2 coord = uv;
	vec2 coordX = dFdx(uv);
	vec2 coordY = dFdy(uv);
	vec3 light = original.rgb;
	#ifdef LAVA
	vec3 glow = vec3(0.0);
	#endif
	vec3 reflected = vec3(0.0);
	if(gl_FragCoord.x >= splitX && dot(normal, normal) > 1e-6) {
		vec3 taken = vec3(0.0);
		float takenFull = 0.0;
		float blocked = 0.0;
		float smoothLight = 0.0; // without the relief
		float thingShadow = 0.0;
		#ifdef SHINE
		vec3 toEye = (eye - position) / max(length(eye - position), 1e-3);
		#endif
		light = vec3(0.0);
		vec3 n = normal / max(length(normal), 1e-4);
		vec3 flatNormal = cross(dFdx(position), dFdy(position));
		flatNormal /= max(length(flatNormal), 1e-8);
		vec3 bent = n;
		#ifdef RELIEF
		vec3 strongest = vec3(0.0); // the light that casts shadows between the stones
		vec3 strongestTo = n;
		float strongestFull = 0.0;
		bool strongestBaked = false;
		if(depth < 1400.0) {
			applyRelief(coord, bent, flatNormal, coordX, coordY);
		}
		#endif
		for(int i = 0; i < count; i++) {
			vec3 to = lightPos[i].xyz - position;
			float dist = max(length(to), 1e-3);
			float fade = clamp((lightPos[i].w - dist) * lightColor[i].w, 0.0, 1.0);
			fade = fade * fade * (3.0 - 2.0 * fade);
			vec3 add = lightColor[i].rgb * (max(dot(n, to / dist), 0.0) * fade);
			if(max(add.r, max(add.g, add.b)) < 0.002) {
				continue;
			}
			// Edges turned towards the light catch more of it, but none comes through from behind the wall
			#ifdef RELIEF
			float straight = dot(n, to / dist);
			// Where light only grazes a wall, a slight bulge must not turn a whole stone dark
			float soften = 0.3 * shaded;
			float relief = min((max(dot(bent, to / dist), 0.0) + soften) / (max(straight, 0.05) + soften), 1.0 + 0.6 * smoothstep(0.0, 0.2, straight));
			relief = mix(1.0, max(relief, 0.25 + 0.2 * shaded), smoothstep(0.0, 0.05, straight));
			#endif
			int lamp = int(lightLamp[i].x);
			bool isBaked = lightLamp[i].y > 0.5;
			float full = dot(add, vec3(1.0 / 3.0));
			if(lamp >= 0) {
				// The weight of painted lamps is already in their color
				vec2 shadow = lampShadow(lamp, position, n, flatNormal);
				float visible = shadow.x * shadow.y;
				#ifdef SHOW_SHADOWS
				shown.r += dot(add, vec3(visible / 3.0));
				shown.b += dot(add, vec3((1.0 - visible) / 3.0));
				#endif
				add *= visible;
				blocked += full * (1.0 - visible);
				thingShadow += full * (1.0 - shadow.y);
			}
			smoothLight += isBaked ? 0.0 : dot(add, vec3(1.0 / 3.0));
			#ifdef RELIEF
			add *= relief;
			float bright = dot(add, vec3(1.0 / 3.0));
			if(bright > strongestFull) {
				strongestFull = bright;
				strongest = add;
				strongestTo = to / dist;
				strongestBaked = isBaked;
			}
			#endif
			#ifdef SHINE
			reflected += add * shineOf(bent, to / dist, toEye);
			#endif
			if(isBaked) {
				taken += add;
				takenFull += full;
			} else {
				light += add;
			}
		}
		#ifdef RELIEF
		vec3 around = rest;
		float fadeOut = shaded * (1.0 - smoothstep(reach * 0.6, reach, depth));
		if(fadeOut > 0.0) {
			if(strongestFull > 0.01) {
				vec3 lost = strongest * ((1.0 - reliefShadow(coord, n, strongestTo)) * fadeOut);
				if(strongestBaked) {
					taken -= lost;
				} else {
					light -= lost;
				}
			}
			// Light from all sides reaches less far into the joints, and comes more from above
			float open = textureLod(heightMap, coord, reliefLod).r - textureLod(heightMap, coord, max(reliefLod + 2.0, 6.0)).r;
			around *= mix(1.0, clamp(0.91 + 0.7 * open + 0.85 * (n.y - bent.y), 0.5, 1.4), fadeOut);
		}
		#else
		vec3 around = rest;
		#endif
		// Lit places keep exactly the light that was painted there, with its soft corners
		float open = takenFull > 1e-4 ? dot(taken, vec3(1.0 / 3.0)) / takenFull : 1.0;
		taken = (baked - rest) * mix(1.0, open, smoothstep(0.0, 0.02, takenFull));
		// Part of the painted light stands for what an important lamp throws back from the walls around it
		vec3 bounce = around * (1.0 - 0.8 * blocked / (blocked + dot(light + taken + rest * 0.35, vec3(1.0 / 3.0)) + 1e-3));
		vec3 painted = max(bounce + taken, min(baked, vec3(minimum * 0.8)));
		light += painted;
		vec3 back = bounced;
		float backLight = dot(back, vec3(1.0 / 3.0));
		if(backLight > 0.002) {
			back *= bounceShare(backLight, smoothLight + dot(painted, vec3(1.0 / 3.0))) * max(dot(bent, n), 0.0);
			if(max(back.r, max(back.g, back.b)) > 0.008) { // less than that cannot be seen on stone
				back *= bounceOpen(position + n * 2.0, bounceWay / backLight);
			}
		}
		// The shadows of people and objects keep their dark core
		back *= 1.0 - 0.75 * smoothstep(0.03, 0.2, thingShadow);
		#ifdef SHOW_BOUNCE
		shown = back * 2.0;
		#endif
		light += back;
		// Bright spots roll off softly instead of turning into flat discs
		float m = max(max(light.r, light.g), max(light.b, 1e-4));
		if(m > 0.7) {
			light *= (0.7 + 0.3 * (1.0 - exp((0.7 - m) / 0.3))) / m;
		}
		#ifdef LAVA
		// Places around lava often have some orange light painted in already
		glow = lavaColor * (max(dot(bent, lava), 0.0) * (1.0 - 0.5 * light.r));
		#endif
	}
	#ifdef SHOW_SHADOWS
	// Red: light from lamps with shadows, blue: what they do not reach, green: light without shadows
	shown.g = dot(rest, vec3(1.0 / 3.0));
	gl_FragColor = vec4(shown, 1.0);
	return;
	#endif
	#ifdef SHOW_BOUNCE
	gl_FragColor = vec4(shown, 1.0);
	return;
	#endif
	vec4 color = textureGrad(tex, coord, coordX, coordY);
	#ifdef LAVA
	vec3 stone = color.rgb;
	#endif
	#ifdef SHINE
	color.rgb = min(color.rgb * light * scale + shineColor(reflected, color.rgb), 1.0);
	#else
	color.rgb = min(color.rgb * light * scale, 1.0);
	#endif
	#ifdef LAVA
	// The brighter the stone, the less is added: it never turns into flat orange.
	// Lava that is painted on the stone along the shore is bright enough by itself.
	color.rgb += stone * glow * (1.0 - color.rgb) * clamp(1.8 - 4.0 * (stone.r - stone.b), 0.0, 1.0);
	#endif
	color.a *= original.a;
	float fog = clamp((gl_Fog.end - depth) * gl_Fog.scale, 0.0, 1.0);
	gl_FragColor = vec4(mix(gl_Fog.color.rgb, color.rgb, fog), color.a);
}
)";

GLuint compile(GLenum type, const char * source) {
	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &source, nullptr);
	glCompileShader(shader);
	GLint ok = 0;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if(!ok) {
		std::array<char, 2048> log = { };
		glGetShaderInfoLog(shader, GLsizei(log.size()), nullptr, log.data());
		LogError << "Could not compile wall light shader: " << log.data();
	}
	return shader;
}

//! Unused parts slow a shader down even if they are skipped, so each kind of material has its own
enum Variant {
	HasRelief = 1,
	HasShine = 2,
	HasLava = 4, // only in levels with lava
	VariantCount = 8
};

struct Program {
	
	GLuint id = 0;
	GLint splitX = -1;
	GLint scale = -1;
	GLint count = -1;
	GLint lightPos = -1;
	GLint lightColor = -1;
	GLint lightLamp = -1;
	GLint takenCount = -1;
	GLint takenPos = -1;
	GLint takenColor = -1;
	GLint slope = -1;
	GLint recess = -1;
	GLint reach = -1;
	GLint shaded = -1;
	GLint depthSteps = -1;
	GLint eye = -1;
	GLint lavaColor = -1;
	GLint shine = -1;
	shadowmap::Uniforms shadows;
	bouncelight::Uniforms bounce;
	
	explicit Program(int variant) {
		const std::string start = std::string("#version 130\n") + ((variant & HasLava) ? "#define LAVA\n" : "");
		GLuint vertex = compile(GL_VERTEX_SHADER, (start + bouncelight::vertexSource + vertexSource).c_str());
		const char * test = std::getenv("ARX_SHADOWS");
		bool show = test && std::string_view(test) == "show";
		std::string source = start + (show ? "#define SHOW_SHADOWS\n" : "")
		                     + ((variant & HasRelief) ? "#define RELIEF\n" : "")
		                     + ((variant & HasShine) ? "#define SHINE\n" : "")
		                     + (bouncelight::isShown() ? "#define SHOW_BOUNCE\n" : "")
		                     + shadowmap::shaderSource + materialShineSource + bouncelight::shareSource + bouncelight::thingsSource + fragmentSource;
		GLuint fragment = compile(GL_FRAGMENT_SHADER, source.c_str());
		id = glCreateProgram();
		glAttachShader(id, vertex);
		glAttachShader(id, fragment);
		glBindAttribLocation(id, LavaAttribute, "lavaLight");
		bouncelight::bindAttributes(id);
		glLinkProgram(id);
		glDeleteShader(vertex);
		glDeleteShader(fragment);
		GLint ok = 0;
		glGetProgramiv(id, GL_LINK_STATUS, &ok);
		if(!ok) {
			LogError << "Could not link wall light shader, using the original light";
			glDeleteProgram(id);
			id = 0;
			return;
		}
		splitX = glGetUniformLocation(id, "splitX");
		scale = glGetUniformLocation(id, "scale");
		count = glGetUniformLocation(id, "count");
		lightPos = glGetUniformLocation(id, "lightPos");
		lightColor = glGetUniformLocation(id, "lightColor");
		lightLamp = glGetUniformLocation(id, "lightLamp");
		takenCount = glGetUniformLocation(id, "takenCount");
		takenPos = glGetUniformLocation(id, "takenPos");
		takenColor = glGetUniformLocation(id, "takenColor");
		slope = glGetUniformLocation(id, "slope");
		recess = glGetUniformLocation(id, "recess");
		reach = glGetUniformLocation(id, "reach");
		shaded = glGetUniformLocation(id, "shaded");
		depthSteps = glGetUniformLocation(id, "depthSteps");
		eye = glGetUniformLocation(id, "eye");
		lavaColor = glGetUniformLocation(id, "lavaColor");
		bounce.locate(id);
		shine = glGetUniformLocation(id, "shine");
		glUseProgram(id);
		glUniform1i(glGetUniformLocation(id, "heightMap"), HeightUnit);
		glUniform1f(glGetUniformLocation(id, "minimum"), BakedMinimum);
		shadows.locate(id);
		glUseProgram(0);
		LogInfo << "Per-pixel wall light ready";
	}
	
};

const Program & program(int variant = 0) {
	if(variant & HasLava) {
		static const std::array<Program, HasLava> lava = {{ Program(4), Program(5), Program(6), Program(7) }};
		return lava[size_t(variant - HasLava)];
	}
	static const std::array<Program, HasLava> instances = {{ Program(0), Program(1), Program(2), Program(3) }};
	return instances[size_t(variant)];
}

//! Everything the shader has to know about the room that is being drawn
struct RoomLights {
	float split = 0.f;
	size_t count = 0;
	size_t taken = 0;
	Vec3f boundsMin = Vec3f(0.f);
	Vec3f boundsMax = Vec3f(0.f);
	Vec3f lava = Vec3f(0.f); // color of the light from lava, black if there is none
	std::array<Vec4f, MaxLights> positions;
	std::array<Vec4f, MaxLights> colors;
	std::array<Vec2f, MaxLights> rows;
	std::array<Vec4f, shadowmap::MaxLamps> takenPositions;
	std::array<Vec4f, shadowmap::MaxLamps> takenColors;
	std::array<bool, VariantCount> uploaded; //!< which programs know about it
};
RoomLights g_room;


//! 0: flat, 1: light only, more: steps to look into the joints
int reliefSteps() {
	static const std::string test = [] {
		const char * value = std::getenv("ARX_RELIEF");
		return std::string(value ? value : "");
	}();
	int steps = remasterQuality().reliefSteps;
	if(test == "off") {
		return 0;
	} else if(test == "relief") {
		return 1;
	} else if(test == "full") {
		return std::max(steps, 10);
	}
	return steps;
}

void upload(const Program & p) {
	glUniform1f(p.splitX, g_room.split * float(g_size.width()));
	glUniform1f(p.scale, 1.f);
	glUniform1i(p.count, GLint(g_room.count));
	glUniform1i(p.takenCount, GLint(g_room.taken));
	if(g_room.count) {
		glUniform4fv(p.lightPos, GLsizei(g_room.count), &g_room.positions[0].x);
		glUniform4fv(p.lightColor, GLsizei(g_room.count), &g_room.colors[0].x);
		glUniform2fv(p.lightLamp, GLsizei(g_room.count), &g_room.rows[0].x);
	}
	if(g_room.taken) {
		glUniform4fv(p.takenPos, GLsizei(g_room.taken), &g_room.takenPositions[0].x);
		glUniform4fv(p.takenColor, GLsizei(g_room.taken), &g_room.takenColors[0].x);
	}
	const int steps = reliefSteps();
	glUniform1i(p.depthSteps, steps > 1 ? steps : 0);
	glUniform3fv(p.eye, 1, &g_camera->m_pos.x);
	glUniform3fv(p.lavaColor, 1, &g_room.lava.x);
	p.bounce.set(g_room.boundsMin, g_room.boundsMax);
	p.shadows.set();
}

} // anonymous namespace

bool begin(const Room & room) {
	
	static const bool disabled = [] {
		const char * value = std::getenv("ARX_WALL_LIGHT");
		return value && std::string_view(value) == "off";
	}();
	
	// The improved vision spell paints its own colors
	float split = postprocess::splitPosition();
	if(disabled || split >= 1.f || player.m_improve || !program().id) {
		return false;
	}
	
	// Lights that reach this room, the ones closest to the camera first
	struct RoomLight {
		float order;
		const EERIE_LIGHT * light;
		int lamp; // row of its shadow map
		bool baked;
	};
	static std::vector<RoomLight> lights;
	lights.clear();
	auto add = [&](const EERIE_LIGHT & light, int lamp, bool baked) {
		Vec3f nearest = glm::clamp(light.pos, room.boundsMin, room.boundsMax);
		if(glm::distance(nearest, light.pos) < light.fallend + 50.f) {
			lights.push_back({ glm::distance(light.pos, g_camera->m_pos) - light.fallend, &light, lamp, baked });
		}
	};
	const std::vector<shadowmap::Lamp> & lamps = shadowmap::lamps();
	for(size_t i = 0; i < g_culledDynamicLightsCount; i++) {
		const EERIE_LIGHT & light = *g_culledDynamicLights[i];
		auto lamp = std::find_if(lamps.begin(), lamps.end(), [&](const shadowmap::Lamp & l) { return l.light == &light; });
		add(light, lamp == lamps.end() ? -1 : int(lamp - lamps.begin()), false);
	}
	size_t limit = MaxLights - size_t(std::count_if(lamps.begin(), lamps.end(), [](const shadowmap::Lamp & l) {
		return l.light && l.baked;
	}));
	if(lights.size() > limit) {
		std::partial_sort(lights.begin(), lights.begin() + std::ptrdiff_t(limit), lights.end(),
		                  [](const RoomLight & a, const RoomLight & b) { return a.order < b.order; });
		lights.resize(limit);
	}
	for(size_t i = 0; i < lamps.size(); i++) {
		if(lamps[i].light && lamps[i].baked) {
			add(*lamps[i].light, int(i), true);
		}
	}
	
	auto & positions = g_room.positions;
	auto & colors = g_room.colors;
	auto & rows = g_room.rows;
	auto & takenPositions = g_room.takenPositions;
	auto & takenColors = g_room.takenColors;
	size_t taken = 0;
	size_t count = lights.size();
	for(size_t i = 0; i < count; i++) {
		const EERIE_LIGHT & light = *lights[i].light;
		const shadowmap::Shine shine = shadowmap::shine(light);
		// Same strength as ApplyTileLights(), painted lights are twice as strong but never flicker
		float strength = light.intensity * 0.85f * 0.5f;
		if(lights[i].baked) {
			strength *= 2.f * lamps[size_t(lights[i].lamp)].weight;
		}
		const bool wasShadowed = lights[i].baked && !(light.extras & EXTRAS_NOCASTED);
		if(wasShadowed) {
			strength *= 0.85f; // usual share where nothing is in the way
		}
		Vec3f color = Vec3f(shine.color.r, shine.color.g, shine.color.b) * strength;
		float falloff = 1.f / std::max(shine.fallend - shine.fallstart, 1.f);
		positions[i] = Vec4f(shine.pos, shine.fallend);
		colors[i] = Vec4f(color, falloff);
		rows[i] = Vec2f(float(lights[i].lamp), lights[i].baked ? 1.f : 0.f);
		if(lights[i].baked) {
			takenPositions[taken] = positions[i];
			takenColors[taken] = wasShadowed ? Vec4f(color / 0.85f, -falloff) : colors[i];
			taken++;
		}
	}
	
	g_room.split = split;
	g_room.lava = lavalight::attach(room, LavaAttribute) ? lavalight::color() : Vec3f(0.f);
	bouncelight::attach(room);
	g_room.boundsMin = room.boundsMin;
	g_room.boundsMax = room.boundsMax;
	g_room.count = count;
	g_room.taken = taken;
	g_room.uploaded.fill(false);
	
	return true;
}

void setMaterial(const TextureContainer & material, float scale) {
	
	const Texture * color = material.currentTexture();
	const Texture * height = (color && reliefSteps() > 0) ? color->height() : nullptr;
	const Vec3f shine = materialShine(material);
	
	int variant = (height ? HasRelief : 0) | (shine.x > 0.f ? HasShine : 0)
	              | (g_room.lava != Vec3f(0.f) ? HasLava : 0);
	if(!program(variant).id) {
		variant = 0; // begin() made sure of this one
	}
	const Program & p = program(variant);
	glUseProgram(p.id);
	if(!g_room.uploaded[size_t(variant)]) {
		upload(p);
		g_room.uploaded[size_t(variant)] = true;
	}
	
	glUniform1f(p.scale, scale);
	glUniform3fv(p.shine, 1, &shine.x);
	if(height) {
		const Relief & relief = reliefOf(material);
		glUniform1f(p.slope, relief.slope);
		glUniform1f(p.recess, relief.depth);
		glUniform1f(p.reach, relief.reach);
		glUniform1f(p.shaded, relief.shaded ? 1.f : 0.f);
		glActiveTexture(GL_TEXTURE0 + HeightUnit);
		glBindTexture(GL_TEXTURE_2D, static_cast<const GLTexture *>(height)->id());
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
		glActiveTexture(GL_TEXTURE0);
	}
	
}

void end() {
	bouncelight::detach();
	if(g_room.lava != Vec3f(0.f)) {
		glDisableVertexAttribArray(LavaAttribute);
	}
	glUseProgram(0);
}

} // namespace worldlight
