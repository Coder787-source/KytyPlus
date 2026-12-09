#include "configuration.h"
#include "common.h"

#include <QCoreApplication>
#include <QSettings>
#include <QTemporaryDir>
#include <cstdio>
#include <cstdlib>

static void Check(bool condition, const char* message) {
	if (!condition) { std::fprintf(stderr, "%s", message); std::abort(); }
}

int main(int argc, char** argv) {
	QCoreApplication app(argc, argv);
	Check(IsGameImagePath("C:/games/My Game.exfat") && IsGameImagePath("C:/games/My Game.EXFAT"),
	      "exFAT image paths are case-insensitive");
	Check(IsGameImagePath("game.ffpfsc") && IsGameImagePath("game.FFPFSC"),
	      "compressed image paths remain supported");
	Check(IsGameImagePath("game.zar") && IsGameImagePath("C:/games/My Game.ZAR"),
	      "ZArchive image paths are case-insensitive");
	// The mount-progress dialog waits for NAPS markers that an in-process archive never emits.
	Check(!IsNapsGameImagePath("game.zar"),
	      "ZArchive paths do not select the external NAPS helper");
	Check(!IsGameImagePath("game.exfat.bak") && !IsGameImagePath("eboot.bin") &&
	          !IsGameImagePath("game.pkg") && !IsGameImagePath("exfat") &&
	          !IsGameImagePath("game.zar.bak") && !IsGameImagePath("zar"),
	      "non-image paths are not treated as game images");
	QTemporaryDir temp;
	Check(temp.isValid(), "temporary settings directory");
	QSettings settings(temp.filePath("settings.ini"), QSettings::IniFormat);
	Configuration fresh;
	Check(!fresh.ps5_pro_enabled, "base console is default");
	Check(!fresh.dlss_enabled && fresh.dlss_folder.isEmpty(), "DLSS is opt-in");
	Check(fresh.upscaler_method == Configuration::UpscalerMethod::Fsr31 &&
	          fresh.upscaler_quality == Configuration::UpscalerQuality::Performance &&
	          fresh.upscaler_sharpness == 0.3f, "fresh launcher FSR defaults");
	fresh.ReadSettings(&settings);
	Check(!fresh.ps5_pro_enabled, "legacy settings keep base console");
	fresh.ps5_pro_enabled = true;
	fresh.dlss_enabled = true;
	fresh.dlss_folder = QStringLiteral("C:/DLSS models");
	Check(fresh.upscaler_method == Configuration::UpscalerMethod::Fsr31 &&
	          fresh.upscaler_quality == Configuration::UpscalerQuality::Performance &&
	          fresh.upscaler_sharpness == 0.3f, "missing settings preserve defaults");
	fresh.upscaler_method = Configuration::UpscalerMethod::Off;
	fresh.upscaler_quality = Configuration::UpscalerQuality::Balanced;
	fresh.upscaler_sharpness = 0.7f;
	fresh.WriteSettings(&settings);
	settings.sync();
	Configuration loaded;
	loaded.ReadSettings(&settings);
	Check(loaded.ps5_pro_enabled, "Trinity preference persisted");
	Check(loaded.dlss_enabled && loaded.dlss_folder == fresh.dlss_folder, "DLSS settings persisted");
	Check(loaded.upscaler_method == Configuration::UpscalerMethod::Off &&
	          loaded.upscaler_quality == Configuration::UpscalerQuality::Balanced &&
	          loaded.upscaler_sharpness == 0.7f, "explicit user overrides preserved");
	Configuration copied;
	copied.CopyEmulatorSettingsFrom(loaded);
	Check(copied.ps5_pro_enabled, "Trinity preference copied per game");
	Check(copied.dlss_enabled && copied.dlss_folder == fresh.dlss_folder, "DLSS settings copied per game");
	Check(copied.upscaler_method == Configuration::UpscalerMethod::Off,
	      "copied per-game settings preserve override");
	std::puts("Launcher configuration regression tests passed");
	return 0;
}
