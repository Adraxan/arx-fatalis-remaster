/*
 * Arx remaster: frame time measurement for tests.
 *
 * ARX_TEST_FPS=seconds      measure for that long, log the result and quit
 * ARX_TEST_FPS_WARMUP=s     wait that long after the level appears (default 6)
 * ARX_TEST_FPS_SHOT=file    also save the last frame as a PPM picture
 *
 * Pictures of motion (all need ARX_TEST_FPS; the run ends after the last picture):
 * ARX_TEST_SEQ=prefix       after the warmup save prefix00.ppm, prefix01.ppm, ...
 * ARX_TEST_SEQ_N=n          number of pictures (default 12)
 * ARX_TEST_SEQ_STEP=f,r,y   move the camera forward/right (units) and turn (degrees) between pictures
 * ARX_TEST_SEQ_EVERY=s      seconds between pictures, 0 = every frame (default)
 *
 * Things to look at, the given seconds after the level appears, ahead of the camera:
 * ARX_TEST_BLOOD=s[,distance]        the game's blood spray, as from a hit
 * ARX_TEST_DROP=s[,distance,height]  a new shield falls from above eye level (never saved)
 *
 * This file is part of a modified version of Arx Libertatis and is distributed
 * under the same terms (GPLv3 or later with additional terms, see COPYING and LICENSE).
 */

#include "graphics/FpsTest.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "game/Camera.h"
#include "game/Entity.h"

#include "graphics/opengl/OpenGLUtil.h"
#include "graphics/particle/ParticleEffects.h"
#include "io/log/Logger.h"
#include "scene/Interactive.h"

namespace fpstest {

namespace {

using Clock = std::chrono::steady_clock;

constexpr size_t QueryFrames = 3;

struct State {
	float duration = 0.f;
	float warmup = 6.f;
	bool started = false;
	bool done = false;
	Clock::time_point launch = Clock::now(); // set while the program starts
	Clock::time_point first;
	Clock::time_point last;
	std::array<std::array<GLuint, 2>, QueryFrames> queries = { };
	std::array<bool, QueryFrames> pending = { };
	size_t slot = 0;
	std::vector<float> frames; // ms
	std::vector<float> gpu; // ms
	bool switches = false; // somebody asks for switchedOff()
	std::vector<std::vector<float>> phases; // GPU times between two switches
	int skip = 0; // frames after a switch that do not count
};

constexpr float SwitchEvery = 2.f; // seconds

State initialState() {
	State state;
	if(const char * value = std::getenv("ARX_TEST_FPS")) {
		state.duration = float(std::atof(value));
	}
	if(const char * value = std::getenv("ARX_TEST_FPS_WARMUP")) {
		state.warmup = float(std::atof(value));
	}
	return state;
}

State g_state = initialState();

float average(const std::vector<float> & values) {
	double sum = 0.0;
	for(float value : values) {
		sum += value;
	}
	return values.empty() ? 0.f : float(sum / double(values.size()));
}

float median(std::vector<float> values) {
	if(values.empty()) {
		return 0.f;
	}
	std::nth_element(values.begin(), values.begin() + values.size() / 2, values.end());
	return values[values.size() / 2];
}

//! Frames where the GPU rarely had to wait for a busy CPU
float lowTenth(std::vector<float> values) {
	if(values.empty()) {
		return 0.f;
	}
	std::nth_element(values.begin(), values.begin() + values.size() / 10, values.end());
	return values[values.size() / 10];
}

//! Average of the slowest hundredth of all frames
float slowest(std::vector<float> values) {
	std::sort(values.begin(), values.end(), [](float a, float b) { return a > b; });
	values.resize(std::min(values.size(), std::max(values.size() / 100, size_t(1))));
	return average(values);
}

//! Video memory in use on the whole card in MiB, -1 if the driver cannot tell (NVIDIA only)
int videoMemory() {
	if(!epoxy_has_gl_extension("GL_NVX_gpu_memory_info")) {
		return -1;
	}
	GLint total = 0, available = 0;
	glGetIntegerv(GL_GPU_MEMORY_INFO_TOTAL_AVAILABLE_MEMORY_NVX, &total);
	glGetIntegerv(GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX, &available);
	return (total - available) / 1024;
}

void savePicture(const char * file, const Vec2i & size) {
	std::vector<unsigned char> pixels(size_t(size.x) * size_t(size.y) * 3);
	glPushClientAttrib(GL_CLIENT_PIXEL_STORE_BIT);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, size.x, size.y, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
	glPopClientAttrib();
	if(std::FILE * out = std::fopen(file, "wb")) {
		std::fprintf(out, "P6\n%d %d\n255\n", size.x, size.y);
		size_t row = size_t(size.x) * 3;
		for(int y = size.y - 1; y >= 0; y--) {
			std::fwrite(pixels.data() + size_t(y) * row, 1, row, out);
		}
		std::fclose(out);
	}
}

//! Pictures of motion and events for them
struct Sequence {
	const char * prefix = std::getenv("ARX_TEST_SEQ");
	int count = 12;
	int index = 0;
	float every = 0.f;
	Vec3f step = Vec3f(0.f); //!< forward, right, yaw
	bool based = false;
	Vec3f base = Vec3f(0.f);
	Clock::time_point shot;
	float bloodAt = -1.f, bloodDistance = 220.f;
	float dropAt = -1.f, dropDistance = 250.f, dropHeight = 80.f;
};

Sequence initialSequence() {
	Sequence q;
	if(const char * value = std::getenv("ARX_TEST_SEQ_N")) {
		q.count = std::atoi(value);
	}
	if(const char * value = std::getenv("ARX_TEST_SEQ_EVERY")) {
		q.every = float(std::atof(value));
	}
	if(const char * value = std::getenv("ARX_TEST_SEQ_STEP")) {
		std::sscanf(value, "%f,%f,%f", &q.step.x, &q.step.y, &q.step.z);
	}
	if(const char * value = std::getenv("ARX_TEST_BLOOD")) {
		std::sscanf(value, "%f,%f", &q.bloodAt, &q.bloodDistance);
	}
	if(const char * value = std::getenv("ARX_TEST_DROP")) {
		std::sscanf(value, "%f,%f,%f", &q.dropAt, &q.dropDistance, &q.dropHeight);
	}
	return q;
}

Sequence g_sequence = initialSequence();

int switchPhase() {
	const float elapsed = std::chrono::duration<float>(Clock::now() - g_state.first).count() - g_state.warmup;
	return (g_state.started && elapsed > 0.f) ? int(elapsed / SwitchEvery) : 0;
}

/*!
 * What does the switched effect cost? Compares each time with it to the ones right before and after without it,
 * so changes of the clock speed and other programs cancel out.
 */
void reportSwitches() {
	std::vector<float> costs;
	for(size_t i = 1; i + 1 < g_state.phases.size(); i += 2) {
		if(g_state.phases[i - 1].size() > 20 && g_state.phases[i].size() > 20 && g_state.phases[i + 1].size() > 20) {
			costs.push_back(median(g_state.phases[i]) - 0.5f * (median(g_state.phases[i - 1]) + median(g_state.phases[i + 1])));
		}
	}
	if(!costs.empty()) {
		std::string all;
		for(float cost : costs) {
			char text[16];
			std::snprintf(text, sizeof(text), " %.2f", double(cost));
			all += text;
		}
		LogInfo << "Switched effect: median " << median(costs) << " ms of" << all;
	}
}

Vec3f aheadOf(float yaw) {
	return Vec3f(-std::sin(glm::radians(yaw)), 0.f, std::cos(glm::radians(yaw)));
}

void testEvents(float elapsed) {
	
	Sequence & q = g_sequence;
	if(!g_camera) {
		return;
	}
	Vec3f ahead = aheadOf(g_camera->angle.getYaw());
	
	if(q.bloodAt >= 0.f && elapsed >= q.bloodAt) {
		q.bloodAt = -1.f;
		Vec3f pos = g_camera->m_pos + ahead * q.bloodDistance + Vec3f(0.f, 40.f, 0.f);
		for(int i = -2; i <= 2; i++) {
			Vec3f p = pos + Vec3f(ahead.z, 0.f, -ahead.x) * float(i * 35);
			ARX_PARTICLES_Spawn_Blood2(p, 30.f, Color::red, nullptr);
			ARX_PARTICLES_Spawn_Splat(p, 30.f, Color::red);
		}
		LogInfo << "Test: blood";
	}
	
	if(q.dropAt >= 0.f && elapsed >= q.dropAt) {
		q.dropAt = -1.f;
		if(Entity * item = AddItem("graph/obj3d/interactive/items/armor/shield_metal/shield_metal")) {
			item->pos = item->initpos = g_camera->m_pos + ahead * q.dropDistance - Vec3f(0.f, q.dropHeight, 0.f);
			item->scriptload = 1; // never part of a save
			item->show = SHOW_FLAG_IN_SCENE;
			ARX_INTERACTIVE_ActivatePhysics(*item);
			LogInfo << "Test: dropped " << item->idString();
		}
	}
	
}

} // anonymous namespace

bool switchedOff() {
	g_state.switches = true;
	return switchPhase() % 2 == 0;
}

int sequenceIndex() {
	return g_sequence.index;
}

void moveCamera(Vec3f & pos, Anglef & angle) {
	
	Sequence & q = g_sequence;
	if(!q.prefix || !q.based) {
		return;
	}
	Vec3f ahead = aheadOf(angle.getYaw());
	Vec3f right = glm::cross(Vec3f(0.f, -1.f, 0.f), ahead);
	pos = q.base + (ahead * q.step.x + right * q.step.y) * float(q.index);
	angle.setYaw(angle.getYaw() + q.step.z * float(q.index));
	
}

void beginFrame() {
	
	State & s = g_state;
	if(s.duration <= 0.f || s.done) {
		return;
	}
	
	if(!s.queries[0][0]) {
		for(auto & pair : s.queries) {
			glGenQueries(2, pair.data());
		}
	}
	
	if(s.started) {
		testEvents(std::chrono::duration<float>(Clock::now() - s.first).count());
	}
	
	// Waiting for the oldest frame also keeps the CPU from running far ahead of the GPU,
	// like waiting for the screen would without vsync
	if(s.pending[s.slot]) {
		GLuint64 start = 0, end = 0;
		glGetQueryObjectui64v(s.queries[s.slot][0], GL_QUERY_RESULT, &start);
		glGetQueryObjectui64v(s.queries[s.slot][1], GL_QUERY_RESULT, &end);
		s.pending[s.slot] = false;
		if(s.started && std::chrono::duration<float>(Clock::now() - s.first).count() > s.warmup) {
			s.gpu.push_back(float(double(end - start) * 1e-6));
			if(s.switches) {
				const size_t phase = size_t(switchPhase());
				if(s.phases.size() <= phase) {
					s.phases.resize(phase + 1);
					s.skip = 12;
				}
				if(s.skip > 0) {
					s.skip--;
				} else {
					s.phases[phase].push_back(s.gpu.back());
				}
			}
		}
	}
	
	glQueryCounter(s.queries[s.slot][0], GL_TIMESTAMP);
	
}

bool endFrame(const Vec2i & size) {
	
	State & s = g_state;
	if(s.duration <= 0.f || s.done) {
		return false;
	}
	
	glQueryCounter(s.queries[s.slot][1], GL_TIMESTAMP);
	s.pending[s.slot] = true;
	s.slot = (s.slot + 1) % QueryFrames;
	
	Clock::time_point now = Clock::now();
	if(!s.started) {
		s.started = true;
		s.first = s.last = now;
		return false;
	}
	float frame = std::chrono::duration<float, std::milli>(now - s.last).count();
	s.last = now;
	float elapsed = std::chrono::duration<float>(now - s.first).count();
	if(elapsed <= s.warmup) {
		return false;
	}
	s.frames.push_back(frame);
	Sequence & q = g_sequence;
	if(q.prefix) {
		if(!q.based) {
			// The next frame is the first one of the sequence
			q.based = true;
			q.base = g_camera->m_pos;
			return false;
		}
		if(q.index > 0 && std::chrono::duration<float>(now - q.shot).count() < q.every) {
			return false;
		}
		char number[16];
		std::snprintf(number, sizeof(number), "%02d.ppm", q.index);
		savePicture((std::string(q.prefix) + number).c_str(), size);
		q.shot = now;
		if(++q.index < q.count) {
			return false;
		}
	} else if(elapsed < s.warmup + s.duration) {
		return false;
	}
	
	s.done = true;
	if(const char * file = std::getenv("ARX_TEST_FPS_SHOT")) {
		savePicture(file, size);
	}
	float avg = average(s.frames);
	char text[256];
	std::snprintf(text, sizeof(text),
	              "size=%dx%d frames=%zu frame_avg=%.2f frame_low1=%.2f fps=%.1f gpu_p10=%.2f gpu_med=%.2f gpu_avg=%.2f gpu_low1=%.2f start_s=%.1f vram_mib=%d",
	              size.x, size.y, s.frames.size(), avg, slowest(s.frames), avg > 0.f ? 1000.f / avg : 0.f,
	              lowTenth(s.gpu), median(s.gpu), average(s.gpu), slowest(s.gpu),
	              std::chrono::duration<double>(s.first - s.launch).count(), videoMemory());
	LogInfo << "FPS result: " << text;
	reportSwitches();
	return true;
}

} // namespace fpstest
