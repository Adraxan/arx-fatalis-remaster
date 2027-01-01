/*
 * Arx remaster: frame time measurement for tests.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_GRAPHICS_FPSTEST_H
#define ARX_GRAPHICS_FPSTEST_H

#include "math/Angle.h"
#include "math/Vector.h"

namespace fpstest {

/*!
 * Call before drawing a game frame. Does nothing unless ARX_TEST_FPS is set.
 */
void beginFrame();

/*!
 * Call after drawing a game frame but before it is shown.
 *
 * \param size size of the window in pixels
 *
 * \return true once the measurement is done and the game should quit
 */
bool endFrame(const Vec2i & size);

/*!
 * Moves the camera along the test sequence. Does nothing unless ARX_TEST_SEQ is set.
 */
void moveCamera(Vec3f & pos, Anglef & angle);

//! Number of the next picture of the test sequence, 0 if there is none
int sequenceIndex();

//! Changes every two seconds. The log shows the difference in GPU time of whatever is left out while this is true.
bool switchedOff();

} // namespace fpstest

#endif // ARX_GRAPHICS_FPSTEST_H
