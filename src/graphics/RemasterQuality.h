/*
 * Arx remaster: quality levels.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_GRAPHICS_REMASTERQUALITY_H
#define ARX_GRAPHICS_REMASTERQUALITY_H

/*!
 * What one quality level stands for. Levels only change precision, never the
 * mood, brightness or colors of the picture.
 */
struct RemasterQuality {
	
	int shadowLights; //!< number of lights that cast shadows, 0 to turn shadows off
	int shadowSize; //!< width and height of each shadow map in pixels
	int shadowSamples; //!< shadow map lookups per pixel to soften edges
	
	int occlusionSamples; //!< ambient occlusion lookups per pixel
	int occlusionDivisor; //!< ambient occlusion resolution: window size divided by this
	int mistSteps; //!< steps through the drifting mist in the distance
	
	int airSteps; //!< steps through the air around each flame for light in the mist, 0 to turn it off
	
	int waterSteps; //!< steps to find reflections in water, 0 for the original water
	
	bool bounce; //!< light from flames that comes back from the walls around them
	int bounceThings; //!< number of people and objects that stand in the way of that light
	
	int reliefSteps; //!< depth of stone walls: 0 flat, 1 light only, more: steps to look into the joints
	
};

/*!
 * Values of the selected level (config.video.remasterQuality: 0 low to 3 ultra).
 * ARX_TEST_QUALITY=low|medium|high|ultra overrides the setting for tests, "cycle" changes it every two seconds.
 *
 * Ask again every frame: the level can be changed in the menu at any time.
 */
const RemasterQuality & remasterQuality();

#endif // ARX_GRAPHICS_REMASTERQUALITY_H
