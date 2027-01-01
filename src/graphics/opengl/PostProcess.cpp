/*
 * Arx remaster: screen-space atmosphere effects.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#include "graphics/opengl/PostProcess.h"
#include "graphics/opengl/ShadowMap.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graphics/RemasterQuality.h"
#include "graphics/ZoneLook.h"
#include "graphics/opengl/OpenGLUtil.h"
#include "graphics/opengl/SoftParticles.h"
#include "io/log/Logger.h"

namespace postprocess {

namespace {

enum Mode { ModeOn, ModeSplit, ModeOff };

constexpr size_t BloomLevels = 6;

struct Target {
	GLuint texture = 0;
	GLuint framebuffer = 0;
	Vec2i size = Vec2i(0);
};

struct Params {
	float ao = 1.f;
	float bloom = 1.f;
	float haze = 1.f;
	float grade = 1.f;
	float vignette = 1.f;
	float adapt = 0.f; // off: dark places should stay dark
	float air = 1.f; // light of the flames in the air
	float match = 1.f; // how much the fog blends with its surroundings
};

const char * const vertexSource = R"(#version 130
out vec2 uv;
void main() {
	uv = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
	gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
)";

// Position reconstruction shared by all shaders that read the depth buffer
#define DEPTH_FUNCTIONS R"(
uniform sampler2D depthTex;
uniform vec4 proj; // xy: focal scale, z: depth scale, w: depth offset
uniform vec2 center;
float viewDepth(vec2 p) {
	float ndc = textureLod(depthTex, p, 0.0).r * 2.0 - 1.0;
	return clamp(proj.w / min(ndc - proj.z, -1e-6), 0.0, 20000.0);
}
vec3 viewPos(vec2 p) {
	float z = viewDepth(p);
	return vec3((p * 2.0 - 1.0 - center) / proj.xy * z, z);
}
)"

const char * const aoSource = "#version 130\n" DEPTH_FUNCTIONS R"(
in vec2 uv;
out vec4 result;
uniform vec2 texel;
uniform float range;
uniform int samples;
const float RADIUS = 55.0;
void main() {
	vec3 p = viewPos(uv);
	if(p.z < 2.0 || p.z > range) {
		result = vec4(1.0);
		return;
	}
	// Use the smaller of the differences on each side to keep normals clean at edges
	vec3 r = viewPos(uv + vec2(texel.x, 0.0)) - p, l = p - viewPos(uv - vec2(texel.x, 0.0));
	vec3 t = viewPos(uv + vec2(0.0, texel.y)) - p, b = p - viewPos(uv - vec2(0.0, texel.y));
	vec3 dx = abs(r.z) < abs(l.z) ? r : l;
	vec3 dy = abs(t.z) < abs(b.z) ? t : b;
	vec3 n = normalize(cross(dx, dy));
	if(dot(n, p) > 0.0) {
		n = -n;
	}
	float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
	vec2 radius = min(abs(proj.xy) * RADIUS / p.z * 0.5, vec2(0.25));
	float sum = 0.0;
	for(int i = 0; i < samples; i++) {
		float a = (float(i) + noise) * 2.399963;
		float d = sqrt((float(i) + 0.5) / float(samples));
		vec3 v = viewPos(uv + vec2(cos(a), sin(a)) * d * radius) - p;
		float len2 = dot(v, v);
		float falloff = clamp(1.0 - len2 / (RADIUS * RADIUS), 0.0, 1.0);
		sum += max(dot(v, n) - 0.004 * p.z - 0.5, 0.0) / sqrt(len2 + 1.0) * falloff;
	}
	float ao = clamp(1.0 - sum * 2.6 / float(samples), 0.0, 1.0);
	result = vec4(mix(ao, 1.0, smoothstep(range * 0.6, range, p.z)));
}
)";

const char * const aoBlurSource = "#version 130\n" DEPTH_FUNCTIONS R"(
in vec2 uv;
out vec4 result;
uniform sampler2D tex;
uniform vec2 direction;
void main() {
	float z = viewDepth(uv);
	vec4 sum = texture(tex, uv);
	float weight = 1.0;
	for(int i = 1; i <= 4; i++) {
		for(int s = -1; s <= 1; s += 2) {
			vec2 p = uv + direction * float(i * s);
			float w = exp(-float(i * i) * 0.12) * max(0.0, 1.0 - abs(viewDepth(p) - z) / (0.03 * z + 2.0));
			sum += texture(tex, p) * w;
			weight += w;
		}
	}
	result = sum / weight;
}
)";

// Light of the flames in the dusty air, blocked by walls, beams and people, alpha: density of the drifting mist.
// All of this is soft, a low resolution is enough. Follows shadowmap::shaderSource.
const char * const airSource = DEPTH_FUNCTIONS R"(
in vec2 uv;
out vec4 result;
uniform mat4 viewToWorld;
uniform float range;
uniform float time;
uniform int lampCount;
uniform vec3 lampColor[16];
uniform int steps;
uniform int mistSteps;
const float CORE = 40.0; // the glow is brightest within this distance of the flame
float dust(vec3 p) {
	// Slow, large waves are enough: drifting mist without visible grain
	p = p * 0.013 + vec3(time * 0.05, time * 0.02, -time * 0.035);
	return 0.75 + 0.25 * (sin(p.x + 1.7 * sin(p.y * 1.3)) * sin(p.z + 1.3 * sin(p.x * 0.7)) + sin(p.y * 2.1 + p.z));
}
float hash(vec3 p) {
	p = fract(p * vec3(0.1031, 0.1030, 0.0973));
	p += dot(p, p.yxz + 33.33);
	return fract((p.x + p.y) * p.z);
}
float valueNoise(vec3 p) {
	vec3 i = floor(p), f = fract(p);
	f = f * f * (3.0 - 2.0 * f);
	return mix(mix(mix(hash(i), hash(i + vec3(1, 0, 0)), f.x),
	               mix(hash(i + vec3(0, 1, 0)), hash(i + vec3(1, 1, 0)), f.x), f.y),
	           mix(mix(hash(i + vec3(0, 0, 1)), hash(i + vec3(1, 0, 1)), f.x),
	               mix(hash(i + vec3(0, 1, 1)), hash(i + vec3(1, 1, 1)), f.x), f.y), f.z);
}
// Drifting mist between the viewer and the fog distance, in world space so that it stays in place
float mistDensity(vec3 view, float dither) {
	vec3 end = view * min(1.0, range * 1.15 / max(view.z, 1.0));
	vec3 wind = vec3(time * 9.0, time * 2.5, time * 5.0);
	float sum = 0.0;
	for(int i = 0; i < mistSteps; i++) {
		vec3 p = (viewToWorld * vec4(end * mix(0.35, 1.0, (float(i) + dither) / float(mistSteps)), 1.0)).xyz + wind;
		p *= vec3(1.0, 1.7, 1.0);
		sum += valueNoise(p * 0.0085) * 0.65 + valueNoise(p * 0.021 + 7.0) * 0.35;
	}
	return smoothstep(0.32, 0.68, sum / float(mistSteps));
}
void main() {
	result = vec4(0.0);
	if(textureLod(depthTex, uv, 0.0).r <= 0.0) {
		return;
	}
	vec3 eye = (viewToWorld * vec4(0.0, 0.0, 0.0, 1.0)).xyz;
	vec3 view = viewPos(uv);
	float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
	if(view.z > range * 0.4) {
		result.a = mistDensity(view, noise);
	}
	view *= min(1.0, range / max(view.z, 1.0));
	vec3 ray = (viewToWorld * vec4(view, 1.0)).xyz - eye;
	float far = length(ray);
	ray /= max(far, 1e-3);
	for(int i = 0; i < lampCount; i++) {
		float reach = lampRange[i].z;
		if(reach <= 0.0) {
			continue;
		}
		vec3 toLamp = lampPlace[i].xyz - eye;
		float middle = dot(toLamp, ray);
		float side2 = dot(toLamp, toLamp) - middle * middle;
		float half2 = reach * reach - side2;
		if(half2 <= 0.0) {
			continue;
		}
		float from = max(-sqrt(half2), -middle), to = min(sqrt(half2), far - middle);
		if(to <= from) {
			continue;
		}
		// Samples at equal angles seen from the flame: many near it, few far away
		float width = sqrt(side2 + CORE * CORE);
		float a0 = atan(from / width), a1 = atan(to / width);
		float sum = 0.0;
		for(int k = 0; k < steps; k++) {
			float t = width * tan(mix(a0, a1, (float(k) + noise) / float(steps)));
			vec3 p = eye + ray * (middle + t);
			float edge = max(1.0 - (side2 + t * t) / (reach * reach), 0.0);
			float hidden = smoothstep(range * 0.45, range * 1.02, view.z * (middle + t) / max(far, 1.0));
			sum += edge * edge * (1.0 - hidden) * airShadow(i, p) * dust(p);
		}
		// The torch in the own hand must not put a veil over the dark
		float own = mix(0.1, 1.0, smoothstep(80.0, 300.0, length(toLamp)));
		result.rgb += lampColor[i] * (sum / float(steps) * CORE * CORE * (a1 - a0) / width * lampPlace[i].w * own);
	}
}
)";

const char * const brightSource = R"(#version 130
in vec2 uv;
out vec4 result;
uniform sampler2D tex;
uniform sampler2D solidTex;
uniform float hasSolid;
uniform vec2 texel;
vec3 fetch(vec2 p) {
	vec3 c = texture(tex, p).rgb;
	float m = max(c.r, max(c.g, c.b));
	c = pow(c, vec3(2.2));
	// Flames, sparks and magic are drawn on top of the solid scene: only what they add is a light source
	vec3 added = max(c - pow(texture(solidTex, p).rgb, vec3(2.2)), 0.0);
	// Clipped flames look pink: move red-dominant light towards the orange of real fire
	float fire = clamp((added.r - added.b) * 4.0, 0.0, 1.0) * step(added.b, added.g + 0.05);
	added *= mix(vec3(1.0), vec3(1.0, 0.80, 0.42), fire);
	// Spray, steam and smoke are pale and dim, unlike flames and magic: they do not give off light
	float strongest = max(max(added.r, added.g), max(added.b, 1e-4));
	float pale = 1.0 - (strongest - min(added.r, min(added.g, added.b))) / strongest;
	added *= mix(1.0, smoothstep(0.35, 0.8, strongest), smoothstep(0.30, 0.55, pale));
	// Blood is also drawn on top of the scene but does not give off light
	added *= smoothstep(0.04, 0.22, (added.g + added.b) / max(added.r, 1e-4));
	vec3 fallback = c * 2.2 * smoothstep(0.80, 1.0, m);
	return c * 0.05 + mix(fallback, added * 1.3, hasSolid);
}
void main() {
	result = vec4((fetch(uv + texel * vec2(-1.0, -1.0)) + fetch(uv + texel * vec2(1.0, -1.0))
	             + fetch(uv + texel * vec2(-1.0, 1.0)) + fetch(uv + texel * vec2(1.0, 1.0))) * 0.25, 1.0);
}
)";

// Average scene brightness, blended over time into a single pixel
const char * const adaptSource = R"(#version 130
out vec4 result;
uniform sampler2D tex;
uniform float rate;
void main() {
	float sum = 0.0;
	for(int y = 0; y < 14; y++) {
		for(int x = 0; x < 24; x++) {
			vec3 c = pow(textureLod(tex, (vec2(x, y) + 0.5) / vec2(24.0, 14.0), 0.0).rgb, vec3(2.2));
			sum += min(dot(c, vec3(0.2126, 0.7152, 0.0722)), 0.15);
		}
	}
	result = vec4(vec3(sum / (24.0 * 14.0)), rate);
}
)";

// Color of the surfaces near each part of the screen, spreading softly into the fog, blended over time
// Colors are multiplied with alpha: how much solid surface there is nearby
const char * const surroundSource = "#version 130\n" DEPTH_FUNCTIONS R"(
in vec2 uv;
out vec4 result;
uniform sampler2D tex;
uniform float range;
void main() {
	vec3 sum = vec3(0.0);
	float weights = 0.0, solid = 0.0, all = 0.0;
	for(int y = -5; y <= 5; y++) {
		for(int x = -5; x <= 5; x++) {
			vec2 offset = vec2(x, y) / 5.0;
			offset *= length(offset); // Most samples close by: strong at the edge of a surface, then fading quickly
			float near = exp(-3.0 * dot(offset, offset));
			vec2 p = uv + offset * vec2(0.25, 0.44);
			if(p != clamp(p, vec2(0.005), vec2(0.995)) || textureLod(depthTex, p, 0.0).r <= 0.0) {
				continue;
			}
			all += near;
			float z = viewDepth(p);
			vec3 c = pow(textureLod(tex, p, 0.0).rgb, vec3(2.2));
			float inFront = step(range * 0.03, z); // not something right in front of the eyes
			// Where the surfaces are: everything that is not completely hidden
			solid += near * inFront * (1.0 - smoothstep(range * 0.8, range * 1.0, z));
			// Which color they have: only the clearly visible ones, flames hardly count
			float weight = (near + 0.01) * inFront * (1.0 - smoothstep(range * 0.35, range * 0.8, z));
			weight /= 1.0 + 40.0 * dot(c, vec3(0.2126, 0.7152, 0.0722));
			sum += c * weight;
			weights += weight;
		}
	}
	solid *= smoothstep(0.0, 0.02, weights / max(all, 1e-3)) / max(all, 1e-3);
	result = vec4(sum / max(weights, 1e-4) * solid, solid);
}
)";

const char * const downSource = R"(#version 130
in vec2 uv;
out vec4 result;
uniform sampler2D tex;
uniform vec2 texel;
void main() {
	vec3 c = texture(tex, uv).rgb * 4.0;
	c += texture(tex, uv + texel * vec2(-1.0, -1.0)).rgb + texture(tex, uv + texel * vec2(1.0, -1.0)).rgb;
	c += texture(tex, uv + texel * vec2(-1.0, 1.0)).rgb + texture(tex, uv + texel * vec2(1.0, 1.0)).rgb;
	result = vec4(c / 8.0, 1.0);
}
)";

// Blended additively onto the next larger level
const char * const upSource = R"(#version 130
in vec2 uv;
out vec4 result;
uniform sampler2D tex;
uniform vec2 texel;
void main() {
	vec3 c = texture(tex, uv).rgb * 4.0;
	c += (texture(tex, uv + texel * vec2(-1.0, 0.0)).rgb + texture(tex, uv + texel * vec2(1.0, 0.0)).rgb
	    + texture(tex, uv + texel * vec2(0.0, -1.0)).rgb + texture(tex, uv + texel * vec2(0.0, 1.0)).rgb) * 2.0;
	c += texture(tex, uv + texel * vec2(-1.0, -1.0)).rgb + texture(tex, uv + texel * vec2(1.0, -1.0)).rgb
	   + texture(tex, uv + texel * vec2(-1.0, 1.0)).rgb + texture(tex, uv + texel * vec2(1.0, 1.0)).rgb;
	result = vec4(c / 16.0 * 0.62, 1.0);
}
)";

const char * const compositeSource = "#version 130\n" DEPTH_FUNCTIONS R"(
in vec2 uv;
out vec4 result;
uniform sampler2D tex;
uniform sampler2D aoTex;
uniform sampler2D glowTex;
uniform sampler2D wideTex;
uniform float range;
uniform vec4 amount; // x: ambient occlusion, y: glow, z: haze, w: grading
uniform float vignette;
uniform float split;
uniform sampler2D adaptTex;
uniform float adapt;
uniform sampler2D surroundTex;
uniform float match;
uniform sampler2D airTex;
uniform float airLight;
uniform float fog; // density of mist and haze in this zone
uniform mat4 viewToWorld;
const vec3 LUMA = vec3(0.2126, 0.7152, 0.0722);
void main() {
	vec3 original = texture(tex, uv).rgb;
	if(uv.x < split) {
		result = vec4(uv.x > split - 0.001 ? vec3(0.6) : original, 1.0);
		return;
	}
	if(textureLod(depthTex, uv, 0.0).r <= 0.0) {
		// Cutscene bars are cleared to zero depth: keep them black
		result = vec4(original, 1.0);
		return;
	}
	vec3 c = pow(original, vec3(2.2));
	// Eyes slowly get used to the dark
	float seen = max(textureLod(adaptTex, vec2(0.5), 0.0).r, 1e-5);
	float eyes = clamp(pow(0.008 / seen, 0.6), 1.0, 2.4);
	c *= mix(1.0, mix(eyes, 1.0, smoothstep(0.02, 0.2, dot(c, LUMA))), adapt);
	// Light is already baked into the image, so protect bright (directly lit) areas from the occlusion
	float ao = mix(1.0, texture(aoTex, uv).r, amount.x);
	c *= mix(ao, 1.0, 0.7 * smoothstep(0.02, 0.35, dot(c, LUMA)));
	c += texture(glowTex, uv).rgb * 0.15 * amount.y;
	// Air between the viewer and distant surfaces picks up the color of nearby light
	float z = viewDepth(uv);
	// The engine fades to a single flat color in the distance: break that up and let it sink into the dark
	float foggy = smoothstep(range * 0.45, range * 1.02, z) * amount.z;
	if(foggy > 0.0) {
		float mist = min(texture(airTex, uv).a * fog, 1.0);
		c *= mix(1.0, mix(0.10, 0.85, mist), foggy);
		// Mist has no single color: close to a surface it takes on some of its color and brightness,
		// further inside it returns to its own, and it gets thinner and darker towards the ceiling
		vec4 around = textureLod(surroundTex, uv, 0.0);
		if(around.a > 1e-3) {
			vec3 surface = around.rgb / around.a;
			float bright = max(dot(surface, LUMA), 1e-5);
			float own = dot(c, LUMA);
			vec3 tint = clamp(surface / bright, vec3(0.5), vec3(1.7));
			// Colorful surfaces must not paint the mist
			float strength = max(tint.r, max(tint.g, tint.b)) - min(tint.r, min(tint.g, tint.b));
			tint = mix(vec3(1.0), tint, min(1.0, 0.6 / max(strength, 1e-3)));
			vec3 lit = tint / dot(tint, LUMA) * mix(own, min(own, bright), 0.5);
			// Fades from the edge of the surface to nothing deep inside the mist
			float closeness = min(1.0, 2.0 * around.a * sqrt(around.a));
			c = mix(c, lit, 0.65 * closeness * foggy * match);
		}
		float up = -normalize(mat3(viewToWorld) * viewPos(uv)).y;
		c *= mix(1.0, mix(1.12, 0.62, smoothstep(-0.25, 0.45, up)), min(foggy * match, 1.0));
	}
	float air = 1.0 - exp(-z / (range * 0.55));
	// Real light in the air replaces most of the soft haze that only imitated it
	c += texture(wideTex, uv).rgb * mix(0.50, 0.20, min(airLight, 1.0)) * air * amount.z * fog;
	if(airLight > 0.0) {
		c += texture(airTex, uv).rgb * airLight;
	}
	vec3 g = c;
	float l = dot(g, LUMA);
	// Most of the game is very dark: firelight on stone is only around 0.01 to 0.08 here
	float lit = smoothstep(0.0015, 0.035, l);
	g = mix(vec3(l), g, mix(1.0, 0.98, lit));
	// Firelight a little warmer, but ice and moonlight stay cold
	float cold = smoothstep(0.0, 0.15, (g.b - g.r) / max(l, 1e-4));
	g *= mix(vec3(0.95, 0.99, 1.05), mix(vec3(1.05, 1.0, 0.94), vec3(1.0), cold), lit);
	// Lift lit surfaces, keep unlit ones dark, roll off highlights
	g *= mix(0.98, 1.38, lit);
	g = g * (1.0 + g * 0.25) / (1.0 + g * 0.95);
	c = mix(c, g, amount.w);
	c = pow(max(c, 0.0), vec3(1.0 / 2.2));
	// Darken only the corners: darkening whole edges looks like black bars on a wide screen
	vec2 q = abs(uv * 2.0 - 1.0);
	c *= 1.0 - 0.22 * vignette * smoothstep(0.25, 1.0, q.x * q.y);
	// Hide color banding in dark areas
	float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
	result = vec4(c + (noise - 0.5) / 255.0, 1.0);
}
)";

//! Brightness of the light in the air, the core of a flame adds about 80 times this
constexpr float AirStrength = 6e-4f;

class Effects {
	
	bool m_initialized = false;
	bool m_usable = false;
	Vec2i m_size = Vec2i(0);
	int m_occlusionDivisor = 0;
	GLuint m_color = 0;
	GLuint m_depth = 0;
	GLuint m_solid = 0;
	bool m_hasSolid = false;
	std::array<Target, 2> m_ao;
	std::array<Target, BloomLevels> m_bloom;
	GLuint m_aoProgram = 0;
	GLuint m_aoBlurProgram = 0;
	GLuint m_brightProgram = 0;
	GLuint m_downProgram = 0;
	GLuint m_adaptProgram = 0;
	Target m_adapt;
	GLuint m_surroundProgram = 0;
	Target m_surround;
	GLuint m_airProgram = 0;
	std::array<Target, 2> m_air;
	shadowmap::Uniforms m_airLamps;
	std::chrono::steady_clock::time_point m_lastFrame;
	GLuint m_upProgram = 0;
	GLuint m_compositeProgram = 0;
	// ARX_POST_TIMING=1: log the GPU time of each pass
	static constexpr size_t Stamps = 7;
	std::array<GLuint, Stamps> m_timers = { };
	bool m_timing = false;
	unsigned m_frame = 0;
	
	static GLuint compile(GLenum type, const char * source) {
		GLuint shader = glCreateShader(type);
		glShaderSource(shader, 1, &source, nullptr);
		glCompileShader(shader);
		GLint ok = 0;
		glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
		if(!ok) {
			std::array<char, 2048> log = { };
			glGetShaderInfoLog(shader, GLsizei(log.size()), nullptr, log.data());
			LogError << "Could not compile atmosphere shader: " << log.data();
			glDeleteShader(shader);
			return 0;
		}
		return shader;
	}
	
	static GLuint link(const char * fragmentSource) {
		GLuint vertex = compile(GL_VERTEX_SHADER, vertexSource);
		GLuint fragment = compile(GL_FRAGMENT_SHADER, fragmentSource);
		if(!vertex || !fragment) {
			return 0;
		}
		GLuint program = glCreateProgram();
		glAttachShader(program, vertex);
		glAttachShader(program, fragment);
		glBindFragDataLocation(program, 0, "result");
		glLinkProgram(program);
		glDeleteShader(vertex);
		glDeleteShader(fragment);
		GLint ok = 0;
		glGetProgramiv(program, GL_LINK_STATUS, &ok);
		if(!ok) {
			LogError << "Could not link atmosphere shader";
			glDeleteProgram(program);
			return 0;
		}
		return program;
	}
	
	static GLuint createTexture(const Vec2i & size, GLint internal, GLenum format, GLenum type, GLint filter) {
		GLuint texture = 0;
		glGenTextures(1, &texture);
		glBindTexture(GL_TEXTURE_2D, texture);
		glTexImage2D(GL_TEXTURE_2D, 0, internal, size.x, size.y, 0, format, type, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		return texture;
	}
	
	bool createTarget(Target & target, const Vec2i & size, GLint internal, GLenum format, GLenum type) {
		target.size = glm::max(size, Vec2i(1));
		target.texture = createTexture(target.size, internal, format, type, GL_LINEAR);
		glGenFramebuffers(1, &target.framebuffer);
		glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target.texture, 0);
		return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
	}
	
	static void destroyTarget(Target & target) {
		if(target.framebuffer) {
			glDeleteFramebuffers(1, &target.framebuffer);
		}
		if(target.texture) {
			glDeleteTextures(1, &target.texture);
		}
		target = Target();
	}
	
	void initialize() {
		m_initialized = true;
		const char * version = reinterpret_cast<const char *>(glGetString(GL_VERSION));
		int major = 0;
		if(!version || std::sscanf(version, "%d.", &major) != 1 || major < 3) {
			LogWarning << "Atmosphere effects need OpenGL 3.0 or newer";
			return;
		}
		m_aoProgram = link(aoSource);
		m_aoBlurProgram = link(aoBlurSource);
		m_brightProgram = link(brightSource);
		m_downProgram = link(downSource);
		m_adaptProgram = link(adaptSource);
		m_surroundProgram = link(surroundSource);
		m_airProgram = link((std::string("#version 130\n") + shadowmap::shaderSource + airSource).c_str());
		if(m_airProgram) {
			glUseProgram(m_airProgram);
			m_airLamps.locate(m_airProgram);
			glUseProgram(0);
		}
		m_upProgram = link(upSource);
		m_compositeProgram = link(compositeSource);
		m_usable = m_aoProgram && m_aoBlurProgram && m_brightProgram && m_adaptProgram && m_surroundProgram && m_airProgram
		           && m_downProgram && m_upProgram && m_compositeProgram;
	}
	
	bool resize(const Vec2i & size) {
		int divisor = remasterQuality().occlusionDivisor;
		if(size == m_size && divisor == m_occlusionDivisor) {
			return true;
		}
		if(m_color) {
			glDeleteTextures(1, &m_color);
			glDeleteTextures(1, &m_depth);
			glDeleteTextures(1, &m_solid);
		}
		std::for_each(m_ao.begin(), m_ao.end(), destroyTarget);
		std::for_each(m_bloom.begin(), m_bloom.end(), destroyTarget);
		std::for_each(m_air.begin(), m_air.end(), destroyTarget);
		m_size = size;
		m_occlusionDivisor = divisor;
		m_color = createTexture(size, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, GL_LINEAR);
		m_solid = createTexture(size, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, GL_LINEAR);
		m_hasSolid = false;
		m_depth = createTexture(size, GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
		bool complete = true;
		for(Target & target : m_ao) {
			complete = createTarget(target, size / divisor, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE) && complete;
		}
		for(Target & target : m_air) {
			complete = createTarget(target, size / 3, GL_RGBA16F, GL_RGBA, GL_FLOAT) && complete;
		}
		Vec2i level = size / 2;
		for(Target & target : m_bloom) {
			complete = createTarget(target, level, GL_RGBA16F, GL_RGBA, GL_FLOAT) && complete;
			level /= 2;
		}
		if(!complete) {
			LogError << "Could not create atmosphere effect buffers";
		}
		return complete;
	}
	
	static void bind(int unit, GLuint texture) {
		glActiveTexture(GL_TEXTURE0 + GLenum(unit));
		glBindTexture(GL_TEXTURE_2D, texture);
	}
	
	static GLint uniform(GLuint program, const char * name) {
		return glGetUniformLocation(program, name);
	}
	
	static void setDepthUniforms(GLuint program, const glm::mat4x4 & m, int unit, float range) {
		glUniform1i(uniform(program, "depthTex"), unit);
		glUniform4f(uniform(program, "proj"), m[0][0], m[1][1], m[2][2], m[3][2]);
		glUniform2f(uniform(program, "center"), m[3][0], m[3][1]);
		glUniform1f(uniform(program, "range"), range);
	}
	
	void stamp(size_t i) {
		if(m_timing) {
			glQueryCounter(m_timers[i], GL_TIMESTAMP);
		}
	}
	
	static void draw(GLuint framebuffer, const Vec2i & size) {
		glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
		glViewport(0, 0, size.x, size.y);
		glDrawArrays(GL_TRIANGLES, 0, 3);
	}
	
	//! Mist and light of the flames in the air, returns false if there is no light
	bool renderAir(const glm::mat4x4 & projection, const glm::mat4x4 & viewToWorld, float range, float time) {
		
		const std::vector<shadowmap::Lamp> & lamps = shadowmap::lamps();
		int steps = remasterQuality().airSteps;
		std::array<Vec3f, shadowmap::MaxLamps> colors;
		colors.fill(Vec3f(0.f));
		bool any = false;
		const ZoneLook & zone = zoneLook();
		const Vec3f tint = Vec3f(zone.warmth, 1.f, 1.f / zone.warmth) * zone.fog;
		for(size_t i = 0; i < lamps.size(); i++) {
			if(steps > 0 && lamps[i].light && !lamps[i].baked) {
				const shadowmap::Shine shine = shadowmap::shine(*lamps[i].light);
				Vec3f color = glm::max(Vec3f(shine.color.r, shine.color.g, shine.color.b), Vec3f(0.f));
				// Dense fog holds more light than clear air
				float density = glm::clamp(1200.f / range, 0.7f, 1.6f);
				colors[i] = glm::pow(color, Vec3f(2.2f)) * (AirStrength * density) * tint;
				any = true;
			}
		}
		
		glUseProgram(m_airProgram);
		m_airLamps.set();
		setDepthUniforms(m_airProgram, projection, 1, range);
		glUniformMatrix4fv(uniform(m_airProgram, "viewToWorld"), 1, GL_FALSE, &viewToWorld[0][0]);
		glUniform1f(uniform(m_airProgram, "time"), time);
		glUniform1i(uniform(m_airProgram, "lampCount"), any ? GLint(lamps.size()) : 0);
		glUniform3fv(uniform(m_airProgram, "lampColor"), GLsizei(colors.size()), &colors[0].x);
		glUniform1i(uniform(m_airProgram, "mistSteps"), remasterQuality().mistSteps);
		glUniform1i(uniform(m_airProgram, "steps"), steps);
		draw(m_air[0].framebuffer, m_air[0].size);
		
		glUseProgram(m_aoBlurProgram);
		setDepthUniforms(m_aoBlurProgram, projection, 1, range);
		glUniform1i(uniform(m_aoBlurProgram, "tex"), 0);
		for(size_t i = 0; i < 2; i++) {
			bind(0, m_air[i].texture);
			Vec2f texel = 1.f / Vec2f(m_air[i].size);
			glUniform2f(uniform(m_aoBlurProgram, "direction"), i ? 0.f : texel.x, i ? texel.y : 0.f);
			draw(m_air[1 - i].framebuffer, m_air[1 - i].size);
		}
		
		return any;
	}
	
	void render(const glm::mat4x4 & projection, const glm::mat4x4 & viewToWorld, const Params & params, float split) {
		
		stamp(0);
		bind(0, m_color);
		glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, m_size.x, m_size.y);
		if(GLuint depth = softparticles::takeDepth(m_size)) {
			bind(1, depth);
		} else {
			bind(1, m_depth);
			glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, m_size.x, m_size.y);
		}
		
		// The projection has its far plane at the view distance, fog is opaque at half of that
		float range = projection[3][2] / (1.f - projection[2][2] - 1e-6f) * 0.5f;
		if(!(range > 100.f && range < 10000.f)) {
			range = 1000.f;
		}
		
		stamp(1);
		glUseProgram(m_aoProgram);
		setDepthUniforms(m_aoProgram, projection, 1, range);
		glUniform2f(uniform(m_aoProgram, "texel"), 1.f / float(m_size.x), 1.f / float(m_size.y));
		glUniform1i(uniform(m_aoProgram, "samples"), remasterQuality().occlusionSamples);
		draw(m_ao[0].framebuffer, m_ao[0].size);
		
		glUseProgram(m_aoBlurProgram);
		setDepthUniforms(m_aoBlurProgram, projection, 1, range);
		glUniform1i(uniform(m_aoBlurProgram, "tex"), 0);
		for(size_t i = 0; i < 2; i++) {
			bind(0, m_ao[i].texture);
			Vec2f texel = 1.f / Vec2f(m_ao[i].size);
			glUniform2f(uniform(m_aoBlurProgram, "direction"), i ? 0.f : texel.x, i ? texel.y : 0.f);
			draw(m_ao[1 - i].framebuffer, m_ao[1 - i].size);
		}
		
		stamp(2);
		
		// After a pause (loading, menus) start fresh instead of adapting slowly
		auto now = std::chrono::steady_clock::now();
		float seconds = std::chrono::duration<float>(now - m_lastFrame).count();
		m_lastFrame = now;
		bind(0, m_color);
		glEnable(GL_BLEND);
		if(params.adapt > 0.f) {
			glUseProgram(m_adaptProgram);
			glUniform1i(uniform(m_adaptProgram, "tex"), 0);
			glUniform1f(uniform(m_adaptProgram, "rate"), seconds > 1.f ? 1.f : 1.f - std::exp(-seconds / 1.2f));
			glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
			draw(m_adapt.framebuffer, m_adapt.size);
		}
		glUseProgram(m_surroundProgram);
		setDepthUniforms(m_surroundProgram, projection, 1, range);
		glUniform1i(uniform(m_surroundProgram, "tex"), 0);
		glBlendColor(0.f, 0.f, 0.f, seconds > 1.f ? 1.f : 1.f - std::exp(-seconds / 0.25f));
		glBlendFunc(GL_CONSTANT_ALPHA, GL_ONE_MINUS_CONSTANT_ALPHA);
		draw(m_surround.framebuffer, m_surround.size);
		glDisable(GL_BLEND);
		
		stamp(3);
		glUseProgram(m_brightProgram);
		bind(0, m_color);
		glUniform1i(uniform(m_brightProgram, "tex"), 0);
		bind(5, m_solid);
		glUniform1i(uniform(m_brightProgram, "solidTex"), 5);
		glUniform1f(uniform(m_brightProgram, "hasSolid"), m_hasSolid ? 1.f : 0.f);
		glActiveTexture(GL_TEXTURE0);
		m_hasSolid = false;
		glUniform2f(uniform(m_brightProgram, "texel"), 1.f / float(m_size.x), 1.f / float(m_size.y));
		draw(m_bloom[0].framebuffer, m_bloom[0].size);
		
		glUseProgram(m_downProgram);
		glUniform1i(uniform(m_downProgram, "tex"), 0);
		for(size_t i = 1; i < m_bloom.size(); i++) {
			bind(0, m_bloom[i - 1].texture);
			glUniform2f(uniform(m_downProgram, "texel"),
			            1.f / float(m_bloom[i - 1].size.x), 1.f / float(m_bloom[i - 1].size.y));
			draw(m_bloom[i].framebuffer, m_bloom[i].size);
		}
		
		glEnable(GL_BLEND);
		glBlendFunc(GL_ONE, GL_ONE);
		glUseProgram(m_upProgram);
		glUniform1i(uniform(m_upProgram, "tex"), 0);
		for(size_t i = m_bloom.size() - 1; i > 0; i--) {
			bind(0, m_bloom[i].texture);
			glUniform2f(uniform(m_upProgram, "texel"),
			            1.f / float(m_bloom[i].size.x), 1.f / float(m_bloom[i].size.y));
			draw(m_bloom[i - 1].framebuffer, m_bloom[i - 1].size);
		}
		glDisable(GL_BLEND);
		
		static const auto start = std::chrono::steady_clock::now();
		std::chrono::duration<float> elapsed = std::chrono::steady_clock::now() - start;
		stamp(4);
		bool air = renderAir(projection, viewToWorld, range, elapsed.count());
		
		stamp(5);
		glUseProgram(m_compositeProgram);
		setDepthUniforms(m_compositeProgram, projection, 1, range);
		bind(0, m_color);
		bind(2, m_ao[0].texture);
		bind(3, m_bloom[0].texture);
		bind(4, m_bloom[3].texture);
		glUniform1i(uniform(m_compositeProgram, "tex"), 0);
		bind(6, m_adapt.texture);
		glUniform1i(uniform(m_compositeProgram, "adaptTex"), 6);
		bind(5, m_surround.texture);
		glUniform1i(uniform(m_compositeProgram, "surroundTex"), 5);
		glUniform1f(uniform(m_compositeProgram, "match"), params.match);
		glUniform1i(uniform(m_compositeProgram, "aoTex"), 2);
		glUniform1i(uniform(m_compositeProgram, "glowTex"), 3);
		glUniform1i(uniform(m_compositeProgram, "wideTex"), 4);
		glUniform4f(uniform(m_compositeProgram, "amount"), params.ao, params.bloom, params.haze, params.grade);
		glUniform1f(uniform(m_compositeProgram, "vignette"), params.vignette);
		glUniform1f(uniform(m_compositeProgram, "adapt"), params.adapt);
		glUniform1f(uniform(m_compositeProgram, "split"), split);
		glUniformMatrix4fv(uniform(m_compositeProgram, "viewToWorld"), 1, GL_FALSE, &viewToWorld[0][0]);
		bind(7, m_air[0].texture);
		glUniform1i(uniform(m_compositeProgram, "airTex"), 7);
		glUniform1f(uniform(m_compositeProgram, "airLight"), air ? params.air : 0.f);
		glUniform1f(uniform(m_compositeProgram, "fog"), zoneLook().fog);
		draw(0, m_size);
		stamp(6);
		
	}
	
public:
	
	void captureSolid(const Vec2i & size) {
		if(!m_usable || size != m_size) {
			return;
		}
		glPushAttrib(GL_TEXTURE_BIT);
		bind(0, m_solid);
		glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, m_size.x, m_size.y);
		glPopAttrib();
		m_hasSolid = true;
	}
	
	void apply(const Vec2i & size, const glm::mat4x4 & projection, const glm::mat4x4 & viewToWorld,
	           const Params & params, float split) {
		
		if((m_initialized && !m_usable) || size.x < 16 || size.y < 16) {
			return;
		}
		
		// Only errors of the effects may turn them off
		for(int i = 0; i < 16; i++) {
			GLenum earlier = glGetError();
			if(earlier == GL_NO_ERROR) {
				break;
			}
			static bool told = false;
			if(!told) {
				LogWarning << "OpenGL error " << earlier << " from before the atmosphere effects";
				told = true;
			}
		}
		
		// The renderer caches the OpenGL state, so everything changed here must be restored
		glPushAttrib(GL_ALL_ATTRIB_BITS);
		glPushClientAttrib(GL_CLIENT_ALL_ATTRIB_BITS);
		glDisable(GL_SCISSOR_TEST);
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_ALPHA_TEST);
		glDisable(GL_BLEND);
		glDisable(GL_CULL_FACE);
		glDisable(GL_MULTISAMPLE);
		glDepthMask(GL_FALSE);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
		glDisableClientState(GL_VERTEX_ARRAY);
		glDisableClientState(GL_COLOR_ARRAY);
		for(int unit = 0; unit < 3; unit++) {
			glClientActiveTexture(GL_TEXTURE0 + GLenum(unit));
			glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		}
		glActiveTexture(GL_TEXTURE0);
		
		if(!m_initialized) {
			initialize();
		}
		if(m_usable && !m_adapt.texture) {
			m_usable = createTarget(m_adapt, Vec2i(1), GL_RGBA16F, GL_RGBA, GL_FLOAT)
			           && createTarget(m_surround, Vec2i(48, 27), GL_RGBA16F, GL_RGBA, GL_FLOAT);
			// They are blended into: what happens to be in new memory would stay
			const std::array<GLfloat, 4> nothing = { };
			for(const Target * target : { &m_adapt, &m_surround }) {
				if(target->framebuffer) {
					glBindFramebuffer(GL_FRAMEBUFFER, target->framebuffer);
					glClearBufferfv(GL_COLOR, 0, nothing.data());
				}
			}
		}
		if(m_usable) {
			m_usable = resize(size);
		}
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		
		if(m_usable) {
			static const bool timing = std::getenv("ARX_POST_TIMING") && epoxy_gl_version() >= 33;
			m_timing = timing && ++m_frame % 120 == 0;
			if(m_timing && !m_timers[0]) {
				glGenQueries(GLsizei(m_timers.size()), m_timers.data());
			}
			render(projection, viewToWorld, params, split);
			if(m_timing) {
				// Waits for the GPU, but only once in a while
				std::array<GLuint64, Stamps> t = { };
				for(size_t i = 0; i < t.size(); i++) {
					glGetQueryObjectui64v(m_timers[i], GL_QUERY_RESULT, &t[i]);
				}
				auto ms = [&t](size_t from, size_t to) { return float(double(t[to] - t[from]) * 1e-6); };
				LogInfo << "Atmosphere effects: " << ms(0, 6) << " ms at " << size.x << 'x' << size.y
				        << " (copy " << ms(0, 1) << ", occlusion " << ms(1, 2) << ", adapt " << ms(2, 3)
				        << ", glow " << ms(3, 4) << ", air " << ms(4, 5) << ", composite " << ms(5, 6) << ")";
			}
			GLenum error = glGetError();
			if(error != GL_NO_ERROR) {
				LogError << "Atmosphere effects disabled after OpenGL error " << error;
				m_usable = false;
			}
		}
		
		glUseProgram(0);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glPopClientAttrib();
		glPopAttrib();
		
	}
	
};

Mode initialMode() {
	const char * mode = std::getenv("ARX_POST");
	if(mode && std::string(mode) == "off") {
		return ModeOff;
	}
	return (mode && std::string(mode) == "split") ? ModeSplit : ModeOn;
}

Params loadParams() {
	Params params;
	if(const char * text = std::getenv("ARX_POST_PARAMS")) {
		std::sscanf(text, "%f,%f,%f,%f,%f,%f,%f,%f",
		            &params.ao, &params.bloom, &params.haze, &params.grade, &params.vignette,
		            &params.adapt, &params.match, &params.air);
	}
	return params;
}

Mode g_mode = initialMode();
Effects g_effects;

} // anonymous namespace

void cycleMode() {
	g_mode = Mode((int(g_mode) + 1) % 3);
}

float splitPosition() {
	return g_mode == ModeOn ? 0.f : (g_mode == ModeSplit ? 0.5f : 1.f);
}

void captureSolid(const Vec2i & size) {
	if(g_mode != ModeOff) {
		g_effects.captureSolid(size);
	}
}

void apply(const Vec2i & size, const glm::mat4x4 & viewToClip, const glm::mat4x4 & viewToWorld) {
	// For tests: another mode every two seconds, as with F8
	static const bool cycle = std::getenv("ARX_POST") && std::string(std::getenv("ARX_POST")) == "cycle";
	static auto lastCycle = std::chrono::steady_clock::now();
	if(cycle && std::chrono::steady_clock::now() - lastCycle > std::chrono::seconds(2)) {
		lastCycle = std::chrono::steady_clock::now();
		cycleMode();
	}
	
	static const Params params = loadParams();
	if(g_mode != ModeOff) {
		g_effects.apply(size, viewToClip, viewToWorld, params, g_mode == ModeSplit ? 0.5f : 0.f);
	}
}

} // namespace postprocess
