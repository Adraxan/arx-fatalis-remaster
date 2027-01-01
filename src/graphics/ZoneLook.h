/*
 * Arx remaster: small differences between the zones that our own effects read.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_GRAPHICS_ZONELOOK_H
#define ARX_GRAPHICS_ZONELOOK_H

//! Factors for what the effects do anyway, 1 leaves everything as it is
struct ZoneLook {
	float fog = 1.f; //!< density of the drifting mist, the haze and the light in the air
	float damp = 1.f; //!< shine of wet ground and mud, dry stone stays dull
	float plants = 1.f; //!< how many places have small plants
	float moths = 1.f; //!< how many torches have moths, 0 for none
	float spiders = 1.f; //!< how many spiders, 0 for none
	float beetles = 1.f; //!< how many beetles, 0 for none
	float embers = 1.f; //!< how often fires throw embers, 0 for none
	float warmth = 1.f; //!< color of the light in the air: above 1 warmer, below 1 colder
};

/*!
 * Values for the current level. Neutral while the effects are off (ARX_POST=off)
 * and with ARX_ZONE_LOOK=off for comparisons.
 */
const ZoneLook & zoneLook();

#endif // ARX_GRAPHICS_ZONELOOK_H
