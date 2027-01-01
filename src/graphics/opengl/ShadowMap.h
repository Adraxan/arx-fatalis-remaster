/*
 * Arx remaster: screen-space atmosphere effects.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_GRAPHICS_OPENGL_SHADOWMAP_H
#define ARX_GRAPHICS_OPENGL_SHADOWMAP_H

#include <stddef.h>
#include <array>
#include <utility>
#include <vector>

#include "graphics/Color.h"
#include "graphics/opengl/OpenGLUtil.h"
#include "math/Types.h"

class Entity;
struct EERIE_LIGHT;

/*!
 * Real shadows from the lamps that matter most around the camera.
 *
 * Each chosen lamp owns one row of six cube faces in a depth atlas. People and objects are drawn only when
 * they move. Flames have a second map with the walls of the level that is drawn once.
 *
 * Torches and other lights that can be put out are not part of the light painted into the level, so their
 * shadows can be used as they are. Lights that were painted in (without shadows, see EXTRAS_NOCASTED) follow
 * a simple formula per corner: the wall shader takes out the share of the chosen ones where people and objects
 * are in front of them. Without that the painted light stays exactly as it was, with its soft corners.
 */
namespace shadowmap {

struct ShadowSettings {
	int lights = 8;   //!< how many lamps throw shadows at the same time, 0 = no shadows
	int size = 512;   //!< width of one cube face in pixels
	int samples = 10; //!< samples per pixel and lamp
};

constexpr size_t MaxLamps = 16;

struct Lamp {
	const EERIE_LIGHT * light = nullptr; //!< nullptr if this row is not in use
	bool baked = false;  //!< painted into the vertex colors of the level
	Vec3f pos = Vec3f(0.f);
	float weight = 0.f;  //!< 0 = no shadow yet, 1 = fully ours
};

void setSettings(const ShadowSettings & settings);
const ShadowSettings & settings();

//! Forget everything about the current level, the lights are about to be destroyed
void levelChanged();

/*!
 * Choose the lamps and draw their shadow maps.
 * Must be called once per frame before anything of the scene is drawn.
 */
void update();

//! Lamps chosen for this frame, the index is the row that is used by the shader. Empty if shadows are off.
const std::vector<Lamp> & lamps();

//! A person or an object as a box that is turned around the vertical axis
struct Thing {
	Vec3f center = Vec3f(0.f);
	Vec3f half = Vec3f(0.f);
	Vec2f turn = Vec2f(1.f, 0.f); //!< cosine and sine
};

//! People and objects around the chosen lamps
std::vector<std::pair<const Entity *, Thing>> things();

struct Shine {
	Vec3f pos;
	Color3f color;
	float fallstart;
	float fallend;
};

/*!
 * How a light looks in this frame: flames flicker smoothly instead of jumping to a new value in each frame,
 * and the player's torch is held in the hand and not between the eyes
 */
Shine shine(const EERIE_LIGHT & light);

/*!
 * GLSL 1.30 fragment shader functions:
 * vec2 lampShadow(int lamp, vec3 position, vec3 normal, vec3 flatNormal)
 * x: not blocked by the level, y: not blocked by people and objects, 0 = dark, 1 = lit
 * float airShadow(int lamp, vec3 position)
 * The same for a point in the air with a single sample, only for flames (lampRange[lamp].z > 0)
 */
extern const char * const shaderSource;

class Uniforms {
	
	GLint m_place = -1;
	GLint m_range = -1;
	GLint m_grid = -1;
	GLint m_taps = -1;
	GLint m_things = -1;
	
public:
	
	//! Look up the uniforms after linking, the program must be in use
	void locate(GLuint program);
	
	//! Set the uniforms of the current frame, the program must be in use
	void set() const;
	
};

} // namespace shadowmap

#endif // ARX_GRAPHICS_OPENGL_SHADOWMAP_H
