#ifndef LAUNCHER_INCLUDE_CONFIGURATION_H_
#define LAUNCHER_INCLUDE_CONFIGURATION_H_

#include "common/emulatorConfig.h"

#include <QByteArray>
#include <QChar>
#include <QColor>
#include <QJsonObject>
#include <QMetaEnum>
#include <QMetaType>
#include <QObject>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QVariant>

// Game images the launcher can pick directly, without a containing game folder.
inline bool IsNapsGameImagePath(const QString& path) {
	return path.endsWith(QStringLiteral(".ffpfsc"), Qt::CaseInsensitive) ||
	       path.endsWith(QStringLiteral(".exfat"), Qt::CaseInsensitive);
}

// ZArchive images are decompressed in-process by the emulator, so they never talk to the external
// NAPS helper and must not be gated on it.
inline bool IsGameImagePath(const QString& path) {
	return IsNapsGameImagePath(path) || path.endsWith(QStringLiteral(".zar"), Qt::CaseInsensitive);
}

template <class T>
inline QStringList EnumToList() {
	QStringList ret;
	auto        me    = QMetaEnum::fromType<T>();
	int         count = me.keyCount();
	for (int i = 0; i < count; i++) {
		auto key = QString(me.key(i));
		ret << (key.startsWith('R') && key.size() > 2 && key.at(1).isDigit()
		            ? key.remove('R').toLower()
		            : key);
	}
	return ret;
}

template <class T>
T TextToEnum(const QString& text) {
	auto me = QMetaEnum::fromType<T>();
	return static_cast<T>(me.keyToValue(
	    ((text.size() > 1 && text.at(0).isDigit()) ? 'R' + text.toUpper() : text).toUtf8().data()));
}

template <class T>
QString EnumToText(T value) {
	auto me  = QMetaEnum::fromType<T>();
	auto key = QString(me.valueToKey(static_cast<int>(value)));
	return (key.startsWith('R') && key.size() > 2 && key.at(1).isDigit() ? key.remove('R').toLower()
	                                                                     : key);
}

struct ControllerSettings {
	QString color;
	int     speaker_volume      = 50;
	int     vibration_intensity = 100;

	void WriteSettings(QSettings* s) const {
		s->setValue("controller_color", color);
		s->setValue("controller_speaker_volume", speaker_volume);
		s->setValue("controller_vibration_intensity", vibration_intensity);
	}

	void ReadSettings(QSettings* s) {
		const QColor saved_color(s->value("controller_color").toString());
		color = saved_color.isValid() ? saved_color.name(QColor::HexRgb) : QString {};
		const auto read_percent = [s](const char* key, int fallback) {
			bool      ok    = false;
			const int value = s->value(key, fallback).toInt(&ok);
			return ok ? qBound(0, value, 100) : fallback;
		};
		speaker_volume      = read_percent("controller_speaker_volume", 50);
		vibration_intensity = read_percent("controller_vibration_intensity", 100);
	}
};

class Configuration: public QObject {
	Q_OBJECT

public:
	static constexpr int DEFAULT_CONSOLE_LANGUAGE = 1;
	static constexpr int MAX_CONSOLE_LANGUAGE     = 29;

	enum class Resolution {
		R1280X720,
		R1920X1080,
		R2560X1440,
		R3840X2160,
	};
	Q_ENUM(Resolution)

	enum class ShaderOptimizationType { None, Size, Performance };
	Q_ENUM(ShaderOptimizationType)

	enum class PresentMode { Fifo, Mailbox, Immediate };
	Q_ENUM(PresentMode)

	enum class UpscalerMethod { Off, Fsr1, Fsr31 };
	Q_ENUM(UpscalerMethod)

	enum class UpscalerQuality { UltraQuality, Quality, Balanced, Performance };
	Q_ENUM(UpscalerQuality)

	// iGPU optimization presets (auto-detected at runtime; Force lets users opt in).
	enum class IgpuOptimization { Off, Auto, Force };
	Q_ENUM(IgpuOptimization)


	enum class PresentFilter { Nearest, Linear, Cubic };
	Q_ENUM(PresentFilter)

	enum class AspectRatio { Stretch, Fit16x9, Fit4x3, Integer };
	Q_ENUM(AspectRatio)

	enum class LogDirection { Silent, Console, File };
	Q_ENUM(LogDirection)

	enum class GameStatus { Unknown, InGame, Logo, DoesntBoot, MainMenu };
	Q_ENUM(GameStatus)

	Configuration() = default;

	QString    name;
	QString    title_id;    /* Serial / title id from sce_sys/param.json */
	QString    gameVersion; /* appVersion / contentVersion from sce_sys/param.json */
	QString    firmwareVer; /* requiredSystemSoftwareVersion from sce_sys/param.json */
	QString    basedir;     /* Game base directory */
	QString    game_path;   /* Launcher-unique game path */
	QString    artwork_icon_path;       /* Cached image artwork; not saved in settings */
	QString    artwork_background_path; /* Cached image artwork; not saved in settings */
	QString    addons_dir;  /* Global setting; not saved per game. */
	bool       custom_settings = false;
	GameStatus game_status     = GameStatus::Unknown;
	QString    game_comment;

	// Controller preferences always come from the global configuration.
	ControllerSettings controller;

	Resolution             screen_resolution           = Resolution::R1280X720;
	QString                user_name                   = "Kyty";
	int                    user_id                     = Config::DEFAULT_USER_ID;
	QString                audio_input_device;
	int                    gpu_index                   = -1;
	bool                   fullscreen_enabled          = false;
	bool                   hdr_enabled                 = false;
	bool                   hide_cursor_enabled         = false;
	bool                   readback_linear_images      = false;
	bool                   sync_raw_image_buffers      = false;
	bool                   tessellation_enabled        = false;
	bool                   trophy_enabled              = true;
	int                    trophy_duration_seconds     = 6;
	bool                   skip_notice_screen          = false;
	bool                   network_connected           = false;
	int                    vblank_frequency            = 60;
	int                    console_language            = DEFAULT_CONSOLE_LANGUAGE;
	bool                   vulkan_validation_enabled   = false;
	bool                   shader_validation_enabled   = false;
	ShaderOptimizationType shader_optimization_type    = ShaderOptimizationType::Performance;
	LogDirection           shader_log_direction        = LogDirection::Silent;
	QString                shader_log_folder           = "_Shaders";
	bool                   command_buffer_dump_enabled = false;
	QString                command_buffer_dump_folder  = "_Buffers";
	LogDirection           printf_direction            = LogDirection::Silent;
	QString                printf_output_file          = "_kyty.txt";
	bool                   profiler_enabled            = false;
	bool                   renderdoc_enabled           = false;
	bool                   amd_cpu_enabled             = false;
#if defined(_WIN32)
	bool red_zone_protection_enabled = false;
#endif
	bool ps5_pro_enabled = false;
	bool dlss_enabled = false;
	QString dlss_folder;
	UpscalerMethod upscaler_method    = UpscalerMethod::Fsr31;
	UpscalerQuality upscaler_quality  = UpscalerQuality::Performance;
	float upscaler_sharpness          = 0.3f;
	int  guest_render_width           = 0;
	int  guest_render_height          = 0;
	int  fsr_output_width             = 0;
	int  fsr_output_height            = 0;
	IgpuOptimization igpu_optimization  = IgpuOptimization::Auto;
	int  texture_lod_bias               = 0;
	PresentMode    present_mode    = PresentMode::Fifo;
	PresentFilter  present_filter  = PresentFilter::Linear;
	AspectRatio    aspect_ratio    = AspectRatio::Stretch;
	QStringList host_input_mapping;

	QString elf = QStringLiteral("eboot.bin");

	void CopyEmulatorSettingsFrom(const Configuration& other) {
		screen_resolution           = other.screen_resolution;
		user_name                   = other.user_name;
		user_id                     = other.user_id;
		audio_input_device          = other.audio_input_device;
		present_mode                = other.present_mode;
		gpu_index                   = other.gpu_index;
		fullscreen_enabled          = other.fullscreen_enabled;
		hdr_enabled                 = other.hdr_enabled;
		hide_cursor_enabled         = other.hide_cursor_enabled;
		readback_linear_images      = other.readback_linear_images;
		sync_raw_image_buffers      = other.sync_raw_image_buffers;
		tessellation_enabled        = other.tessellation_enabled;
		trophy_enabled              = other.trophy_enabled;
		trophy_duration_seconds     = other.trophy_duration_seconds;
		skip_notice_screen          = other.skip_notice_screen;
		network_connected           = other.network_connected;
		vblank_frequency            = other.vblank_frequency;
		console_language            = other.console_language;
		vulkan_validation_enabled   = other.vulkan_validation_enabled;
		shader_validation_enabled   = other.shader_validation_enabled;
		shader_optimization_type    = other.shader_optimization_type;
		shader_log_direction        = other.shader_log_direction;
		shader_log_folder           = other.shader_log_folder;
		command_buffer_dump_enabled = other.command_buffer_dump_enabled;
		command_buffer_dump_folder  = other.command_buffer_dump_folder;
		printf_direction            = other.printf_direction;
		printf_output_file          = other.printf_output_file;
		profiler_enabled            = other.profiler_enabled;
		renderdoc_enabled           = other.renderdoc_enabled;
		amd_cpu_enabled             = other.amd_cpu_enabled;
#if defined(_WIN32)
		red_zone_protection_enabled = other.red_zone_protection_enabled;
#endif
		ps5_pro_enabled    = other.ps5_pro_enabled;
		dlss_enabled = other.dlss_enabled;
		dlss_folder = other.dlss_folder;
		upscaler_method    = other.upscaler_method;
		upscaler_quality   = other.upscaler_quality;
		upscaler_sharpness = other.upscaler_sharpness;
		guest_render_width = other.guest_render_width;
		guest_render_height = other.guest_render_height;
		fsr_output_width   = other.fsr_output_width;
		fsr_output_height  = other.fsr_output_height;
		igpu_optimization  = other.igpu_optimization;
		texture_lod_bias   = other.texture_lod_bias;
		present_mode    = other.present_mode;
		present_filter  = other.present_filter;
		aspect_ratio    = other.aspect_ratio;
		host_input_mapping = other.host_input_mapping;
	}

	void CopyGameInfoFrom(const Configuration& other) {
		name            = other.name;
		title_id        = other.title_id;
		gameVersion     = other.gameVersion;
		firmwareVer     = other.firmwareVer;
		basedir         = other.basedir;
		game_path       = other.game_path;
		artwork_icon_path       = other.artwork_icon_path;
		artwork_background_path = other.artwork_background_path;
		custom_settings = other.custom_settings;
		game_status     = other.game_status;
		game_comment    = other.game_comment;
	}

	void CopyFrom(const Configuration& other) {
		CopyGameInfoFrom(other);
		CopyEmulatorSettingsFrom(other);
		elf = other.elf;
	}

	void WriteSettings(QSettings* s) const;
	void ReadSettings(QSettings* s);

	[[nodiscard]] QVariantMap GameSettings() const;
	// Call on a temporary configuration: validation can fail after loading values.
	bool SetGameSettings(const QJsonObject& settings, QString& error);

private:
	template <class Settings>
	void ReadGameSettingsValues(const Settings& s);
};

Q_DECLARE_METATYPE(Configuration*)

#endif /* LAUNCHER_INCLUDE_CONFIGURATION_H_ */
