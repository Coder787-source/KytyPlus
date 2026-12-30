#include "common/stringUtils.h"
#include "common/textureSparseResidency.h"
#include "common/u59Preset.h"
#include "graphics/shader/recompiler/CodegenOptions.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#define KYTY_TEST_PID _getpid()
#else
#include <unistd.h>
#define KYTY_TEST_PID getpid()
#endif

namespace {

using namespace Common::U59Preset;

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "U59PresetTests: failed: %s\n", message);
		std::abort();
	}
}

bool Contains(const std::string& text, const std::string& part) {
	return text.find(part) != std::string::npos;
}

struct FakeEnv {
	std::map<std::string, std::string> values;

	[[nodiscard]] EnvLookup Lookup() const {
		return [this](const char* name) -> const char* {
			const auto it = values.find(name);
			return it == values.end() ? nullptr : it->second.c_str();
		};
	}
};

FakeEnv EnvFrom(const std::vector<Entry>& entries) {
	FakeEnv env;
	for (const auto& entry: entries) {
		env.values[entry.key] = entry.value;
	}
	return env;
}

void WriteFile(const std::filesystem::path& path, const std::string& text) {
	std::ofstream file(path, std::ios::binary | std::ios::trunc);
	file << text;
	Check(static_cast<bool>(file), "the test can write its preset file");
}

void TestParse() {
	std::vector<Entry> entries;
	std::string        error;
	Check(Parse(R"({"KYTY_A": "1", "TRACY_B": ""})", entries, error) && entries.size() == 2,
	      "KYTY_ and TRACY_ string values parse");
	Check(Parse("{}", entries, error) && entries.empty(), "an empty object is a valid preset");
	Check(!Parse("{\"KYTY_A\": \"1\"", entries, error) && entries.empty() && !error.empty(),
	      "truncated JSON is invalid");
	Check(!Parse(R"(["KYTY_A"])", entries, error), "an array is not a preset");
	// Issue #85: keys added by hand with a comma after the last one.
	Check(Parse("{\n  \"KYTY_A\": \"1\",\n  \"KYTY_B\": \"2\",\n}\n", entries, error) &&
	          entries.size() == 2 && entries[1].key == "KYTY_B",
	      "a trailing comma after the last key is accepted");
	Check(Parse("{\n  // added by me\n  \"KYTY_A\": \"1\"\n}", entries, error) && entries.size() == 1,
	      "a // comment line is accepted");
	Check(!Parse("{\n  \"KYTY_A\": \"1\"\n  \"KYTY_B\": \"2\"\n}", entries, error) &&
	          entries.empty() && Contains(error, "line 3"),
	      "a missing comma is rejected and its line is named");
	Check(!Parse(R"({"KYTY_A": "1", "PATH": "x"})", entries, error) && entries.empty() &&
	          Contains(error, "PATH"),
	      "a key outside KYTY_/TRACY_ rejects the whole file and is named");
	Check(!Parse(R"({"KYTY_A": 1})", entries, error) && Contains(error, "KYTY_A"),
	      "a non-string value rejects the file and is named");
}

void TestLoad() {
	const auto root = std::filesystem::temp_directory_path() /
	                  ("kyty_u59_preset_tests_" + std::to_string(KYTY_TEST_PID));
	std::error_code ec;
	std::filesystem::remove_all(root, ec);
	const auto first  = root / "launcher";
	const auto second = root;
	std::filesystem::create_directories(first, ec);
	Check(!ec, "the test can create its directories");

	auto missing = Load({first, second});
	Check(missing.status == Status::Missing && missing.searched.size() == 2 && missing.path.empty(),
	      "no file: Missing, both directories searched");
	const auto missing_text = Describe(missing);
	Check(Contains(missing_text, "u59-preset.json was not found") &&
	          Contains(missing_text, Common::PathToString(first)) &&
	          Contains(missing_text, Common::PathToString(second)),
	      "the Missing message names every directory searched");

	WriteFile(second / FileName, R"({"KYTY_CP_SEQ": "1"})");
	auto parent = Load({first, second});
	Check(parent.status == Status::Loaded && parent.entries.size() == 1 &&
	          parent.entries[0].key == "KYTY_CP_SEQ" && parent.path == second / FileName,
	      "the file one folder up is found when the first folder has none");
	Check(Describe(parent).empty(), "a loaded preset needs no message");

	WriteFile(first / FileName, R"({"KYTY_CP_SEQ": 1})");
	auto invalid = Load({first, second});
	Check(invalid.status == Status::Invalid && invalid.entries.empty() &&
	          invalid.path == first / FileName,
	      "the first folder's file decides, even when it is invalid");
	const auto invalid_text = Describe(invalid);
	Check(Contains(invalid_text, "not valid") && Contains(invalid_text, "KYTY_CP_SEQ") &&
	          Contains(invalid_text, Common::PathToString(first / FileName)),
	      "the Invalid message names the file and the reason");

	std::filesystem::remove_all(root, ec);
}

// u59-preset.<TITLE_ID>.json: found like the bundled preset, only for a well-formed title id.
void TestLoadTitle() {
	const auto root = std::filesystem::temp_directory_path() /
	                  ("kyty_u59_title_preset_tests_" + std::to_string(KYTY_TEST_PID));
	std::error_code ec;
	std::filesystem::remove_all(root, ec);
	const auto first  = root / "launcher";
	const auto second = root;
	std::filesystem::create_directories(first, ec);
	Check(!ec, "the test can create its directories");

	Check(TitleFileName("PPSA01417") == "u59-preset.PPSA01417.json", "the title file name");
	Check(LoadTitle({first, second}, "PPSA01417").status == Status::Missing,
	      "no title file: Missing");
	WriteFile(second / "u59-preset.PPSA01417.json", R"({"KYTY_DRAW_RUN": "0"})");
	const auto title = LoadTitle({first, second}, "PPSA01417");
	Check(title.status == Status::Loaded && title.entries.size() == 1 &&
	          title.entries[0].key == "KYTY_DRAW_RUN" && title.entries[0].value == "0" &&
	          title.path == second / "u59-preset.PPSA01417.json",
	      "the title file one folder up is found");
	Check(LoadTitle({first, second}, "PPSA21567").status == Status::Missing,
	      "another title does not take this title's file");
	// The title presets this repository ships parse.
	for (const char* id: {"PPSA01340", "PPSA01341", "PPSA01342", "PPSA01417", "PPSA01474", "PPSA03671", "PPSA08705"}) {
		const auto shipped = LoadTitle({std::filesystem::path(KYTY_U59_PRESET_DIR)}, id);
		Check(shipped.status == Status::Loaded && !shipped.entries.empty(),
		      "every shipped tools/u59-preset.<TITLE_ID>.json loads");
	}
	for (const char* bad: {"", "PPSA0141", "../PPSA0141", "ppsa01417", "PPSA01417x"}) {
		Check(LoadTitle({first, second}, bad).status == Status::Missing,
		      "a malformed title id loads nothing");
	}
	std::filesystem::remove_all(root, ec);
}

void TestWolverinePreset() {
	const auto root = std::filesystem::temp_directory_path() /
	                  ("kyty_wolverine_preset_tests_" + std::to_string(KYTY_TEST_PID));
	const auto source = std::filesystem::path(KYTY_U59_PRESET_DIR);
	std::error_code ec;
	std::filesystem::remove_all(root, ec);
	const auto unset = [](const std::string&) { return false; };
	for (const auto& exe: {root / "flat", root / "KytyPlus.app" / "Contents" / "MacOS"}) {
		const auto dir = exe.filename() == "flat" ? exe / "presets" : exe.parent_path() / "Resources" / "presets";
		std::filesystem::create_directories(exe, ec);
		Check(!ec, "executable test path");
		std::filesystem::create_directories(dir, ec);
		Check(!ec, "packaged preset path");
		std::filesystem::copy_file(source / "u59-preset.PPSA03671.json", dir / "u59-preset.PPSA03671.json", ec);
		Check(!ec, "install Wolverine preset");
		const auto wolverine = LoadGamePreset(exe, "PPSA03671", unset);
		const auto wolverine_env = EnvFrom(wolverine.entries);
		Check(wolverine.status == Status::Loaded &&
		          wolverine_env.values.at("KYTY_AMPR_ASYNC") == "1" &&
		          wolverine_env.values.at("KYTY_BACK_ADDRESS_BASES") == "1" &&
		          !wolverine_env.values.contains("KYTY_SMALL_CPU_RULE"),
		      "Wolverine enables async AMPR and address backing without importing Astro defaults");
		const auto explicit_ampr = LoadGamePreset(exe, "PPSA03671", [](const std::string& key) {
			return key == "KYTY_AMPR_ASYNC";
		});
		Check(!EnvFrom(explicit_ampr.entries).values.contains("KYTY_AMPR_ASYNC"),
		      "explicit AMPR setting takes priority");
		const auto indirect_gpu = wolverine_env.values.find("KYTY_INDIRECT_THREADS_GPU");
		Check(indirect_gpu != wolverine_env.values.end() && indirect_gpu->second == "1",
		      "Wolverine converts GPU-written indirect thread counts on the GPU");
		const auto explicit_indirect = LoadGamePreset(exe, "PPSA03671", [](const std::string& key) {
			return key == "KYTY_INDIRECT_THREADS_GPU";
		});
		Check(!EnvFrom(explicit_indirect.entries).values.contains("KYTY_INDIRECT_THREADS_GPU"),
		      "explicit indirect thread counts setting takes priority");
		Check(LoadGamePreset(exe, "PPSA01342", unset).status == Status::Missing, "unrelated title");
	}
	std::filesystem::remove_all(root, ec);
	std::puts("U59PresetTests: Wolverine preset passed");
}

void TestAsyncStreamingPreset(const char* title_id) {
	const auto root = std::filesystem::temp_directory_path() /
	                  ("kyty_ampr_preset_tests_" + std::to_string(KYTY_TEST_PID));
	const auto source = std::filesystem::path(KYTY_U59_PRESET_DIR);
	const auto unset = [](const std::string&) { return false; };
	std::error_code ec;
	std::filesystem::remove_all(root, ec);
	for (const auto& exe: {root / "flat", root / "KytyPlus.app" / "Contents" / "MacOS"}) {
		const auto dir = exe.filename() == "flat" ? exe / "presets"
		                                               : exe.parent_path() / "Resources" / "presets";
		std::filesystem::create_directories(exe, ec);
		Check(!ec, "executable test path");
		std::filesystem::create_directories(dir, ec);
		Check(!ec, "packaged async streaming preset path");
		const auto file = TitleFileName(title_id);
		std::filesystem::copy_file(source / file, dir / file, ec);
		Check(!ec, "install async streaming preset");
		const auto gta = LoadGamePreset(exe, title_id, unset);
		const auto env = EnvFrom(gta.entries);
		const bool is_first_light = std::string_view(title_id) == "PPSA11386";
		Check(gta.status == Status::Loaded && env.values.size() == (is_first_light ? 16u : 4u) &&
		          env.values.at("KYTY_AMPR_ASYNC") == "1",
		      "the title enables deferred AMPR in both package layouts");
		if (!is_first_light) {
			Check(env.values.at("KYTY_AMM_APR_ORDER") == "1",
			      "GTA VI orders overlapping APR and AMM submissions in both package layouts");
			const auto override_order = LoadGamePreset(exe, title_id, [](const std::string& key) {
				return key == "KYTY_AMM_APR_ORDER";
			});
			Check(!EnvFrom(override_order.entries).values.contains("KYTY_AMM_APR_ORDER"),
			      "GTA VI preserves the explicit streaming order override");
			Check(env.values.at("KYTY_AMM_AUTO_ZERO") == "1",
			      "GTA VI clears recycled automatic AMM backing when it is mapped");
			const auto override_zero = LoadGamePreset(exe, title_id, [](const std::string& key) {
				return key == "KYTY_AMM_AUTO_ZERO";
			});
			Check(!EnvFrom(override_zero.entries).values.contains("KYTY_AMM_AUTO_ZERO"),
			      "GTA VI preserves the explicit AMM auto-zero override");
			// Diagnostic only (issue #38): the four slot addresses read by the faulting loop in all 12
			// captures (two mapping bases, two slots each). Logs APR copies, maps and the source file.
			Check(env.values.at("KYTY_WATCH_RANGE") ==
			          "0xe01685c0d8:8,0xe016720418:8,0xe01785c0d8:8,0xe017720418:8",
			      "GTA VI watches the issue #38 fault slots");
		}
		if (is_first_light) {
			// v8.8: 25083 of 25088 DCC decisions drained the GPU (images over the metadata), ~10 ms each.
			Check(env.values.at("KYTY_DCC_GPU_WIDE") == "3", "First Light decides aliased DCC keys on the GPU");
			// v8.9: 188,251 native image creates, 2 pool hits (usage always above the pool's mark).
			Check(env.values.at("KYTY_NATIVE_IMAGE_POOL_FLOOR_MB") == "512",
			      "First Light keeps recycling its transient targets under memory pressure");
			// First Light's story load skips runtime-descriptor shaders on v8.1.
			// Use the real sampled-image path on supported devices.
			Check(env.values.at("KYTY_BINDLESS") == "1" &&
			          env.values.at("KYTY_RUNTIME_IMAGES") == "1",
			      "First Light enables runtime sampled-image descriptors");
			const auto override_renderer = LoadGamePreset(exe, title_id, [](const std::string& key) {
				return key == "KYTY_BINDLESS" || key == "KYTY_RUNTIME_IMAGES";
			});
			const auto override_env = EnvFrom(override_renderer.entries);
			Check(override_env.values.size() == 14 && override_env.values.contains("KYTY_AMPR_ASYNC") &&
			          override_env.values.contains("KYTY_CFG_CLONE_REGIONS") &&
			          override_env.values.contains("KYTY_CFG_CLONE_EXITS"),
			      "First Light preserves explicit renderer overrides");
			// v8.2 log: compute shader 0xe817a640edfde0d8 failed structurization (a selection
			// region entered from outside) and became a 1.8M-word dispatcher that the driver
			// did not finish building. Retry that structurization with a private region copy.
			Check(env.values.at("KYTY_CFG_CLONE_REGIONS") == "1",
			      "First Light retries structurization with private region copies");
			const auto override_clone = LoadGamePreset(exe, title_id, [](const std::string& key) {
				return key == "KYTY_CFG_CLONE_REGIONS";
			});
			Check(!EnvFrom(override_clone.entries).values.contains("KYTY_CFG_CLONE_REGIONS"),
			      "First Light preserves the explicit region cloning setting");
			// v8.3 retest log: nine pixel shaders still became dispatcher loops because a conditional
			// had no structured merge (a shared discard tail entered from several places, the 723- and
			// 820-block ones with 48 loops each). Wolverine uses the same retry for that shape.
			Check(env.values.at("KYTY_CFG_CLONE_EXITS") == "1",
			      "First Light retries structurization with copies of shared exit blocks");
			const auto override_exits = LoadGamePreset(exe, title_id, [](const std::string& key) {
				return key == "KYTY_CFG_CLONE_EXITS";
			});
			Check(!EnvFrom(override_exits.entries).values.contains("KYTY_CFG_CLONE_EXITS"),
			      "First Light preserves the explicit exit cloning setting");
			// 007 run on a Radeon 780M (v8.6 source): with the translated-program cache off, the 24,260-
			// instruction compute shader 0xe817a640edfde0d8 and others were translated again on every
			// launch (draw/dispatch blocked 6 to 10 s each, hang watchdog at 5 s); with it on, the second
			// launch loaded 214 sources in 21 ms and had no compile waits.
			Check(env.values.at("KYTY_PROGRAM_CACHE") == "1",
			      "First Light keeps translated programs between launches");
			const auto override_cache = LoadGamePreset(exe, title_id, [](const std::string& key) {
				return key == "KYTY_PROGRAM_CACHE";
			});
			Check(!EnvFrom(override_cache.entries).values.contains("KYTY_PROGRAM_CACHE"),
			      "First Light preserves the explicit program cache setting");
		}
		const auto explicit_ampr = LoadGamePreset(exe, title_id, [](const std::string& key) {
			return key == "KYTY_AMPR_ASYNC";
		});
		Check(!EnvFrom(explicit_ampr.entries).values.contains("KYTY_AMPR_ASYNC"),
		      "The title preserves an explicit AMPR setting");
		Check(LoadGamePreset(exe, "PPSA38501", unset).status == Status::Missing,
		      "unrelated title does not receive the async streaming preset");
	}
	std::filesystem::remove_all(root, ec);
	std::printf("U59PresetTests: %s AMPR preset passed\n", title_id);
}

void TestWwePreset() {
	const auto root = std::filesystem::temp_directory_path() /
	                  ("kyty_wwe_preset_tests_" + std::to_string(KYTY_TEST_PID));
	const auto source = std::filesystem::path(KYTY_U59_PRESET_DIR);
	const auto unset = [](const std::string&) { return false; };
	std::error_code ec;
	std::filesystem::remove_all(root, ec);
	for (const auto& exe: {root / "flat", root / "KytyPlus.app" / "Contents" / "MacOS"}) {
		const auto dir = exe.filename() == "flat" ? exe / "presets"
		                                               : exe.parent_path() / "Resources" / "presets";
		std::filesystem::create_directories(exe, ec);
		Check(!ec, "WWE executable path");
		std::filesystem::create_directories(dir, ec);
		Check(!ec, "WWE packaged preset path");
		const auto file = TitleFileName("PPSA34299");
		std::filesystem::copy_file(source / file, dir / file, ec);
		Check(!ec, "install WWE preset");
		const auto preset = LoadGamePreset(exe, "PPSA34299", unset);
		const auto env = EnvFrom(preset.entries);
		Check(preset.status == Status::Loaded && env.values.size() == 19 &&
		          env.values.at("KYTY_PASS_DUMP_AUTO") == "130,20,10" &&
		          env.values.at("KYTY_PASS_DUMP_SKIP_PS") == "947ce5267a9c1768" &&
		          env.values.at("KYTY_DISPATCH_PEEK") == "b7@206160+64,b7@404160+64,b3+64,b6+64" &&
		          env.values.at("KYTY_INDIRECT_VERTEX_BASE") == "1" &&
		          env.values.at("KYTY_INDIRECT_FIRST_INDEX") == "1" &&
		          env.values.at("KYTY_FRAME_TRACE_AUTO") == "15,60:3000" &&
		          env.values.at("KYTY_BINDLESS") == "1" &&
		          env.values.at("KYTY_RUNTIME_IMAGES") == "1" &&
		          env.values.at("KYTY_BINDLESS_RETRY_LATE_DIRECT_VIEW") == "1" &&
		          env.values.at("KYTY_BINDLESS_SAMPLERS") == "1" &&
		          env.values.at("KYTY_SRT_UNRESOLVED_ALL") == "1" &&
					  env.values.at("KYTY_BINDLESS_REQ_LOG") == "256" &&
					  env.values.at("KYTY_BINDLESS_INCOMPATIBLE_LOG") == "64" &&
					  env.values.at("KYTY_BINDLESS_KEY_LOG") == "1",
		      "WWE enables runtime descriptor paths and bounded direct texture retries");
		const auto explicit_runtime = LoadGamePreset(exe, "PPSA34299", [](const std::string& key) {
			return key == "KYTY_RUNTIME_IMAGES" || key == "KYTY_BINDLESS_RETRY_LATE_DIRECT_VIEW";
		});
		const auto overridden = EnvFrom(explicit_runtime.entries);
		Check(!overridden.values.contains("KYTY_RUNTIME_IMAGES") && !overridden.values.contains("KYTY_BINDLESS_RETRY_LATE_DIRECT_VIEW"),
		      "WWE preserves an explicit runtime-image setting");
		Check(LoadGamePreset(exe, "PPSA34300", unset).status == Status::Missing,
		      "unrelated titles do not receive the WWE preset");
	}
	std::filesystem::remove_all(root, ec);
	std::puts("U59PresetTests: WWE runtime descriptor preset passed");
}

// v8.5 shipped the Undisputed preset in presets/, but LoadGamePreset only searched presets/ for a
// fixed list of title ids that did not include PPSA21915, so the emulator never applied it (the
// v8.5 log has no "Per-title preset applied" line and the dispatcher cap stayed at 4096).
void TestUndisputedPreset() {
	const auto root = std::filesystem::temp_directory_path() /
	                  ("kyty_undisputed_tests_" + std::to_string(KYTY_TEST_PID));
	const auto source = std::filesystem::path(KYTY_U59_PRESET_DIR);
	const auto unset = [](const std::string&) { return false; };
	std::error_code ec;
	std::filesystem::remove_all(root, ec);
	for (const auto& exe: {root / "flat", root / "KytyPlus.app" / "Contents" / "MacOS"}) {
		const auto dir = exe.filename() == "flat" ? exe / "presets"
		                                               : exe.parent_path() / "Resources" / "presets";
		std::filesystem::create_directories(exe, ec);
		Check(!ec, "Undisputed executable path");
		std::filesystem::create_directories(dir, ec);
		Check(!ec, "Undisputed packaged preset path");
		const auto file = TitleFileName("PPSA21915");
		std::filesystem::copy_file(source / file, dir / file, ec);
		Check(!ec, "install Undisputed preset");
		const auto preset = LoadGamePreset(exe, "PPSA21915", unset);
		const auto env = EnvFrom(preset.entries);
		Check(preset.status == Status::Loaded && env.values.size() == 6 &&
		          env.values.at("KYTY_PASS_DUMP_AUTO") == "90,30,10" &&
		          env.values.at("KYTY_PASS_DUMP_INPUTS") == "1" &&
		          env.values.at("KYTY_DISPATCHER_CAP") == "262144" &&
		          env.values.at("KYTY_SKIP_EMPTY_INDIRECT") == "0",
		      "Undisputed is loaded from the packaged presets folder with the raised dispatcher cap "
		      "and no empty-indirect skipping");
		// v8.5 log: 72% of the fight's indirect dispatches were skipped as empty (none in the
		// tutorial that rendered), and only HUD pixels reach the screen.
		const auto explicit_skip = LoadGamePreset(exe, "PPSA21915", [](const std::string& key) {
			return key == "KYTY_SKIP_EMPTY_INDIRECT";
		});
		Check(!EnvFrom(explicit_skip.entries).values.contains("KYTY_SKIP_EMPTY_INDIRECT"),
		      "Undisputed preserves an explicit empty-indirect setting");
		const auto explicit_cap = LoadGamePreset(exe, "PPSA21915", [](const std::string& key) {
			return key == "KYTY_DISPATCHER_CAP";
		});
		Check(!EnvFrom(explicit_cap.entries).values.contains("KYTY_DISPATCHER_CAP"),
		      "Undisputed preserves an explicit dispatcher cap");
		Check(LoadGamePreset(exe, "PPSA21916", unset).status == Status::Missing,
		      "unrelated titles do not receive the Undisputed preset");
		// Issue #37: v8.8 shipped San Andreas's file, but a fixed title list kept it from loading.
		// Every per-title file loads from presets/ (Astro's need their shared file; tested below).
		uint32_t shipped = 0;
		for (const auto& item: std::filesystem::directory_iterator(source, ec)) {
			const auto name = item.path().filename().string();
			if (name.size() != 25 || name.rfind("u59-preset.PPSA", 0) != 0) continue;
			const auto id = name.substr(11, 9);
			if (id == "PPSA01325" || id == "PPSA21564" || id == "PPSA21567") continue;
			std::filesystem::copy_file(item.path(), dir / name, std::filesystem::copy_options::overwrite_existing, ec);
			Check(!ec, "install a shipped preset");
			const auto any = LoadGamePreset(exe, id, unset);
			Check(any.status == Status::Loaded && !any.entries.empty(), "every shipped title preset loads");
			shipped++;
		}
		Check(shipped >= 10, "the shipped title presets were found");
	}
	std::filesystem::remove_all(root, ec);
	std::puts("U59PresetTests: Undisputed dispatcher cap preset passed");
}

void TestDwoAndHalloweenPresets() {
	const auto root = std::filesystem::temp_directory_path() /
	                  ("kyty_dwo_halloween_tests_" + std::to_string(KYTY_TEST_PID));
	const auto source = std::filesystem::path(KYTY_U59_PRESET_DIR);
	const auto unset = [](const std::string&) { return false; };
	std::error_code ec;
	std::filesystem::remove_all(root, ec);
	for (const auto& exe: {root / "flat", root / "KytyPlus.app" / "Contents" / "MacOS"}) {
		const auto dir = exe.filename() == "flat" ? exe / "presets"
		                                               : exe.parent_path() / "Resources" / "presets";
		std::filesystem::create_directories(exe, ec);
		Check(!ec, "executable path");
		std::filesystem::create_directories(dir, ec);
		Check(!ec, "packaged preset path");
		for (const auto* id : {"PPSA15972", "PPSA29340"}) {
			const auto file = TitleFileName(id);
			std::filesystem::copy_file(source / file, dir / file, ec);
			Check(!ec, "install title preset");
		}
		// Every slow Dynasty Warriors log (v7.5 to v8.6) shows the guest GPU-finish wait at 2.0 s and one
		// "CP frame fence: queue 0 waited over 2 s" line; the November KytyPS5 build without the fence runs
		// the same scene at 25 to 49 FPS. KYTY_FRAME_FENCE=0 removes the 2 s hold per frame.
		const auto dwo = LoadGamePreset(exe, "PPSA15972", unset);
		const auto dwo_env = EnvFrom(dwo.entries);
		Check(dwo.status == Status::Loaded && dwo_env.values.size() == 8 &&
		          // v8.7: single compute pipelines blocked every dispatch for 10 to 28 s on NVIDIA.
		          dwo_env.values.at("KYTY_PIPELINE_FAST_FIRST_COMPUTE") == "nvidia" &&
		          dwo_env.values.at("KYTY_PIPELINE_PREFETCH") == "1" &&
		          dwo_env.values.at("KYTY_PIPELINE_PREFETCH_THREADS") == "4" &&
		          dwo_env.values.at("KYTY_PIPELINE_PREFETCH_PROGRAMS") == "1" &&
          dwo_env.values.at("KYTY_PIPELINE_SKIP") == "1" &&
          dwo_env.values.at("KYTY_PIPELINE_SKIP_THREADS") == "4" &&
          dwo_env.values.at("KYTY_PIPELINE_SKIP_ORDER") == "1" &&
		          dwo_env.values.at("KYTY_FRAME_FENCE") == "0",
		      "DWO cold pipeline prefetch settings");
		const auto halloween = LoadGamePreset(exe, "PPSA29340", unset);
		const auto halloween_env = EnvFrom(halloween.entries);
		Check(halloween.status == Status::Loaded && halloween_env.values.size() == 11 &&
		          // v8.8: CS 0xca9f6fd3f7ed97f9 alone compiled for about 16 s with every queue waiting.
		          halloween_env.values.at("KYTY_PIPELINE_FAST_FIRST_COMPUTE") == "nvidia" &&
		          // v8.7: CS 0x226267e2cc1a4aa2 (one function call) was skipped at the menu transition.
		          halloween_env.values.at("KYTY_SHADER_CALLS") == "1" &&
		          halloween_env.values.at("KYTY_SHADER_CALLS_ASYNC") == "0" &&
		          halloween_env.values.at("KYTY_CALL_TRACE_MEMORY") == "1" &&
		          halloween_env.values.at("KYTY_LABEL_MODE") == "split",
		      "Halloween uses completion-visible labels and command-processor overlay");
		// Five Halloween logs (v7.8 to 37307df) show CS 0x0fecd0aa38db25a6 failing structurization
		// (a selection region entered from outside) and every one ends in the same menu stall.
		Check(halloween_env.values.at("KYTY_CFG_CLONE_REGIONS") == "1",
		      "Halloween retries structurization with private region copies");
		// v8.9: the story's loading screen keeps flipping while its main thread never returns from the
		// level load, so the watchdog reports every thread's stack every 30 s.
		Check(halloween_env.values.at("KYTY_HANG_TRACE") == "1" &&
		          halloween_env.values.at("KYTY_HANG_TRACE_IMPORTS") == "0" &&
		          halloween_env.values.at("KYTY_HANG_WATCHDOG_TRIGGER") == "periodic" &&
		          halloween_env.values.at("KYTY_HANG_WATCHDOG_MS") == "30000" &&
		          halloween_env.values.at("KYTY_HANG_WATCHDOG_REPORTS") == "16",
		      "Halloween records the threads behind its endless loading screen");
		// v9.0 decided DCC on the GPU for this title (KYTY_DCC_GPU_WIDE=3, with fault-ahead limits):
		// the house behind the menu no longer rendered and the story office never loaded (issue #35).
		Check(!halloween_env.values.contains("KYTY_DCC_GPU_WIDE") &&
		          !halloween_env.values.contains("KYTY_FAULT_AHEAD_SEQUENTIAL") &&
		          !halloween_env.values.contains("KYTY_FAULT_AHEAD_ADAPT"),
		      "Halloween keeps the v8.9 DCC and speculative page settings");
		const auto explicit_clone = LoadGamePreset(exe, "PPSA29340", [](const std::string& key) {
			return key == "KYTY_CFG_CLONE_REGIONS";
		});
		Check(!EnvFrom(explicit_clone.entries).values.contains("KYTY_CFG_CLONE_REGIONS") &&
		          EnvFrom(explicit_clone.entries).values.contains("KYTY_LABEL_MODE"),
		      "Halloween preserves an explicit region cloning setting");
		const auto explicit_label = LoadGamePreset(exe, "PPSA29340", [](const std::string& key) {
			return key == "KYTY_LABEL_MODE";
		});
		Check(!EnvFrom(explicit_label.entries).values.contains("KYTY_LABEL_MODE"),
		      "Halloween preserves an explicit label mode");
		Check(LoadGamePreset(exe, "PPSA15973", unset).status == Status::Missing,
		      "unrelated game does not use the DWO preset");
	}
	std::filesystem::remove_all(root, ec);
	std::puts("U59PresetTests: DWO and Halloween presets passed");
}

void TestAstroPresets() {
	const auto root = std::filesystem::temp_directory_path() /
	                  ("kyty_astro_tests_" + std::to_string(KYTY_TEST_PID));
	const auto source = std::filesystem::path(KYTY_U59_PRESET_DIR);
	std::error_code ec;
	std::filesystem::remove_all(root, ec);
	const auto unset = [](const std::string&) { return false; };
	for (const auto& exe: {root / "flat", root / "KytyPlus.app" / "Contents" / "MacOS"}) {
		const auto dir = exe.filename() == "flat" ? exe / "presets" : exe.parent_path() / "Resources" / "presets";
		std::filesystem::create_directories(exe, ec);
		Check(!ec, "executable test path");
		std::filesystem::create_directories(dir, ec);
		Check(!ec, "packaged preset test path");
		for (const char* name: {"astro-performance.json", "u59-preset.PPSA21564.json",
		                        "u59-preset.PPSA21567.json", "u59-preset.PPSA01325.json"}) {
			std::filesystem::copy_file(source / name, dir / name, ec);
			Check(!ec, "install Astro preset");
		}
		for (std::string_view id: {"PPSA21564", "PPSA21567", "PPSA01325"}) {
			const auto result = LoadGamePreset(exe, id, unset);
			auto env = EnvFrom(result.entries);
			Check(result.status == Status::Loaded && StartupWarnings(env.Lookup()).empty(),
			      "both layouts load the full set of Astro performance markers");
			Check(env.values["KYTY_SUBMISSION_MODE"] == "queued" &&
			          env.values["KYTY_SUBMISSION_COALESCE"] == "1" &&
			          env.values["KYTY_SMALL_CPU_RULE"] == "1" &&
			          (!env.values.contains("KYTY_PIPELINE_SKIP") || env.values["KYTY_PIPELINE_SKIP"] == "0"),
                      "ordered submission without draw skipping");
			if (id != "PPSA01325") {
				Check(env.values["KYTY_FAULT_AHEAD_ADAPT"] == (id == "PPSA21564" ? "64" : "auto"),
                      "title-specific fault window");
			}
			const auto custom = LoadGamePreset(exe, id, [](const std::string& key) {
				return key == "KYTY_CP_RECORDER" || key == "KYTY_SMALL_CPU_RULE";
			});
			const auto filtered = EnvFrom(custom.entries);
			Check(!filtered.values.contains("KYTY_CP_RECORDER") &&
			          !filtered.values.contains("KYTY_SMALL_CPU_RULE"), "explicit settings retained");
		}
		Check(LoadGamePreset(exe, "PPSA01342", unset).status == Status::Missing, "unrelated title");
		WriteFile(exe / TitleFileName("PPSA21567"), R"({"KYTY_CP_RECORDER":"0"})");
		const auto local = LoadGamePreset(exe, "PPSA21567", unset);
		Check(local.entries.size() == 1 && local.entries.front().value == "0", "local preset wins");
		WriteFile(exe / TitleFileName("PPSA21567"), "{");
		Check(LoadGamePreset(exe, "PPSA21567", unset).status == Status::Invalid, "invalid override fails closed");
	}
	std::filesystem::remove_all(root, ec);
}

// The emulator's own load of the title preset when the launcher did not apply it.
// The launcher puts u59-preset.json into the environment first: its values must not hide a title's
// own file in presets/, and a value somebody chose must still win.
void TestBundledValuesDoNotHidePresets() {
	const auto root = std::filesystem::temp_directory_path() /
	                  ("kyty_bundled_preset_tests_" + std::to_string(KYTY_TEST_PID));
	std::error_code ec;
	std::filesystem::remove_all(root, ec);
	const auto exe = root / "emulator";
	std::filesystem::create_directories(exe / "presets", ec);
	Check(!ec, "bundled preset test folders");
	std::ofstream(exe / "u59-preset.json") << R"({"KYTY_PIPELINE_SKIP": "0", "KYTY_VRAM_STATS": "0"})";
	std::ofstream(exe / "presets" / "u59-preset.PPSA03524.json")
	    << R"({"KYTY_PIPELINE_SKIP": "1", "KYTY_VRAM_STATS": "1"})";

	const auto environment = [](const char* key) -> const char* {
		if (std::string_view(key) == "KYTY_PIPELINE_SKIP") {
			return "0"; // the bundled value
		}
		return std::string_view(key) == "KYTY_VRAM_STATS" ? "2" : nullptr; // chosen by the user
	};
	const auto result = LoadGamePreset(exe, "PPSA03524", ChosenByUser(exe, environment));
	const auto values = EnvFrom(result.entries).values;
	Check(result.status == Status::Loaded && values.contains("KYTY_PIPELINE_SKIP"),
	      "a bundled value does not hide the title's setting");
	Check(!values.contains("KYTY_VRAM_STATS"), "a chosen value still wins");
	std::filesystem::remove_all(root, ec);
	std::puts("U59PresetTests: bundled values passed");
}

void TestEmulatorTitleFallback() {
	Check(TitleIdFromParamJson(R"({"titleId": "PPSA01474", "contentId": "UP9000-PPSA01474_00-RATCHETPS5000000"})") ==
	          "PPSA01474",
	      "param.json titleId is the title id");
	Check(TitleIdFromParamJson(R"({"contentId": "UP9000-PPSA01417_00-0000000000000000"})") == "PPSA01417",
	      "without titleId, the contentId's nine characters are the title id");
	Check(TitleIdFromParamJson(R"({"contentId": "short"})").empty(), "a malformed contentId gives nothing");
	Check(TitleIdFromParamJson("not json").empty(), "text that is not JSON gives nothing");
	Check(TitleIdFromParamJson("[]").empty(), "a JSON array gives nothing");
	Check(EmulatorTitleFallbackWanted(nullptr) && EmulatorTitleFallbackWanted(""),
	      "no KYTY_TITLE_PRESET (an int21 launcher, a direct start): the emulator loads the file");
	Check(!EmulatorTitleFallbackWanted("C:/Kyty/u59-preset.PPSA01474.json"),
	      "a launcher that applied the file is not overridden");
	Check(!EmulatorTitleFallbackWanted("none"), "KYTY_TITLE_PRESET=none turns the emulator's load off");
}

// The preset this repository ships parses, covers every marker and sets what the defaults need.
void TestShippedPreset() {
	const auto shipped = Load({std::filesystem::path(KYTY_U59_PRESET_DIR)});
	Check(shipped.status == Status::Loaded, "tools/u59-preset.json loads");
	const auto env = EnvFrom(shipped.entries);
	for (const auto key: MarkerKeys()) {
		Check(env.values.contains(std::string(key)), "tools/u59-preset.json sets every marker key");
	}
	Check(StartupWarnings(env.Lookup()).empty(), "the shipped preset gives no startup warning");
	const auto it = env.values.find("KYTY_SRT_VARIANT_READS");
	Check(it == env.values.end() || it->second != "0",
	      "the shipped preset does not turn KYTY_SRT_VARIANT_READS off");
	// Draw reuse (int19.4 shipped without these three) and sparse residency only below 16 GB.
	for (const char* key: {"KYTY_DRAW_RUN_RECALL", "KYTY_DRAW_RUN_TARGETS", "KYTY_DRAW_RUN_PIPESWAP"}) {
		const auto found = env.values.find(key);
		Check(found != env.values.end() && found->second == "1",
		      "the shipped preset turns draw-run recall, targets and pipeswap on");
	}
	Check(!env.values.contains("KYTY_DRAW_RUN_MESH"), "the shipped preset leaves KYTY_DRAW_RUN_MESH unset");
	const auto sparse = env.values.find("KYTY_TEXTURE_SPARSE_RESIDENCY");
	Check(sparse != env.values.end() && sparse->second == "auto",
	      "the shipped preset sets KYTY_TEXTURE_SPARSE_RESIDENCY=auto");
}

// KYTY_TEXTURE_SPARSE_RESIDENCY=auto: off from the 16 GB class (reported heap >= 15 GiB) up.
void TestTextureSparseResidency() {
	namespace Sparse = Common::TextureSparseResidency;
	constexpr uint64_t MiB = 1ull << 20u;
	Check(Sparse::Parse(nullptr) == Sparse::Mode::Off, "unset: off (code default)");
	Check(Sparse::Parse("0") == Sparse::Mode::Off && Sparse::Parse("") == Sparse::Mode::Off,
	      "0 and empty: off");
	Check(Sparse::Parse("1") == Sparse::Mode::On && Sparse::Parse("on") == Sparse::Mode::On, "1: on");
	Check(Sparse::Parse("auto") == Sparse::Mode::Auto, "auto parses");

	const uint64_t rtx3090 = 24348 * MiB; // 23.8 GiB
	const uint64_t card16  = 16076 * MiB; // a 16 GB card's heap (15.7 GiB)
	const uint64_t card12  = 12010 * MiB; // 11.7 GiB
	const uint64_t card8   = 8018 * MiB;
	Check(!Sparse::Requested(Sparse::Mode::Auto, rtx3090), "auto: off on a 24 GB card");
	Check(!Sparse::Requested(Sparse::Mode::Auto, card16), "auto: off on a 16 GB card");
	Check(!Sparse::Requested(Sparse::Mode::Auto, Sparse::AutoOffMinHeapBytes), "auto: off at the cut");
	Check(Sparse::Requested(Sparse::Mode::Auto, Sparse::AutoOffMinHeapBytes - 1), "auto: on below the cut");
	Check(Sparse::Requested(Sparse::Mode::Auto, card12) && Sparse::Requested(Sparse::Mode::Auto, card8),
	      "auto: on on 12 GB and 8 GB cards");
	Check(Sparse::Requested(Sparse::Mode::Auto, 0), "auto: on when no device-local heap is reported");
	Check(Sparse::Requested(Sparse::Mode::On, rtx3090) && !Sparse::Requested(Sparse::Mode::Off, card8),
	      "explicit 1 and 0 ignore the VRAM size");

	const auto off = Sparse::Describe("auto", Sparse::Mode::Auto, rtx3090, true);
	Check(off == "Texture sparse residency (KYTY_TEXTURE_SPARSE_RESIDENCY=auto): off, 23.8 GiB VRAM "
	             ">= 16 GiB class\n",
	      "auto off line");
	const auto on = Sparse::Describe("auto", Sparse::Mode::Auto, card12, true);
	Check(Contains(on, "=auto): on, 11.7 GiB VRAM < 16 GiB class"), "auto on line");
	const auto missing = Sparse::Describe("auto", Sparse::Mode::Auto, card8, false);
	Check(Contains(missing, "unavailable"), "auto on without device support: unavailable");
	const auto forced = Sparse::Describe("1", Sparse::Mode::On, rtx3090, true);
	Check(Contains(forced, "=1): on, 23.8 GiB VRAM"), "explicit 1 line");
	Check(Contains(Sparse::Describe(nullptr, Sparse::Mode::Off, card8, false), "=unset): off"),
	      "unset line");
	Check(std::string(Sparse::ResolvedName(Sparse::Mode::Auto, false)) == "auto:off" &&
	          std::string(Sparse::ResolvedName(Sparse::Mode::Auto, true)) == "auto:on" &&
	          std::string(Sparse::ResolvedName(Sparse::Mode::On, true)) == "on",
	      "resolved names for the stability line");
}

void TestStartupWarnings() {
	FakeEnv empty;
	const auto none = StartupWarnings(empty.Lookup());
	Check(none.size() == 1 && Contains(none[0], "u59-preset.json not applied") &&
	          none[0].ends_with("\n"),
	      "no preset variables: one 'not applied' line");

	FakeEnv full;
	for (const auto key: MarkerKeys()) {
		full.values[std::string(key)] = "1";
	}
	Check(StartupWarnings(full.Lookup()).empty(), "every marker set: no warning");

	FakeEnv partial = full;
	partial.values.erase("KYTY_PIPELINE_JOURNAL");
	partial.values["KYTY_SHADER_PRECOMPILE"] = "";
	const auto old = StartupWarnings(partial.Lookup());
	Check(old.size() == 1 && Contains(old[0], "looks old or edited") &&
	          Contains(old[0], "KYTY_PIPELINE_JOURNAL") && Contains(old[0], "KYTY_SHADER_PRECOMPILE") &&
	          !Contains(old[0], "KYTY_CP_SEQ"),
	      "some markers unset (or empty): the missing ones are named");

	FakeEnv variant_off = full;
	variant_off.values["KYTY_SRT_VARIANT_READS"] = "0";
	const auto variant = StartupWarnings(variant_off.Lookup());
	Check(variant.size() == 1 && Contains(variant[0], "KYTY_SRT_VARIANT_READS=0") &&
	          Contains(variant[0], "black"),
	      "KYTY_SRT_VARIANT_READS=0 warns about black lighting");
	variant_off.values["KYTY_SRT_VARIANT_READS"] = "1";
	Check(StartupWarnings(variant_off.Lookup()).empty(), "KYTY_SRT_VARIANT_READS=1 is fine");

	FakeEnv rt_off = full;
	rt_off.values["KYTY_RT_SOFTWARE"] = "0";
	const auto rt = StartupWarnings(rt_off.Lookup());
	Check(rt.size() == 1 && Contains(rt[0], "KYTY_RT_SOFTWARE=0"), "KYTY_RT_SOFTWARE=0 warns");
	rt_off.values["KYTY_RT_STUB"] = "1";
	Check(StartupWarnings(rt_off.Lookup()).empty(),
	      "KYTY_RT_SOFTWARE=0 with KYTY_RT_STUB=1 keeps the passes: no warning");
	rt_off.values["KYTY_RT_SOFTWARE"] = "auto";
	rt_off.values.erase("KYTY_RT_STUB");
	Check(StartupWarnings(rt_off.Lookup()).empty(), "KYTY_RT_SOFTWARE=auto is fine");
}

void TestCodegenDefaults() {
	const Libs::Graphics::ShaderRecompiler::CodegenOptions defaults;
	Check(defaults.srt_variant_reads,
	      "KYTY_SRT_VARIANT_READS defaults on (lighting without u59-preset.json)");
	Check(defaults.rt_software && defaults.rt_software_auto, "software RT defaults on (auto)");
}

} // namespace

int main(int argc, char** argv) {
	if (argc == 2 && std::string_view(argv[1]) == "--wolverine-only") {
		TestWolverinePreset();
		return 0;
	}
	TestWolverinePreset();
	TestAsyncStreamingPreset("PPSA38500");
	TestAsyncStreamingPreset("PPSA11386");
	TestWwePreset();
	TestUndisputedPreset();
	TestDwoAndHalloweenPresets();
	TestParse();
	TestLoad();
	TestLoadTitle();
	TestBundledValuesDoNotHidePresets();
	TestEmulatorTitleFallback();
	TestShippedPreset();
	TestAstroPresets();
	TestTextureSparseResidency();
	TestStartupWarnings();
	TestCodegenDefaults();
	std::printf("U59PresetTests: all passed\n");
	return 0;
}
