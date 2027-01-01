/*
 * Arx remaster: objects that are placed often do not all look the same.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#ifndef ARX_GRAPHICS_OBJECTLOOK_H
#define ARX_GRAPHICS_OBJECTLOOK_H

#include <string_view>

#include "graphics/Color.h"
#include "platform/Platform.h"

class Entity;
class TextureContainer;

/*!
 * Which look (TextureContainer::m_looks) an object has, and a trace of its own brightness and warmth.
 *
 * Both follow from the place where the object was put into the level (creatures: from their number),
 * so they are the same after every visit and every load, and nothing is saved. Things that can be carried always have
 * the normal look, and so has every texture that a script has given to the object.
 * Only used while drawing: the shared models are never changed. ARX_OBJECT_LOOKS=off turns it off for comparisons,
 * ARX_OBJECT_LOOKS=<look> gives everything that has it this look.
 */
namespace objectlook {

class Choice {
	
	const Entity * m_entity = nullptr; // null if the object keeps the normal look
	u64 m_seed = 0;
	TextureContainer * m_last = nullptr;
	TextureContainer * m_lastLook = nullptr;
	
	TextureContainer * choose(TextureContainer & material) const;
	
public:
	
	explicit Choice(const Entity * entity);
	
	//! The texture to draw instead of this material
	TextureContainer * of(TextureContainer * material) {
		if(!m_entity) {
			return material;
		}
		if(material != m_last) {
			m_last = material;
			m_lastLook = choose(*material);
		}
		return m_lastLook;
	}
	
	//! Factor for the light on the object, at most 6 percent from white
	Color3f tint() const;
	
};

/*!
 * Load the looks that the objects in the level have, so that this does not interrupt the game later.
 * Looks that nothing in the level has are not loaded.
 */
void prepare();

//! How much a look shines compared to the normal version
float shine(std::string_view look);

} // namespace objectlook

#endif // ARX_GRAPHICS_OBJECTLOOK_H
