/*
 * Arx remaster: quality levels.
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#include "graphics/RemasterQuality.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <string_view>

#include "core/Config.h"

namespace {

constexpr std::array<RemasterQuality, 4> levels = {{
	// shadow lights, size, samples; occlusion samples, divisor; mist steps; air steps; water steps; bounce, things; relief steps
	{ 0,    0,  0,   8, 3, 4,  0,  0, false, 0,  0 }, // low
	{ 6,  512,  8,  12, 2, 5,  0, 10, true, 0,  1 }, // medium
	{ 8,  512, 10,  12, 2, 6,  6, 18, true, 8, 10 }, // high
	{ 12, 768, 16,  24, 2, 6, 12, 32, true, 12, 16 }, // ultra
}};

int testLevel() {
	if(const char * value = std::getenv("ARX_TEST_QUALITY")) {
		constexpr std::array<std::string_view, 4> names = { "low", "medium", "high", "ultra" };
		for(size_t i = 0; i < names.size(); i++) {
			if(names[i] == value) {
				return int(i);
			}
		}
	}
	return -1;
}

} // anonymous namespace

const RemasterQuality & remasterQuality() {
	static const int test = testLevel();
	static const bool cycle = std::getenv("ARX_TEST_QUALITY") && std::string_view(std::getenv("ARX_TEST_QUALITY")) == "cycle";
	if(cycle) {
		// Another level every two seconds, to test changes in a running game
		static const auto start = std::chrono::steady_clock::now();
		return levels[size_t((std::chrono::steady_clock::now() - start) / std::chrono::seconds(2)) % levels.size()];
	}
	int level = (test >= 0) ? test : config.video.remasterQuality;
	return levels[size_t(std::clamp(level, 0, int(levels.size()) - 1))];
}
