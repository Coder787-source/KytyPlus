#include "common/emulatorConfig.h"

#include "common/assert.h"
#include "common/logging/log.h"

#include <algorithm>
#include <memory>

namespace Config {

static std::unique_ptr<ConfigOptions> g_config;

void Initialize() {
	EXIT_IF(g_config != nullptr);

	g_config = std::make_unique<ConfigOptions>();
}

void Shutdown() {
	g_config.reset();
}

void Load(const ConfigOptions& cfg) {
	EXIT_IF(g_config == nullptr);
	EXIT_IF(cfg.user_name.empty() || cfg.user_name.size() > MAX_USER_NAME_LENGTH);
	EXIT_IF(!IsConfiguredUserIdValid(cfg.user_id));
	EXIT_IF(cfg.controller_speaker_volume > 100 || cfg.controller_vibration_intensity > 100);

	*g_config = cfg;
}

void ApplyIgpuDefaults(bool integrated_gpu) {
	EXIT_IF(g_config == nullptr);

	if (!integrated_gpu) {
		return;
	}

	// Preserve the user-selected FSR setting. Per-frame upscaler resources are
	// retired by the presentation fence; iGPU defaults only affect LOD/present mode.
	bool changed = false;
	if (g_config->texture_lod_bias == 0) {
		g_config->texture_lod_bias = 1;
		changed                    = true;
	}
	// KytyPlus iGPU: Immediate/Mailbox present produced a black client area on the
	// Radeon 840M windowed path (game renders internally, nothing composed). FIFO is
	// the always-supported mode and was in effect for every verified-good run, so it
	// is a hard floor on integrated GPUs unless the user explicitly set it.
	if (g_config->present_mode != Config::PresentMode::Fifo) {
		g_config->present_mode = Config::PresentMode::Fifo;
		changed                = true;
	}
	if (changed) {
		LOGF("Config: integrated GPU detected â€” applied floor defaults: "
		     "texture LOD bias 1, present mode FIFO (upscaler setting preserved)\n");
	}
}

bool IsPs5Pro() {
	return g_config != nullptr && g_config->ps5_pro_enabled;
}

bool DlssEnabled() {
	return g_config != nullptr && g_config->dlss_enabled;
}

const std::filesystem::path& GetDlssFolder() {
	static const std::filesystem::path empty;
	return g_config ? g_config->dlss_folder : empty;
}

uint32_t GetDlssPreset() {
	return g_config ? g_config->dlss_preset : 0;
}

uint32_t GetScreenWidth() {
	return g_config->screen_width;
}

uint32_t GetScreenHeight() {
	return g_config->screen_height;
}

uint32_t GetGuestRenderWidth() {
	return g_config->guest_render_width;
}

uint32_t GetGuestRenderHeight() {
	return g_config->guest_render_height;
}

uint32_t GetFsrOutputWidth() {
	return g_config->fsr_output_width;
}

uint32_t GetFsrOutputHeight() {
	return g_config->fsr_output_height;
}

const std::string& GetUserName() {
	return g_config->user_name;
}

int32_t GetUserId() {
	return g_config->user_id;
}

const std::string& GetAudioInputDevice() {
	return g_config->audio_input_device;
}

const std::optional<ControllerColor>& GetControllerColor() {
	return g_config->controller_color;
}

uint32_t GetControllerSpeakerVolume() {
	return g_config->controller_speaker_volume;
}

uint32_t GetControllerVibrationIntensity() {
	return g_config->controller_vibration_intensity;
}

int32_t GetGpuIndex() {
	return g_config->gpu_index;
}

bool FullscreenEnabled() {
	return g_config->fullscreen_enabled;
}

bool HdrEnabled() {
	return g_config->hdr_enabled;
}

bool HideCursorEnabled() {
	return g_config->hide_cursor_enabled;
}

bool VrEnabled() {
	return g_config->vr_enabled;
}

bool AmdCpuEnabled() {
	return g_config->amd_cpu_enabled;
}

uint32_t GetVblankFrequency() {
	return std::clamp(g_config->vblank_frequency, 30u, 360u);
}

uint32_t GetConsoleLanguage() {
	return g_config->console_language;
}

bool VulkanValidationEnabled() {
	return g_config->vulkan_validation_enabled;
}

bool IsNetworkConnected() {
	return g_config->network_connected;
}

bool ShaderValidationEnabled() {
	return g_config->shader_validation_enabled;
}

ShaderOptimizationType GetShaderOptimizationType() {
	return g_config->shader_optimization_type;
}

LogDirection GetShaderLogDirection() {
	return g_config->shader_log_direction;
}

std::filesystem::path GetShaderLogFolder() {
	return g_config->shader_log_folder;
}

bool CommandBufferDumpEnabled() {
	return g_config->command_buffer_dump_enabled;
}

std::filesystem::path GetCommandBufferDumpFolder() {
	return g_config->command_buffer_dump_folder;
}

bool GraphicsDebugDumpEnabled() {
	return g_config->graphics_debug_dump_enabled;
}

LogDirection GetPrintfDirection() {
	return g_config->printf_direction;
}

std::filesystem::path GetPrintfOutputFile() {
	return g_config->printf_output_file;
}

bool ProfilerEnabled() {
	return g_config->profiler_enabled;
}

bool SpirvDebugPrintfEnabled() {
	return g_config->spirv_debug_printf_enabled;
}

bool GpuAssistedValidationEnabled() {
	return g_config->gpu_assisted_validation_enabled && g_config->vulkan_validation_enabled;
}

bool RenderDocEnabled() {
	return g_config->renderdoc_enabled;
}

bool NggRectlistDrawEnabled() {
	return g_config->ngg_rectlist_draw_enabled;
}

bool DccGpuClearEnabled() {
	return g_config->dcc_gpu_clear_enabled;
}

bool ReadbackLinearImagesEnabled() {
	return g_config->readback_linear_images;
}

bool SyncRawImageBuffersEnabled() {
	return g_config->sync_raw_image_buffers;
}

bool TessellationEnabled() {
	return g_config->tessellation_enabled;
}

bool TrophyEnabled() {
	return g_config->trophy_enabled;
}

uint32_t GetTrophyDurationSeconds() {
	return std::clamp(g_config->trophy_duration_seconds, 5u, 10u);
}

bool PlayGoHackEnabled() {
	return g_config->playgo_hack_enabled;
}

bool SkipNoticeScreen() {
	return g_config->skip_notice_screen;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
bool RedZoneProtectionEnabled() {
	return g_config->red_zone_protection_enabled;
}
#endif

const Keymap& GetKeymap() {
	return g_config->keymap;
}

PresentFilter GetPresentFilter() {
	return g_config->present_filter;
}

PresentMode GetPresentMode() {
	return g_config->present_mode;
}

AspectRatio GetAspectRatio() {
	return g_config->aspect_ratio;
}

uint32_t GetScreenshotHotkey() {
	return g_config->screenshot_hotkey;
}

std::filesystem::path GetScreenshotFolder() {
	return g_config->screenshot_folder;
}

bool AsyncPipelineCompilationEnabled() {
	return g_config->async_pipeline_compilation;
}

// --- iGPU optimization accessors ---

bool ForceIgpuMode() {
	return g_config->force_igpu_mode;
}

bool DisableIgpuMode() {
	return g_config->disable_igpu_mode;
}

ResolutionScale GetResolutionScale() {
	return g_config->resolution_scale;
}

int32_t GetTextureLodBias() {
	return g_config->texture_lod_bias;
}

bool UmaStagingBypass() {
	return g_config->uma_staging_bypass;
}

void SetUmaStagingBypass(bool value) {
	EXIT_IF(g_config == nullptr);
	g_config->uma_staging_bypass = value;
}

float GetResolutionScaleFactor() {
	switch (g_config->resolution_scale) {
		case ResolutionScale::Native:  return 1.0f;
		case ResolutionScale::Half:    return 0.5f;
		case ResolutionScale::Quarter: return 0.25f;
	}
	return 1.0f;
}

float GetRenderScale() {
	const float scale = g_config->render_scale;
	if (!(scale > 0.0f) || scale > 1.0f) {
		return 1.0f;
	}
	return scale;
}

// --- Upscaler accessors ---

UpscalerMethod GetUpscalerMethod() {
	return g_config->upscaler_method;
}

UpscalerQuality GetUpscalerQuality() {
	return g_config->upscaler_quality;
}

float GetUpscalerSharpness() {
	return std::clamp(g_config->upscaler_sharpness, 0.0f, 1.0f);
}

float GetUpscalerRenderScale() {
	switch (g_config->upscaler_quality) {
		case UpscalerQuality::UltraQuality: return 0.77f;
		case UpscalerQuality::Quality:      return 0.67f;
		case UpscalerQuality::Balanced:     return 0.59f;
		case UpscalerQuality::Performance:  return 0.50f;
	}
	return 0.67f;
}

bool DualSenseEnabled() {
	return g_config->dualsense_enabled;
}

bool NetworkOnlineEnabled() {
	return g_config->network_online_enabled;
}

bool UnimplementedStrictMode() {
	// Called from guard macros that may run before/without config init; default to the
	// non-fatal (soft) path so an early call cannot itself fault.
	return g_config != nullptr && g_config->strict_unimplemented_enabled;
}

const std::vector<std::string>& GetGuestArguments() {
	return g_config->guest_arguments;
}

} // namespace Config
