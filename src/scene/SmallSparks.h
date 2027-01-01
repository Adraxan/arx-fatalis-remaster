/*
 * Arx remaster: embers above fires and dust where something heavy comes down.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_SCENE_SMALLSPARKS_H
#define ARX_SCENE_SMALLSPARKS_H

/*!
 * Purely decorative: it only watches the game and adds sprites to the render batcher.
 * ARX_SMALL_SPARKS=off disables it, =log reports what it does, =show also raises dust
 * in front of the camera now and then (both only for tests).
 */
namespace smallsparks {

//! Move and queue the embers and dust. Call once per frame with the 3D scene.
void render();

//! Forget everything, for level changes and loading
void reset();

} // namespace smallsparks

#endif // ARX_SCENE_SMALLSPARKS_H
