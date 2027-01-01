/*
 * Arx remaster: how much a material reflects the flames around it.
 */
#ifndef ARX_GRAPHICS_OPENGL_MATERIALSHINE_H
#define ARX_GRAPHICS_OPENGL_MATERIALSHINE_H

#include "graphics/data/TextureContainer.h"
#include "math/Vector.h"

/*!
 * The original textures carry their material in the name, for the sound of steps and hits.
 *
 * \return x: strength of the reflection, y: how sharp it is, z: share of the color of the material in it.
 *         All 0 if the quality level has no shine.
 */
Vec3f materialShine(const TextureContainer & material);

//! Shader function: reflection of a flame, to be multiplied with the light that arrives there
extern const char * const materialShineSource;

#endif // ARX_GRAPHICS_OPENGL_MATERIALSHINE_H
