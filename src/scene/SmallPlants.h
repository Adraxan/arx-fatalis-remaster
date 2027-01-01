/*
 * Arx remaster: small plants (hanging roots, mushrooms, moss and grass tufts).
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_SCENE_SMALLPLANTS_H
#define ARX_SCENE_SMALLPLANTS_H

/*!
 * Purely decorative plants: no collision, entity or effect on the game.
 * ARX_SMALL_PLANTS=off disables them and =log reports where they are (only for tests).
 */
namespace smallplants {

//! Grow and draw the plants near the camera. Call with the opaque 3D geometry.
void render();

//! Forget everything, for level changes and loading
void reset();

} // namespace smallplants

#endif // ARX_SCENE_SMALLPLANTS_H
