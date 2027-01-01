/*
 * Arx remaster: screen-space atmosphere effects.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_GRAPHICS_OPENGL_MODELLIGHT_H
#define ARX_GRAPHICS_OPENGL_MODELLIGHT_H

#include <stddef.h>
#include <vector>

#include "graphics/Vertex.h"

class Entity;
class TextureContainer;
struct ColorMod;
struct ShaderLight;

//! Per-pixel light for characters and objects in the game world
namespace modellight {

//! Only the game world uses this: the book and the menus light their models in their own way
void setActive(bool active);

/*!
 * Remember the lights of one model until reset()
 *
 * \param center about the middle of the model
 * \param self the object it belongs to
 * \return number to store in ModelLightVertex::row, 0 to use the original per-corner light
 */
size_t addModel(const Vec3f & center, const ShaderLight * lights, size_t count, const ColorMod & colorMod, float diffuse,
                const Entity * self);

/*!
 * Draw a triangle list with the current render state
 *
 * \return false if nothing was drawn and the original method should be used
 */
bool draw(const std::vector<TexturedVertex> & vertices, std::vector<ModelLightVertex> & light, bool fog,
          const TextureContainer & material);

//! Forget all models, call this when the batches have been cleared
void reset();

} // namespace modellight

#endif // ARX_GRAPHICS_OPENGL_MODELLIGHT_H
