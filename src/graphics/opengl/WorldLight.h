/*
 * Arx remaster: screen-space atmosphere effects.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_GRAPHICS_OPENGL_WORLDLIGHT_H
#define ARX_GRAPHICS_OPENGL_WORLDLIGHT_H

struct Room;
class TextureContainer;

//! Per-pixel torch light for walls and floors
namespace worldlight {

/*!
 * Start drawing the opaque polygons of a room with per-pixel light.
 *
 * \return false if the original per-corner light should be used, end() must not be called then
 */
bool begin(const Room & room);

/*!
 * Set the material of the polygons drawn next.
 *
 * \param scale texture brightness, 2 for metal
 */
void setMaterial(const TextureContainer & material, float scale);

void end();

} // namespace worldlight

#endif // ARX_GRAPHICS_OPENGL_WORLDLIGHT_H
