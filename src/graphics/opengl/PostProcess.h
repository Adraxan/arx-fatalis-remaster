/*
 * Arx remaster: screen-space atmosphere effects.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_GRAPHICS_OPENGL_POSTPROCESS_H
#define ARX_GRAPHICS_OPENGL_POSTPROCESS_H

#include "math/Types.h"

namespace postprocess {

//! Switch between: on, split screen (left half original), off
void cycleMode();

//! Horizontal position in 0..1 where our version starts: 0 = everywhere, 0.5 = split, 1 = off
float splitPosition();

/*!
 * Remember the scene without flames, sparks and magic so that only those glow.
 * Must be called after drawing the solid scene and before drawing particles.
 */
void captureSolid(const Vec2i & size);

/*!
 * Apply ambient occlusion, glow, haze and color grading to the current frame.
 *
 * Must be called after the 3D scene has been drawn and before any interface elements.
 *
 * \param size       size of the window in pixels
 * \param viewToClip projection used to draw the scene, needed to interpret the depth buffer
 * \param viewToWorld camera transform, keeps the mist in place when looking around
 */
void apply(const Vec2i & size, const glm::mat4x4 & viewToClip, const glm::mat4x4 & viewToWorld);

} // namespace postprocess

#endif // ARX_GRAPHICS_OPENGL_POSTPROCESS_H
