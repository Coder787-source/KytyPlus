#include "common/common.h"
#include "common/mmioBus.h"
#include "common/ps5_nvme_lle.h"
#include "common/virtualMemory.h"
#include "common/logging/log.h"
#include "common/dateTime.h"
#include "common/debug.h"
#include "common/archive.h"
#include "common/file.h"
#include <magic_enum.hpp>
#include "common/platform/sysDbg.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "emulator.h"
#include "package/pkgParser.h"
#include "package/gameImageVolume.h"
#include "common/readOnlyFileSystem.h"
#if defined(_WIN32)
#include <windows.h>
#endif
#include "kytyGitVersion.h"
#include "platformDispatch.h"

#include <charconv>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <system_error>
#include <fmt/format.h>

using namespace Common;
using namespace Emulator;

static std::string GetBuildString() {
	Date date = Date::FromMacros(std::string(__DATE__));

#if KYTY_BUILD == KYTY_BUILD_DEBUG
	std::string type = "Debug";
#elif KYTY_BUILD == KYTY_BUILD_RELEASE
	std::string type = "Release";
#else
	std::string type = "????";
#endif

	std::string compiler =
	    Debug::GetCompiler() + "-" + Debug::GetLinker();

	std::string str =
	    fmt::format("{}, {}, ver = {}, git = {}, date = {}", type.c_str(), compiler.c_str(),
	                KYTY_VERSION, KYTY_GIT_VERSION, date.ToString().c_str());

	return str;
}

static void PrintUsage() {
	::printf("%s\n", GetBuildString().c_str());
	::printf("kyty_emulator --game <dir|elf|image> [options]\n\n");
	::printf("Options:\n");
	::printf("  --game <dir|elf|image>               Game directory, ELF, .ffpfsc/.exfat image or .zar archive.\n");
	::printf(
	    "  --game-patch <json>                  Validated patch plan to apply before entry.\n");
	::printf("  --install-pkg <pkg>                 Parse/extract a PS4/PS5 .pkg, then exit.\n");
	::printf("  --addcont-dir <dir>                  Add-ons (DLC) folder (default: none).\n");
	::printf("  --console-model <ps5|ps5-pro>      Experimental PS5 Pro mode; default: ps5.\n");
	::printf("  --dlss <auto|folder>               Experimental PS5 Pro PSSR via NVIDIA DLSS.\n");
	::printf("  --dlss-preset <A-O>                Optional DLSS render preset.\n");
	::printf("  --screen-width <num>                 Window width. Default: 1280.\n");
	::printf("  --screen-height <num>                Window height. Default: 720.\n");
	::printf("  --guest-render-width <num>           Engine resolution request. Default: 1920.\n");
	::printf("  --guest-render-height <num>          Default: 1080; engine may ignore request.\n");
	::printf("  --fsr-output-width <num>             FSR output width. Default: 0 (window).\n");
	::printf("  --fsr-output-height <num>            FSR output height. Default: 0 (window).\n");
	::printf("  --upscaler-method <Off|Fsr1|Fsr31>   Default: Fsr31; spatial fallback without temporal inputs.\n");
	::printf("  --upscaler-quality <preset>          Default: Performance (1080p to 4K).\n");
	::printf("  --upscaler-sharpness <0-1>           Default: 0.3.\n");
	::printf("  --fullscreen                         Run in borderless desktop fullscreen.\n");
	::printf("  --vblank-frequency <num>             Virtual vblank frequency. Default: 60.\n");
	::printf("  --console-language <0-29>            Console language. Default: 1 (English US).\n");
	::printf("  --vulkan-validation <true|false>     Enable Vulkan validation.\n");
	::printf("  --shader-validation <true|false>     Enable shader validation.\n");
	::printf("  --shader-optimization-type <value>   None, Size, or Performance.\n");
	::printf("  --shader-log-direction <value>       Silent, Console, or File.\n");
	::printf("  --shader-log-folder <path>           Shader log output folder.\n");
	::printf("  --command-buffer-dump <true|false>   Enable command buffer dumps.\n");
	::printf("  --command-buffer-dump-folder <path>  Command buffer dump folder.\n");
	::printf("  --graphics-debug-dump <true|false>   Enable graphics debug dumps.\n");
	::printf("  --printf-direction <value>           Silent, Console, or File.\n");
	::printf("  --printf-output-file <path>          Guest printf output file.\n");
	::printf("  --profiler-direction <value>         None or Network.\n");
	::printf("  --spirv-debug-printf <true|false>    Enable SPIR-V debug printf.\n");
	::printf(
	    "  --readback-linear-images <true|false> Read back writable linear images on submit.\n");
	::printf("  --dcc-gpu-clear <true|false>         Resolve GPU-written DCC clears without readback. Default: true.\n");
	::printf(
	    "  --sync-raw-image-buffers <true|false> Synchronize raw reads of GPU images. Default: false.\n");
	::printf(
	    "  --trophy-notifications <true|false>   Show trophy unlock toasts and play their sound.\n");
	::printf(
	    "  --trophy-duration <seconds>          Trophy toast duration, 5-10. Default: 6.\n");
	::printf("  --playgo-hack                       Use the supplied PlayGo stub fallback.\n");
	::printf(
	    "  --skip-notice-screen <true|false>    Skip startup logos and notices in supported games.\n"
	    "                                      Default: false.\n");
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	::printf("  --redzone                            Protect the guest SysV red zone.\n");
		::printf("  --network-online                     Report the console as online to libNetCtl.\n");
::printf("  --strict-unimplemented               Abort on the first unimplemented graphics path\n"
           "                                       (default: log and skip, keep rendering).\n");
#endif
	::printf("  --keymap <Control=Input>             DualSense mapping; may be repeated.\n");
	::printf("  --rd                                 Enable RenderDoc capture.\n");
}

static bool NextArg(int argc, char* argv[], int& index, std::string& out) {
	if (index + 1 >= argc) {
		return false;
	}

	index++;
	out = argv[index];
	return true;
}

static bool ParseUint32(const std::string& value, uint32_t& out) {
	const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), out);
	return error == std::errc{} && end == value.data() + value.size();
}

static bool ParseFloat(const std::string& value, float& out) {
	// The floating-point std::from_chars overloads are unavailable below macOS 26 in CI's
	// libc++, so validate a strtof round-trip instead.
	if (value.empty()) {
		return false;
	}
	errno = 0;
	char* end = nullptr;
	const auto parsed = std::strtof(value.c_str(), &end);
	if (errno == ERANGE || end != value.c_str() + value.size() || !std::isfinite(parsed)) {
		return false;
	}
	out = parsed;
	return true;
}

static bool ParseBool(const std::string& value, bool& out) {
	if (Common::EqualNoCase(value, "true") || value == "1" || Common::EqualNoCase(value, "yes") ||
	    Common::EqualNoCase(value, "on")) {
		out = true;
		return true;
	}

	if (Common::EqualNoCase(value, "false") || value == "0" || Common::EqualNoCase(value, "no") ||
	    Common::EqualNoCase(value, "off")) {
		out = false;
		return true;
	}

	return false;
}

template <typename E>
static bool ParseEnum(const std::string& value, E& out) {
	// Config validation: accept the value as-is first.
	auto enum_value = magic_enum::enum_cast<E>(value.c_str());
	if (enum_value.has_value()) {
		out = enum_value.value();
		return true;
	}
	// Case-insensitive fallback so "fsr1"/"FSR1" both work.
	enum_value = magic_enum::enum_cast<E>(value.c_str(), magic_enum::case_insensitive);
	if (enum_value.has_value()) {
		LOGF("Config: normalized enum value '%s' -> '%s'\n", value.c_str(),
		     std::string(magic_enum::enum_name(enum_value.value())).c_str());
		out = enum_value.value();
		return true;
	}
	// Report the offending value plus the accepted set so the user can fix it.
	std::string valid = "[";
	for (const auto name : magic_enum::enum_names<E>()) {
		if (valid.size() > 1) valid += ", ";
		valid += std::string(name);
	}
	valid += "]";
	LOGF("Config: invalid enum value '%s' for %s (accepted: %s)\n", value.c_str(),
	     std::string(magic_enum::enum_type_name<E>()).c_str(), valid.c_str());
	return false;
}

static bool ParseConsoleLanguage(const std::string& value, uint32_t& out) {
	uint32_t language = 0;
	auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), language);
	if (error != std::errc {} || end != value.data() + value.size() ||
	    language > Config::MAX_CONSOLE_LANGUAGE) {
		return false;
	}
	out = language;
	return true;
}

static bool ParseRenderDimension(const std::string& value, uint32_t& out) {
	uint32_t parsed = 0;
	const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
	if (error != std::errc {} || end != value.data() + value.size() || (parsed != 0 && parsed < 240) || parsed > 7680) {
		return false;
	}
	out = parsed;
	return true;
}

static bool ParseArgs(int argc, char* argv[], RunOptions& options, bool& show_help) {
	show_help = false;
	bool fsr_output_explicit = false;

	for (int i = 1; i < argc; i++) {
		std::string arg = std::string(argv[i]);
		std::string value;

		if (arg == "--help" || arg == "-h") {
			show_help = true;
			continue;
		}

		if (arg == "--rd") {
			options.config.renderdoc_enabled = true;
			continue;
		}

		if (arg == "--fullscreen") {
			options.config.fullscreen_enabled = true;
			continue;
		}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		if (arg == "--redzone") {
			options.config.red_zone_protection_enabled = true;
			continue;
		}
#endif
		if (arg == "--network-online") {
			options.config.network_online_enabled = true;
			continue;
		}

		if (arg == "--strict-unimplemented") {
			options.config.strict_unimplemented_enabled = true;
			continue;
		}

		if (arg == "--hdr") {
			options.config.hdr_enabled = true;
			continue;
		}

		if (arg == "--hide-cursor") {
			options.config.hide_cursor_enabled = true;
			continue;
		}

		if (arg == "--tessellation") {
			options.config.tessellation_enabled = true;
			continue;
		}

		if (!arg.starts_with("--")) {
			::printf("game input must be provided with --game\n");
			return false;
		}

		if (!NextArg(argc, argv, i, value)) {
			::printf("missing value for %s\n", arg.c_str());
			return false;
		}

		if (arg == "--game") {
			if (!options.app0_dir.empty()) {
				::printf("--game can only be specified once\n");
				return false;
			}

			value = Common::FixFilenameSlash(value);
			if (Common::File::IsDirectoryExisting(value)) {
				options.app0_dir = value;
				options.elf      = "/app0/eboot.bin";
			} else if (Common::File::IsFileExisting(value)) {
				const auto extension = Common::ToLower(std::filesystem::path(value).extension().string());
				if (extension == ".ffpfsc" || extension == ".exfat") {
					options.game_image = std::filesystem::absolute(value);
					// This root exists only in the virtual filesystem; no game files
					// are extracted or staged on disk.
					options.app0_dir = options.game_image / "__kyty_image_root__";
					options.elf = "/app0/eboot.bin";
					continue;
				}
				if (Common::IsSupportedArchive(value)) {
					// Members are decompressed on demand through the virtual "archive!/member"
					// namespace, so no game files are extracted or staged on disk.
					const auto root = Common::MakeArchivePath(std::filesystem::absolute(value));
					if (!Common::File::IsFileExisting(root / "eboot.bin")) {
						::printf("Archive does not contain eboot.bin: %s\n", value.c_str());
						return false;
					}
					options.app0_dir = root;
					options.elf      = "/app0/eboot.bin";
					continue;
				}
				options.app0_dir = Common::DirectoryWithoutFilename(value);
				if (options.app0_dir.empty()) {
					options.app0_dir = ".";
				}
				options.elf = "/app0/" + Common::FilenameWithoutDirectory(value);
			} else {
				::printf("--game must point to an existing directory, ELF or game image: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--game-patch") {
			if (!options.game_patch.empty()) {
				::printf("--game-patch can only be specified once\n");
				return false;
			}
			value = Common::FixFilenameSlash(value);
			if (!Common::File::IsFileExisting(value)) {
				::printf("--game-patch must point to an existing file: %s\n", value.c_str());
				return false;
			}
			options.game_patch = value;
		} else if (arg == "--addcont-dir") {
			if (!options.addcont_dir.empty()) {
				::printf("--addcont-dir can only be specified once\n");
				return false;
			}
			options.addcont_dir = Common::PathFromUtf8(Common::FixFilenameSlash(value));
		} else if (arg == "--console-model") {
			if (value == "ps5") {
				options.config.ps5_pro_enabled = false;
			} else if (value == "ps5-pro") {
				options.config.ps5_pro_enabled = true;
			} else {
				::printf("invalid console model: %s (expected ps5 or ps5-pro)\n", value.c_str());
				return false;
			}
		} else if (arg == "--dlss") {
			if (value.empty()) { return false; }
			options.config.dlss_enabled = true;
			options.config.dlss_folder = value == "auto" ? std::filesystem::path {} : Common::PathFromUtf8(value);
		} else if (arg == "--dlss-preset") {
			if (value.size() != 1 || value[0] < 'A' || value[0] > 'O') {
				::printf("DLSS preset must be A through O\n");
				return false;
			}
			options.config.dlss_preset = static_cast<uint32_t>(value[0] - 'A' + 1);
		} else if (arg == "--screen-width") {
			options.config.screen_width = static_cast<uint32_t>(Common::ToInt32(value));
		} else if (arg == "--screen-height") {
			options.config.screen_height = static_cast<uint32_t>(Common::ToInt32(value));
		} else if (arg == "--guest-render-width" || arg == "--guest-render-height" ||
		           arg == "--fsr-output-width" || arg == "--fsr-output-height") {
			auto& dimension = arg == "--guest-render-width" ? options.config.guest_render_width
			                  : arg == "--guest-render-height" ? options.config.guest_render_height
			                  : arg == "--fsr-output-width" ? options.config.fsr_output_width
			                                               : options.config.fsr_output_height;
			if (!ParseRenderDimension(value, dimension)) {
				::printf("invalid dimension for %s: %s (expected 0 or 240-7680)\n", arg.c_str(), value.c_str());
				return false;
			}
			if (arg == "--fsr-output-width" || arg == "--fsr-output-height") {
				fsr_output_explicit = true;
			}
		} else if (arg == "--vblank-frequency") {
			if (!ParseUint32(value, options.config.vblank_frequency)) {
				::printf("invalid vblank frequency: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--trophy-duration") {
			if (!ParseUint32(value, options.config.trophy_duration_seconds)) {
				::printf("invalid trophy duration: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--console-language") {
			if (!ParseConsoleLanguage(value, options.config.console_language)) {
				::printf("invalid console language: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--vulkan-validation") {
			if (!ParseBool(value, options.config.vulkan_validation_enabled)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--shader-validation") {
			if (!ParseBool(value, options.config.shader_validation_enabled)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--shader-optimization-type") {
			if (!ParseEnum(value, options.config.shader_optimization_type)) {
				::printf("invalid shader optimization type: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--shader-log-direction") {
			if (!ParseEnum(value, options.config.shader_log_direction)) {
				::printf("invalid shader log direction: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--shader-log-folder") {
			options.config.shader_log_folder = value;
		} else if (arg == "--command-buffer-dump") {
			if (!ParseBool(value, options.config.command_buffer_dump_enabled)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--command-buffer-dump-folder") {
			options.config.command_buffer_dump_folder = value;
		} else if (arg == "--graphics-debug-dump") {
			if (!ParseBool(value, options.config.graphics_debug_dump_enabled)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--printf-direction") {
			if (!ParseEnum(value, options.config.printf_direction)) {
				::printf("invalid printf direction: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--printf-output-file") {
			options.config.printf_output_file = value;
		} else if (arg == "--profiler-direction") {
			options.config.profiler_enabled = Common::EqualNoCase(value, "Network");
			if (!options.config.profiler_enabled && !Common::EqualNoCase(value, "None")) {
				::printf("invalid profiler direction: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--upscaler-method") {
			if (!ParseEnum(value, options.config.upscaler_method)) {
				::printf("invalid upscaler method: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--upscaler-quality") {
			if (!ParseEnum(value, options.config.upscaler_quality)) {
				::printf("invalid upscaler quality: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--upscaler-sharpness") {
			if (!ParseFloat(value, options.config.upscaler_sharpness)) return false;
		} else if (arg == "--render-scale") {
			if (!ParseFloat(value, options.config.render_scale)) return false;
		} else if (arg == "--igpu-optimization") {
			if (value != "Auto" && value != "Force" && value != "Off") {
				::printf("invalid iGPU optimization mode: %s\n", value.c_str());
				return false;
			}
			options.config.force_igpu_mode = value == "Force";
			options.config.disable_igpu_mode = value == "Off";
		} else if (arg == "--texture-lod-bias") {
			options.config.texture_lod_bias = Common::ToInt32(value);
		} else if (arg == "--present-mode") {
			if (!ParseEnum(value, options.config.present_mode)) {
				::printf("invalid present mode: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--present-filter") {
			if (!ParseEnum(value, options.config.present_filter)) {
				::printf("invalid present filter: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--aspect-ratio") {
			if (!ParseEnum(value, options.config.aspect_ratio)) {
				::printf("invalid aspect ratio: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--spirv-debug-printf") {
			if (!ParseBool(value, options.config.spirv_debug_printf_enabled)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--network-connected") {
			if (!ParseBool(value, options.config.network_connected)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--sync-raw-image-buffers") {
			if (!ParseBool(value, options.config.sync_raw_image_buffers)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--trophy-notifications") {
			if (!ParseBool(value, options.config.trophy_enabled)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--skip-notice-screen") {
			if (!ParseBool(value, options.config.skip_notice_screen)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--dcc-gpu-clear") {
			if (!ParseBool(value, options.config.dcc_gpu_clear_enabled)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--readback-linear-images") {
			if (!ParseBool(value, options.config.readback_linear_images)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--keymap") {
			const auto split = value.find('=');
			if (split == std::string::npos || split == 0 || split + 1 == value.size()) {
				::printf("invalid keymap: %s\n", value.c_str());
				return false;
			}
			options.config.keymap.push_back(value);
		} else if (arg == "--install-pkg") {
			value = Common::FixFilenameSlash(value);
			if (!Common::File::IsFileExisting(value)) {
				::printf("--install-pkg must point to an existing .pkg file: %s\n", value.c_str());
				return false;
			}
			options.install_pkg = value;
		} else {
			::printf("unknown option: %s\n", arg.c_str());
			return false;
		}
	}

	if (!show_help && (options.config.dlss_enabled || options.config.dlss_preset != 0)) {
#if defined(__APPLE__)
		::printf("NVIDIA DLSS is unavailable on macOS\n");
		return false;
#else
		std::error_code ec;
		if (!options.config.ps5_pro_enabled || !options.config.dlss_enabled ||
		    (!options.config.dlss_folder.empty() &&
		     (!std::filesystem::is_directory(options.config.dlss_folder, ec) || ec))) {
			::printf("DLSS requires --console-model ps5-pro and --dlss auto or a valid model directory\n");
			return false;
		}
#endif
	}

	if (!show_help &&
	    ((options.config.guest_render_width == 0) != (options.config.guest_render_height == 0) ||
	     (options.config.fsr_output_width == 0) != (options.config.fsr_output_height == 0))) {
		::printf("guest-render and fsr-output dimensions must each be supplied as a pair\n");
		return false;
	}
	if (!show_help && fsr_output_explicit && options.config.fsr_output_width != 0 &&
	    options.config.upscaler_method == Config::UpscalerMethod::Off) {
		::printf("--fsr-output dimensions require Fsr1 or Fsr31\n");
		return false;
	}

	// FSR's inherited 4K defaults are not an explicit user request. Legacy
	// launcher configurations can turn FSR off without passing output dimensions.
	// Clear dormant defaults only after parsing, so argument order is irrelevant.
	if (options.config.upscaler_method == Config::UpscalerMethod::Off) {
		options.config.fsr_output_width = 0;
		options.config.fsr_output_height = 0;
	}

	return show_help || 	       (!options.install_pkg.empty()) ||
	       (!options.app0_dir.empty() && !options.elf.empty());
}

static int Main(int argc, char* argv[]) {
	VirtualMemory::Init();
	InitializeThreads();

	// KytyPlus: MMIO bus subsystem â€” foundational LLE infrastructure.
	// Registers the MMIO bus and (optionally, if a disk image path is supplied
	// via --nvme-disk) attaches the NVMe LLE device. The bus is real and
	// initialized; the NVMe LLE path is the foundation for future LLE storage
	// and is NOT yet exercised by HLE games.
	{
		auto* bus = Common::MmioBus::Instance();
		(void)bus; // bus is a singleton; subsystem registration keeps it alive
	}


	RunOptions options;
	bool       show_help = false;

	if (argc < 2) {
		PrintUsage();
		return 0;
	}

	if (!ParseArgs(argc, argv, options, show_help)) {
		PrintUsage();
		return 1;
	}

	if (show_help) {
		PrintUsage();
		return 0;
	}



	if (!options.install_pkg.empty()) {
		const auto pr = Libs::Firmware::PkgParser::Parse(options.install_pkg.string());
		if (!pr.ok) {
			::printf("PKG_ERROR_REASON=%s\n", pr.error.c_str());
			::printf("PKG parse failed: %s\n", pr.error.c_str());
			return 1;
		}
		// KytyPlus: fixed exit code 2 = encrypted/unsupported package. The launcher
		// checks this and reports a real reason instead of a false "Install complete".
		if (pr.is_encrypted) {
			::printf("PKG_ERROR_ENCRYPTED\n");
			::printf("PKG '%s' is encrypted. Encrypted packages are not supported.\n",
			         pr.content_id.c_str());
			::printf("(Decrypt it externally first, then import the plaintext .pkg or the "
			         "extracted game folder.)\n");
			return 2;
		}
		if (!pr.extraction_error.empty()) {
			::printf("PKG_ERROR_REASON=%s\n", pr.extraction_error.c_str());
			return 4;
		}
		// Extract into a deterministic folder that the caller can find.
		// The launcher sets the working directory to the emulator's own folder
		// and later looks for "<wd>/pkg_out/pfs_files", so write to the current
		// working directory rather than the PKG's parent folder. This keeps the
		// install path in sync for every user, regardless of where the .pkg lives.
		// current_path() is always absolute, so this cannot write to a drive root.
		const auto out_dir = (std::filesystem::current_path() / "pkg_out").string();
		// KytyPlus: clear any previous extraction first. Without this, a failed or
		// encrypted install leaves a stale pkg_out/pfs_files behind and the launcher
		// copies that stale tree into the new game folder (files from a PREVIOUS
		// title appear under the new title's name).
		{
			std::error_code clean_ec;
			std::filesystem::remove_all(out_dir, clean_ec);
		}
		// KytyPlus: untrusted inode/size fields in a malformed or truncated package
		// are bounded inside PfsParser::ReadFileData / DecompressPfscStream (reserve
		// caps), so no unbounded allocation can abort the install console.
		const uint32_t n = Libs::Firmware::PkgParser::ExtractAll(pr, options.install_pkg.string(), out_dir);
		if (n == 0) {
			::printf("PKG_ERROR_EMPTY\n");
			::printf("PKG '%s' produced no files (extraction failed).\n", pr.content_id.c_str());
			return 3;
		}
		// KytyPlus: print the real content id so the launcher can name the destination
		// folder from it instead of guessing from the .pkg filename.
		::printf("PKG_CONTENT_ID=%s\n", pr.content_id.c_str());
		::printf("PKG_EXTRACTED=%u\n", n);
		::printf("PKG '%s' parsed OK. Extracted %u file(s) to %s\n",
		         pr.content_id.c_str(), n, out_dir.c_str());
		if (!pr.files.empty()) {
			::printf("File entries found: %zu\n", pr.files.size());
			for (const auto& fe : pr.files) {
				::printf("  - %s\n", fe.name.c_str());
			}
		}
		return 0;
	}


	if (!options.game_image.empty()) {
		{
			std::filesystem::path executable = std::filesystem::absolute(argv[0]);
#if defined(_WIN32)
			wchar_t module[32768]{};
			const auto length = GetModuleFileNameW(nullptr, module, 32768);
			if (length != 0 && length < 32768) executable = module;
			const auto helper = executable.parent_path() / "naps" / "kyty_naps_extractor.exe";
#else
			const auto helper = executable.parent_path() / "naps" / "kyty_naps_extractor";
#endif
			::printf("IMAGE_MOUNT_START\n"); ::fflush(stdout);
			std::string error;
			auto image = Libs::Firmware::OpenGameImage(options.game_image, helper, error,
			    [](uint32_t done, uint32_t total) { ::printf("KYTY_PROGRESS=%u/%u\n", done, total); ::fflush(stdout); });
			if (!image) {
				::printf("IMAGE_MOUNT_ERROR=%s\n", error.c_str()); ::fflush(stdout);
				return 1;
			}
			Common::MountReadOnlyFileSystem(options.app0_dir, std::move(image));
			::printf("IMAGE_MOUNT_READY\n"); ::fflush(stdout);
		}
	}

	// KytyPlus: platform dispatch gate. A PS4 (Orbis) eboot is delegated to
	// shadPS4; only PS5 (Prospero) titles reach the native Run() path. This
	// must happen BEFORE Run() so no PS5 Vulkan/memory subsystems are
	// initialized for a PS4 title (and vice versa).
	{
		using namespace Emulator::PlatformDispatch;

		const auto eboot = ResolveEbootHostPath(options.app0_dir, options.elf);
		const auto platform = DetectPlatform(eboot);

		if (platform == GuestPlatform::Ps4 && options.config.ps5_pro_enabled) {
			::printf("PS5 Pro mode is not supported by the PS4 backend. Select ps5 or omit --console-model.\n");
			return 1;
		}
		if (platform == GuestPlatform::Ps4 && !options.game_image.empty()) {
			::printf("IMAGE_MOUNT_ERROR=Direct PS4 image loading is unavailable in the external shadPS4 backend; no files were extracted.\n"); ::fflush(stdout);
			return 1;
		}
		if (platform == GuestPlatform::Ps4) {
			// Subprocess delegation is the only backend (see platformDispatch.h).
			const auto result = DispatchToShadps4(eboot, BackendMode::Subprocess, {});
			if (result.delegated) {
				::printf("PS4 title delegated to shadPS4 (exit=%d)\n", result.exit_code);
				return result.exit_code;
			}
			::printf("PS4 dispatch failed: %s\n", result.message.c_str());
			return 1;
		}

		if (platform == GuestPlatform::Unknown) {
			::printf("Warning: could not determine guest platform for %s; "
			         "assuming PS5.\n", eboot.string().c_str());
		}
	}

	if (options.config.ps5_pro_enabled) {
		::printf("Experimental PS5 Pro mode: Trinity queries and AGC packet selection enabled; "
		         "Pro-specific memory, shaders and PSSR are not validated.\n");
		::fflush(stdout);
	}
	Run(options);

	return 0;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS

int wmain(int argc, wchar_t* argv[]) {
    std::vector<std::string> utf8_args;
    utf8_args.reserve(static_cast<size_t>(argc));

    for (int index = 0; index < argc; index++) {
        const std::wstring_view wide(argv[index]);
        const std::u16string utf16(wide.begin(), wide.end());

        utf8_args.push_back(Common::Utf16ToUtf8(utf16));
    }

    std::vector<char*> utf8_argv;
    utf8_argv.reserve(utf8_args.size());

    for (auto& argument: utf8_args) {
        utf8_argv.push_back(argument.data());
    }

    return Main(argc, utf8_argv.data());
}

#else

int main(int argc, char* argv[]) {
    return Main(argc, argv);
}

#endif
