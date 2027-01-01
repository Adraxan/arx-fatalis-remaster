/*
 * Arx remaster: small differences between the zones that our own effects read.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#include "graphics/ZoneLook.h"

#include <cstdlib>
#include <cstring>

#include "core/Core.h"
#include "graphics/opengl/PostProcess.h"

namespace {

struct ZoneEntry {
	int level;
	ZoneLook look;
};

/*
 * Levels that are not listed keep 1 everywhere. Fog, damp, plants and warmth of 1 and 15 stay at 1 (approved).
 * Limits: fog and damp 0.7 to 1.3, plants 0.8 to 1.2, warmth only a trace; the small life and embers 0 to 1.6.
 * Moths belong to dry built places, spiders and beetles to damp ones, neither to lava.
 */
const ZoneEntry zoneTable[] = {
	//      fog    damp   plants moths spiders beetles embers warmth
	{  0, { 0.85f, 1.00f, 0.80f, 1.2f, 0.7f, 0.7f, 0.8f, 1.03f } }, // hall
	{  1, { 1.00f, 1.00f, 1.00f, 0.7f, 1.2f, 1.2f, 1.0f, 1.00f } }, // damp cellar
	{  2, { 1.10f, 1.10f, 1.10f, 0.3f, 1.0f, 1.1f, 1.1f, 1.00f } }, // rough cave
	{  3, { 1.20f, 1.20f, 1.20f, 0.2f, 1.3f, 1.1f, 0.8f, 1.00f } }, // damp cave
	{  4, { 1.25f, 0.70f, 0.80f, 0.0f, 0.0f, 0.3f, 0.7f, 1.00f } }, // misty hall
	{  5, { 1.10f, 0.90f, 0.80f, 0.6f, 0.4f, 0.4f, 0.6f, 0.98f } }, // cool hall
	{  6, { 1.30f, 1.30f, 1.10f, 0.0f, 1.1f, 1.5f, 1.0f, 1.00f } }, // foul damp cave
	{  7, { 0.85f, 0.70f, 0.80f, 0.0f, 0.0f, 0.0f, 1.6f, 1.05f } }, // lava
	{  8, { 0.85f, 1.00f, 0.80f, 1.0f, 0.5f, 0.5f, 1.0f, 1.03f } }, // hall
	{ 10, { 1.00f, 1.00f, 1.00f, 0.5f, 0.6f, 0.6f, 0.6f, 1.00f } }, // quiet hall
	{ 11, { 0.80f, 0.90f, 1.00f, 1.2f, 0.5f, 0.5f, 1.0f, 1.02f } }, // streets
	{ 12, { 0.85f, 1.00f, 1.10f, 1.1f, 0.8f, 0.8f, 1.1f, 1.04f } }, // lived-in cave
	{ 13, { 1.15f, 1.20f, 1.00f, 0.0f, 1.4f, 0.5f, 0.7f, 0.95f } }, // cold cave
	{ 14, { 1.20f, 0.70f, 0.80f, 0.3f, 0.3f, 0.5f, 1.5f, 1.02f } }, // smoky hall
	{ 15, { 1.00f, 1.00f, 1.00f, 0.6f, 0.8f, 1.4f, 1.4f, 1.00f } }, // smoky lived-in cave
	{ 16, { 0.90f, 1.00f, 1.00f, 1.0f, 1.0f, 0.8f, 1.1f, 1.04f } }, // lived-in cave
	{ 17, { 0.80f, 0.70f, 0.80f, 0.0f, 0.8f, 0.4f, 0.6f, 0.96f } }, // cold dry hall
	{ 18, { 1.15f, 1.20f, 1.20f, 0.3f, 1.2f, 1.2f, 1.2f, 1.00f } }, // damp cave
	{ 19, { 0.75f, 0.70f, 0.80f, 0.0f, 0.7f, 0.4f, 0.6f, 0.95f } }, // cold dry hall
	{ 20, { 1.20f, 1.20f, 1.00f, 0.2f, 1.0f, 1.0f, 0.7f, 1.00f } }, // cave with water
	{ 21, { 0.80f, 0.70f, 0.80f, 0.3f, 0.6f, 0.4f, 0.6f, 1.00f } }, // dry hall
	{ 22, { 0.80f, 0.70f, 0.80f, 0.5f, 0.4f, 0.4f, 0.7f, 1.03f } }, // dry hall
	{ 23, { 0.70f, 0.70f, 0.80f, 0.0f, 0.2f, 0.2f, 0.5f, 1.00f } }, // dark dry hall
};

const ZoneLook neutralZone;

} // anonymous namespace

const ZoneLook & zoneLook() {
	
	static const bool disabled = [] {
		const char * value = std::getenv("ARX_ZONE_LOOK");
		return value && !std::strcmp(value, "off");
	}();
	if(disabled || !g_currentArea || postprocess::splitPosition() >= 1.f) {
		return neutralZone;
	}
	
	for(const ZoneEntry & entry : zoneTable) {
		if(entry.level == int(g_currentArea)) {
			return entry.look;
		}
	}
	
	return neutralZone;
}
