#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/subsystems.h"
#include "common/threads.h"
#include "graphics/guest_gpu/pssr.h"
#include "graphics/host_gpu/renderer/dlss.h"
#include "loader/systemContent.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

static void Check(bool condition, const char* message) {
	if (!condition) {
		std::fprintf(stderr, "DlssFallbackTests: %s\n", message);
		std::abort();
	}
}

int main() {
	namespace Dlss = Libs::Graphics::Dlss;
	Common::InitializeThreads();
	Common::Subsystems subsystems;
	subsystems.Initialize<Config::Lifecycle>();
	Config::ConfigOptions options;
	options.printf_direction = Config::LogDirection::Silent;
	Config::Load(options);
	subsystems.Initialize<Log::Lifecycle>();
	Dlss::Load();
	Check(Dlss::Capabilities() == nullptr, "base console must not initialize NGX");
	options.ps5_pro_enabled = true;
	options.dlss_enabled = true;
	Config::Load(options);
	Dlss::Load();
	Check(Dlss::Capabilities() == nullptr, "base-only content on Pro must not initialize NGX");
	const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
	const auto folder = std::filesystem::temp_directory_path() /
	                    ("kyty-dlss-fallback-" + std::to_string(unique));
	Check(std::filesystem::create_directory(folder), "create isolated model directory");
	const auto metadata = folder / "param.json";
	Common::File file;
	Check(file.Create(metadata), "create Pro-capable metadata");
	constexpr char json[] = R"({"attribute3":4194304})";
	uint32_t written = 0;
	file.Write(json, sizeof(json) - 1, &written);
	file.Close();
	Check(written == sizeof(json) - 1, "write Pro-capable metadata");
	Loader::SystemContentLoadParamSfo(metadata);
	Check(Loader::SystemContentIsTrinityMode(), "test title enters Pro execution");
	options.dlss_folder = folder / "missing-model-directory";
	Config::Load(options);
	Dlss::Load();
	Check(Dlss::Capabilities() == nullptr, "missing model directory falls back without initializing NGX");
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	options.dlss_folder = folder;
	Config::Load(options);
	Dlss::Load();
	Check(Dlss::Capabilities() == nullptr, "directory without Super Resolution model falls back");
#endif
	std::vector<const char*> extensions;
	Dlss::AppendExtensions(extensions, {}, false);
	Dlss::AppendExtensions(extensions, {}, true);
	Check(extensions.empty(), "unavailable NGX must not change required Vulkan extensions");
	Dlss::Creation creation {};
	Check(Dlss::CreateFeature({}, creation) == nullptr, "feature creation without NGX must fall back");
	Libs::Graphics::Pssr::Request request {};
	Dlss::Inputs inputs {};
	Check(!Dlss::Evaluate({}, nullptr, request, inputs, false),
	      "evaluation without NGX must fall back without dereferencing parameter objects");
	Dlss::ReleaseFeature(nullptr);
	Dlss::Shutdown();
	Dlss::Shutdown();
	Check(Dlss::Capabilities() == nullptr, "shutdown is safe when initialization was skipped");
	Check(Common::File::DeleteFile(metadata), "remove owned metadata fixture");
	Check(std::filesystem::remove(folder), "remove owned empty model directory");
	std::puts("DLSS unavailable-backend regression tests passed");
	return 0;
}
