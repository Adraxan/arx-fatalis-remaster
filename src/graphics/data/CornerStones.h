/*
 * Arx remaster: worn stones along the outer corners of laid stone walls.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_GRAPHICS_DATA_CORNERSTONES_H
#define ARX_GRAPHICS_DATA_CORNERSTONES_H

#include <vector>

#include "graphics/GraphicsTypes.h"
#include "graphics/Vertex.h"
#include "math/Types.h"

/*!
 * Two walls of laid stone that meet at an outer corner end in one straight line. For the picture only, both polygons
 * are drawn with another shape there: every course of stones sticks out a little differently, the joints that are
 * painted in the texture cut into the outline, and some stones have lost a corner.
 *
 * The level itself (EERIEPOLY) is never changed: collision, paths and everything else still see the straight corner.
 *
 * ARX_CORNERS=off, switch (off and on in turns to measure the cost, see fpstest::switchedOff()),
 * list (write the places to the log, also of the corners that were left alone).
 */
namespace corners {

struct Vertex {
	Vec3f pos;
	Vec2f uv; //!< without the offset of the texture
	Vec3f normal;
	float weights[4]; //!< of the corners of the polygon
	float other[2]; //!< of two corners of the other wall
	bool moved; //!< not on the original wall
	Vec3f lightPos; //!< the same for all vertices nearby, for light that takes long to calculate
};

//! What is drawn instead of a polygon
struct Patch {
	const EERIEPOLY * poly = nullptr;
	const EERIEPOLY * other[2] = { nullptr, nullptr }; //!< the wall around each corner
	unsigned char otherCorner[2][2] = { };
	Patch * otherPatch[2] = { nullptr, nullptr };
	unsigned char otherSide[2] = { }; //!< which stones of the other wall belong to the same corner
	RoomHandle room; //!< where it is drawn
	Vec2s tile;
	u32 drawn[2] = { 0, 0 }; //!< frame in which these stones were drawn last
	std::vector<Vertex> vertices;
	std::vector<unsigned char> side; //!< for each vertex: which of the other walls
	std::vector<unsigned short> wall; //!< triangles of the wall itself
	std::vector<unsigned short> stones[2]; //!< triangles that must also be drawn if only the other wall can be seen
	unsigned short first = 0; //!< place in the vertices of the texture in this room
	
	[[nodiscard]] size_t indexCount() const { return wall.size() + stones[0].size() + stones[1].size(); }
};

//! A new level is loaded: straight corners until its doors, levers and so on are in their places
void waitForThings();

//! Makes the vertex buffers again, now with the worn corners
void thingsPlaced();

//! Finds the corners of a new level. Call when its textures are loaded, before the vertex buffers are filled.
void levelChanged();

//! The other shape of this polygon or nullptr. Does not depend on the settings.
Patch * patchOf(const EERIEPOLY & poly);

//! Whether to draw the other shapes in this frame
bool enabled();

//! Position, texture and light of one vertex, with the light the polygons have now
void fill(SMY_VERTEX & vertex, const Patch & patch, size_t index);

} // namespace corners

#endif // ARX_GRAPHICS_DATA_CORNERSTONES_H
