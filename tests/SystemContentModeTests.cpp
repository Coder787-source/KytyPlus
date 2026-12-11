#include "common/common.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/subsystems.h"
#include "common/threads.h"
#include "loader/systemContent.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>

static void Check(bool condition, const char* message) {
	if (!condition) {
		std::fprintf(stderr, "SystemContentModeTests: %s\n", message);
		std::abort();
	}
}

int main() {
	Common::InitializeThreads();
	Common::Subsystems subsystems;
	subsystems.Initialize<Config::Lifecycle>();
	Config::ConfigOptions config;
	config.printf_direction = Config::LogDirection::Silent;
	Config::Load(config);
	subsystems.Initialize<Log::Lifecycle>();
	Check(!Loader::SystemContentIsTrinityMode(), "no Pro mode before content is loaded");
	const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
	const auto path = std::filesystem::temp_directory_path() /
	                  ("kyty-trinity-mode-" + std::to_string(unique) + ".json");
	const auto load = [&](std::string_view json) {
		Common::File file;
		Check(file.Create(path), "create test metadata");
		uint32_t written = 0;
		file.Write(json.data(), static_cast<uint32_t>(json.size()), &written);
		file.Close();
		Check(written == json.size(), "write complete test metadata");
		Loader::SystemContentLoadParamSfo(path);
	};

	load(R"({"attribute3":4194304})");
	Check(!Loader::SystemContentIsTrinityMode(), "Pro-capable content on base hardware stays base");
	config.ps5_pro_enabled = true;
	Config::Load(config);
	Check(Loader::SystemContentIsTrinityMode(), "Pro-capable content enables Trinity on Pro hardware");
	load(R"({"attribute3":0})");
	Check(!Loader::SystemContentIsTrinityMode(), "base title on Pro hardware keeps base mode");
	load(R"({"attribute3":2097152})");
	Check(!Loader::SystemContentIsTrinityMode(), "unrelated attribute bit does not enable Trinity");
	load(R"({"attribute3":2147483648})");
	Check(!Loader::SystemContentIsTrinityMode(), "high attribute bit does not enable Trinity");
	load(R"({"attribute3":2151677952})");
	Check(Loader::SystemContentIsTrinityMode(), "Pro bit survives signed 32-bit attribute storage");
	load(R"({"attribute3":"4194304"})");
	Check(!Loader::SystemContentIsTrinityMode(), "a string attribute is not a Pro capability");
	load(R"({})");
	Check(!Loader::SystemContentIsTrinityMode(), "missing metadata does not inherit a previous title's mode");
	load(R"({"attribute3":4194304})");
	config.ps5_pro_enabled = false;
	Config::Load(config);
	Check(!Loader::SystemContentIsTrinityMode(), "turning off Pro restores base mode");
	Check(Common::File::DeleteFile(path), "remove owned metadata fixture");
	std::puts("System content mode regression tests passed");
	return 0;
}
