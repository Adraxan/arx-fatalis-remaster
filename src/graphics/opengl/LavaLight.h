/*
 * Arx remaster: warm light from lava.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_GRAPHICS_OPENGL_LAVALIGHT_H
#define ARX_GRAPHICS_OPENGL_LAVALIGHT_H

#include "graphics/opengl/OpenGLUtil.h"
#include "math/Types.h"

struct Room;

/*!
 * Lava lights the rock, objects and characters around it.
 *
 * Only the picture knows about this light: it is not in any of the light lists, so hiding in the dark and
 * scripts work as before. When a level starts, each corner of the walls near lava gets one vector: where the
 * lava light comes from and how much of it arrives, with walls in between taken into account.
 * Set ARX_LAVA_LIGHT=off for comparisons.
 */
namespace lavalight {

//! The level or its vertex buffers are new
void levelChanged();

//! Call once per frame before the level is drawn
void update();

//! Color of the light in this frame, black if there is none
Vec3f color();

/*!
 * Attach the vectors of all corners of a room to a vertex attribute (vec3).
 *
 * \return false if no lava light reaches this room
 */
bool attach(const Room & room, GLuint attribute);

struct Lamp {
	Vec3f pos;
	Vec3f color;
	float fallend;
};

//! One light that stands for all lava around a character or an object, false if there is none
bool lampFor(const Vec3f & pos, Lamp & lamp);

} // namespace lavalight

#endif // ARX_GRAPHICS_OPENGL_LAVALIGHT_H
