#include "graphics/presentation/window/macosVulkanBackend.h"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace Libs::Graphics::MacVulkan;

static void Check(bool value, const char* message) {
	if (!value) throw std::runtime_error(message);
}

static void Touch(const std::filesystem::path& file) {
	std::filesystem::create_directories(file.parent_path());
	std::ofstream stream(file);
	stream << "fixture";
	if (!stream) throw std::runtime_error("could not create fixture");
}

int main() {
	const auto root = std::filesystem::temp_directory_path() /
	    ("kyty-mac-vulkan-" + std::to_string(
	        std::chrono::steady_clock::now().time_since_epoch().count()));
	struct Cleanup {
		std::filesystem::path root;
		~Cleanup() { std::error_code error; std::filesystem::remove_all(root, error); }
	} cleanup {root};
	try {
		Check(ProductMajor("26.0") == 26 && ProductMajor("27.1.2") == 27, "OS version parsing");
		Check(ProductMajor("15.7") == 15 && ProductMajor("26") == 26, "older/bare version");
		Check(ProductMajor("") == 0 && ProductMajor("26bad") == 0 &&
		      ProductMajor("9999999999999999999999.0") == 0, "malformed version");
		Check(PreferKosmicKrisp(true, 26, "") && PreferKosmicKrisp(true, 27, "auto"),
		      "Apple Silicon Tahoe and newer");
		Check(!PreferKosmicKrisp(true, 15, "") && !PreferKosmicKrisp(false, 26, ""),
		      "older OS and Intel preserve MoltenVK");
		Check(!PreferKosmicKrisp(true, 26, "moltenvk") &&
		      PreferKosmicKrisp(false, 15, "kosmickrisp"), "explicit backend selection");
		const auto flat = root / "standalone with spaces";
		Check(FindBundle(flat, true).loader.empty(), "absent bundle");
		Touch(flat / "libMoltenVK.dylib");
		Check(!FindBundle(flat, true).kosmickrisp, "incomplete bundle fallback");
		Touch(flat / "libvulkan.dylib");
		Touch(flat / "libvulkan_kosmickrisp.dylib");
		Check(!FindBundle(flat, true).kosmickrisp, "missing ICD fallback");
		Touch(flat / "kyty_kosmickrisp.json");
		auto bundle = FindBundle(flat, true);
		Check(bundle.kosmickrisp && bundle.loader == (flat / "libvulkan.dylib").string() &&
		      bundle.manifest == (flat / "kyty_kosmickrisp.json").string(), "standalone pair");
		Check(!FindBundle(flat, false).kosmickrisp, "explicit MoltenVK with full bundle");
		const auto app = root / "KytyPlus.app/Contents";
		std::filesystem::create_directories(app / "MacOS");
		Touch(app / "Frameworks/libvulkan.dylib");
		Touch(app / "Frameworks/libvulkan_kosmickrisp.dylib");
		Touch(app / "Resources/kyty_kosmickrisp.json");
		Touch(app / "Frameworks/libMoltenVK.dylib");
		for (const auto& base : {app / "MacOS", app / "Resources"}) {
			bundle = FindBundle(base, true);
			Check(bundle.kosmickrisp &&
			      std::filesystem::equivalent(bundle.loader, app / "Frameworks/libvulkan.dylib") &&
			      std::filesystem::equivalent(bundle.manifest, app / "Resources/kyty_kosmickrisp.json"),
			      "app executable and SDL resource base paths");
		}
		std::filesystem::remove(app / "Frameworks/libvulkan_kosmickrisp.dylib");
		bundle = FindBundle(app / "MacOS", true);
		Check(!bundle.kosmickrisp &&
		      std::filesystem::equivalent(bundle.loader, app / "Frameworks/libMoltenVK.dylib"),
		      "missing app driver fallback");
		std::cout << "macOS Vulkan selection tests passed\n";
		return EXIT_SUCCESS;
	} catch (const std::exception& error) {
		std::cerr << error.what() << '\n';
		return EXIT_FAILURE;
	}
}
