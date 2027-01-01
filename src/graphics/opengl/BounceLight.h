/*
 * Arx remaster: light from flames that comes back from the walls.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_GRAPHICS_OPENGL_BOUNCELIGHT_H
#define ARX_GRAPHICS_OPENGL_BOUNCELIGHT_H

#include "graphics/opengl/OpenGLUtil.h"
#include "math/Types.h"

class Entity;
struct Room;

/*!
 * Walls that are lit by a torch or fire throw a faint light back into the room, in their own color.
 *
 * When a level starts, rays from each flame find the lit walls around it. Each corner of the level then gets
 * what arrives there from the walls of its two most important flames, with walls in between taken into account.
 * It is kept apart for each flame, so it goes out, comes back and flickers with it.
 *
 * Only the picture knows about this light, like the one from lava (see LavaLight.h).
 * Set ARX_BOUNCE=off for comparisons or ARX_BOUNCE=show to see nothing but this light, twice as bright.
 * ARX_BOUNCE=compare leaves it out in the first picture of a test sequence (ARX_TEST_SEQ) and ignores people and
 * objects in the second one, "show" does the latter as well.
 * ARX_BOUNCE=switch turns it on and off to measure what it costs, see fpstest::switchedOff().
 */
namespace bouncelight {

constexpr int MaxThings = 12; //!< must match the shader
constexpr int MaxFlames = 128; //!< per level, must match the vertex shader

//! The level, its lights or its vertex buffers are new
void levelChanged();

//! Call once per frame before the level is drawn, after shadowmap::update()
void update();

//! ARX_BOUNCE=show
bool isShown();

//! Attach the light of all corners of a room to the vertex attributes of the program made of vertexSource
void attach(const Room & room);
void detach();

//! Before linking a program with vertexSource
void bindAttributes(GLuint program);

class Uniforms {
	
	GLint m_flames = -1;
	GLint m_count = -1;
	GLint m_place = -1;
	GLint m_half = -1;
	GLint m_turn = -1;
	
public:
	
	//! Look up the uniforms after linking
	void locate(GLuint program);
	
	//! Set the uniforms of the current frame for a room with these bounds, the program must be in use
	void set(const Vec3f & low, const Vec3f & high) const;
	
};

/*!
 * GLSL 1.30 vertex shader function:
 * vec3 bounceLight(out vec3 way)
 * way: where most of it comes from, multiplied by its brightness
 */
extern const char * const vertexSource;

/*!
 * GLSL 1.30 fragment shader functions:
 * float bounceShare(float bounce, float light)
 * How much of it is used, depending on its own brightness and on the other light
 * float bounceOpen(vec3 position, vec3 way)
 * Softly darker where people or objects stand in front of the lit walls
 */
extern const char * const shareSource;
extern const char * const thingsSource;

struct Glow {
	Vec3f color = Vec3f(0.f);
	Vec3f direction = Vec3f(0.f); //!< where most of it comes from, shorter if it comes from all sides
};

//! The light that arrives at a character or an object. It does not stand in its own way.
Glow glowAt(const Vec3f & pos, const Entity * self);

} // namespace bouncelight

#endif // ARX_GRAPHICS_OPENGL_BOUNCELIGHT_H
