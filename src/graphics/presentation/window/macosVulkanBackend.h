#pragma once

#include <charconv>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <string_view>
#include <system_error>

namespace Libs::Graphics::MacVulkan {

inline unsigned ProductMajor(std::string_view version) noexcept {
	const auto end = version.find('.');
	const auto major = version.substr(0, end);
	if (major.empty()) return 0u;
	unsigned result = 0;
	const auto parsed = std::from_chars(major.data(), major.data() + major.size(), result);
	return parsed.ec == std::errc {} && parsed.ptr == major.data() + major.size() ? result : 0u;
}

inline bool PreferKosmicKrisp(bool apple_silicon, unsigned major,
                              std::string_view requested) noexcept {
	return requested == "kosmickrisp" ||
	       ((requested.empty() || requested == "auto") && apple_silicon && major >= 26u);
}

struct Bundle {
	std::string loader;
	std::string manifest;
	bool kosmickrisp = false;
};

inline bool IsFile(const std::filesystem::path& path) {
	std::error_code error;
	return std::filesystem::is_regular_file(path, error) && !error;
}

inline Bundle FindBundle(const std::filesystem::path& base, bool prefer_kosmickrisp) {
	if (prefer_kosmickrisp) {
		for (bool app : {false, true}) {
			const auto libraries = app ? base / "../Frameworks" : base;
			const auto resources = app ? base / "../Resources" : base;
			const auto loader = libraries / "libvulkan.dylib";
			const auto driver = libraries / "libvulkan_kosmickrisp.dylib";
			const auto manifest = resources / "kyty_kosmickrisp.json";
			if (IsFile(loader) && IsFile(driver) && IsFile(manifest)) {
				return {loader.string(), manifest.string(), true};
			}
		}
	}
	for (const auto& path : {base / "libMoltenVK.dylib",
	                        base / "../Frameworks/libMoltenVK.dylib"}) {
		if (IsFile(path)) return {path.string(), {}, false};
	}
	return {};
}

} // namespace Libs::Graphics::MacVulkan
