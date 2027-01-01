/*
 * Arx remaster: small life (moths, spiders, beetles).
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_SCENE_SMALLLIFE_H
#define ARX_SCENE_SMALLLIFE_H

/*!
 * Purely decorative creatures: no collision, sound, entity or effect on the game.
 * ARX_SMALL_LIFE=off disables them, =show places one of each in front of the camera
 * and =log reports where they are (both only for tests).
 */
namespace smalllife {

//! Move and draw the creatures near the camera. Call with the opaque 3D geometry.
void render();

//! Forget everything, for level changes and loading
void reset();

} // namespace smalllife

#endif // ARX_SCENE_SMALLLIFE_H
