/*
 * Arx remaster: water with small waves, reflections and glints instead of a flat pattern.
 */
#ifndef ARX_GRAPHICS_OPENGL_WATERSURFACE_H
#define ARX_GRAPHICS_OPENGL_WATERSURFACE_H

#include <vector>

#include "math/Types.h"
#include "math/Vector.h"

class Texture;

namespace watersurface {

//! Is our water drawn at all? If not, the original pattern has to be drawn everywhere.
bool available();

/*!
 * Draw the surface over everything that was drawn so far, the original water texture included.
 * \param triangles corners of the lying water polygons in world space, waterfalls keep their original look
 * \param time      in seconds, stands still while the game is paused
 * \param pattern   the light pattern of the original water, may be null
 */
void draw(const std::vector<Vec3f> & triangles, const Vec2i & size, const glm::mat4x4 & worldToView,
          const glm::mat4x4 & viewToClip, float time, const Texture * pattern);

} // namespace watersurface

#endif // ARX_GRAPHICS_OPENGL_WATERSURFACE_H
