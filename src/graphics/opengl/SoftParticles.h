/*
 * Arx remaster: mist, smoke and flames fade out where they touch walls, floors and water.
 */
#ifndef ARX_GRAPHICS_OPENGL_SOFTPARTICLES_H
#define ARX_GRAPHICS_OPENGL_SOFTPARTICLES_H

#include "math/Types.h"

namespace softparticles {

//! Copies the depth of the scene drawn so far. Returns false if particles keep their hard edges.
bool prepare(const Vec2i & size, const glm::mat4x4 & viewToClip);

//! Everything drawn between begin() and end() gets soft edges, must be textured with stage 0 only.
void begin();
void end();

/*!
 * The depth copied by prepare() if it still is the one of this frame, else 0. Particles never change the depth.
 * Can be asked for once per copy.
 */
unsigned takeDepth(const Vec2i & size);

} // namespace softparticles

#endif // ARX_GRAPHICS_OPENGL_SOFTPARTICLES_H
