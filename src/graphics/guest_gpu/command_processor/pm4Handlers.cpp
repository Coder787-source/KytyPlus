#include "common/assert.h"
#include "common/hangTrace.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/skipInvalid.h"
#include "common/stringUtils.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/command_processor/pm4Dispatch.h"
#include "graphics/guest_gpu/command_processor/passCensus.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window.h"
#include "graphics/shader/shader.h"
#include "kernel/memory.h"
#include "libs/agc.h"
#include "libs/errno.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define KYTY_HW_CTX_PARSER_ARGS                                                                    \
	[[maybe_unused]] CommandProcessor &cp, uint32_t cmd_id, [[maybe_unused]] uint32_t cmd_offset,  \
	    const uint32_t *buffer, [[maybe_unused]] uint32_t dw
#define KYTY_HW_UC_PARSER_ARGS                                                                     \
	[[maybe_unused]] CommandProcessor &cp, uint32_t cmd_id, [[maybe_unused]] uint32_t cmd_offset,  \
	    const uint32_t *buffer, [[maybe_unused]] uint32_t dw
#define KYTY_HW_SH_PARSER_ARGS                                                                     \
	[[maybe_unused]] CommandProcessor &cp, uint32_t cmd_id, [[maybe_unused]] uint32_t cmd_offset,  \
	    const uint32_t *buffer, [[maybe_unused]] uint32_t dw

#define KYTY_HW_CTX_PARSER(f) uint32_t f(KYTY_HW_CTX_PARSER_ARGS)
#define KYTY_HW_UC_PARSER(f)  uint32_t f(KYTY_HW_UC_PARSER_ARGS)
#define KYTY_HW_SH_PARSER(f)  uint32_t f(KYTY_HW_SH_PARSER_ARGS)

#define KYTY_HW_CTX_INDIRECT_ARGS                                                                  \
	CommandProcessor &cp, [[maybe_unused]] uint32_t cmd_offset, uint32_t value
#define KYTY_HW_UC_INDIRECT_ARGS                                                                   \
	CommandProcessor &cp, [[maybe_unused]] uint32_t cmd_offset, uint32_t value
#define KYTY_HW_SH_INDIRECT_ARGS                                                                   \
	CommandProcessor &cp, [[maybe_unused]] uint32_t cmd_offset, uint32_t value

#define KYTY_CP_OP_PARSER_ARGS                                                                     \
	[[maybe_unused]] CommandProcessor &cp, [[maybe_unused]] uint32_t cmd_id,                       \
	    [[maybe_unused]] const uint32_t *buffer, [[maybe_unused]] uint32_t dw,                     \
	    [[maybe_unused]] uint32_t num_dw
#define KYTY_CP_OP_PARSER(f) uint32_t f(KYTY_CP_OP_PARSER_ARGS)

namespace Libs::Graphics {

namespace {

constexpr uint32_t GcrGl2MetadataInvalidate = 1u << 1u;
constexpr uint32_t GcrGl0VectorInvalidate   = 1u << 2u;
constexpr uint32_t GcrGl1Invalidate         = 1u << 3u;
constexpr uint32_t GcrGl2Unshared           = 1u << 4u;
constexpr uint32_t GcrGl2Invalidate         = 1u << 8u;
constexpr uint32_t GcrGl2Writeback          = 1u << 9u;
constexpr uint32_t GcrOrder012              = 1u << 10u;
constexpr uint32_t GcrOrder210              = 2u << 10u;
constexpr uint32_t GcrKnownMask             = GcrGl2MetadataInvalidate | GcrGl0VectorInvalidate |
                                              GcrGl1Invalidate | GcrGl2Unshared | GcrGl2Invalidate |
                                              GcrGl2Writeback | GcrOrder012 | GcrOrder210;
constexpr uint32_t RegisterSelectorMask     = 0x70000000u;

constexpr uint32_t NormalizeRegisterOffset(uint32_t raw_offset) {
	return raw_offset & ~RegisterSelectorMask;
}

bool ReleaseMemGcrNeedsBarrier(uint32_t eop_event_type, uint32_t gcr_cntl) {
	return eop_event_type != 0x28u ||
	       (gcr_cntl & (GcrGl2MetadataInvalidate | GcrGl0VectorInvalidate | GcrGl1Invalidate |
	                    GcrGl2Invalidate | GcrGl2Writeback)) != 0;
}

uint32_t ReleaseMemCacheActionFromGcr(uint32_t gcr_cntl) {
	return ((gcr_cntl & GcrGl2Writeback) != 0 ? 0x38u : 0x00u);
}

void LogUnknownReleaseMemGcr(uint32_t gcr_cntl) {
	const uint32_t unknown = (gcr_cntl & ~GcrKnownMask);
	if (unknown != 0) {
		LOGF("\t warning: release_mem uses unknown GCR bits: 0x%04" PRIx32 "\n", unknown);
	}
}

} // namespace

// SET_*_REG_INDIRECT pairs can be GPU-written. They are read once, synchronized, before any
// register is applied (CommandProcessor::ReadRegisterPairs); register setters do not touch guest
// memory, so the copy stays current.
static const uint32_t* ReadIndirectRegisterPairs(CommandProcessor& cp, const uint32_t* address,
                                                 uint32_t num_regs) {
	return cp.ReadRegisterPairs(reinterpret_cast<uint64_t>(address), num_regs);
}

// Frame counters of the parse: a reference front (KYTY_CP_SEQ_VERIFY) parses every packet a
// second time and does not count.
static void CountFrameWork(const CommandProcessor& cp, Profiler::FrameWork work) {
	if (!cp.IsReferenceFront()) {
		Profiler::CountFrameWork(work);
	}
}

static HW::BlendControl DecodeBlendControl(uint32_t value) {
	HW::BlendControl r {};

	r.color_srcblend       = KYTY_PM4_GET(value, CB_BLEND0_CONTROL, COLOR_SRCBLEND);
	r.color_comb_fcn       = KYTY_PM4_GET(value, CB_BLEND0_CONTROL, COLOR_COMB_FCN);
	r.color_destblend      = KYTY_PM4_GET(value, CB_BLEND0_CONTROL, COLOR_DESTBLEND);
	r.alpha_srcblend       = KYTY_PM4_GET(value, CB_BLEND0_CONTROL, ALPHA_SRCBLEND);
	r.alpha_comb_fcn       = KYTY_PM4_GET(value, CB_BLEND0_CONTROL, ALPHA_COMB_FCN);
	r.alpha_destblend      = KYTY_PM4_GET(value, CB_BLEND0_CONTROL, ALPHA_DESTBLEND);
	r.separate_alpha_blend = KYTY_PM4_GET(value, CB_BLEND0_CONTROL, SEPARATE_ALPHA_BLEND) != 0;
	r.enable               = KYTY_PM4_GET(value, CB_BLEND0_CONTROL, ENABLE) != 0;

	return r;
}

static HW::ClipControl DecodeClipControl(uint32_t value) {
	HW::ClipControl r {};

	r.user_clip_planes          = KYTY_PM4_GET(value, PA_CL_CLIP_CNTL, UCP_ENA);
	r.user_clip_plane_mode      = KYTY_PM4_GET(value, PA_CL_CLIP_CNTL, PS_UCP_MODE);
	r.dx_clip_space             = KYTY_PM4_GET(value, PA_CL_CLIP_CNTL, DX_CLIP_SPACE_DEF) != 0;
	r.vertex_kill_any           = KYTY_PM4_GET(value, PA_CL_CLIP_CNTL, VTX_KILL_OR) != 0;
	r.min_z_clip_disable        = KYTY_PM4_GET(value, PA_CL_CLIP_CNTL, ZCLIP_NEAR_DISABLE) != 0;
	r.max_z_clip_disable        = KYTY_PM4_GET(value, PA_CL_CLIP_CNTL, ZCLIP_FAR_DISABLE) != 0;
	r.user_clip_plane_negate_y  = KYTY_PM4_GET(value, PA_CL_CLIP_CNTL, PS_UCP_Y_SCALE_NEG) != 0;
	r.clip_disable              = KYTY_PM4_GET(value, PA_CL_CLIP_CNTL, CLIP_DISABLE) != 0;
	r.user_clip_plane_cull_only = KYTY_PM4_GET(value, PA_CL_CLIP_CNTL, UCP_CULL_ONLY_ENA) != 0;
	r.cull_on_clipping_error_disable =
	    KYTY_PM4_GET(value, PA_CL_CLIP_CNTL, DIS_CLIP_ERR_DETECT) != 0;
	r.linear_attribute_clip_enable =
	    KYTY_PM4_GET(value, PA_CL_CLIP_CNTL, DX_LINEAR_ATTR_CLIP_ENA) != 0;
	r.force_viewport_index_from_vs_enable =
	    KYTY_PM4_GET(value, PA_CL_CLIP_CNTL, VTE_VPORT_PROVOKE_DISABLE) != 0;

	return r;
}

static HW::ColorControl DecodeColorControl(uint32_t value) {
	HW::ColorControl r {};
	r.mode = KYTY_PM4_GET(value, CB_COLOR_CONTROL, MODE);
	r.op   = KYTY_PM4_GET(value, CB_COLOR_CONTROL, ROP3);
	return r;
}

static HW::DepthControl DecodeDepthControl(uint32_t value) {
	HW::DepthControl r {};

	r.stencil_enable      = KYTY_PM4_GET(value, DB_DEPTH_CONTROL, STENCIL_ENABLE) != 0;
	r.z_enable            = KYTY_PM4_GET(value, DB_DEPTH_CONTROL, Z_ENABLE) != 0;
	r.z_write_enable      = KYTY_PM4_GET(value, DB_DEPTH_CONTROL, Z_WRITE_ENABLE) != 0;
	r.depth_bounds_enable = KYTY_PM4_GET(value, DB_DEPTH_CONTROL, DEPTH_BOUNDS_ENABLE) != 0;
	r.zfunc               = KYTY_PM4_GET(value, DB_DEPTH_CONTROL, ZFUNC);
	r.backface_enable     = KYTY_PM4_GET(value, DB_DEPTH_CONTROL, BACKFACE_ENABLE) != 0;
	r.stencilfunc         = KYTY_PM4_GET(value, DB_DEPTH_CONTROL, STENCILFUNC);
	r.stencilfunc_bf      = KYTY_PM4_GET(value, DB_DEPTH_CONTROL, STENCILFUNC_BF);

	return r;
}

static HW::ModeControl DecodeModeControl(uint32_t value) {
	HW::ModeControl r {};

	r.cull_front           = KYTY_PM4_GET(value, PA_SU_SC_MODE_CNTL, CULL_FRONT) != 0;
	r.cull_back            = KYTY_PM4_GET(value, PA_SU_SC_MODE_CNTL, CULL_BACK) != 0;
	r.face                 = KYTY_PM4_GET(value, PA_SU_SC_MODE_CNTL, FACE) != 0;
	r.poly_mode            = KYTY_PM4_GET(value, PA_SU_SC_MODE_CNTL, POLY_MODE);
	r.polymode_front_ptype = KYTY_PM4_GET(value, PA_SU_SC_MODE_CNTL, POLYMODE_FRONT_PTYPE);
	r.polymode_back_ptype  = KYTY_PM4_GET(value, PA_SU_SC_MODE_CNTL, POLYMODE_BACK_PTYPE);
	r.poly_offset_front_enable =
	    KYTY_PM4_GET(value, PA_SU_SC_MODE_CNTL, POLY_OFFSET_FRONT_ENABLE) != 0;
	r.poly_offset_back_enable =
	    KYTY_PM4_GET(value, PA_SU_SC_MODE_CNTL, POLY_OFFSET_BACK_ENABLE) != 0;
	r.vtx_window_offset_enable =
	    KYTY_PM4_GET(value, PA_SU_SC_MODE_CNTL, VTX_WINDOW_OFFSET_ENABLE) != 0;
	r.provoking_vtx_last = KYTY_PM4_GET(value, PA_SU_SC_MODE_CNTL, PROVOKING_VTX_LAST) != 0;
	r.persp_corr_dis     = KYTY_PM4_GET(value, PA_SU_SC_MODE_CNTL, PERSP_CORR_DIS) != 0;

	return r;
}

static HW::RenderControl DecodeRenderControl(uint32_t value) {
	HW::RenderControl r {};

	r.depth_clear_enable   = KYTY_PM4_GET(value, DB_RENDER_CONTROL, DEPTH_CLEAR_ENABLE) != 0;
	r.stencil_clear_enable = KYTY_PM4_GET(value, DB_RENDER_CONTROL, STENCIL_CLEAR_ENABLE) != 0;
	r.resummarize_enable   = KYTY_PM4_GET(value, DB_RENDER_CONTROL, RESUMMARIZE_ENABLE) != 0;
	r.stencil_compress_disable =
	    KYTY_PM4_GET(value, DB_RENDER_CONTROL, STENCIL_COMPRESS_DISABLE) != 0;
	r.depth_compress_disable = KYTY_PM4_GET(value, DB_RENDER_CONTROL, DEPTH_COMPRESS_DISABLE) != 0;
	r.copy_depth_to_color = KYTY_PM4_GET(value, DB_RENDER_CONTROL, COPY_DEPTH_TO_COLOR) != 0;
	r.copy_stencil_to_color =
	    KYTY_PM4_GET(value, DB_RENDER_CONTROL, COPY_STENCIL_TO_COLOR) != 0;
	r.copy_centroid          = KYTY_PM4_GET(value, DB_RENDER_CONTROL, COPY_CENTROID) != 0;
	r.copy_sample            = KYTY_PM4_GET(value, DB_RENDER_CONTROL, COPY_SAMPLE);

	return r;
}

static HW::ScanModeControl DecodeScanModeControl(uint32_t value) {
	HW::ScanModeControl r {};

	r.msaa_enable          = KYTY_PM4_GET(value, PA_SC_MODE_CNTL_0, MSAA_ENABLE) != 0;
	r.vport_scissor_enable = KYTY_PM4_GET(value, PA_SC_MODE_CNTL_0, VPORT_SCISSOR_ENABLE) != 0;
	r.line_stipple_enable  = KYTY_PM4_GET(value, PA_SC_MODE_CNTL_0, LINE_STIPPLE_ENABLE) != 0;

	return r;
}

static HW::StencilControl DecodeStencilControl(uint32_t value) {
	HW::StencilControl r {};

	r.stencil_fail     = KYTY_PM4_GET(value, DB_STENCIL_CONTROL, STENCILFAIL);
	r.stencil_zpass    = KYTY_PM4_GET(value, DB_STENCIL_CONTROL, STENCILZPASS);
	r.stencil_zfail    = KYTY_PM4_GET(value, DB_STENCIL_CONTROL, STENCILZFAIL);
	r.stencil_fail_bf  = KYTY_PM4_GET(value, DB_STENCIL_CONTROL, STENCILFAIL_BF);
	r.stencil_zpass_bf = KYTY_PM4_GET(value, DB_STENCIL_CONTROL, STENCILZPASS_BF);
	r.stencil_zfail_bf = KYTY_PM4_GET(value, DB_STENCIL_CONTROL, STENCILZFAIL_BF);

	return r;
}

static HW::AaConfig ParseAaConfig(uint32_t value) {
	HW::AaConfig r;

	r.msaa_num_samples      = KYTY_PM4_GET(value, PA_SC_AA_CONFIG, MSAA_NUM_SAMPLES);
	r.aa_mask_centroid_dtmn = KYTY_PM4_GET(value, PA_SC_AA_CONFIG, AA_MASK_CENTROID_DTMN) != 0;
	r.max_sample_dist       = KYTY_PM4_GET(value, PA_SC_AA_CONFIG, MAX_SAMPLE_DIST);
	r.msaa_exposed_samples  = KYTY_PM4_GET(value, PA_SC_AA_CONFIG, MSAA_EXPOSED_SAMPLES);

	return r;
}

KYTY_HW_CTX_PARSER(HwCtxSetAaConfig) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::PA_SC_AA_CONFIG);

	cp.GetCtx().SetAaConfig(ParseAaConfig(buffer[0]));

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetAaSampleControl) {
	if (cmd_id == 0xc0016900 && cmd_offset >= Pm4::PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0 &&
	    cmd_offset < Pm4::PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0 + 16) {
		auto r = cp.GetCtx().GetAaSampleControl();
		r.locations[cmd_offset - Pm4::PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0] = buffer[0];
		cp.GetCtx().SetAaSampleControl(r);
		return 1;
	}

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0106900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0);

	uint32_t count = 1;

	if (dw >= 20 && buffer[16] == 0xc0026900 && buffer[17] == Pm4::PA_SC_CENTROID_PRIORITY_0) {
		count = 20;

		HW::AaSampleControl r;

		memcpy(r.locations, buffer, static_cast<size_t>(16) * 4);

		r.centroid_priority =
		    static_cast<uint64_t>(buffer[18]) | (static_cast<uint64_t>(buffer[19]) << 32u);

		cp.GetCtx().SetAaSampleControl(r);
	} else {
		KYTY_NOT_IMPLEMENTED;
	}

	return count;
}

KYTY_HW_CTX_PARSER(HwCtxSetCentroidPriority) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;
	auto r          = cp.GetCtx().GetAaSampleControl();

	for (uint32_t i = 0; i < num_values; i++) {
		auto offset = cmd_offset + i;
		switch (offset) {
			case Pm4::PA_SC_CENTROID_PRIORITY_0:
				r.centroid_priority = (r.centroid_priority & 0xffffffff00000000ull) | buffer[i];
				break;
			case Pm4::PA_SC_CENTROID_PRIORITY_1:
				r.centroid_priority = (r.centroid_priority & 0x00000000ffffffffull) |
				                      (static_cast<uint64_t>(buffer[i]) << 32u);
				break;
			default: break;
		}
	}

	cp.GetCtx().SetAaSampleControl(r);

	return num_values;
}

// PA_SC_AA_MASK: kept for KYTY_AA_MASK_COVERAGE=1 (default off, startup; aaMaskCoverage.h, from the
// GT7 fork's fc4111066), ignored otherwise as before.
static void HwCtxSetAaMaskRegister(CommandProcessor& cp, uint32_t cmd_offset, uint32_t value) {
	static const bool kept = [] {
		const char* text = std::getenv("KYTY_AA_MASK_COVERAGE");
		return text != nullptr && text[0] != '\0' && text[0] != '0';
	}();
	if (!kept) return;
	if (cmd_offset == Pm4::PA_SC_AA_MASK_X0Y0_X1Y0) {
		cp.GetCtx().SetAaMask(0, value);
	} else if (cmd_offset == Pm4::PA_SC_AA_MASK_X0Y1_X1Y1) {
		cp.GetCtx().SetAaMask(1, value);
	}
}

// DB_ALPHA_TO_MASK as alpha-to-coverage (upstream 13b291f99). KYTY_ALPHA_TO_MASK=0 ignores the
// register as before (no coverage from alpha, early depth tests kept).
static bool AlphaToMaskHonoured() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_ALPHA_TO_MASK");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

static void HwCtxIgnoreDisabledUserClipPlane(CommandProcessor& cp, uint32_t value) {
	EXIT_NOT_IMPLEMENTED(value != 0 || cp.GetCtx().GetClipControl().user_clip_planes != 0);
}

// VGT_DRAW_PAYLOAD_CNTL and PA_CL_OBJPRIM_ID_CNTL: kept for the hardware ObjPrimID write
// (KYTY_OBJPRIM_ID). Only the first register of a SET_CONTEXT_REG run is the named one.
static void HwCtxSetDrawPayloadControlValue(CommandProcessor& cp, uint32_t value) {
	cp.GetCtx().SetDrawPayloadControl(value);
}

static void HwCtxSetObjprimIdControlValue(CommandProcessor& cp, uint32_t value) {
	cp.GetCtx().SetObjprimIdControl(value);
}

static void HwCtxIgnorePrimitiveIdReset([[maybe_unused]] uint32_t value) {}

static void HwCtxIgnoreVtxControl([[maybe_unused]] uint32_t value) {}

static void HwCtxSetDepthBoundsRegister(CommandProcessor& cp, uint32_t cmd_offset, uint32_t value) {
	auto& ctx    = cp.GetCtx();
	auto  fvalue = *reinterpret_cast<const float*>(&value);

	switch (cmd_offset) {
		case Pm4::DB_DEPTH_BOUNDS_MIN: ctx.SetDepthBoundsMin(fvalue); break;
		case Pm4::DB_DEPTH_BOUNDS_MAX: ctx.SetDepthBoundsMax(fvalue); break;
		default: EXIT("unknown depth bounds register: 0x%08" PRIx32 "\n", cmd_offset);
	}
}

static void HwCtxSetDepthMetadataRegister(CommandProcessor& cp, uint32_t cmd_offset,
                                         uint32_t value) {
	if (cmd_offset == Pm4::DB_COUNT_CONTROL) {
		cp.GetCtx().SetDepthCountControl(value);
		return;
	}
	if (cmd_offset == Pm4::DB_RENDER_OVERRIDE) {
		HW::DepthRenderOverride control;
		control.force_z_valid       = (value & 0x20000000u) != 0;
		control.force_z_dirty       = (value & 0x08000000u) != 0;
		control.force_stencil_valid = (value & 0x40000000u) != 0;
		control.force_stencil_dirty = (value & 0x10000000u) != 0;
		cp.GetCtx().SetDepthRenderOverride(control);
	}
}

static void HwCtxIgnoreFovWindow([[maybe_unused]] uint32_t value) {}

static void HwCtxIgnoreFsrRegister([[maybe_unused]] uint32_t cmd_offset,
                                   [[maybe_unused]] uint32_t value) {}

static void HwCtxIgnoreScanModeControl1([[maybe_unused]] uint32_t value) {}

static void HwCtxIgnorePaScExtendedControl([[maybe_unused]] uint32_t cmd_offset,
                                           [[maybe_unused]] uint32_t value) {}

static void HwCtxIgnoreCbDccControl([[maybe_unused]] uint32_t value) {}

static void HwCtxIgnorePointState([[maybe_unused]] uint32_t cmd_offset,
                                  [[maybe_unused]] uint32_t value) {}

static void HwCtxIgnoreBorderColorTableAddr([[maybe_unused]] uint32_t cmd_offset,
                                            [[maybe_unused]] uint32_t value) {}

static void HwCtxIgnoreSpiTmpringSize(uint32_t value) {
	static std::atomic<uint32_t> log_count {0};
	if (log_count.fetch_add(1, std::memory_order_relaxed) < 4) {
		LOGF("\t temporary: accepting SPI_TMPRING_SIZE = 0x%08" PRIx32 "\n", value);
	}
}

KYTY_HW_CTX_PARSER(HwCtxSetSpiTmpringSize) {
	auto reg_num = (cmd_id >> 16u) & 0x3fffu;

	EXIT_NOT_IMPLEMENTED(reg_num != 1);

	HwCtxIgnoreSpiTmpringSize(buffer[0]);

	return 1;
}

static bool HwCtxIsFakeRegister(uint32_t cmd_offset) {
	switch (cmd_offset) {
		case Pm4::CX_NOP: return true;
		default: return false;
	}
}

static void HwCtxIgnoreFakeRegister([[maybe_unused]] uint32_t cmd_offset,
                                    [[maybe_unused]] uint32_t value) {}

static bool HwCtxTrySetFakeRegister(uint32_t cmd_offset, uint32_t value) {
	if (!HwCtxIsFakeRegister(cmd_offset)) {
		return false;
	}

	if (cmd_offset != Pm4::CX_NOP) {
		HwCtxIgnoreFakeRegister(cmd_offset, value);
	}

	return true;
}

KYTY_HW_CTX_PARSER(HwCtxSetDepthBounds) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	for (uint32_t i = 0; i < num_values; i++) {
		HwCtxSetDepthBoundsRegister(cp, cmd_offset + i, buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetDepthMetadataRegisters) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	for (uint32_t i = 0; i < num_values; i++) {
		HwCtxSetDepthMetadataRegister(cp, cmd_offset + i, buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetBorderColorTableAddr) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	for (uint32_t i = 0; i < num_values; i++) {
		HwCtxIgnoreBorderColorTableAddr(cmd_offset + i, buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetPaScExtendedControl) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	for (uint32_t i = 0; i < num_values; i++) {
		HwCtxIgnorePaScExtendedControl(cmd_offset + i, buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetCbDccControl) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	for (uint32_t i = 0; i < num_values; i++) {
		HwCtxIgnoreCbDccControl(buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetPointState) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	for (uint32_t i = 0; i < num_values; i++) {
		HwCtxIgnorePointState(cmd_offset + i, buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetDrawPayloadControl) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	// Only the first value is VGT_DRAW_PAYLOAD_CNTL; the following registers stay ignored.
	if (num_values != 0) {
		HwCtxSetDrawPayloadControlValue(cp, buffer[0]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetObjprimIdControl) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	// Only the first value is PA_CL_OBJPRIM_ID_CNTL; the following registers stay ignored.
	if (num_values != 0) {
		HwCtxSetObjprimIdControlValue(cp, buffer[0]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetPrimitiveIdReset) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	for (uint32_t i = 0; i < num_values; i++) {
		HwCtxIgnorePrimitiveIdReset(buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetVtxControl) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	for (uint32_t i = 0; i < num_values; i++) {
		HwCtxIgnoreVtxControl(buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetFovWindow) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	for (uint32_t i = 0; i < num_values; i++) {
		HwCtxIgnoreFovWindow(buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetScanModeControl1) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	for (uint32_t i = 0; i < num_values; i++) {
		HwCtxIgnoreScanModeControl1(buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetAaMask) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	for (uint32_t i = 0; i < num_values; i++) {
		HwCtxSetAaMaskRegister(cp, cmd_offset + i, buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetBlendControl) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);

	uint32_t param = (cmd_offset - Pm4::CB_BLEND0_CONTROL) / 1;

	cp.GetCtx().SetBlendControl(param, DecodeBlendControl(buffer[0]));

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetClipControl) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::PA_CL_CLIP_CNTL);

	cp.GetCtx().SetClipControl(DecodeClipControl(buffer[0]));

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetColorControl) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::CB_COLOR_CONTROL);

	cp.GetCtx().SetColorControl(DecodeColorControl(buffer[0]));

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetColorInfo) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0016900);

	uint32_t param = (cmd_offset - Pm4::CB_COLOR0_INFO) / 15;

	HW::ColorInfo r;
	r.format =
	    static_cast<Prospero::ChannelLayout>(KYTY_PM4_GET(buffer[0], CB_COLOR0_INFO, FORMAT));
	r.channel_type =
	    static_cast<Prospero::ChannelType>(KYTY_PM4_GET(buffer[0], CB_COLOR0_INFO, NUMBER_TYPE));
	r.channel_order =
	    static_cast<Prospero::ChannelOrder>(KYTY_PM4_GET(buffer[0], CB_COLOR0_INFO, COMP_SWAP));
	r.cmask_fast_clear_enable  = KYTY_PM4_GET(buffer[0], CB_COLOR0_INFO, FAST_CLEAR) != 0;
	r.fmask_compression_enable = KYTY_PM4_GET(buffer[0], CB_COLOR0_INFO, COMPRESSION) != 0;
	r.blend_clamp              = KYTY_PM4_GET(buffer[0], CB_COLOR0_INFO, BLEND_CLAMP) != 0;
	r.blend_bypass             = KYTY_PM4_GET(buffer[0], CB_COLOR0_INFO, BLEND_BYPASS) != 0;
	r.round_mode               = KYTY_PM4_GET(buffer[0], CB_COLOR0_INFO, ROUND_MODE) != 0;
	r.fmask_data_compression_disable =
	    KYTY_PM4_GET(buffer[0], CB_COLOR0_INFO, FMASK_COMPRESSION_DISABLE) != 0;
	r.fmask_one_frag_mode = KYTY_PM4_GET(buffer[0], CB_COLOR0_INFO, FMASK_COMPRESS_1FRAG_ONLY) != 0;
	r.dcc_compression_enable = KYTY_PM4_GET(buffer[0], CB_COLOR0_INFO, DCC_ENABLE) != 0;

	cp.GetCtx().SetColorInfo(param, r);

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetDepthClear) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::DB_DEPTH_CLEAR);

	cp.GetCtx().SetDepthClearValue(*reinterpret_cast<const float*>(buffer));

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetDepthControl) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::DB_DEPTH_CONTROL);

	cp.GetCtx().SetDepthControl(DecodeDepthControl(buffer[0]));

	return 1;
}

static void HwCtxSetDepthShadingRateEncodingRegister(CommandProcessor& cp, uint32_t value) {
	const auto shading_rate_encoding =
	    KYTY_PM4_GET(value, DB_SHADING_RATE_ENCODING, SHADING_RATE_ENCODING);
	EXIT_NOT_IMPLEMENTED(shading_rate_encoding > 2u);

	auto& ctx                       = cp.GetCtx();
	auto  target                    = ctx.GetDepthRenderTarget();
	target.shading_rate_encoding    = static_cast<uint8_t>(shading_rate_encoding);
	ctx.SetDepthRenderTarget(target);
}

static HW::EqaaControl ParseEqaaControl(uint32_t value) {
	HW::EqaaControl r;

	r.max_anchor_samples         = KYTY_PM4_GET(value, DB_EQAA, MAX_ANCHOR_SAMPLES);
	r.ps_iter_samples            = KYTY_PM4_GET(value, DB_EQAA, PS_ITER_SAMPLES);
	r.mask_export_num_samples    = KYTY_PM4_GET(value, DB_EQAA, MASK_EXPORT_NUM_SAMPLES);
	r.alpha_to_mask_num_samples  = KYTY_PM4_GET(value, DB_EQAA, ALPHA_TO_MASK_NUM_SAMPLES);
	r.high_quality_intersections = KYTY_PM4_GET(value, DB_EQAA, HIGH_QUALITY_INTERSECTIONS) != 0;
	r.incoherent_eqaa_reads      = KYTY_PM4_GET(value, DB_EQAA, INCOHERENT_EQAA_READS) != 0;
	r.interpolate_comp_z         = KYTY_PM4_GET(value, DB_EQAA, INTERPOLATE_COMP_Z) != 0;
	r.static_anchor_associations = KYTY_PM4_GET(value, DB_EQAA, STATIC_ANCHOR_ASSOCIATIONS) != 0;

	return r;
}

KYTY_HW_CTX_PARSER(HwCtxSetEqaaControl) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::DB_EQAA);

	cp.GetCtx().SetEqaaControl(ParseEqaaControl(buffer[0]));

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetGenericScissor) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;
	EXIT_NOT_IMPLEMENTED(num_values == 0);
	EXIT_NOT_IMPLEMENTED(cmd_offset < Pm4::PA_SC_GENERIC_SCISSOR_TL);
	EXIT_NOT_IMPLEMENTED(cmd_offset + num_values - 1u > Pm4::PA_SC_GENERIC_SCISSOR_BR);

	for (uint32_t i = 0; i < num_values; i++) {
		g_hw_ctx_indirect_func[(cmd_offset + i) & (Pm4::CX_NUM - 1)](cp, cmd_offset + i, buffer[i]);
	}

	return num_values;
}

static int ParseScissorCoord15(uint32_t value) {
	return static_cast<int16_t>(static_cast<uint16_t>(value & 0x7fffu));
}

KYTY_HW_CTX_PARSER(HwCtxSetViewportScissor) {
	auto reg_num = (cmd_id >> 16u) & 0x3fffu;
	EXIT_NOT_IMPLEMENTED(reg_num == 0);
	EXIT_NOT_IMPLEMENTED(cmd_offset < Pm4::PA_SC_VPORT_SCISSOR_0_TL);
	EXIT_NOT_IMPLEMENTED(cmd_offset + reg_num - 1u > Pm4::PA_SC_VPORT_SCISSOR_15_BR);

	for (uint32_t i = 0; i < reg_num; i++) {
		const auto reg      = cmd_offset + i;
		const auto viewport = (reg - Pm4::PA_SC_VPORT_SCISSOR_0_TL) / 2u;
		const auto value    = buffer[i];

		EXIT_NOT_IMPLEMENTED(viewport >= 16);
		if (((reg - Pm4::PA_SC_VPORT_SCISSOR_0_TL) % 2u) == 0) {
			const int  left                  = ParseScissorCoord15(value);
			const int  top                   = ParseScissorCoord15(value >> 16u);
			const bool window_offset_disable = (value & 0x80000000u) != 0;
			cp.GetCtx().SetViewportScissorTL(viewport, left, top, !window_offset_disable);
		} else {
			const int right  = ParseScissorCoord15(value);
			const int bottom = ParseScissorCoord15(value >> 16u);
			cp.GetCtx().SetViewportScissorBR(viewport, right, bottom);
		}
	}

	return reg_num;
}

static void HwCtxSetClipRectRegister(CommandProcessor& cp, uint32_t cmd_offset, uint32_t value) {
	auto& ctx = cp.GetCtx();
	if (cmd_offset == Pm4::PA_SC_CLIPRECT_RULE) {
		ctx.SetClipRectRule(static_cast<uint16_t>(value & 0xffffu));
		return;
	}

	if (cmd_offset >= Pm4::PA_SC_CLIPRECT_0_TL && cmd_offset < Pm4::PA_SC_CLIPRECT_0_TL + 8u) {
		const uint32_t rect_id = (cmd_offset - Pm4::PA_SC_CLIPRECT_0_TL) / 2u;
		if (((cmd_offset - Pm4::PA_SC_CLIPRECT_0_TL) & 1u) == 0) {
			const int  left                  = ParseScissorCoord15(value);
			const int  top                   = ParseScissorCoord15(value >> 16u);
			const bool window_offset_disable = (value & 0x80000000u) != 0;
			ctx.SetClipRectTL(rect_id, left, top, !window_offset_disable);
		} else {
			const int right  = ParseScissorCoord15(value);
			const int bottom = ParseScissorCoord15(value >> 16u);
			ctx.SetClipRectBR(rect_id, right, bottom);
		}
		return;
	}

	EXIT("unknown clip-rect register: 0x%08" PRIx32 "\n", cmd_offset);
}

KYTY_HW_CTX_PARSER(HwCtxSetClipRect) {
	const auto value_count = (cmd_id >> 16u) & 0x3fffu;
	EXIT_NOT_IMPLEMENTED(value_count == 0);
	EXIT_NOT_IMPLEMENTED(cmd_offset < Pm4::PA_SC_CLIPRECT_RULE);
	EXIT_NOT_IMPLEMENTED(cmd_offset + value_count > Pm4::PA_SC_CLIPRECT_0_TL + 8u);

	for (uint32_t i = 0; i < value_count; i++) {
		HwCtxSetClipRectRegister(cp, cmd_offset + i, buffer[i]);
	}

	return value_count;
}

KYTY_HW_CTX_PARSER(HwCtxSetHardwareScreenOffset) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::PA_SU_HARDWARE_SCREEN_OFFSET);

	// uint32_t x = static_cast<uint16_t>(buffer[0] & 0xffffu);
	// uint32_t y = static_cast<uint16_t>((buffer[0] >> 16u) & 0xffffu);

	uint32_t x = KYTY_PM4_GET(buffer[0], PA_SU_HARDWARE_SCREEN_OFFSET, HW_SCREEN_OFFSET_X);
	uint32_t y = KYTY_PM4_GET(buffer[0], PA_SU_HARDWARE_SCREEN_OFFSET, HW_SCREEN_OFFSET_Y);

	cp.GetCtx().SetHardwareScreenOffset(x, y);

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetWindowOffset) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::PA_SC_WINDOW_OFFSET);

	int offset_x = static_cast<int16_t>(
	    static_cast<uint16_t>(KYTY_PM4_GET(buffer[0], PA_SC_WINDOW_OFFSET, WINDOW_X)));
	int offset_y = static_cast<int16_t>(
	    static_cast<uint16_t>(KYTY_PM4_GET(buffer[0], PA_SC_WINDOW_OFFSET, WINDOW_Y)));

	cp.GetCtx().SetWindowOffset(offset_x, offset_y);

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetWindowScissor) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;
	EXIT_NOT_IMPLEMENTED(num_values == 0);
	EXIT_NOT_IMPLEMENTED(cmd_offset < Pm4::PA_SC_WINDOW_SCISSOR_TL);
	EXIT_NOT_IMPLEMENTED(cmd_offset + num_values - 1u > Pm4::PA_SC_WINDOW_SCISSOR_BR);

	for (uint32_t i = 0; i < num_values; i++) {
		g_hw_ctx_indirect_func[(cmd_offset + i) & (Pm4::CX_NUM - 1)](cp, cmd_offset + i, buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetLineControl) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::PA_SU_LINE_CNTL);

	auto line_width = KYTY_PM4_GET(buffer[0], PA_SU_LINE_CNTL, WIDTH);

	if (line_width == 8) {
		cp.GetCtx().SetLineWidth(1.0f);
	} else {
		cp.GetCtx().SetLineWidth(static_cast<float>(line_width) / 8.0f);
	}

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetModeControl) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::PA_SU_SC_MODE_CNTL);

	cp.GetCtx().SetModeControl(DecodeModeControl(buffer[0]));

	return 1;
}

static void HwCtxSetPolyOffsetRegister(CommandProcessor& cp, uint32_t cmd_offset, uint32_t value) {
	HW::PolyOffset offset = cp.GetCtx().GetPolyOffset();

	switch (cmd_offset) {
		case Pm4::PA_SU_POLY_OFFSET_DB_FMT_CNTL: {
			const auto neg_bits =
			    KYTY_PM4_GET(value, PA_SU_POLY_OFFSET_DB_FMT_CNTL, NEG_NUM_DB_BITS);
			offset.neg_num_db_bits = std::bit_cast<int8_t>(static_cast<uint8_t>(neg_bits));
			offset.db_is_float_fmt =
			    KYTY_PM4_GET(value, PA_SU_POLY_OFFSET_DB_FMT_CNTL, DB_IS_FLOAT_FMT) != 0;
			break;
		}
		case Pm4::PA_SU_POLY_OFFSET_CLAMP: offset.clamp = std::bit_cast<float>(value); break;
		case Pm4::PA_SU_POLY_OFFSET_FRONT_SCALE:
			offset.front_scale = std::bit_cast<float>(value);
			break;
		case Pm4::PA_SU_POLY_OFFSET_FRONT_OFFSET:
			offset.front_offset = std::bit_cast<float>(value);
			break;
		case Pm4::PA_SU_POLY_OFFSET_BACK_SCALE:
			offset.back_scale = std::bit_cast<float>(value);
			break;
		case Pm4::PA_SU_POLY_OFFSET_BACK_OFFSET:
			offset.back_offset = std::bit_cast<float>(value);
			break;
		default:
			EXIT("unknown polygon offset context register 0x%03" PRIx32 " = 0x%08" PRIx32 "\n",
			     cmd_offset, value);
	}

	cp.GetCtx().SetPolyOffset(offset);
}

KYTY_HW_CTX_PARSER(HwCtxSetPolyOffsetRegisters) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	for (uint32_t i = 0; i < num_values; i++) {
		HwCtxSetPolyOffsetRegister(cp, cmd_offset + i, buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetPsInput) {
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::SPI_PS_INPUT_CNTL_0);

	uint32_t count = (cmd_id >> 16u) & 0x3fffu;

	EXIT_NOT_IMPLEMENTED(count == 0);
	EXIT_NOT_IMPLEMENTED(count > 32);

	for (uint32_t i = 0; i < count; i++) {
		cp.GetCtx().SetPsInputSettings(i, buffer[i]);
	}

	return count;
}
KYTY_HW_CTX_PARSER(HwCtxSetRenderControl) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::DB_RENDER_CONTROL);

	cp.GetCtx().SetRenderControl(DecodeRenderControl(buffer[0]));

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetRenderTargetMask) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::CB_TARGET_MASK);

	cp.GetCtx().SetRenderTargetMask(*buffer);

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetScanModeControl) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::PA_SC_MODE_CNTL_0);

	cp.GetCtx().SetScanModeControl(DecodeScanModeControl(buffer[0]));

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetScreenScissor) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;
	EXIT_NOT_IMPLEMENTED(num_values == 0);
	EXIT_NOT_IMPLEMENTED(cmd_offset < Pm4::PA_SC_SCREEN_SCISSOR_TL);
	EXIT_NOT_IMPLEMENTED(cmd_offset + num_values - 1u > Pm4::PA_SC_SCREEN_SCISSOR_BR);

	for (uint32_t i = 0; i < num_values; i++) {
		g_hw_ctx_indirect_func[(cmd_offset + i) & (Pm4::CX_NUM - 1)](cp, cmd_offset + i, buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetShaderStages) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::VGT_SHADER_STAGES_EN);

	cp.GetCtx().SetShaderStages(buffer[0]);

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetStencilClear) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::DB_STENCIL_CLEAR);

	cp.GetCtx().SetStencilClearValue(KYTY_PM4_GET(buffer[0], DB_STENCIL_CLEAR, CLEAR));

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetStencilControl) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::DB_STENCIL_CONTROL);

	cp.GetCtx().SetStencilControl(DecodeStencilControl(buffer[0]));

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetStencilInfo) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::DB_STENCIL_INFO);

	cp.GetCtx().SetDepthStencilInfo(HW::DepthStencilInfo::Decode(buffer[0]));

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetStencilMask) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;
	EXIT_NOT_IMPLEMENTED(num_values == 0);
	EXIT_NOT_IMPLEMENTED(cmd_offset < Pm4::DB_STENCILREFMASK);
	EXIT_NOT_IMPLEMENTED(cmd_offset + num_values - 1u > Pm4::DB_STENCILREFMASK_BF);

	for (uint32_t i = 0; i < num_values; i++) {
		g_hw_ctx_indirect_func[(cmd_offset + i) & (Pm4::CX_NUM - 1)](cp, cmd_offset + i, buffer[i]);
	}

	return num_values;
}

KYTY_HW_CTX_PARSER(HwCtxSetViewportScaleOffset) {
	auto reg_num = (cmd_id >> 16u) & 0x3fffu;
	EXIT_NOT_IMPLEMENTED(reg_num == 0);
	EXIT_NOT_IMPLEMENTED(cmd_offset < Pm4::PA_CL_VPORT_XSCALE);
	EXIT_NOT_IMPLEMENTED(cmd_offset + reg_num - 1u > Pm4::PA_CL_VPORT_ZOFFSET_15);

	for (uint32_t i = 0; i < reg_num; i++) {
		const auto reg      = cmd_offset + i;
		const auto viewport = (reg - Pm4::PA_CL_VPORT_XSCALE) / 6u;
		const auto field    = (reg - Pm4::PA_CL_VPORT_XSCALE) % 6u;
		const auto value    = *reinterpret_cast<const float*>(buffer + i);

		EXIT_NOT_IMPLEMENTED(viewport >= 16);
		switch (field) {
			case 0: cp.GetCtx().SetViewportXScale(viewport, value); break;
			case 1: cp.GetCtx().SetViewportXOffset(viewport, value); break;
			case 2: cp.GetCtx().SetViewportYScale(viewport, value); break;
			case 3: cp.GetCtx().SetViewportYOffset(viewport, value); break;
			case 4: cp.GetCtx().SetViewportZScale(viewport, value); break;
			case 5: cp.GetCtx().SetViewportZOffset(viewport, value); break;
			default: EXIT("invalid viewport scale/offset field\n");
		}
	}

	return reg_num;
}

KYTY_HW_CTX_PARSER(HwCtxSetViewportTransformControl) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0016900);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::PA_CL_VTE_CNTL);

	cp.GetCtx().SetViewportTransformControl(*buffer);

	return 1;
}

KYTY_HW_CTX_PARSER(HwCtxSetViewportZ) {
	auto reg_num = (cmd_id >> 16u) & 0x3fffu;
	EXIT_NOT_IMPLEMENTED(reg_num == 0);
	EXIT_NOT_IMPLEMENTED(cmd_offset < Pm4::PA_SC_VPORT_ZMIN_0);
	EXIT_NOT_IMPLEMENTED(cmd_offset + reg_num - 1u > Pm4::PA_SC_VPORT_ZMAX_15);

	for (uint32_t i = 0; i < reg_num; i++) {
		const auto reg      = cmd_offset + i;
		const auto viewport = (reg - Pm4::PA_SC_VPORT_ZMIN_0) / 2u;
		const auto value    = *reinterpret_cast<const float*>(buffer + i);

		EXIT_NOT_IMPLEMENTED(viewport >= 16);
		if (((reg - Pm4::PA_SC_VPORT_ZMIN_0) % 2u) == 0) {
			cp.GetCtx().SetViewportZMin(viewport, value);
		} else {
			cp.GetCtx().SetViewportZMax(viewport, value);
		}
	}

	return reg_num;
}

static void HwShIgnoreComputeRegister([[maybe_unused]] uint32_t cmd_offset,
                                      [[maybe_unused]] uint32_t value) {}
static void HwShIgnoreShaderRegister([[maybe_unused]] uint32_t cmd_offset,
                                     [[maybe_unused]] uint32_t value) {}

KYTY_HW_SH_PARSER(HwShSetRegisters) {
	const auto reg_num = (cmd_id >> 16u) & 0x3fffu;
	EXIT_NOT_IMPLEMENTED(reg_num == 0);

	for (uint32_t i = 0; i < reg_num; i++) {
		const auto offset = cmd_offset + i;
		EXIT_NOT_IMPLEMENTED(offset >= Pm4::SH_NUM || g_hw_sh_indirect_func[offset] == nullptr);
		g_hw_sh_indirect_func[offset](cp, offset, buffer[i]);
	}

	return reg_num;
}

static void HwShSetCsRegister(CommandProcessor& cp, uint32_t cmd_offset, uint32_t value) {
	auto cs_regs = cp.GetShCtx().GetCs().cs_regs;

	switch (cmd_offset) {
		case Pm4::COMPUTE_PGM_LO:
			cs_regs.data_addr &= 0xFFFFFF00000000FFull;
			cs_regs.data_addr |= static_cast<uint64_t>(value) << 8u;
			break;
		case Pm4::COMPUTE_PGM_HI:
			cs_regs.data_addr &= 0xFFFF00FFFFFFFFFFull;
			cs_regs.data_addr |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
			break;
		case Pm4::COMPUTE_PGM_RSRC1:
			cs_regs.vgprs =
			    (value >> Pm4::COMPUTE_PGM_RSRC1_VGPRS_SHIFT) & Pm4::COMPUTE_PGM_RSRC1_VGPRS_MASK;
			cs_regs.priority = (value >> Pm4::COMPUTE_PGM_RSRC1_PRIORITY_SHIFT) &
			                   Pm4::COMPUTE_PGM_RSRC1_PRIORITY_MASK;
			cs_regs.float_mode    = (value >> Pm4::COMPUTE_PGM_RSRC1_FLOAT_MODE_SHIFT) &
			                        Pm4::COMPUTE_PGM_RSRC1_FLOAT_MODE_MASK;
			cs_regs.dx10_clamp    = ((value >> Pm4::COMPUTE_PGM_RSRC1_DX10_CLAMP_SHIFT) &
			                         Pm4::COMPUTE_PGM_RSRC1_DX10_CLAMP_MASK) != 0u;
			cs_regs.debug_mode    = ((value >> Pm4::COMPUTE_PGM_RSRC1_DEBUG_MODE_SHIFT) &
			                         Pm4::COMPUTE_PGM_RSRC1_DEBUG_MODE_MASK) != 0u;
			cs_regs.ieee_mode     = ((value >> Pm4::COMPUTE_PGM_RSRC1_IEEE_MODE_SHIFT) &
			                         Pm4::COMPUTE_PGM_RSRC1_IEEE_MODE_MASK) != 0u;
			cs_regs.fp16_overflow = ((value >> Pm4::COMPUTE_PGM_RSRC1_FP16_OVFL_SHIFT) &
			                         Pm4::COMPUTE_PGM_RSRC1_FP16_OVFL_MASK) != 0u;
			cs_regs.threadgroup_configuration = ((value >> Pm4::COMPUTE_PGM_RSRC1_WGP_MODE_SHIFT) &
			                                     Pm4::COMPUTE_PGM_RSRC1_WGP_MODE_MASK) != 0u;
			cs_regs.require_forward_progress =
			    ((value >> Pm4::COMPUTE_PGM_RSRC1_FWD_PROGRESS_SHIFT) &
			     Pm4::COMPUTE_PGM_RSRC1_FWD_PROGRESS_MASK) != 0u;
			// Compute shaders are recompiled with the graphics float state (FLOAT_MODE 0xC0: f32
			// denormals flushed, DX10_CLAMP, IEEE off). Report the first kernels that ask for
			// something else (RDNA2 ISA 6.4); this state is not modelled.
			if (cs_regs.float_mode != 0xc0u || !cs_regs.dx10_clamp || cs_regs.ieee_mode) {
				static std::atomic<uint32_t> reported {0};
				if (reported.fetch_add(1, std::memory_order_relaxed) < 8u) {
					LOGF("Compute: COMPUTE_PGM_RSRC1 float_mode=0x%02x dx10_clamp=%u ieee=%u is not "
					     "modelled (shader at 0x%016" PRIx64 ")\n",
					     cs_regs.float_mode, cs_regs.dx10_clamp ? 1u : 0u,
					     cs_regs.ieee_mode ? 1u : 0u, cs_regs.data_addr);
				}
			}
			break;
		case Pm4::COMPUTE_PGM_RSRC2:
			cs_regs.scratch_en     = ((value >> Pm4::COMPUTE_PGM_RSRC2_SCRATCH_EN_SHIFT) &
			                          Pm4::COMPUTE_PGM_RSRC2_SCRATCH_EN_MASK) != 0u;
			cs_regs.user_sgpr      = (value >> Pm4::COMPUTE_PGM_RSRC2_USER_SGPR_SHIFT) &
			                         Pm4::COMPUTE_PGM_RSRC2_USER_SGPR_MASK;
			cs_regs.tgid_x_en      = ((value >> Pm4::COMPUTE_PGM_RSRC2_TGID_X_EN_SHIFT) &
			                          Pm4::COMPUTE_PGM_RSRC2_TGID_X_EN_MASK) != 0u;
			cs_regs.tgid_y_en      = ((value >> Pm4::COMPUTE_PGM_RSRC2_TGID_Y_EN_SHIFT) &
			                          Pm4::COMPUTE_PGM_RSRC2_TGID_Y_EN_MASK) != 0u;
			cs_regs.tgid_z_en      = ((value >> Pm4::COMPUTE_PGM_RSRC2_TGID_Z_EN_SHIFT) &
			                          Pm4::COMPUTE_PGM_RSRC2_TGID_Z_EN_MASK) != 0u;
			cs_regs.tg_size_en     = ((value >> Pm4::COMPUTE_PGM_RSRC2_TG_SIZE_EN_SHIFT) &
			                          Pm4::COMPUTE_PGM_RSRC2_TG_SIZE_EN_MASK) != 0u;
			cs_regs.tidig_comp_cnt = (value >> Pm4::COMPUTE_PGM_RSRC2_TIDIG_COMP_CNT_SHIFT) &
			                         Pm4::COMPUTE_PGM_RSRC2_TIDIG_COMP_CNT_MASK;
			cs_regs.lds_size       = (value >> Pm4::COMPUTE_PGM_RSRC2_LDS_SIZE_SHIFT) &
			                         Pm4::COMPUTE_PGM_RSRC2_LDS_SIZE_MASK;
			break;
		case Pm4::COMPUTE_PGM_RSRC3:
			cs_regs.shared_vgprs =
			    (value >> Pm4::COMPUTE_PGM_RSRC3_SHARED_VGPRS_SHIFT) &
			    Pm4::COMPUTE_PGM_RSRC3_SHARED_VGPRS_MASK;
			break;
		case Pm4::COMPUTE_NUM_THREAD_X: cs_regs.num_thread_x = value; break;
		case Pm4::COMPUTE_NUM_THREAD_Y: cs_regs.num_thread_y = value; break;
		case Pm4::COMPUTE_NUM_THREAD_Z: cs_regs.num_thread_z = value; break;
		case Pm4::COMPUTE_START_X:
		case Pm4::COMPUTE_START_Y:
		case Pm4::COMPUTE_START_Z:
		case Pm4::COMPUTE_RESOURCE_LIMITS:
		case Pm4::COMPUTE_TMPRING_SIZE:
		case Pm4::COMPUTE_PACE_ID: HwShIgnoreComputeRegister(cmd_offset, value); break;
		default:
			EXIT("unsupported compute SH register 0x%08" PRIx32 " = 0x%08" PRIx32 "\n", cmd_offset,
			     value);
	}

	cp.GetShCtx().SetCsShader(cs_regs);
}

KYTY_HW_SH_PARSER(HwShSetCsRegisters) {
	auto reg_num = (cmd_id >> 16u) & 0x3fffu;
	EXIT_NOT_IMPLEMENTED(reg_num == 0);

	for (uint32_t i = 0; i < reg_num; i++) {
		HwShSetCsRegister(cp, cmd_offset + i, buffer[i]);
	}

	return reg_num;
}

KYTY_HW_SH_PARSER(HwShSetCsUserSgpr) {
	uint32_t slot = cmd_offset - Pm4::COMPUTE_USER_DATA_0;

	auto reg_num = (cmd_id >> 16u) & 0x3fffu;
	EXIT_NOT_IMPLEMENTED(reg_num > 16u - slot);

	for (uint32_t i = 0; i < reg_num; i++) {
		cp.GetShCtx().SetCsUserSgpr(slot + i, buffer[i], cp.GetUserDataMarker());
	}
	cp.SetUserDataMarker(HW::UserSgprType::Unknown);

	return reg_num;
}

KYTY_HW_SH_PARSER(HwShSetPsUserSgpr) {
	uint32_t slot = cmd_offset - Pm4::SPI_SHADER_USER_DATA_PS_0;

	auto reg_num = (cmd_id >> 16u) & 0x3fffu;
	EXIT_NOT_IMPLEMENTED(reg_num > 32u - slot);

	for (uint32_t i = 0; i < reg_num; i++) {
		cp.GetShCtx().SetPsUserSgpr(slot + i, buffer[i], cp.GetUserDataMarker());
	}
	cp.SetUserDataMarker(HW::UserSgprType::Unknown);

	return reg_num;
}

KYTY_HW_SH_PARSER(HwShSetGsUserSgpr) {
	uint32_t slot = cmd_offset - Pm4::SPI_SHADER_USER_DATA_GS_0;

	auto reg_num = (cmd_id >> 16u) & 0x3fffu;
	EXIT_NOT_IMPLEMENTED(reg_num > 32u - slot);

	for (uint32_t i = 0; i < reg_num; i++) {
		cp.GetShCtx().SetGsUserSgpr(slot + i, buffer[i], cp.GetUserDataMarker());
	}
	cp.SetUserDataMarker(HW::UserSgprType::Unknown);

	return reg_num;
}

KYTY_HW_SH_PARSER(HwShSetHsUserSgpr) {
	uint32_t slot = cmd_offset - Pm4::SPI_SHADER_USER_DATA_HS_0;

	auto reg_num = (cmd_id >> 16u) & 0x3fffu;
	EXIT_NOT_IMPLEMENTED(reg_num > 32u - slot);

	for (uint32_t i = 0; i < reg_num; i++) {
		cp.GetShCtx().SetHsUserSgpr(slot + i, buffer[i], cp.GetUserDataMarker());
	}
	cp.SetUserDataMarker(HW::UserSgprType::Unknown);

	return reg_num;
}

static bool HwShIsUserAccumulatorRange(uint32_t first, uint32_t count, uint32_t base) {
	return first >= base && first - base < 4u && count <= 4u - (first - base);
}

// The user accumulator registers are ignored; only their low 7 bits are defined. A value with
// other bits set comes from a register list the game was rewriting as the GPU read it (GT7 at
// launch). With KYTY_SKIP_INVALID it is logged a few times and ignored.
static void HwShIgnoreUserAccumulatorRegister(uint32_t cmd_offset, uint32_t value) {
	if ((value & ~0x7fu) == 0) {
		return;
	}
	EXIT_NOT_IMPLEMENTED(!Common::SkipInvalidEnabled());
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) < 8u) {
		LOGF("\t temporary: ignoring user accumulator register 0x%04" PRIx32 " = 0x%08" PRIx32
		     " (undefined bits set)\n",
		     cmd_offset, value);
	}
}

KYTY_HW_SH_PARSER(HwShIgnoreUserAccumulator) {
	const auto reg_num = (cmd_id >> 16u) & 0x3fffu;
	const bool valid_range =
	    HwShIsUserAccumulatorRange(cmd_offset, reg_num, Pm4::SPI_SHADER_USER_ACCUM_PS_0) ||
	    HwShIsUserAccumulatorRange(cmd_offset, reg_num, Pm4::SPI_SHADER_USER_ACCUM_ESGS_0) ||
	    HwShIsUserAccumulatorRange(cmd_offset, reg_num, Pm4::SPI_SHADER_USER_ACCUM_LSHS_0) ||
	    HwShIsUserAccumulatorRange(cmd_offset, reg_num, Pm4::COMPUTE_USER_ACCUM_0);
	EXIT_NOT_IMPLEMENTED(reg_num == 0 || !valid_range);

	for (uint32_t i = 0; i < reg_num; i++) {
		HwShIgnoreUserAccumulatorRegister(cmd_offset + i, buffer[i]);
	}

	return reg_num;
}

KYTY_HW_UC_PARSER(HwUcSetPrimitiveType) {
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0017900 && cmd_id != 0xC0017A00);
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::VGT_PRIMITIVE_TYPE);

	uint32_t prim_type = KYTY_PM4_GET(buffer[0], VGT_PRIMITIVE_TYPE, PRIM_TYPE);

	cp.GetUcfg().SetPrimitiveType(static_cast<Prospero::PrimitiveType>(prim_type));

	return 1;
}

KYTY_HW_UC_PARSER(HwUcSetIndexType) {
	EXIT_NOT_IMPLEMENTED(dw < KYTY_PM4_LEN(cmd_id));
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::VGT_INDEX_TYPE);
	cp.SetIndexType(buffer[0] & 0x3u);

	return 1;
}

KYTY_HW_UC_PARSER(HwUcSetObjectId) {
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::VGT_OBJECT_ID);
	cp.GetUcfg().SetObjectId(buffer[0]);

	return 1;
}

static void HwUcIgnoreTextureGradientFactors([[maybe_unused]] uint32_t value) {}

KYTY_HW_UC_PARSER(HwUcSetTextureGradientFactors) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;
	EXIT_NOT_IMPLEMENTED(num_values == 0 || cmd_offset < Pm4::TEXTURE_GRADIENT_FACTORS ||
	                     cmd_offset + num_values - 1u > Pm4::TEXTURE_GRADIENT_CONTROL);

	for (uint32_t i = 0; i < num_values; i++) {
		HwUcIgnoreTextureGradientFactors(buffer[i]);
	}

	return num_values;
}

static void HwUcIgnoreIaMultiVgtParam([[maybe_unused]] uint32_t value) {}

KYTY_HW_UC_PARSER(HwUcSetIaMultiVgtParam) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	for (uint32_t i = 0; i < num_values; i++) {
		HwUcIgnoreIaMultiVgtParam(buffer[i]);
	}

	return num_values;
}

KYTY_HW_UC_PARSER(HwUcSetMultiPrimIbReset) {
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::GE_MULTI_PRIM_IB_RESET_EN);
	cp.GetUcfg().SetPrimitiveResetControl(buffer[0]);
	return 1;
}

static void HwUcIgnoreBorderColorTableAddr([[maybe_unused]] uint32_t cmd_offset,
                                           [[maybe_unused]] uint32_t value) {}

KYTY_HW_UC_PARSER(HwUcSetBorderColorTableAddr) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;
	EXIT_NOT_IMPLEMENTED(num_values == 0 || cmd_offset < Pm4::TA_CS_BC_BASE_ADDR ||
	                     cmd_offset + num_values - 1u > Pm4::TA_CS_BC_BASE_ADDR_HI);

	for (uint32_t i = 0; i < num_values; i++) {
		HwUcIgnoreBorderColorTableAddr(cmd_offset + i, buffer[i]);
	}

	return num_values;
}

KYTY_HW_UC_PARSER(HwUcSetGeIndexOffset) {
	EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::GE_INDX_OFFSET);
	cp.GetUcfg().SetIndexOffset(buffer[0]);

	return 1;
}

static void HwUcSetGdsOaRegister(CommandProcessor& cp, uint32_t cmd_offset, uint32_t value) {
	auto& ucfg = cp.GetUcfg();

	switch (cmd_offset) {
		case Pm4::GDS_OA_CNTL: ucfg.SetGdsOaCntl(value); break;
		case Pm4::GDS_OA_COUNTER: ucfg.SetGdsOaCounter(value); break;
		case Pm4::GDS_OA_ADDRESS: ucfg.SetGdsOaAddress(value); break;
		default: EXIT("unknown GDS OA register: 0x%08" PRIx32 "\n", cmd_offset);
	}

	const auto                   index = ucfg.GetGdsOaState().GetIndex();
	const auto&                  oa    = ucfg.GetGdsOaCounter(index);
	static std::atomic<uint32_t> log_count {0};
	if (oa.IsCounterEnabled() && log_count.fetch_add(1, std::memory_order_relaxed) < 128) {
		LOGF("GDS_OA: index=%u address_bytes=0x%04" PRIx32 " space=0x%08" PRIx32
		     " crawler=%u crawler_id=%u "
		     "alloc_crawler=%s raw_cntl=0x%08" PRIx32 " raw_counter=0x%08" PRIx32
		     " raw_address=0x%08" PRIx32 "\n",
		     index, oa.GetAddressBytes(), oa.GetSpaceAvailable(), oa.GetCrawlerType(),
		     oa.GetCrawlerId(), oa.IsAllocationCrawlerDisabled() ? "disabled" : "enabled",
		     ucfg.GetGdsOaState().cntl, oa.counter, oa.address);
	}
}

KYTY_HW_UC_PARSER(HwUcSetGdsOaRegisters) {
	auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;

	for (uint32_t i = 0; i < num_values; i++) {
		HwUcSetGdsOaRegister(cp, cmd_offset + i, buffer[i]);
	}

	return num_values;
}

KYTY_CP_OP_PARSER(CpOpAcquireMem) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	// IT_ACQUIRE_MEM in its PS4 (7 DWORDs) and PS5 (8 DWORDs, what AgcDcbAcquireMem emits) forms,
	// and the custom NOP form older builds emitted (kept for recorded command streams).
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0055800 && cmd_id != 0xc0065800 && cmd_id != 0xc0061050);
	// KYTY_PM4_BARRIERS=guest (render.h GuestSyncBarriersEnabled): the guest's wait for its
	// earlier work and its cache actions, recorded as a CS partial flush's full barrier.
	if (GuestSyncBarriersEnabled()) {
		cp.TriggerEvent(0x00000007, 0, 0);
	}
	return cmd_id == 0xc0061050 ? 7 : KYTY_PM4_LEN(cmd_id) - 1;
}

KYTY_CP_OP_PARSER(CpOpDispatchDirect) {
	KYTY_PROFILER_DETAIL_FUNCTION();
	if (PassCensus::Tracking()) PassCensus::Packet(&cp, true); // KYTY_TRACE_PASS_CENSUS
	CountFrameWork(cp, Profiler::FrameWork::DispatchDirectCommands);

	EXIT_NOT_IMPLEMENTED(KYTY_PM4_LEN(cmd_id) != 5u);

	uint32_t thread_group_x = buffer[0];
	uint32_t thread_group_y = buffer[1];
	uint32_t thread_group_z = buffer[2];
	uint32_t mode           = buffer[3];

	cp.DispatchDirect(thread_group_x, thread_group_y, thread_group_z, mode);

	return KYTY_PM4_LEN(cmd_id) - 1;
}

KYTY_CP_OP_PARSER(CpOpDispatchIndirect) {
	KYTY_PROFILER_DETAIL_FUNCTION();
	if (PassCensus::Tracking()) PassCensus::Packet(&cp, true); // KYTY_TRACE_PASS_CENSUS
	CountFrameWork(cp, Profiler::FrameWork::DispatchIndirectCommands);

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0011600 && cmd_id != 0xc0021600);

	if (cmd_id == 0xc0021600) {
		cp.DispatchIndirect(buffer[0] | (static_cast<uint64_t>(buffer[1]) << 32u), buffer[2]);
		return 3;
	}

	const auto base_addr = cp.GetDispatchIndirectArgsBaseAddress();
	EXIT_NOT_IMPLEMENTED(base_addr == 0);
	cp.DispatchIndirect(base_addr + buffer[0], buffer[1]);

	return 2;
}

KYTY_CP_OP_PARSER(CpOpGetLodStats) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0038e00);
	if (Profiler::LoadingEnabled() && !cp.IsReferenceFront()) {
		const auto control = buffer[3];
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::LodStatsPackets);
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::LodStatsBufferBytes, buffer[0]);
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::LodStatsReportAndResetPackets,
		                            (control >> 19u) & 1u);
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::LodStatsForceResetPackets,
		                            (control >> 18u) & 1u);
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::LodStatsResetCountSum,
		                            (control >> 10u) & 0xffu);
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::LodStatsInterval100kSum,
		                            (control >> 2u) & 0xffu);
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::LodStatsCachePolicySum,
		                            (control >> 28u) & 3u);
	}

	cp.GetLodStats(buffer);

	return 4;
}

KYTY_CP_OP_PARSER(CpOpDispatchReset) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0001024);

	cp.Reset();

	return 1;
}

KYTY_CP_OP_PARSER(CpOpPfpSyncMe) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0004200);

	return 1;
}

KYTY_CP_OP_PARSER(CpOpRewind) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0005900);
	EXIT_NOT_IMPLEMENTED((buffer[0] & ~0x81000000u) != 0);

	cp.WaitForRewind((buffer[0] & 0x80000000u) != 0);

	return 1;
}

KYTY_CP_OP_PARSER(CpOpSetPredication) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	auto payload_dw = KYTY_PM4_LEN(cmd_id) - 1u;

	EXIT_NOT_IMPLEMENTED(payload_dw < 2);

	uint32_t           flags                  = 0;
	uint64_t           address_value          = 0;
	constexpr uint32_t predication_flags_mask = 0x00071100u;
	if (payload_dw >= 3 && (buffer[0] & ~predication_flags_mask) == 0 && buffer[2] <= 0x0000ffffu) {
		flags         = buffer[0];
		address_value = (static_cast<uint64_t>(buffer[2]) << 32u) | (buffer[1] & 0xfffffff0u);
	} else {
		flags = buffer[1];
		address_value =
		    (buffer[0] & 0xfffffff0u) | (static_cast<uint64_t>(buffer[1] & 0xffu) << 32u);
	}

	auto  condition       = (flags >> 8u) & 0x1u;
	auto  wait_op         = (flags >> 12u) & 0x1u;
	auto  op              = (flags >> 16u) & 0x7u;
	auto* address         = reinterpret_cast<const volatile void*>(address_value);
	auto  count_in_dwords = 0u;

	cp.SetPredication(condition, op, wait_op, address, count_in_dwords);

	return payload_dw;
}

KYTY_CP_OP_PARSER(CpOpCondExec) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	auto payload_dw = KYTY_PM4_LEN(cmd_id) - 1u;

	EXIT_NOT_IMPLEMENTED(payload_dw < 4);

	auto addr       = (static_cast<uint64_t>(buffer[1]) << 32u) | (buffer[0] & 0xfffffffcu);
	auto control    = buffer[0] & 0x3u;
	auto exec_count = buffer[3] & 0x3fffu;

	EXIT_NOT_IMPLEMENTED(control != 0);
	EXIT_NOT_IMPLEMENTED(buffer[2] != 0);
	EXIT_NOT_IMPLEMENTED(addr == 0);
	EXIT_NOT_IMPLEMENTED(payload_dw + exec_count >= dw);

	if (!cp.CondExec(addr)) {
		return payload_dw + exec_count;
	}

	return payload_dw;
}

KYTY_CP_OP_PARSER(CpOpBranch) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	auto payload_dw = KYTY_PM4_LEN(cmd_id) - 1u;

	auto* compare_addr = reinterpret_cast<const volatile uint64_t*>(
	    (buffer[1] & 0xfffffff8u) | (static_cast<uint64_t>(buffer[2]) << 32u));
	uint64_t mask        = buffer[3] | (static_cast<uint64_t>(buffer[4]) << 32u);
	uint64_t reference   = buffer[5] | (static_cast<uint64_t>(buffer[6]) << 32u);
	uint32_t mode        = buffer[0] & 0x3u;
	uint32_t function    = (buffer[0] >> 8u) & 0x7u;
	auto*    then_buffer = reinterpret_cast<const uint32_t*>(
	    (buffer[7] & 0xfffffffcu) | (static_cast<uint64_t>(buffer[8]) << 32u));
	uint32_t then_num_dw = buffer[9] & 0xfffffu;
	auto*    else_buffer = reinterpret_cast<const uint32_t*>(
	    (buffer[10] & 0xfffffffcu) | (static_cast<uint64_t>(buffer[11]) << 32u));
	uint32_t else_num_dw = buffer[12] & 0xfffffu;

	EXIT_NOT_IMPLEMENTED(compare_addr == nullptr);
	EXIT_NOT_IMPLEMENTED(mode != 1 && mode != 2);
	EXIT_NOT_IMPLEMENTED(function > 6);
	EXIT_NOT_IMPLEMENTED(then_buffer == nullptr || then_num_dw == 0);

	if (cp.Branch(reinterpret_cast<uint64_t>(compare_addr), mask, reference, function)) {
		cp.ProcessIndirectBuffer({then_buffer, then_num_dw}, true);
	} else if (mode == 2 && else_num_dw != 0) {
		EXIT_NOT_IMPLEMENTED(else_buffer == nullptr);
		cp.ProcessIndirectBuffer({else_buffer, else_num_dw}, true);
	}

	return payload_dw;
}

static uint8_t CopyDataDstToDma(uint32_t dst) {
	switch (dst) {
		case 2:
		case 4:
		case 5: return 3;
		case 3:
		case 6:
		case 7: return 1;
		default: break;
	}

	EXIT("unsupported copyData destination selector 0x%02" PRIx32 "\n", dst);
}

static uint8_t CopyDataSrcToDma(uint32_t src) {
	switch (src) {
		case 2:
		case 4:
		case 5: return 3;
		case 3:
		case 6:
		case 7: return 1;
		case 5 << 1:
		case (5 << 1) | 1: return 2;
		default: break;
	}

	EXIT("unsupported copyData source selector 0x%02" PRIx32 "\n", src);
}

KYTY_CP_OP_PARSER(CpOpCopyData) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != KYTY_PM4(6, Pm4::IT_COPY_DATA, 0u));

	const uint32_t control             = buffer[0];
	const uint32_t src_sel             = ((control & 0xfu) << 1u) | ((control >> 30u) & 0x1u);
	const uint32_t dst_sel             = ((control >> 8u) & 0xfu) << 1u;
	const uint8_t  src_cache           = static_cast<uint8_t>((control >> 13u) & 0x3u);
	const uint8_t  dst_cache           = static_cast<uint8_t>((control >> 25u) & 0x3u);
	const uint8_t  write_confirm       = static_cast<uint8_t>((control >> 20u) & 0x1u);
	const uint32_t num_bytes           = ((control >> 16u) & 0x1u) != 0 ? 8u : 4u;
	const uint64_t src                 = buffer[1] | (static_cast<uint64_t>(buffer[2]) << 32u);
	const uint64_t dst                 = buffer[3] | (static_cast<uint64_t>(buffer[4]) << 32u);
	uint32_t       reference_clock_dst = 0;
	switch (src_sel) {
		case 9u: reference_clock_dst = 2u; break;
		case 18u: reference_clock_dst = 4u; break;
		default: break;
	}
	if (reference_clock_dst != 0) {
		if (dst_sel != reference_clock_dst || dst == 0 || (dst & (num_bytes - 1u)) != 0) {
			EXIT("unsupported reference-clock copyData, src_sel=0x%02" PRIx32
			     " dst_sel=0x%02" PRIx32 " dst=0x%016" PRIx64 " size=%u\n",
			     src_sel, dst_sel, dst, num_bytes);
		}
		cp.WriteReferenceClock(dst, num_bytes);
		return 5;
	}
	const auto dma_src = CopyDataSrcToDma(src_sel);
	if (dma_src == 2 && num_bytes == 8) {
		EXIT("unsupported 64-bit immediate copyData\n");
	}

	cp.DmaData(0, CopyDataDstToDma(dst_sel), dst_cache, dst, dma_src, src_cache, src, num_bytes, 1,
	           write_confirm, 1);

	return 5;
}

KYTY_CP_OP_PARSER(CpOpDmaData) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != KYTY_PM4(7, Pm4::IT_DMA_DATA, 0u));

	const uint32_t control  = buffer[0];
	const uint32_t control2 = buffer[5];
	const uint64_t src      = buffer[1] | (static_cast<uint64_t>(buffer[2]) << 32u);
	const uint64_t dst      = buffer[3] | (static_cast<uint64_t>(buffer[4]) << 32u);

	if (control == 0x60000000 && dst == 0x0003022c && (control2 >> 21u) == 0x141u) {
		return 6;
	}

	const uint8_t engine           = static_cast<uint8_t>(control & 0x1u);
	const uint8_t src_cache_policy = static_cast<uint8_t>((control >> 13u) & 0x3u);
	const uint8_t dst_sel          = static_cast<uint8_t>(
	    ((control >> 20u) & 0x3u) | ((control2 >> 25u) & 0x4u) | ((control2 >> 26u) & 0x8u));
	const uint8_t dst_cache_policy = static_cast<uint8_t>((control >> 25u) & 0x3u);
	const uint8_t src_sel          = static_cast<uint8_t>(
	    ((control >> 29u) & 0x3u) | ((control2 >> 24u) & 0x4u) | ((control2 >> 25u) & 0x8u));
	const uint8_t  block_engine  = static_cast<uint8_t>((control >> 31u) & 0x1u);
	const uint8_t  wait_previous = static_cast<uint8_t>((control2 >> 30u) & 0x1u);
	const uint8_t  write_confirm = static_cast<uint8_t>((control2 >> 31u) & 0x1u);
	const uint32_t num_bytes     = control2 & 0x03ffffffu;

	cp.DmaData(engine, dst_sel, dst_cache_policy, dst, src_sel, src_cache_policy, src, num_bytes,
	           wait_previous, write_confirm, block_engine);

	return 6;
}

// The first stage's user SGPR at an SH register location: the GS user SGPR, 32 + the HS user SGPR
// for a tessellated draw (LS-HS), -1 for another register.
static int32_t FirstStageUserSgprAt(uint32_t location) {
	const auto id = location - Pm4::SPI_SHADER_USER_DATA_GS_0;
	if (id < 32u) return static_cast<int32_t>(id);
	const auto hs = location - Pm4::SPI_SHADER_USER_DATA_HS_0;
	return hs < 32u ? static_cast<int32_t>(32u + hs) : -1;
}

// The GS user SGPR at an SH register location, -1 for another register.
// KYTY_START_INSTANCE_SGPR=0: indirect draws name no start-instance SGPR (the shaders still count
// the instance ID from 0, as the GPU does).
static int32_t GsUserSgprAt(uint32_t location) {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_START_INSTANCE_SGPR");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}();
	if (!enabled) {
		return -1;
	}
	const auto id = location - Pm4::SPI_SHADER_USER_DATA_GS_0;
	if (id < 32u) return static_cast<int32_t>(id);
	// A tessellated draw's first stage is LS-HS: 32 + its HS user SGPR.
	const auto hs = location - Pm4::SPI_SHADER_USER_DATA_HS_0;
	return hs < 32u ? static_cast<int32_t>(32u + hs) : -1;
}

// KYTY_INDIRECT_VERTEX_BASE=1 (default off; upstream a833e1b73): an indirect draw's vertex
// shader gets index VGPRs without the record's base vertex, as the GPU's are, and the base vertex
// only in the GS user SGPR at BASE_VTX_LOC (none for SH_NOP). Off: Vulkan's vertex index, which
// includes the base vertex, as before.
static bool IndirectVertexBaseEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_INDIRECT_VERTEX_BASE");
		return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

// KYTY_INDIRECT_RUNS (default on, upstream b30f2d6c9; read once; "0" emits one draw per packet as
// before): runs of DRAW_INDIRECT / DRAW_INDEX_INDIRECT packets with identical words on consecutive
// records are one indirect draw of several records (CpOpDrawIndirect, CommandProcessor::DrawIndirect).
static bool IndirectRunsEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_INDIRECT_RUNS");
		return value == nullptr || value[0] == '\0' || std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

static void SetIndirectVertexBase(CommandProcessor& cp, uint32_t base_vertex_location) {
	if (!IndirectVertexBaseEnabled()) {
		return;
	}
	const auto id = base_vertex_location - Pm4::SPI_SHADER_USER_DATA_GS_0;
	cp.GetShCtx().SetIndirectVertexBase(true, id < 32u ? static_cast<int32_t>(id) : -1);
}

KYTY_CP_OP_PARSER(CpOpDrawIndex) {
	KYTY_PROFILER_DETAIL_FUNCTION();
	if (PassCensus::Tracking()) PassCensus::Packet(&cp, false); // KYTY_TRACE_PASS_CENSUS
	// Ported from chenxiao07/KytyPS5 3b351932d: only an indirect draw has the CP write a start
	// instance (START_INST_LOC); the vertex shader is translated for it.
	cp.GetShCtx().SetStartInstanceUserSgpr(-1);
	cp.GetShCtx().SetIndirectVertexBase(false, -1);

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0042700);

	uint32_t max_index_count = buffer[0];
	auto*    index_addr =
	    reinterpret_cast<void*>(buffer[1] | (static_cast<uint64_t>(buffer[2]) << 32u));
	uint32_t index_count = buffer[3];
	uint32_t flags       = buffer[4];

	EXIT_NOT_IMPLEMENTED(index_count > max_index_count);
	EXIT_NOT_IMPLEMENTED((flags & ~0x20u) != 0);

	cp.DrawIndex({.index_count = index_count, .index_addr = index_addr});

	return 5;
}

// DRAW_INDEX_MULTI_INST (upstream bf2af5285, fields in packet order): the instance count, the
// object-ID table (one ID per instance, not modelled), the index buffer size, the index buffer, the
// index count and the draw initiator.
KYTY_CP_OP_PARSER(CpOpDrawIndexMultiInst) {
	KYTY_PROFILER_DETAIL_FUNCTION();
	if (PassCensus::Tracking()) PassCensus::Packet(&cp, false); // KYTY_TRACE_PASS_CENSUS
	cp.GetShCtx().SetStartInstanceUserSgpr(-1);
	cp.GetShCtx().SetIndirectVertexBase(false, -1);

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0073a00);

	uint32_t instance_count  = buffer[0];
	uint32_t max_index_count = buffer[3];
	auto*    index_addr =
	    reinterpret_cast<void*>(buffer[4] | (static_cast<uint64_t>(buffer[5]) << 32u));
	uint32_t index_count = buffer[6];
	uint32_t flags       = buffer[7];

	EXIT_NOT_IMPLEMENTED(index_count > max_index_count);
	EXIT_NOT_IMPLEMENTED((flags & ~0xa0u) != 0);

	// DrawIndex replaces a zero instance count with NUM_INSTANCES; this packet draws none then.
	if (instance_count != 0) {
		cp.DrawIndex({.index_count    = index_count,
		              .index_addr     = index_addr,
		              .instance_count = instance_count});
	}

	return 8;
}

KYTY_CP_OP_PARSER(CpOpDrawIndirect) {
	KYTY_PROFILER_DETAIL_FUNCTION();
	if (PassCensus::Tracking()) PassCensus::Packet(&cp, false); // KYTY_TRACE_PASS_CENSUS
	CountFrameWork(cp, Profiler::FrameWork::DrawIndirectCommands);

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0032400 && cmd_id != 0xc0032500);

	const auto data_offset    = buffer[0];
	const auto draw_initiator = buffer[3];
	const bool indexed        = (cmd_id == 0xc0032500);
	// START_INST_LOC: the SH register the CP writes the arguments' start instance into.
	cp.GetShCtx().SetStartInstanceUserSgpr(GsUserSgprAt(buffer[2] & 0xffffu));
	SetIndirectVertexBase(cp, buffer[1] & 0xffffu);
	// The native indexed packet enables the high-half first-index destination in word 3.
	const IndirectDrawRegisters registers {
	    buffer[1] & 0xffffu, buffer[2] & 0xffffu,
	    indexed && (buffer[2] & (1u << 28u)) != 0 ? buffer[1] >> 16u : Pm4::SH_NOP};

	// KYTY_INDIRECT_RUNS (upstream b30f2d6c9): following packets with the same other words (the
	// header without a predicate bit, registers, initiator), each drawing the record right after the
	// previous one, join this draw as records of one multi-draw (DrawIndirect's `records`). Nothing
	// runs between them on the GPU either, the front state is the same for all of them, and the
	// bytes were checked with the rest of the command buffer (CheckCommandBytes) before this parse.
	constexpr uint32_t packet_dw   = 5;
	const uint32_t     record_size = indexed ? 20u : 16u; // DrawIndexedIndirectArgs, DrawIndirectArgs
	uint32_t           records     = 1;
	if (IndirectRunsEnabled()) {
		for (uint32_t at = 4; at + packet_dw < dw; at += packet_dw, records++) {
			const auto* next = buffer + at;
			if (next[0] != cmd_id || next[1] != uint64_t {next[-4]} + record_size ||
			    next[2] != buffer[1] || next[3] != buffer[2] || next[4] != buffer[3]) {
				break;
			}
		}
	}
	// The per-packet counters count every packet of the run.
	for (uint32_t i = 1; i < records; i++) {
		if (PassCensus::Tracking()) PassCensus::Packet(&cp, false); // KYTY_TRACE_PASS_CENSUS
		CountFrameWork(cp, Profiler::FrameWork::DrawIndirectCommands);
	}
	cp.DrawIndirect(data_offset, registers, draw_initiator, indexed, records);

	return 4 + packet_dw * (records - 1);
}

KYTY_CP_OP_PARSER(CpOpDrawIndirectMulti) {
	KYTY_PROFILER_DETAIL_FUNCTION();
	if (PassCensus::Tracking()) PassCensus::Packet(&cp, false); // KYTY_TRACE_PASS_CENSUS
	CountFrameWork(cp, Profiler::FrameWork::DrawIndirectMultiCommands);

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0082c00 && cmd_id != 0xc0083800);

	const auto data_offset        = buffer[0];
	cp.GetShCtx().SetStartInstanceUserSgpr(GsUserSgprAt(buffer[2] & 0xffffu));
	SetIndirectVertexBase(cp, buffer[1] & 0xffffu);
	const auto count_indirect     = (buffer[3] >> 30u) & 0x1u;
	const auto max_count_or_count = buffer[4];
	auto*      count_addr         = reinterpret_cast<const volatile uint32_t*>(
	    buffer[5] | (static_cast<uint64_t>(buffer[6]) << 32u));
	const auto stride_in_bytes = buffer[7];
	const auto draw_initiator  = buffer[8];
	const bool indexed         = (cmd_id == 0xc0083800);
	// Multi-draw moves the first-index enable to word 4; the destinations stay in 2/3.
	const IndirectDrawRegisters registers {
	    buffer[1] & 0xffffu, buffer[2] & 0xffffu,
	    indexed && (buffer[3] & (1u << 28u)) != 0 ? buffer[1] >> 16u : Pm4::SH_NOP};

	// DRAW_INDEX_ENABLE (word 3 bit 31): the CP writes each record's index into the user SGPR at
	// DRAW_INDEX_LOC (bits 0..15) before drawing it (Insomniac mesh draws index a per-draw table).
	const int32_t draw_index_sgpr =
	    (buffer[3] >> 31u) != 0u ? FirstStageUserSgprAt(buffer[3] & 0xffffu) : -1;

	if (count_indirect == 0) {
		count_addr = nullptr;
	}

	cp.DrawIndirectMulti(data_offset, max_count_or_count, count_addr, stride_in_bytes,
	                     registers, draw_initiator, indexed, draw_index_sgpr);

	return 9;
}

KYTY_CP_OP_PARSER(CpOpDrawIndexOffset) {
	KYTY_PROFILER_DETAIL_FUNCTION();
	if (PassCensus::Tracking()) PassCensus::Packet(&cp, false); // KYTY_TRACE_PASS_CENSUS

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0033500);
	cp.GetShCtx().SetStartInstanceUserSgpr(-1);
	cp.GetShCtx().SetIndirectVertexBase(false, -1);

	uint32_t max_index_size = buffer[0];
	uint32_t index_offset   = buffer[1];
	uint32_t index_count    = buffer[2];
	uint32_t flags          = buffer[3];

	EXIT_NOT_IMPLEMENTED(index_count > max_index_size);
	EXIT_NOT_IMPLEMENTED((flags & ~0x20u) != 0);

	cp.DrawIndexOffset(index_offset, index_count);

	return 4;
}

KYTY_CP_OP_PARSER(CpOpDrawIndexAuto) {
	KYTY_PROFILER_DETAIL_FUNCTION();
	if (PassCensus::Tracking()) PassCensus::Packet(&cp, false); // KYTY_TRACE_PASS_CENSUS

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0012d00);
	cp.GetShCtx().SetStartInstanceUserSgpr(-1);
	cp.GetShCtx().SetIndirectVertexBase(false, -1);

	uint32_t index_count = buffer[0];
	uint32_t flags       = buffer[1];

	EXIT_NOT_IMPLEMENTED((flags & ~0x22u) != 0);

	cp.DrawIndexAuto({.vertex_count = index_count});

	return 2;
}

KYTY_CP_OP_PARSER(CpOpClearState) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0001200);
	EXIT_NOT_IMPLEMENTED((buffer[0] & ~0xfu) != 0);

	cp.ApplyContextStateOperation(ContextStateOperation::Clear);

	return 1;
}

KYTY_CP_OP_PARSER(CpOpContextState) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	const auto packet_size_dw = KYTY_PM4_LEN(cmd_id);
	EXIT_NOT_IMPLEMENTED(KYTY_PM4_R(cmd_id) != Pm4::R_CONTEXT_STATE);
	EXIT_NOT_IMPLEMENTED(packet_size_dw != 3u && packet_size_dw != 5u);
	EXIT_NOT_IMPLEMENTED(buffer[0] > static_cast<uint32_t>(ContextStateOperation::PushClear));

	const auto operation = static_cast<ContextStateOperation>(buffer[0]);
	cp.ApplyContextStateOperation(operation);
	// KYTY_CONTEXT_CLEAR_DEFAULTS=1 (default off; adapted from superkeka/KytyPS5-bc250 08d150a2 and
	// 72d4449e): libSceAgc's context-state clear loads its default context (SET_CONTEXT_REG_INDIRECT
	// of the register defaults), not zeros. Registers the command processor does not model are
	// skipped. (Dead Cells depth failures went from 2% to ~0 in the fork.)
	static const bool clear_defaults = [] {
		const char* value = std::getenv("KYTY_CONTEXT_CLEAR_DEFAULTS");
		return value != nullptr && value[0] == '1';
	}();
	if (clear_defaults &&
	    (operation == ContextStateOperation::Clear || operation == ContextStateOperation::PushClear)) {
		for (const auto& [offset, value]: Gen5::AgcContextClearDefaults()) {
			if (offset < Pm4::CX_NUM && g_hw_ctx_indirect_func[offset] != nullptr) {
				g_hw_ctx_indirect_func[offset](cp, offset, value);
			}
		}
	}

	return packet_size_dw - 1u;
}

KYTY_CP_OP_PARSER(CpOpDumpConstRam) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0038300);

	auto  offset = buffer[0];
	auto  dw_num = buffer[1];
	auto* dst = reinterpret_cast<uint32_t*>(buffer[2] | (static_cast<uint64_t>(buffer[3]) << 32u));

	EXIT_NOT_IMPLEMENTED(dw_num >= 0x3000);
	EXIT_NOT_IMPLEMENTED(offset > 0xbffc);
	EXIT_NOT_IMPLEMENTED((offset & 0x3u) != 0);

	cp.DumpConstRam(dst, offset, dw_num);

	return 4;
}

KYTY_CP_OP_PARSER(CpOpEventWrite) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	const auto packet_size_dw = KYTY_PM4_LEN(cmd_id);
	uint32_t   event_index    = (buffer[0] >> 8u) & 0x7u;
	uint32_t   event_type     = (buffer[0]) & 0x3fu;
	uint64_t   event_address  = 0;

	if (event_type == 0x39u) {
		EXIT_NOT_IMPLEMENTED(packet_size_dw != 4u);
		event_address = buffer[1] | (static_cast<uint64_t>(buffer[2]) << 32u);
	}

	cp.TriggerEvent(event_type, event_index, event_address);

	return packet_size_dw - 1u;
}

KYTY_CP_OP_PARSER(CpOpEventWriteEop) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0044700);

	uint32_t cache_policy       = (buffer[0] >> 25u) & 0x3u;
	uint32_t event_write_dest   = ((buffer[0] >> 23u) & 0x10u) | ((buffer[2] >> 16u) & 0x01u);
	uint32_t eop_event_type     = (buffer[0]) & 0x3fu;
	uint32_t cache_action       = (buffer[0] >> 12u) & 0x3fu;
	uint32_t event_index        = (buffer[0] >> 8u) & 0x7u;
	uint32_t event_write_source = ((buffer[2] >> 29u) & 0x7u);
	uint32_t interrupt_selector = (buffer[2] >> 24u) & 0x7u;
	auto*    dst_gpu_addr =
	    reinterpret_cast<void*>(buffer[1] | (static_cast<uint64_t>(buffer[2] & 0xffffu) << 32u));
	uint64_t value = (buffer[3] | (static_cast<uint64_t>(buffer[4]) << 32u));

	cp.WriteAtEndOfPipe64(cache_policy, event_write_dest, eop_event_type, cache_action, event_index,
	                      event_write_source, dst_gpu_addr, value, interrupt_selector);

	return 5;
}

KYTY_CP_OP_PARSER(CpOpEventWriteEos) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0034802);

	uint32_t cache_policy       = (buffer[0] >> 25u) & 0x3u;
	uint32_t event_write_dest   = 0;
	uint32_t eop_event_type     = (buffer[0]) & 0x3fu;
	uint32_t cache_action       = (buffer[0] >> 12u) & 0x3fu;
	uint32_t event_index        = (buffer[0] >> 8u) & 0x7u;
	uint32_t event_write_source = ((buffer[2] >> 29u) & 0x7u);
	uint32_t interrupt_selector = (buffer[2] >> 24u) & 0x7u;

	auto* dst_gpu_addr =
	    reinterpret_cast<void*>(buffer[1] | (static_cast<uint64_t>(buffer[2] & 0xffffu) << 32u));
	uint32_t value = buffer[3];

	cp.WriteAtEndOfPipe32(cache_policy, event_write_dest, eop_event_type, cache_action, event_index,
	                      event_write_source, dst_gpu_addr, value, interrupt_selector);

	return 4;
}

KYTY_CP_OP_PARSER(CpOpFlip) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc004105c);

	CommandProcessor::FlipInfo f;

	f.handle    = static_cast<int>(buffer[0]);
	f.index     = static_cast<int>(buffer[1]);
	f.flip_mode = static_cast<int>(buffer[2]);
	f.flip_arg  = static_cast<int64_t>(buffer[3] | (static_cast<uint64_t>(buffer[4]) << 32u));

	cp.SetFlip(f);
	cp.Flip();
	return 5;
}

// Experimental Pro mode (upstream 651ef73a0): libPsml's linear PSSR request.
KYTY_CP_OP_PARSER(CpOpPssr) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	const auto packet_dw = KYTY_PM4_LEN(cmd_id) - 1;
	EXIT_NOT_IMPLEMENTED(packet_dw < Pssr::RequestDwords || packet_dw > dw);
	Pssr::Request request {};
	std::memcpy(&request, buffer, sizeof(request));
	cp.ProcessPssr(request);
	return packet_dw;
}

KYTY_CP_OP_PARSER(CpOpIncrementCeCounter) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0008400);
	EXIT_NOT_IMPLEMENTED(buffer[0] != 1);

	cp.IncrementCe();

	return 1;
}

KYTY_CP_OP_PARSER(CpOpIncrementDeCounter) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0008500);
	EXIT_NOT_IMPLEMENTED(buffer[0] != 0);

	cp.IncrementDe();

	return 1;
}

KYTY_CP_OP_PARSER(CpOpIndexType) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0002A00);

	cp.SetIndexType(buffer[0]);

	return 1;
}

KYTY_CP_OP_PARSER(CpOpIndexBufferSize) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0001300);

	cp.SetIndexBufferSize(buffer[0]);

	return 1;
}

KYTY_CP_OP_PARSER(CpOpIndexBase) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0012600);

	auto index_base_addr = buffer[0] | (static_cast<uint64_t>(buffer[1]) << 32u);

	cp.SetIndexBaseAddress(index_base_addr);

	return 2;
}

KYTY_CP_OP_PARSER(CpOpSetBase) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(KYTY_PM4_LEN(cmd_id) != 4u);

	auto base_index = buffer[0] & 0xfu;
	auto base_addr  = (buffer[1] & ~0x7ull) | (static_cast<uint64_t>(buffer[2] & 0xffffu) << 32u);
	// libSceAgc::setBaseIndirectArgs encodes Gnmp::ShaderType in PM4 header bit 1.
	auto shader_type = (cmd_id >> 1u) & 0x3u;

	EXIT_NOT_IMPLEMENTED(base_index != 1u);
	EXIT_NOT_IMPLEMENTED(shader_type > 1u);

	if (shader_type == 0u) {
		cp.SetDrawIndirectArgsBaseAddress(base_addr);
	} else {
		cp.SetDispatchIndirectArgsBaseAddress(base_addr);
	}

	return 3;
}

KYTY_CP_OP_PARSER(CpOpIndirectBuffer) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	if (KYTY_PM4_LEN(cmd_id) == 14u) {
		return CpOpBranch(cp, cmd_id, buffer, dw, num_dw);
	}

	EXIT_NOT_IMPLEMENTED(KYTY_PM4_LEN(cmd_id) != 4u);

	const uint32_t control = buffer[2];

	auto* indirect_buffer =
	    reinterpret_cast<const uint32_t*>(buffer[0] | (static_cast<uint64_t>(buffer[1]) << 32u));
	const uint32_t indirect_num_dw = control & 0xfffffu;

	if (indirect_num_dw == 0) {
		return 3;
	}
	if (indirect_buffer == nullptr) {
		EXIT("indirect command buffer has null address, num_dw = %" PRIu32
		     ", control = 0x%08" PRIx32 "\n",
		     indirect_num_dw, buffer[2]);
	}

	if (!cp.IsReferenceFront()) {
		GraphicsDbgDumpDcb("ci", indirect_num_dw, indirect_buffer);
	}

	cp.ProcessIndirectBuffer({indirect_buffer, indirect_num_dw}, (control & (1u << 20u)) != 0);

	return 3;
}

// KYTY_DROP_STALE_REG_LISTS=1 (default off; the GT7 preset): GT7's indirect register lists are
// sometimes not register pairs at all around boot and scene changes (floats in the offset slots:
// read before written, or after reuse). Applying the pairs that happen to decode puts random values
// into real registers. A list with an offset outside its register file is dropped whole.
static bool DropStaleRegisterLists() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_DROP_STALE_REG_LISTS");
		return value != nullptr && std::strcmp(value, "0") != 0;
	}();
	return on;
}

static bool IndirectRegisterListIsStale(const uint32_t* list, uint32_t count, uint32_t num_regs,
                                        uint32_t nop, const char* kind) {
	if (!DropStaleRegisterLists()) {
		return false;
	}
	uint32_t bad = count;
	for (uint32_t i = 0; i < count; i++) {
		const auto raw    = list[i * 2u];
		const auto offset = NormalizeRegisterOffset(raw);
		if (raw == 0xffffffffu || offset == nop || (raw == 0u && list[i * 2u + 1u] == 0u)) {
			continue;
		}
		if (offset >= num_regs) {
			bad = i;
			break;
		}
	}
	if (bad == count) {
		return false;
	}
	static std::atomic<uint32_t> reports {0};
	const auto                   report = reports.fetch_add(1, std::memory_order_relaxed);
	if (report < 16u || (report & (report + 1u)) == 0u) {
		LOGF("\t temporary: dropping stale indirect %s register list at %p: entry %" PRIu32
		     " of %" PRIu32 " has offset 0x%08" PRIx32 " (%" PRIu32 " dropped so far)\n",
		     kind, static_cast<const void*>(list), bad, count, list[bad * 2u], report + 1u);
		if (report < 4u) {
			for (uint32_t j = 0; j < count && j < 16u; j++) {
				LOGF("\t   %s_indirect[%" PRIu32 "] offset=0x%08" PRIx32 ", value=0x%08" PRIx32
				     "\n",
				     kind, j, list[j * 2u], list[j * 2u + 1u]);
			}
		}
	}
	return true;
}

KYTY_CP_OP_PARSER(CpOpIndirectCxRegs) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(KYTY_PM4_LEN(cmd_id) != 5u);

	auto* indirect_buffer =
	    reinterpret_cast<const uint32_t*>((static_cast<uint64_t>(buffer[0]) & 0xfffffffcu) |
	                                      (static_cast<uint64_t>(buffer[1]) << 32u));
	uint32_t indirect_num_dw = buffer[3] & 0x3fffu;

	if (indirect_num_dw == 0) {
		return KYTY_PM4_LEN(cmd_id) - 1u;
	}
	if (indirect_buffer == nullptr) {
		EXIT("indirect CX registers have null address, num_regs = %" PRIu32 "\n", indirect_num_dw);
	}
	indirect_buffer = ReadIndirectRegisterPairs(cp, indirect_buffer, indirect_num_dw);
	if (indirect_buffer == nullptr) {
		return KYTY_PM4_LEN(cmd_id) - 1u;
	}
	if (IndirectRegisterListIsStale(indirect_buffer, indirect_num_dw, Pm4::CX_NUM, Pm4::CX_NOP, "CX")) {
		return KYTY_PM4_LEN(cmd_id) - 1u;
	}
	for (uint32_t i = 0; i < indirect_num_dw; i++, indirect_buffer += 2) {
		// Keep the encoded offset for packet control values, and use the normalized offset
		// only for register dispatch.
		auto raw_cmd_offset = indirect_buffer[0];
		auto cmd_offset     = NormalizeRegisterOffset(raw_cmd_offset);
		auto value          = indirect_buffer[1];

		if (HwCtxTrySetFakeRegister(cmd_offset, value)) {
			continue;
		}

		// The sentinel is an encoded descriptor value and must be checked before normalization.
		if (raw_cmd_offset == 0xffffffffu) {
			static bool logged = false;
			if (!logged) {
				LOGF("\t temporary: skipping indirect CX sentinel pair offset = 0xffffffff, value "
				     "= 0x%08" PRIx32 "\n",
				     value);
				logged = true;
			}
			continue;
		}

		if (cmd_offset >= Pm4::CX_NUM) {
			static std::atomic<uint32_t> log_count {0};
			if (log_count.fetch_add(1, std::memory_order_relaxed) < 16) {
				LOGF("\t temporary: skipping unknown indirect CX extended offset = 0x%08" PRIx32
				     ", value = 0x%08" PRIx32 "\n",
				     cmd_offset, value);
			}
			continue;
		}

		auto pfunc = g_hw_ctx_indirect_func[cmd_offset & (Pm4::CX_NUM - 1)];

		if (pfunc == nullptr) {
			if (raw_cmd_offset == 0x24au && value == 0u) {
				static std::atomic_flag logged = ATOMIC_FLAG_INIT;
				if (!logged.test_and_set(std::memory_order_relaxed)) {
					Log::WriteToConsoleAndLog(
					    "\t diagnostic: ignoring indirect CX {0x24a, 0}; hardware effect unresolved\n");
				}
				continue;
			}
			// GT7: lists read before written / after reuse. Skipped like the other unknown
			// indirect entries (KYTY_SKIP_INVALID).
			if (!Common::SkipInvalidEnabled()) {
				EXIT("unknown cx reg at %05" PRIx32 ": 0x%" PRIx32 "\n", num_dw - dw, cmd_offset);
			}
			static std::atomic<uint32_t> unknown_reports {0};
			if (unknown_reports.fetch_add(1, std::memory_order_relaxed) < 16u) {
				LOGF("\t temporary: skipping unknown indirect CX register 0x%" PRIx32
				     " (raw 0x%08" PRIx32 "), value = 0x%08" PRIx32 "\n",
				     cmd_offset, raw_cmd_offset, value);
			}
			continue;
		}

		pfunc(cp, cmd_offset, value);
	}

	return KYTY_PM4_LEN(cmd_id) - 1u;
}

KYTY_CP_OP_PARSER(CpOpIndirectShRegs) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(KYTY_PM4_LEN(cmd_id) != 5u);

	auto* indirect_buffer =
	    reinterpret_cast<const uint32_t*>((static_cast<uint64_t>(buffer[0]) & 0xfffffffcu) |
	                                      (static_cast<uint64_t>(buffer[1]) << 32u));
	uint32_t indirect_num_dw = buffer[3] & 0x3fffu;

	if (indirect_num_dw == 0) {
		return KYTY_PM4_LEN(cmd_id) - 1u;
	}
	if (indirect_buffer == nullptr) {
		EXIT("indirect SH registers have null address, num_regs = %" PRIu32 "\n", indirect_num_dw);
	}
	const auto indirect_address = reinterpret_cast<uint64_t>(indirect_buffer);
	indirect_buffer = ReadIndirectRegisterPairs(cp, indirect_buffer, indirect_num_dw);
	if (indirect_buffer == nullptr) {
		return KYTY_PM4_LEN(cmd_id) - 1u;
	}
	if (IndirectRegisterListIsStale(indirect_buffer, indirect_num_dw, Pm4::SH_NUM, Pm4::SH_NOP, "SH")) {
		return KYTY_PM4_LEN(cmd_id) - 1u;
	}

	for (uint32_t i = 0; i < indirect_num_dw; i++, indirect_buffer += 2) {
		auto raw_cmd_offset = indirect_buffer[0];
		auto cmd_offset     = NormalizeRegisterOffset(raw_cmd_offset);
		auto value          = indirect_buffer[1];

		// Not sure if this is correct
		// if (raw_cmd_offset != cmd_offset) {
		// 	LOGF_COLOR(Log::Color::Red,
		// 	           "\t temporary: normalized indirect SH register offset 0x%08" PRIx32
		// 	           " -> 0x%08" PRIx32 "\n",
		// 	           raw_cmd_offset, cmd_offset);
		// }

		// Not sure if this is correct
		if (cmd_offset == Pm4::SH_NOP || raw_cmd_offset == 0xffffffffu) {
			continue;
		}

		if (cmd_offset >= Pm4::SH_NUM) {
			// Stale or partly written table entries (GT7 at boot, one run in several).
			if (!Common::SkipInvalidEnabled()) {
				EXIT("unsupported indirect SH register offset 0x%08" PRIx32 " (raw 0x%08" PRIx32
				     "), value = 0x%08" PRIx32 "\n",
				     cmd_offset, raw_cmd_offset, value);
			}
			static std::atomic<uint32_t> log_count {0};
			if (log_count.fetch_add(1, std::memory_order_relaxed) < 16u) {
				LOGF("\t temporary: skipping unknown indirect SH register offset 0x%08" PRIx32
				     " (raw 0x%08" PRIx32 "), value = 0x%08" PRIx32 ", index=%" PRIu32 "/%" PRIu32
				     ", regs=0x%016" PRIx64 "\n",
				     cmd_offset, raw_cmd_offset, value, i, indirect_num_dw, indirect_address);
			}
			continue;
		}

		auto pfunc = g_hw_sh_indirect_func[cmd_offset];

		if (pfunc == nullptr) {
			static std::atomic<uint32_t> unknown_reports {0};
			const bool                   skip = Common::SkipInvalidEnabled();
			if (!skip || unknown_reports.fetch_add(1, std::memory_order_relaxed) < 4u) {
				LOGF("unknown indirect SH register: index=%" PRIu32 "/%" PRIu32
				     ", regs=0x%016" PRIx64 ", offset=0x%08" PRIx32 ", value=0x%08" PRIx32 "%s\n",
				     i, indirect_num_dw, indirect_address, cmd_offset, value,
				     skip ? " (skipped)" : "");
				auto* dump_regs = indirect_buffer - i * 2;
				for (uint32_t j = 0; j < indirect_num_dw && j < 16; j++) {
					LOGF("\t sh_indirect[%" PRIu32 "] offset=0x%08" PRIx32 ", value=0x%08" PRIx32
					     "\n",
					     j, dump_regs[j * 2], dump_regs[j * 2 + 1]);
				}
			}
			if (!skip) {
				EXIT("unknown sh reg at %05" PRIx32 ": 0x%" PRIx32 "\n", num_dw - dw, cmd_offset);
			}
			continue;
		}

		pfunc(cp, cmd_offset, value);
	}

	return KYTY_PM4_LEN(cmd_id) - 1u;
}

KYTY_CP_OP_PARSER(CpOpIndirectUcRegs) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(KYTY_PM4_LEN(cmd_id) != 5u);

	auto* indirect_buffer =
	    reinterpret_cast<const uint32_t*>((static_cast<uint64_t>(buffer[0]) & 0xfffffffcu) |
	                                      (static_cast<uint64_t>(buffer[1]) << 32u));
	uint32_t indirect_num_dw = buffer[3] & 0x3fffu;

	if (indirect_num_dw == 0) {
		return KYTY_PM4_LEN(cmd_id) - 1u;
	}
	if (indirect_buffer == nullptr) {
		EXIT("indirect UC registers have null address, num_regs = %" PRIu32 "\n", indirect_num_dw);
	}
	indirect_buffer = ReadIndirectRegisterPairs(cp, indirect_buffer, indirect_num_dw);
	if (indirect_buffer == nullptr) {
		return KYTY_PM4_LEN(cmd_id) - 1u;
	}
	if (IndirectRegisterListIsStale(indirect_buffer, indirect_num_dw, Pm4::UC_NUM, Pm4::UC_NOP, "UC")) {
		return KYTY_PM4_LEN(cmd_id) - 1u;
	}
	for (uint32_t i = 0; i < indirect_num_dw; i++, indirect_buffer += 2) {
		auto raw_cmd_offset = indirect_buffer[0];
		auto cmd_offset     = NormalizeRegisterOffset(raw_cmd_offset);
		auto value          = indirect_buffer[1];

		// Not sure if this is correct
		// if (raw_cmd_offset != cmd_offset) {
		// 	LOGF_COLOR(Log::Color::Red,
		// 	           "\t temporary: normalized indirect UC register offset 0x%08" PRIx32
		// 	           " -> 0x%08" PRIx32 "\n",
		// 	           raw_cmd_offset, cmd_offset);
		// }
		if (cmd_offset == Pm4::UC_NOP) {
			continue;
		}
		const bool skip_invalid = Common::SkipInvalidEnabled();
		if (skip_invalid && raw_cmd_offset == 0u && value == 0u) {
			// An all-zero pair: the list is not filled in yet or was released (GT7 leaving the
			// garage). Register 0 has no handler.
			static std::atomic<uint32_t> zero_reports {0};
			if (zero_reports.fetch_add(1, std::memory_order_relaxed) < 8u) {
				LOGF("\t temporary: skipping all-zero indirect UC register entry %" PRIu32
				     " of %" PRIu32 "\n",
				     i, indirect_num_dw);
			}
			continue;
		}
		if (raw_cmd_offset == 0xffffffffu || cmd_offset >= Pm4::UC_NUM) {
			// The 0xffffffff sentinel and offsets outside the UC range (GT7 leaving the World
			// Circuit menu, amid stale register lists) are skipped as for CX and SH.
			if (!skip_invalid) {
				EXIT("unsupported indirect UC register offset 0x%08" PRIx32 " (raw 0x%08" PRIx32
				     "), value = 0x%08" PRIx32 "\n",
				     cmd_offset, raw_cmd_offset, value);
			}
			static std::atomic<uint32_t> skip_reports {0};
			if (skip_reports.fetch_add(1, std::memory_order_relaxed) < 16u) {
				LOGF("\t temporary: skipping indirect UC register offset 0x%08" PRIx32
				     " (raw 0x%08" PRIx32 "), value = 0x%08" PRIx32 ", entry %" PRIu32
				     " of %" PRIu32 "\n",
				     cmd_offset, raw_cmd_offset, value, i, indirect_num_dw);
			}
			continue;
		}

		auto pfunc = g_hw_uc_indirect_func[cmd_offset & (Pm4::UC_NUM - 1)];

		if (pfunc == nullptr) {
			static std::atomic<uint32_t> unknown_reports {0};
			if (!skip_invalid || unknown_reports.fetch_add(1, std::memory_order_relaxed) < 16u) {
				auto* dump_regs = indirect_buffer - i * 2;
				for (uint32_t j = 0; j < indirect_num_dw && j < 16; j++) {
					LOGF("\t uc_indirect[%" PRIu32 "] offset=0x%08" PRIx32 ", value=0x%08" PRIx32
					     "\n",
					     j, dump_regs[j * 2], dump_regs[j * 2 + 1]);
				}
				LOGF("\t unknown indirect UC register 0x%" PRIx32 " (raw 0x%08" PRIx32
				     "), value = 0x%08" PRIx32 "%s\n",
				     cmd_offset, raw_cmd_offset, value, skip_invalid ? " (skipped)" : "");
			}
			if (!skip_invalid) {
				EXIT("unknown uc reg at %05" PRIx32 ": 0x%" PRIx32 "\n", num_dw - dw, cmd_offset);
			}
			continue;
		}
		pfunc(cp, cmd_offset, value);
	}

	return KYTY_PM4_LEN(cmd_id) - 1u;
}

KYTY_CP_OP_PARSER(CpOpMarker) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	uint32_t len_dw = ((cmd_id >> 16u) & 0x3fffu);

	switch (buffer[0]) {
		case 0x68750004: cp.SetUserDataMarker(HW::UserSgprType::Vsharp); break;
		case 0x6875000d: cp.SetUserDataMarker(HW::UserSgprType::Region); break;
		case 0x68750777: {
			cp.Flip();
			break;
		}
		case 0x68750778: {
			auto* addr =
			    reinterpret_cast<void*>(buffer[1] | (static_cast<uint64_t>(buffer[2]) << 32u));
			uint32_t value = buffer[3];
			cp.Flip(addr, value);
			break;
		}
		case 0x68750781: {
			auto* addr =
			    reinterpret_cast<void*>(buffer[1] | (static_cast<uint64_t>(buffer[2]) << 32u));
			uint32_t value          = buffer[3];
			uint32_t eop_event_type = buffer[4];
			uint32_t cache_action   = buffer[5];
			cp.FlipWithInterrupt(eop_event_type, cache_action, addr, value);
			break;
		}
		// NOP payloads are caller-owned data; only complete known marker tags execute.
		default: break;
	}

	return len_dw + 1;
}

KYTY_CP_OP_PARSER(CpOpNop) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	auto r = KYTY_PM4_R(cmd_id);

	if (r == Pm4::R_ZERO) {
		if ((buffer[0] & 0xffff0000u) == 0x68750000u) {
			return CpOpMarker(cp, cmd_id, buffer, dw, num_dw);
		}
		return KYTY_PM4_LEN(cmd_id) - 1;
	}

	auto cp_op = g_cp_op_custom_func[r];

	if (cp_op != nullptr) {
		return cp_op(cp, cmd_id, buffer, dw, num_dw);
	}

	EXIT("unknown custom code at 0x%05" PRIx32 ": 0x%02" PRIx32 "\n", num_dw - dw, r);

	return 0;
}

KYTY_CP_OP_PARSER(CpOpNumInstances) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0002f00);

	cp.SetNumInstances(buffer[0]);

	return 1;
}

KYTY_CP_OP_PARSER(CpOpPopMarker) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	auto dw_num = (cmd_id >> 16u) & 0x3fffu;

	if (PassCensus::Tracking()) PassCensus::Marker(&cp, nullptr); // KYTY_TRACE_PASS_CENSUS

	return dw_num + 1;
}

KYTY_CP_OP_PARSER(CpOpPushMarker) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	auto dw_num = (cmd_id >> 16u) & 0x3fffu;

	const char* str = reinterpret_cast<const char*>(buffer);

	if (PassCensus::Tracking()) PassCensus::Marker(&cp, str); // KYTY_TRACE_PASS_CENSUS

	return dw_num + 1;
}

KYTY_CP_OP_PARSER(CpOpReleaseMem) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	// Agc emits RELEASE_MEM as a private NOP (R_RELEASE_MEM); a guest-built native packet
	// (upstream bf5dd62ee) has the same body, with ADDRESS_LO's low two bits reserved.
	if (cmd_id == 0xc0064900) {
		uint32_t body[7];
		std::memcpy(body, buffer, sizeof(body));
		body[2] &= ~0x3u;
		cp.ReleaseMem(body);
		return 7;
	}

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0061060);

	cp.ReleaseMem(buffer);

	return 7;
}

KYTY_CP_OP_PARSER(CpOpMemSemaphore) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	const auto control = buffer[2];
	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0023900 || (control & ~0xe0110000u) != 0 ||
	                     (control >> 29u) < 6u);

	auto* counter = reinterpret_cast<uint64_t*>(
	    (buffer[0] & ~0x7u) | (static_cast<uint64_t>(buffer[1] & 0x3ffffu) << 32u));
	// A signal updates the counter before the next packet, so its mailbox stall never waits.
	cp.MemSemaphore(counter, (control >> 29u) == 6u, ((control >> 20u) & 0x1u) != 0);

	return 3;
}

KYTY_CP_OP_PARSER(CpOpSetContextReg) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	auto cmd_offset = NormalizeRegisterOffset(buffer[0]);

	if (HwCtxTrySetFakeRegister(cmd_offset, buffer[1])) {
		return 2;
	}

	if (cmd_offset >= Pm4::CX_NUM) {
		EXIT("unknown extended context register\n\t%05" PRIx32 ":\n\tcmd_id = %08" PRIx32
		     "\n\tcmd_offset = %08" PRIx32 "\n\tvalue = %08" PRIx32 "\n",
		     num_dw - dw, cmd_id, cmd_offset, buffer[1]);
	}

	auto pfunc = g_hw_ctx_func[cmd_offset & (Pm4::CX_NUM - 1)];

	if (pfunc == nullptr) {
		auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;
		bool handled    = true;
		for (uint32_t i = 0; i < num_values; i++) {
			if (cmd_offset + i >= Pm4::CX_NUM ||
			    g_hw_ctx_indirect_func[(cmd_offset + i) & (Pm4::CX_NUM - 1)] == nullptr) {
				handled = false;
				break;
			}
		}
		if (handled) {
			for (uint32_t i = 0; i < num_values; i++) {
				g_hw_ctx_indirect_func[(cmd_offset + i) & (Pm4::CX_NUM - 1)](cp, cmd_offset + i,
				                                                             buffer[1 + i]);
			}
			return num_values + 1u;
		}
		EXIT("unknown context register\n\t%05" PRIx32 ":\n\tcmd_id = %08" PRIx32
		     "\n\tcmd_offset = %08" PRIx32 "\n",
		     num_dw - dw, cmd_id, cmd_offset);
	}

	auto s = pfunc(cp, cmd_id, cmd_offset, buffer + 1, dw);

	EXIT_IF(s == 0);

	return s + 1;
}

KYTY_CP_OP_PARSER(CpOpSetShaderReg) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	auto cmd_offset = buffer[0];
	if (cmd_offset == Pm4::SH_NOP) {
		return 2;
	}

	EXIT_NOT_IMPLEMENTED(cmd_offset >= Pm4::SH_NUM);

	auto pfunc = g_hw_sh_func[cmd_offset];

	if (pfunc == nullptr) {
		auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;
		bool handled    = num_values != 0;
		for (uint32_t i = 0; i < num_values; i++) {
			if (cmd_offset + i >= Pm4::SH_NUM || g_hw_sh_indirect_func[cmd_offset + i] == nullptr) {
				handled = false;
				break;
			}
		}
		if (handled) {
			for (uint32_t i = 0; i < num_values; i++) {
				g_hw_sh_indirect_func[cmd_offset + i](cp, cmd_offset + i, buffer[1 + i]);
			}
			return num_values + 1u;
		}
		if (Common::SkipInvalidEnabled()) {
			// usa-ratt/KytyPS5-GT7 8f279c916 (adapted): GT7 writes the removed PS block offsets
			// 0x000/0x001 together mid-race. A SET_SH_REG of registers without a handler is
			// skipped and logged (the first 8) instead of ending the emulator; the register tables
			// keep those slots unhandled (indirect ones are skipped in CpOpIndirectShRegs).
			static std::atomic<uint32_t> log_count {0};
			if (log_count.fetch_add(1, std::memory_order_relaxed) < 8u) {
				LOGF("\t temporary: skipping SET_SH_REG of unhandled register 0x%03" PRIx32
				     " (%u values, first 0x%08" PRIx32 ")\n",
				     cmd_offset, num_values, num_values != 0 ? buffer[1] : 0u);
			}
			return num_values + 1u;
		}
		EXIT("unknown shader register\n\t%05" PRIx32 ":\n\tcmd_id = %08" PRIx32
		     "\n\tcmd_offset = %08" PRIx32 "\n",
		     num_dw - dw, cmd_id, cmd_offset);
	}

	auto s = pfunc(cp, cmd_id, cmd_offset, buffer + 1, dw);
	EXIT_IF(s == 0);
	return s + 1;
}

KYTY_CP_OP_PARSER(CpOpSetUconfigReg) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	if (Gen5::AgcIsInternalDataPacket(cmd_id, buffer)) {
		return KYTY_PM4_LEN(cmd_id) - 1u;
	}

	auto raw_cmd_offset = buffer[0];
	auto cmd_offset     = NormalizeRegisterOffset(raw_cmd_offset);

	if (((cmd_id >> 8u) & 0xffu) == Pm4::IT_SET_UCONFIG_REG_INDEX) {
		cmd_offset = raw_cmd_offset & 0x0fffffffu;
	}

	// if (raw_cmd_offset != cmd_offset) {
	// 	LOGF_COLOR(Log::Color::Red,
	// 	           "\t temporary: normalized UC register offset 0x%08" PRIx32 " -> 0x%08" PRIx32
	// 	           "\n",
	// 	           raw_cmd_offset, cmd_offset);
	// }
	if (cmd_offset == Pm4::UC_NOP) {
		return KYTY_PM4_LEN(cmd_id) - 1u;
	}
	// SQ_THREAD_TRACE_USERDATA_0..7 (0x340-0x347): profiler markers (titles and libSceAgcDriver
	// write 0x342/0x343 around passes); without a thread trace running they do nothing (from
	// superkeka/KytyPS5-bc250 894c3e4b; before, an unknown-register exit).
	if (cmd_offset >= 0x340u && cmd_offset + (KYTY_PM4_LEN(cmd_id) - 2u) <= 0x348u) {
		return KYTY_PM4_LEN(cmd_id) - 1u;
	}
	if (cmd_offset >= Pm4::UC_NUM) {
		EXIT("unsupported UC register offset 0x%08" PRIx32 " (raw 0x%08" PRIx32
		     "), cmd_id = 0x%08" PRIx32 "\n",
		     cmd_offset, raw_cmd_offset, cmd_id);
	}

	auto pfunc = g_hw_uc_func[cmd_offset & (Pm4::UC_NUM - 1)];

	if (pfunc == nullptr) {
		auto num_values = KYTY_PM4_LEN(cmd_id) - 2u;
		bool handled    = true;
		for (uint32_t i = 0; i < num_values; i++) {
			if (cmd_offset + i >= Pm4::UC_NUM ||
			    g_hw_uc_indirect_func[(cmd_offset + i) & (Pm4::UC_NUM - 1)] == nullptr) {
				handled = false;
				break;
			}
		}
		if (handled) {
			for (uint32_t i = 0; i < num_values; i++) {
				g_hw_uc_indirect_func[(cmd_offset + i) & (Pm4::UC_NUM - 1)](cp, cmd_offset + i,
				                                                            buffer[1 + i]);
			}
			return num_values + 1u;
		}
		EXIT("unknown user config register\n\t%05" PRIx32 ":\n\tcmd_id = %08" PRIx32
		     "\n\tcmd_offset = %08" PRIx32 "\n",
		     num_dw - dw, cmd_id, cmd_offset);
	}

	auto s = pfunc(cp, cmd_id, cmd_offset, buffer + 1, dw);
	EXIT_IF(s == 0);
	return s + 1;
}

KYTY_CP_OP_PARSER(CpOpWaitFlipDone) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xc0051018);

	auto video_out_handle     = buffer[0];
	auto display_buffer_index = buffer[1];

	cp.WaitFlipDone(video_out_handle, display_buffer_index);

	return 6;
}

template <typename T>
static T CpOpWaitRegMemReadValue(const uint32_t* buffer) {
	static_assert(sizeof(T) == sizeof(uint32_t) || sizeof(T) == sizeof(uint64_t));

	if constexpr (sizeof(T) == sizeof(uint32_t)) {
		return buffer[0];
	} else {
		return buffer[0] | (static_cast<uint64_t>(buffer[1]) << 32u);
	}
}

template <typename T>
static uint32_t CpOpWaitRegMemWaitOp(uint32_t control) {
	static_assert(sizeof(T) == sizeof(uint32_t) || sizeof(T) == sizeof(uint64_t));

	if constexpr (sizeof(T) == sizeof(uint32_t)) {
		return ((control >> 8u) & 0x3u) | ((control >> 4u) & 0xcu);
	} else {
		return ((control >> 8u) & 0x1u) | ((control >> 5u) & 0x6u);
	}
}

template <typename T>
static uint32_t CpOpWaitRegMemSized(CommandProcessor& cp, uint32_t cmd_id, const uint32_t* buffer) {
	static_assert(sizeof(T) == sizeof(uint32_t) || sizeof(T) == sizeof(uint64_t));

	constexpr auto value_dw = static_cast<uint32_t>(sizeof(T) / sizeof(uint32_t));
	constexpr auto payload_dw = 4u + value_dw * 2u;
	constexpr auto packet_dw  = payload_dw + 1u;
	constexpr auto opcode =
	    (sizeof(T) == sizeof(uint32_t) ? Pm4::IT_WAIT_REG_MEM : Pm4::IT_WAIT_REG_MEM_64);

	EXIT_NOT_IMPLEMENTED(((cmd_id >> 8u) & 0xffu) != opcode || KYTY_PM4_R(cmd_id) != 0u);
	EXIT_NOT_IMPLEMENTED(KYTY_PM4_LEN(cmd_id) != packet_dw);

	constexpr auto address_align_mask = (sizeof(T) == sizeof(uint32_t) ? 0x3u : 0x7u);
	auto  ctrl = buffer[0];
	auto* addr = reinterpret_cast<const T*>((buffer[1] & ~address_align_mask) |
	                                        (static_cast<uint64_t>(buffer[2] & 0x3ffffu) << 32u));
	auto  ref  = CpOpWaitRegMemReadValue<T>(buffer + 3u);
	auto  mask = CpOpWaitRegMemReadValue<T>(buffer + 3u + value_dw);
	auto  poll = buffer[3u + value_dw * 2u];

	EXIT_NOT_IMPLEMENTED((ctrl & 0x10u) == 0);

	cp.WaitRegMem(ctrl & 0x7u, addr, ref, mask, poll, CpOpWaitRegMemWaitOp<T>(ctrl));

	return payload_dw;
}

KYTY_CP_OP_PARSER(CpOpWaitRegMem32) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	return CpOpWaitRegMemSized<uint32_t>(cp, cmd_id, buffer);
}

KYTY_CP_OP_PARSER(CpOpWaitRegMem64) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	return CpOpWaitRegMemSized<uint64_t>(cp, cmd_id, buffer);
}

KYTY_CP_OP_PARSER(CpOpWaitOnCeCounter) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0008600);
	EXIT_NOT_IMPLEMENTED(buffer[0] != 1);

	cp.WaitCe();

	return 1;
}

KYTY_CP_OP_PARSER(CpOpWaitOnDeCounterDiff) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	EXIT_NOT_IMPLEMENTED(cmd_id != 0xC0008800);

	cp.WaitDeDiff(buffer[0]);

	return 1;
}

KYTY_CP_OP_PARSER(CpOpWriteConstRam) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	auto dw_num = (cmd_id >> 16u) & 0x3fffu;
	auto offset = buffer[0];

	EXIT_NOT_IMPLEMENTED(dw_num >= 0x3000);
	EXIT_NOT_IMPLEMENTED(offset > 0xbffc);
	EXIT_NOT_IMPLEMENTED((offset & 0x3u) != 0);

	cp.WriteConstRam(offset, buffer + 1, dw_num);

	return 1 + dw_num;
}

KYTY_CP_OP_PARSER(CpOpWriteData) {
	KYTY_PROFILER_DETAIL_FUNCTION();

	auto op = (cmd_id >> 8u) & 0xffu;

	EXIT_NOT_IMPLEMENTED(op != Pm4::IT_WRITE_DATA);

	auto dw_num = (cmd_id >> 16u) & 0x3fffu;

	auto  write_control = buffer[0];
	auto* dst = reinterpret_cast<uint32_t*>(buffer[1] | (static_cast<uint64_t>(buffer[2]) << 32u));

	// libSceAgcDriver's debug markers write the rest of their string to SQ_THREAD_TRACE_USERDATA_3
	// (register 0xc343, DST_SEL 0 = register): thread-trace data, nothing to do (from
	// superkeka/KytyPS5-bc250 de408a24).
	if (((write_control >> 8u) & 0xfu) == 0u && (write_control >> 30u) == 0u && buffer[2] == 0u &&
	    buffer[1] >= 0xc340u && buffer[1] <= 0xc347u) {
		return 1 + dw_num;
	}

	cp.WriteData(dst, buffer + 3, dw_num - 2, write_control);

	return 1 + dw_num;
}

static CpSeq::EndOfPipeOp ReleaseMemEndOfPipe(uint32_t cache_policy, uint32_t event_write_dest,
                                              uint32_t eop_event_type, uint32_t cache_action,
                                              uint32_t event_index, uint32_t event_write_source,
                                              const void* dst_gpu_addr, uint64_t value,
                                              uint32_t interrupt_selector,
                                              uint32_t interrupt_context_id, uint32_t size) {
	CpSeq::EndOfPipeOp op;
	op.dst                  = reinterpret_cast<uint64_t>(dst_gpu_addr);
	op.value                = value;
	op.cache_policy         = cache_policy;
	op.event_write_dest     = event_write_dest;
	op.eop_event_type       = eop_event_type;
	op.cache_action         = cache_action;
	op.event_index          = event_index;
	op.event_write_source   = event_write_source;
	op.interrupt_selector   = interrupt_selector;
	op.interrupt_context_id = interrupt_context_id;
	op.size                 = size;
	return op;
}

// RELEASE_MEM, executed: the packet body decoded as the handler did before it became an op.
void CommandProcessor::ExecReleaseMem(const CpSeq::ReleaseMemOp& op) {
	KYTY_PROFILER_DETAIL_FUNCTION();
	const auto* body = op.body;

	uint32_t cache_policy       = (body[0] >> 25u) & 0x3u;
	uint32_t eop_event_type     = body[0] & 0x3fu;
	uint32_t event_index        = (body[0] >> 8u) & 0x7u;
	uint32_t gcr_cntl           = (body[0] >> 12u) & 0xfffu;
	uint32_t release_dst        = (body[1] >> 16u) & 0x3u;
	uint32_t event_write_dest   = 0;
	uint32_t data_sel           = (body[1] >> 29u) & 0x7u;
	uint32_t interrupt_selector = (body[1] >> 24u) & 0x7u;
	auto*    dst_gpu_addr = reinterpret_cast<void*>(body[2] | (static_cast<uint64_t>(body[3]) << 32u));
	uint64_t value                = body[4] | (static_cast<uint64_t>(body[5]) << 32u);
	uint32_t interrupt_context_id = body[6] & 0x07ffffffu;

	constexpr uint32_t ReleaseMemDstMemory = 0;
	constexpr uint32_t ReleaseMemDstTcL2   = 1;
	EXIT_NOT_IMPLEMENTED(release_dst != ReleaseMemDstMemory && release_dst != ReleaseMemDstTcL2);
	EXIT_NOT_IMPLEMENTED(data_sel != 0 && data_sel != 1 && data_sel != 2 && data_sel != 3 &&
	                     data_sel != 5);

	LogUnknownReleaseMemGcr(gcr_cntl);

	const bool gl2_writeback = ((gcr_cntl & GcrGl2Writeback) != 0);

	auto trigger_interrupt = [&]() {
		bool queued = false;
		switch (interrupt_selector) {
			case 0x00:
			case 0x03: break;
			case 0x01:
			case 0x02:
			case 0x04:
				TriggerEopEventAtEndOfPipe(interrupt_context_id);
				queued = true;
				break;
			default: EXIT("unknown release_mem interrupt selector\n");
		}
		if (queued) {
			BufferFlushForEop();
		}
	};

	if (data_sel == 0 || interrupt_selector == 4) {
		if (eop_event_type != 0x28 || gcr_cntl != 0) {
			EmitGlobalBarrier(GuestBarrierKind::ReleaseMem);
		}

		// INT_SEL does not gate DATA_SEL on RDNA: write the data too (KYTY_EOP_DROPPED_LABELS).
		if (interrupt_selector == 4 && data_sel != 0 && dst_gpu_addr != nullptr &&
		    WriteReleaseMemDroppedData(dst_gpu_addr, value, data_sel, true, interrupt_context_id)) {
			BufferFlushForEop(); // the deferred data write raises the interrupt
			return;
		}

		trigger_interrupt();

		return;
	}

	if (release_dst == ReleaseMemDstMemory && dst_gpu_addr == nullptr) {
		if (eop_event_type != 0x28 || gcr_cntl != 0) {
			EmitGlobalBarrier(GuestBarrierKind::ReleaseMem);
		}

		trigger_interrupt();

		return;
	}

	if (ReleaseMemGcrNeedsBarrier(eop_event_type, gcr_cntl)) {
		EmitGlobalBarrier(GuestBarrierKind::ReleaseMem);
	}

	auto cache_action = ReleaseMemCacheActionFromGcr(gcr_cntl);
	cache_policy      = 0;

	if (data_sel == 1) {
		eop_event_type    = 0x2f;
		event_index       = 6;
		auto event_source = 2u;

		ExecEndOfPipe(ReleaseMemEndOfPipe(cache_policy, event_write_dest, eop_event_type,
		                                  cache_action, event_index, event_source, dst_gpu_addr,
		                                  static_cast<uint32_t>(value), interrupt_selector,
		                                  interrupt_context_id, sizeof(uint32_t)));
		BufferFlushForEop();

		return;
	}

	if (data_sel == 5) {
		if (gl2_writeback) {
			cache_action = 0;
		}

		eop_event_type    = 0x2f;
		event_index       = 6;
		auto event_source = 1u;

		ExecEndOfPipe(ReleaseMemEndOfPipe(cache_policy, event_write_dest, eop_event_type,
		                                  cache_action, event_index, event_source, dst_gpu_addr,
		                                  static_cast<uint32_t>(value), interrupt_selector,
		                                  interrupt_context_id, sizeof(uint32_t)));
		if (interrupt_selector == 0x01) {
			BufferFlushForEop();
		}

		return;
	}

	const bool keep_native_event_index =
	    (eop_event_type == 0x04 && cache_action == 0x00) ||
	    (eop_event_type == 0x2f && event_index == 0x06 && cache_action == 0x38);

	if (data_sel == 2) {
		if (!keep_native_event_index) {
			event_index = 0;
		}
	} else {
		EXIT_IF(data_sel != 3);
		if (!keep_native_event_index) {
			event_index = 0;
		}
		data_sel = 4;
	}

	ExecEndOfPipe(ReleaseMemEndOfPipe(cache_policy, event_write_dest, eop_event_type, cache_action,
	                                  event_index, data_sel, dst_gpu_addr, value,
	                                  interrupt_selector, interrupt_context_id, sizeof(uint64_t)));
}

// GET_LOD_STATS, executed (the report, or its KYTY_LOD_STATS_MODE fallback write).
void CommandProcessor::ExecLodStats(const CpSeq::LodStatsOp& op) {
	const auto* body        = op.body;
	const auto  buffer_size = body[0];
	auto*       dst         = reinterpret_cast<void*>((body[1] & 0xffffffc0u) |
	                                                  (static_cast<uint64_t>(body[2]) << 32u));

	HangTrace::DisarmLodReportWatch();
	HangTrace::RecordLodStats(dst, buffer_size, body[3]);

	// GET_LOD_STATS writes a mip-statistics report: a 64-byte header whose first dword marks it
	// valid, then one 64-bit entry per T# counter (sample count in bits 0..23, finest mip in
	// bits 56..59, 0xF when unsampled). Astro Bot's streamer (eboot+0x479d40 / +0x7021175) moves
	// each texture's desired detail to the reported mip and lets unsampled textures decay.
	// KYTY_LOD_STATS_MODE (read once):
	//   gpu (default) real statistics from instrumented pixel shaders (LodStatsCounter)
	//   zero          "no data yet": no thrash, but textures decay to low detail
	//   legacy        old placeholder: every texture wants mip 0, which thrashes the streamer
	//   untouched / ones  diagnostics
	static const int lod_mode = [] {
		const auto* mode = std::getenv("KYTY_LOD_STATS_MODE");
		if (mode == nullptr || mode[0] == 0 || std::strcmp(mode, "gpu") == 0) {
			std::printf("GET_LOD_STATS mode: gpu\n");
			return 4;
		}
		if (std::strcmp(mode, "legacy") == 0) {
			std::printf("GET_LOD_STATS mode: legacy\n");
			return 0;
		}
		if (mode != nullptr && std::strcmp(mode, "untouched") == 0) {
			std::printf("GET_LOD_STATS mode: untouched\n");
			return 2;
		}
		if (mode != nullptr && std::strcmp(mode, "ones") == 0) {
			std::printf("GET_LOD_STATS mode: ones\n");
			return 3;
		}
		return 1;
	}();

	if (lod_mode == 4) {
		ReportLodStats(reinterpret_cast<uint64_t>(dst), buffer_size, body[3]);
	} else if (dst != nullptr && buffer_size != 0 && lod_mode != 2) {
		StreamCopyDefer::NoteGpuOnlyWrite(reinterpret_cast<uint64_t>(dst), buffer_size);
		memset(dst, lod_mode == 3 ? 0xff : 0, buffer_size);
		if ((lod_mode == 0 || lod_mode == 3) && buffer_size >= sizeof(uint32_t)) {
			auto* label = static_cast<uint32_t*>(dst);
			*label      = 1;
		}
		NoteCpWrite(reinterpret_cast<uint64_t>(dst), buffer_size);
	}
	HangTrace::ArmLodReportWatch(dst, buffer_size);
}


void GraphicsInitJmpTablesCxIndirect() {
	for (auto& func: g_hw_ctx_indirect_func) {
		func = nullptr;
	}

	for (auto cmd_offset = Pm4::SPI_PS_INPUT_CNTL_0; cmd_offset <= Pm4::SPI_PS_INPUT_CNTL_31;
	     cmd_offset++) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t slot = cmd_offset - Pm4::SPI_PS_INPUT_CNTL_0;
			cp.GetCtx().SetPsInputSettings(slot, value);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_BASE; cmd_offset <= Pm4::CB_COLOR7_BASE;
	     cmd_offset += 15) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t slot = (cmd_offset - Pm4::CB_COLOR0_BASE) / 15;
			auto     base = cp.GetCtx().GetRenderTarget(slot).base;
			base.addr &= 0xFFFFFF00000000FFull;
			base.addr |= static_cast<uint64_t>(value) << 8u;
			cp.GetCtx().SetColorBase(slot, base);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_BASE_EXT; cmd_offset <= Pm4::CB_COLOR7_BASE_EXT;
	     cmd_offset++) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t slot = (cmd_offset - Pm4::CB_COLOR0_BASE_EXT);
			auto     base = cp.GetCtx().GetRenderTarget(slot).base;
			base.addr &= 0xFFFF00FFFFFFFFFFull;
			base.addr |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
			cp.GetCtx().SetColorBase(slot, base);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_VIEW; cmd_offset <= Pm4::CB_COLOR7_VIEW;
	     cmd_offset += 15) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t      slot = (cmd_offset - Pm4::CB_COLOR0_VIEW) / 15;
			HW::ColorView view;
			view.base_array_slice_index = KYTY_PM4_GET(value, CB_COLOR0_VIEW, SLICE_START);
			view.last_array_slice_index = KYTY_PM4_GET(value, CB_COLOR0_VIEW, SLICE_MAX);
			view.current_mip_level      = KYTY_PM4_GET(value, CB_COLOR0_VIEW, MIP_LEVEL);
			cp.GetCtx().SetColorView(slot, view);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_INFO; cmd_offset <= Pm4::CB_COLOR7_INFO;
	     cmd_offset += 15) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t      slot = (cmd_offset - Pm4::CB_COLOR0_INFO) / 15;
			HW::ColorInfo info;
			info.format =
			    static_cast<Prospero::ChannelLayout>(KYTY_PM4_GET(value, CB_COLOR0_INFO, FORMAT));
			info.channel_type = static_cast<Prospero::ChannelType>(
			    KYTY_PM4_GET(value, CB_COLOR0_INFO, NUMBER_TYPE));
			info.channel_order =
			    static_cast<Prospero::ChannelOrder>(KYTY_PM4_GET(value, CB_COLOR0_INFO, COMP_SWAP));
			info.cmask_fast_clear_enable  = KYTY_PM4_GET(value, CB_COLOR0_INFO, FAST_CLEAR) != 0;
			info.fmask_compression_enable = KYTY_PM4_GET(value, CB_COLOR0_INFO, COMPRESSION) != 0;
			info.blend_clamp              = KYTY_PM4_GET(value, CB_COLOR0_INFO, BLEND_CLAMP) != 0;
			info.blend_bypass             = KYTY_PM4_GET(value, CB_COLOR0_INFO, BLEND_BYPASS) != 0;
			info.round_mode               = KYTY_PM4_GET(value, CB_COLOR0_INFO, ROUND_MODE) != 0;
			info.fmask_data_compression_disable =
			    KYTY_PM4_GET(value, CB_COLOR0_INFO, FMASK_COMPRESSION_DISABLE) != 0;
			info.fmask_one_frag_mode =
			    KYTY_PM4_GET(value, CB_COLOR0_INFO, FMASK_COMPRESS_1FRAG_ONLY) != 0;
			info.dcc_compression_enable = KYTY_PM4_GET(value, CB_COLOR0_INFO, DCC_ENABLE) != 0;
			cp.GetCtx().SetColorInfo(slot, info);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_ATTRIB; cmd_offset <= Pm4::CB_COLOR7_ATTRIB;
	     cmd_offset += 15) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t        slot = (cmd_offset - Pm4::CB_COLOR0_ATTRIB) / 15;
			HW::ColorAttrib attrib;
			attrib.force_dest_alpha_to_one =
			    KYTY_PM4_GET(value, CB_COLOR0_ATTRIB, FORCE_DST_ALPHA_1) != 0;
			attrib.num_samples   = KYTY_PM4_GET(value, CB_COLOR0_ATTRIB, NUM_SAMPLES);
			attrib.num_fragments = KYTY_PM4_GET(value, CB_COLOR0_ATTRIB, NUM_FRAGMENTS);
			cp.GetCtx().SetColorAttrib(slot, attrib);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_DCC_CONTROL; cmd_offset <= Pm4::CB_COLOR7_DCC_CONTROL;
	     cmd_offset += 15) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t            slot = (cmd_offset - Pm4::CB_COLOR0_DCC_CONTROL) / 15;
			HW::ColorDccControl dcc;
			dcc.overwrite_combiner_disable =
			    KYTY_PM4_GET(value, CB_COLOR0_DCC_CONTROL, OVERWRITE_COMBINER_DISABLE) != 0;
			dcc.dcc_clear_key_enable =
			    KYTY_PM4_GET(value, CB_COLOR0_DCC_CONTROL, KEY_CLEAR_ENABLE) != 0;
			dcc.max_uncompressed_block_size =
			    KYTY_PM4_GET(value, CB_COLOR0_DCC_CONTROL, MAX_UNCOMPRESSED_BLOCK_SIZE);
			dcc.max_compressed_block_size =
			    KYTY_PM4_GET(value, CB_COLOR0_DCC_CONTROL, MAX_COMPRESSED_BLOCK_SIZE);
			dcc.color_transform = KYTY_PM4_GET(value, CB_COLOR0_DCC_CONTROL, COLOR_TRANSFORM);
			dcc.data_write_on_dcc_clear_to_reg =
			    KYTY_PM4_GET(value, CB_COLOR0_DCC_CONTROL, ENABLE_CONSTANT_ENCODE_REG_WRITE) != 0;
			const bool independent_64b =
			    KYTY_PM4_GET(value, CB_COLOR0_DCC_CONTROL, INDEPENDENT_64B_BLOCKS) != 0;
			const bool independent_128b =
			    KYTY_PM4_GET(value, CB_COLOR0_DCC_CONTROL, INDEPENDENT_128B_BLOCKS) != 0;
			EXIT_NOT_IMPLEMENTED(independent_64b && independent_128b);
			dcc.independent_block_size =
			    independent_64b
			        ? HW::ColorDccControl::IndependentBlockSize::Bytes64
			        : independent_128b ? HW::ColorDccControl::IndependentBlockSize::Bytes128
			                           : HW::ColorDccControl::IndependentBlockSize::Disabled;
			cp.GetCtx().SetColorDccControl(slot, dcc);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_CMASK; cmd_offset <= Pm4::CB_COLOR7_CMASK;
	     cmd_offset += 15) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t slot = (cmd_offset - Pm4::CB_COLOR0_CMASK) / 15;
			auto     base = cp.GetCtx().GetRenderTarget(slot).cmask;
			base.addr &= 0xFFFFFF00000000FFull;
			base.addr |= static_cast<uint64_t>(value) << 8u;
			cp.GetCtx().SetColorCmask(slot, base);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_CMASK_BASE_EXT;
	     cmd_offset <= Pm4::CB_COLOR7_CMASK_BASE_EXT; cmd_offset++) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t slot = (cmd_offset - Pm4::CB_COLOR0_CMASK_BASE_EXT);
			auto     base = cp.GetCtx().GetRenderTarget(slot).cmask;
			base.addr &= 0xFFFF00FFFFFFFFFFull;
			base.addr |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
			cp.GetCtx().SetColorCmask(slot, base);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_FMASK; cmd_offset <= Pm4::CB_COLOR7_FMASK;
	     cmd_offset += 15) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t slot = (cmd_offset - Pm4::CB_COLOR0_FMASK) / 15;
			auto     base = cp.GetCtx().GetRenderTarget(slot).fmask;
			base.addr &= 0xFFFFFF00000000FFull;
			base.addr |= static_cast<uint64_t>(value) << 8u;
			cp.GetCtx().SetColorFmask(slot, base);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_FMASK_BASE_EXT;
	     cmd_offset <= Pm4::CB_COLOR7_FMASK_BASE_EXT; cmd_offset++) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t slot = (cmd_offset - Pm4::CB_COLOR0_FMASK_BASE_EXT);
			auto     base = cp.GetCtx().GetRenderTarget(slot).fmask;
			base.addr &= 0xFFFF00FFFFFFFFFFull;
			base.addr |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
			cp.GetCtx().SetColorFmask(slot, base);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_CLEAR_WORD0; cmd_offset <= Pm4::CB_COLOR7_CLEAR_WORD0;
	     cmd_offset += 15) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			HW::ColorClearWord0 clear_word0;
			clear_word0.word0 = value;
			uint32_t slot     = (cmd_offset - Pm4::CB_COLOR0_CLEAR_WORD0) / 15;
			cp.GetCtx().SetColorClearWord0(slot, clear_word0);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_CLEAR_WORD1; cmd_offset <= Pm4::CB_COLOR7_CLEAR_WORD1;
	     cmd_offset += 15) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			HW::ColorClearWord1 clear_word1;
			clear_word1.word1 = value;
			uint32_t slot     = (cmd_offset - Pm4::CB_COLOR0_CLEAR_WORD1) / 15;
			cp.GetCtx().SetColorClearWord1(slot, clear_word1);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_DCC_BASE; cmd_offset <= Pm4::CB_COLOR7_DCC_BASE;
	     cmd_offset += 15) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t slot = (cmd_offset - Pm4::CB_COLOR0_DCC_BASE) / 15;
			auto     base = cp.GetCtx().GetRenderTarget(slot).dcc_addr;
			base.addr &= 0xFFFFFF00000000FFull;
			base.addr |= static_cast<uint64_t>(value) << 8u;
			cp.GetCtx().SetColorDccAddr(slot, base);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_DCC_BASE_EXT; cmd_offset <= Pm4::CB_COLOR7_DCC_BASE_EXT;
	     cmd_offset++) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t slot = (cmd_offset - Pm4::CB_COLOR0_DCC_BASE_EXT);
			auto     base = cp.GetCtx().GetRenderTarget(slot).dcc_addr;
			base.addr &= 0xFFFF00FFFFFFFFFFull;
			base.addr |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
			cp.GetCtx().SetColorDccAddr(slot, base);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_ATTRIB2; cmd_offset <= Pm4::CB_COLOR7_ATTRIB2;
	     cmd_offset++) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t         slot = (cmd_offset - Pm4::CB_COLOR0_ATTRIB2);
			HW::ColorAttrib2 attrib2;
			attrib2.height         = KYTY_PM4_GET(value, CB_COLOR0_ATTRIB2, MIP0_HEIGHT);
			attrib2.width          = KYTY_PM4_GET(value, CB_COLOR0_ATTRIB2, MIP0_WIDTH);
			attrib2.num_mip_levels = KYTY_PM4_GET(value, CB_COLOR0_ATTRIB2, MAX_MIP);
			cp.GetCtx().SetColorAttrib2(slot, attrib2);
		};
	}

	for (auto cmd_offset = Pm4::CB_COLOR0_ATTRIB3; cmd_offset <= Pm4::CB_COLOR7_ATTRIB3;
	     cmd_offset++) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t         slot = (cmd_offset - Pm4::CB_COLOR0_ATTRIB3);
			HW::ColorAttrib3 attrib3;
			attrib3.depth     = KYTY_PM4_GET(value, CB_COLOR0_ATTRIB3, MIP0_DEPTH);
			attrib3.tile_mode = static_cast<Prospero::TileMode>(
			    KYTY_PM4_GET(value, CB_COLOR0_ATTRIB3, COLOR_SW_MODE));
			attrib3.dimension = KYTY_PM4_GET(value, CB_COLOR0_ATTRIB3, RESOURCE_TYPE);
			const bool cmask_pipe_aligned =
			    KYTY_PM4_GET(value, CB_COLOR0_ATTRIB3, CMASK_PIPE_ALIGNED) != 0;
			const bool dcc_pipe_aligned =
			    KYTY_PM4_GET(value, CB_COLOR0_ATTRIB3, DCC_PIPE_ALIGNED) != 0;
			EXIT_NOT_IMPLEMENTED(cmask_pipe_aligned != dcc_pipe_aligned);
			attrib3.metadata_pipe_aligned = cmask_pipe_aligned;
			attrib3.write_vrs_rate_hint_to_cmask =
			    KYTY_PM4_GET(value, CB_COLOR0_ATTRIB3, WRITE_VRS_RATE_HINT_TO_CMASK) != 0;
			cp.GetCtx().SetColorAttrib3(slot, attrib3);
		};
	}

	for (auto cmd_offset = Pm4::PA_CL_VPORT_XSCALE; cmd_offset <= Pm4::PA_CL_VPORT_XSCALE_15;
	     cmd_offset += 6) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			cp.GetCtx().SetViewportXScale((cmd_offset - Pm4::PA_CL_VPORT_XSCALE) / 6,
			                              *reinterpret_cast<const float*>(&value));
		};
	}

	for (auto cmd_offset = Pm4::PA_CL_VPORT_XOFFSET; cmd_offset <= Pm4::PA_CL_VPORT_XOFFSET_15;
	     cmd_offset += 6) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			cp.GetCtx().SetViewportXOffset((cmd_offset - Pm4::PA_CL_VPORT_XOFFSET) / 6,
			                               *reinterpret_cast<const float*>(&value));
		};
	}

	for (auto cmd_offset = Pm4::PA_CL_VPORT_YSCALE; cmd_offset <= Pm4::PA_CL_VPORT_YSCALE_15;
	     cmd_offset += 6) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			cp.GetCtx().SetViewportYScale((cmd_offset - Pm4::PA_CL_VPORT_YSCALE) / 6,
			                              *reinterpret_cast<const float*>(&value));
		};
	}

	for (auto cmd_offset = Pm4::PA_CL_VPORT_YOFFSET; cmd_offset <= Pm4::PA_CL_VPORT_YOFFSET_15;
	     cmd_offset += 6) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			cp.GetCtx().SetViewportYOffset((cmd_offset - Pm4::PA_CL_VPORT_YOFFSET) / 6,
			                               *reinterpret_cast<const float*>(&value));
		};
	}

	for (auto cmd_offset = Pm4::PA_CL_VPORT_ZSCALE; cmd_offset <= Pm4::PA_CL_VPORT_ZSCALE_15;
	     cmd_offset += 6) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			cp.GetCtx().SetViewportZScale((cmd_offset - Pm4::PA_CL_VPORT_ZSCALE) / 6,
			                              *reinterpret_cast<const float*>(&value));
		};
	}

	for (auto cmd_offset = Pm4::PA_CL_VPORT_ZOFFSET; cmd_offset <= Pm4::PA_CL_VPORT_ZOFFSET_15;
	     cmd_offset += 6) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			cp.GetCtx().SetViewportZOffset((cmd_offset - Pm4::PA_CL_VPORT_ZOFFSET) / 6,
			                               *reinterpret_cast<const float*>(&value));
		};
	}

	for (auto cmd_offset = Pm4::PA_CL_UCP_0_X; cmd_offset <= Pm4::PA_CL_UCP_5_W; cmd_offset++) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			cp.GetCtx().SetUserClipPlane(cmd_offset - Pm4::PA_CL_UCP_0_X, value);
		};
	}

	for (auto cmd_offset = Pm4::PA_SC_VPORT_SCISSOR_0_TL;
	     cmd_offset <= Pm4::PA_SC_VPORT_SCISSOR_15_TL; cmd_offset += 2) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			int left = static_cast<int16_t>(
			    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_VPORT_SCISSOR_0_TL, TL_X)));
			int top = static_cast<int16_t>(
			    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_VPORT_SCISSOR_0_TL, TL_Y)));
			bool window_offset_disable =
			    KYTY_PM4_GET(value, PA_SC_VPORT_SCISSOR_0_TL, WINDOW_OFFSET_DISABLE) != 0;
			cp.GetCtx().SetViewportScissorTL((cmd_offset - Pm4::PA_SC_VPORT_SCISSOR_0_TL) / 2, left,
			                                 top, !window_offset_disable);
		};
	}

	for (auto cmd_offset = Pm4::PA_SC_VPORT_SCISSOR_0_BR;
	     cmd_offset <= Pm4::PA_SC_VPORT_SCISSOR_15_BR; cmd_offset += 2) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			int right = static_cast<int16_t>(
			    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_VPORT_SCISSOR_0_BR, BR_X)));
			int bottom = static_cast<int16_t>(
			    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_VPORT_SCISSOR_0_BR, BR_Y)));
			cp.GetCtx().SetViewportScissorBR((cmd_offset - Pm4::PA_SC_VPORT_SCISSOR_0_BR) / 2,
			                                 right, bottom);
		};
	}

	for (auto cmd_offset = Pm4::PA_SC_VPORT_ZMIN_0; cmd_offset <= Pm4::PA_SC_VPORT_ZMIN_15;
	     cmd_offset += 2) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			cp.GetCtx().SetViewportZMin((cmd_offset - Pm4::PA_SC_VPORT_ZMIN_0) / 2,
			                            *reinterpret_cast<const float*>(&value));
		};
	}

	for (auto cmd_offset = Pm4::PA_SC_VPORT_ZMAX_0; cmd_offset <= Pm4::PA_SC_VPORT_ZMAX_15;
	     cmd_offset += 2) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			cp.GetCtx().SetViewportZMax((cmd_offset - Pm4::PA_SC_VPORT_ZMAX_0) / 2,
			                            *reinterpret_cast<const float*>(&value));
		};
	}

	g_hw_ctx_indirect_func[Pm4::PA_CL_GB_VERT_CLIP_ADJ] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto vp = cp.GetCtx().GetScreenViewport();
		cp.GetCtx().SetGuardBands(vp.guard_band_horz_clip, *reinterpret_cast<const float*>(&value),
		                          vp.guard_band_horz_discard, vp.guard_band_vert_discard);
	};

	g_hw_ctx_indirect_func[Pm4::PA_CL_GB_VERT_DISC_ADJ] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto vp = cp.GetCtx().GetScreenViewport();
		cp.GetCtx().SetGuardBands(vp.guard_band_horz_clip, vp.guard_band_vert_clip,
		                          vp.guard_band_horz_discard,
		                          *reinterpret_cast<const float*>(&value));
	};

	g_hw_ctx_indirect_func[Pm4::PA_CL_GB_HORZ_CLIP_ADJ] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto vp = cp.GetCtx().GetScreenViewport();
		cp.GetCtx().SetGuardBands(*reinterpret_cast<const float*>(&value), vp.guard_band_vert_clip,
		                          vp.guard_band_horz_discard, vp.guard_band_vert_discard);
	};

	g_hw_ctx_indirect_func[Pm4::PA_CL_GB_HORZ_DISC_ADJ] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto vp = cp.GetCtx().GetScreenViewport();
		cp.GetCtx().SetGuardBands(vp.guard_band_horz_clip, vp.guard_band_vert_clip,
		                          *reinterpret_cast<const float*>(&value),
		                          vp.guard_band_vert_discard);
	};

	for (auto cmd_offset = Pm4::CB_BLEND_RED; cmd_offset <= Pm4::CB_BLEND_ALPHA; cmd_offset++) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			auto color = cp.GetCtx().GetBlendColor();
			auto f     = *reinterpret_cast<const float*>(&value);
			switch (cmd_offset) {
				case Pm4::CB_BLEND_RED: color.red = f; break;
				case Pm4::CB_BLEND_GREEN: color.green = f; break;
				case Pm4::CB_BLEND_BLUE: color.blue = f; break;
				case Pm4::CB_BLEND_ALPHA: color.alpha = f; break;
				default: break;
			}
			cp.GetCtx().SetBlendColor(color);
		};
	}
	g_hw_ctx_indirect_func[Pm4::CB_DCC_CONTROL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnoreCbDccControl(value);
	};
	g_hw_ctx_indirect_func[Pm4::DB_COUNT_CONTROL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetDepthMetadataRegister(cp, cmd_offset, value);
	};
	for (auto cmd_offset = Pm4::DB_SRESULTS_COMPARE_STATE0;
	     cmd_offset <= Pm4::DB_SRESULTS_COMPARE_STATE1; cmd_offset++) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			HwCtxSetDepthMetadataRegister(cp, cmd_offset, value);
		};
	}
	g_hw_ctx_indirect_func[Pm4::DB_RENDER_OVERRIDE] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetDepthMetadataRegister(cp, cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::DB_RENDER_OVERRIDE2] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetDepthMetadataRegister(cp, cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::DB_DFSM_CONTROL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetDepthMetadataRegister(cp, cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::DB_RMI_L2_CACHE_CONTROL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetDepthMetadataRegister(cp, cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::CB_RMI_GL2_CACHE_CONTROL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetDepthMetadataRegister(cp, cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::TA_BC_BASE_ADDR] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnoreBorderColorTableAddr(cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::TA_BC_BASE_ADDR_HI] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnoreBorderColorTableAddr(cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SU_POINT_SIZE] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnorePointState(cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SU_POINT_MINMAX] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnorePointState(cmd_offset, value);
	};

	g_hw_ctx_indirect_func[Pm4::SPI_VS_OUT_CONFIG] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetVsOutConfig(value);
	};

	g_hw_ctx_indirect_func[Pm4::SPI_SHADER_POS_FORMAT] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetShaderPosFormat(value);
	};
	g_hw_ctx_indirect_func[Pm4::SPI_SHADER_IDX_FORMAT] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetShaderIdxFormat(value);
	};
	g_hw_ctx_indirect_func[Pm4::SPI_TMPRING_SIZE] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnoreSpiTmpringSize(value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_CL_VS_OUT_CNTL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetClVsOutCntl(value);
	};
	g_hw_ctx_indirect_func[Pm4::GE_NGG_SUBGRP_CNTL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetNggSubgrpCntl(value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_GS_INSTANCE_CNT] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetGsInstanceCnt(value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_GS_ONCHIP_CNTL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetGsOnchipCntl(value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_HOS_MAX_TESS_LEVEL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetHosMaxTessLevel(value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_HOS_MIN_TESS_LEVEL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetHosMinTessLevel(value);
	};

	g_hw_ctx_indirect_func[Pm4::GE_MAX_OUTPUT_PER_SUBGROUP] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetMaxOutputPerSubgroup(value);
	};

	g_hw_ctx_indirect_func[Pm4::VGT_ESGS_RING_ITEMSIZE] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetEsgsRingItemsize(value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_GS_MAX_VERT_OUT] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetGsMaxVertOut(value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_PRIMITIVEID_EN] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetPrimitiveIdEn(value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_REUSE_OFF] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetReuseOff(value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_MULTI_PRIM_IB_RESET_INDX] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetPrimitiveResetIndex(value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_TESS_DISTRIBUTION] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetTessDistribution(value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_SHADER_STAGES_EN] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetShaderStages(value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_LS_HS_CONFIG] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetLsHsConfig(value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_GS_OUT_PRIM_TYPE] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetGsOutPrimType(value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_TF_PARAM] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetTfParam(value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_DRAW_PAYLOAD_CNTL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetDrawPayloadControlValue(cp, value);
	};
	g_hw_ctx_indirect_func[Pm4::VGT_PRIMITIVEID_RESET] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnorePrimitiveIdReset(value);
	};
	g_hw_ctx_indirect_func[Pm4::SPI_SHADER_Z_FORMAT] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetShaderZFormat(value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_CL_OBJPRIM_ID_CNTL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetObjprimIdControlValue(cp, value);
	};

	for (auto cmd_offset = Pm4::PA_SC_CLIPRECT_RULE; cmd_offset < Pm4::PA_SC_CLIPRECT_0_TL + 8u;
	     cmd_offset++) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			HwCtxSetClipRectRegister(cp, cmd_offset, value);
		};
	}

	g_hw_ctx_indirect_func[Pm4::SPI_SHADER_COL_FORMAT] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		for (uint32_t i = 0; i < 8; i++) {
			cp.GetCtx().SetTargetOutputMode(i, (value >> (i * 4)) & 0xFu);
		}
	};

	g_hw_ctx_indirect_func[Pm4::SPI_PS_INPUT_ENA] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetPsInputEna(value);
	};
	g_hw_ctx_indirect_func[Pm4::SPI_PS_INPUT_ADDR] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetPsInputAddr(value);
	};
	g_hw_ctx_indirect_func[Pm4::SPI_PS_IN_CONTROL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetPsInControl(value);
	};
	g_hw_ctx_indirect_func[Pm4::SPI_BARYC_CNTL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetBarycCntl(value);
	};

	g_hw_ctx_indirect_func[Pm4::DB_SHADER_CONTROL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HW::DepthShaderControl db_shader_control {};
		db_shader_control.other_bits = value & 0xFFFF908Eu;
		db_shader_control.conservative_z_export_value =
		    KYTY_PM4_GET(value, DB_SHADER_CONTROL, CONSERVATIVE_Z_EXPORT);
		db_shader_control.shader_z_behavior = KYTY_PM4_GET(value, DB_SHADER_CONTROL, Z_ORDER);
		db_shader_control.shader_kill_enable =
		    KYTY_PM4_GET(value, DB_SHADER_CONTROL, KILL_ENABLE) != 0;
		db_shader_control.shader_z_export_enable =
		    KYTY_PM4_GET(value, DB_SHADER_CONTROL, Z_EXPORT_ENABLE) != 0;
		db_shader_control.shader_mask_export_enable =
		    KYTY_PM4_GET(value, DB_SHADER_CONTROL, MASK_EXPORT_ENABLE) != 0;
		db_shader_control.shader_dual_export_enable =
		    KYTY_PM4_GET(value, DB_SHADER_CONTROL, DUAL_EXPORT_ENABLE) != 0;
		db_shader_control.shader_execute_on_noop =
		    KYTY_PM4_GET(value, DB_SHADER_CONTROL, EXEC_ON_NOOP) != 0;
		db_shader_control.alpha_to_mask_disable =
		    KYTY_PM4_GET(value, DB_SHADER_CONTROL, ALPHA_TO_MASK_DISABLE) != 0;
		cp.GetCtx().SetDepthShaderControl(db_shader_control);
	};

	g_hw_ctx_indirect_func[Pm4::CB_SHADER_MASK] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetShaderMask(value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SC_SHADER_CONTROL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetScShaderControl(value);
	};
	g_hw_ctx_indirect_func[Pm4::CB_TARGET_MASK] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetRenderTargetMask(value);
	};

	g_hw_ctx_indirect_func[Pm4::PA_SC_SCREEN_SCISSOR_TL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		const auto& vp   = cp.GetCtx().GetScreenViewport();
		int         left = static_cast<int16_t>(
		    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_SCREEN_SCISSOR_TL, TL_X)));
		int top = static_cast<int16_t>(
		    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_SCREEN_SCISSOR_TL, TL_Y)));
		cp.GetCtx().SetScreenScissor(left, top, vp.screen_scissor_right, vp.screen_scissor_bottom);
	};

	g_hw_ctx_indirect_func[Pm4::PA_SC_SCREEN_SCISSOR_BR] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		const auto& vp    = cp.GetCtx().GetScreenViewport();
		int         right = static_cast<int16_t>(
		    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_SCREEN_SCISSOR_BR, BR_X)));
		int bottom = static_cast<int16_t>(
		    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_SCREEN_SCISSOR_BR, BR_Y)));
		cp.GetCtx().SetScreenScissor(vp.screen_scissor_left, vp.screen_scissor_top, right, bottom);
	};

	g_hw_ctx_indirect_func[Pm4::PA_SC_GENERIC_SCISSOR_TL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		const auto& vp   = cp.GetCtx().GetScreenViewport();
		int         left = static_cast<int16_t>(
		    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_GENERIC_SCISSOR_TL, TL_X)));
		int top = static_cast<int16_t>(
		    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_GENERIC_SCISSOR_TL, TL_Y)));
		bool window_offset_disable =
		    KYTY_PM4_GET(value, PA_SC_GENERIC_SCISSOR_TL, WINDOW_OFFSET_DISABLE) != 0;
		cp.GetCtx().SetGenericScissor(left, top, vp.generic_scissor_right,
		                              vp.generic_scissor_bottom, !window_offset_disable);
	};

	g_hw_ctx_indirect_func[Pm4::PA_SC_GENERIC_SCISSOR_BR] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		const auto& vp    = cp.GetCtx().GetScreenViewport();
		int         right = static_cast<int16_t>(
		    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_GENERIC_SCISSOR_BR, BR_X)));
		int bottom = static_cast<int16_t>(
		    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_GENERIC_SCISSOR_BR, BR_Y)));
		cp.GetCtx().SetGenericScissor(vp.generic_scissor_left, vp.generic_scissor_top, right,
		                              bottom, vp.generic_scissor_window_offset_enable);
	};

	g_hw_ctx_indirect_func[Pm4::PA_SU_HARDWARE_SCREEN_OFFSET] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		uint32_t x = KYTY_PM4_GET(value, PA_SU_HARDWARE_SCREEN_OFFSET, HW_SCREEN_OFFSET_X);
		uint32_t y = KYTY_PM4_GET(value, PA_SU_HARDWARE_SCREEN_OFFSET, HW_SCREEN_OFFSET_Y);
		cp.GetCtx().SetHardwareScreenOffset(x, y);
	};

	g_hw_ctx_indirect_func[Pm4::PA_SC_WINDOW_OFFSET] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		int offset_x = static_cast<int16_t>(
		    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_WINDOW_OFFSET, WINDOW_X)));
		int offset_y = static_cast<int16_t>(
		    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_WINDOW_OFFSET, WINDOW_Y)));

		cp.GetCtx().SetWindowOffset(offset_x, offset_y);
	};

	g_hw_ctx_indirect_func[Pm4::PA_SC_WINDOW_SCISSOR_TL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		const auto& vp   = cp.GetCtx().GetScreenViewport();
		int         left = static_cast<int16_t>(
		    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_WINDOW_SCISSOR_TL, TL_X)));
		int top = static_cast<int16_t>(
		    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_WINDOW_SCISSOR_TL, TL_Y)));
		bool window_offset_disable =
		    KYTY_PM4_GET(value, PA_SC_WINDOW_SCISSOR_TL, WINDOW_OFFSET_DISABLE) != 0;
		cp.GetCtx().SetWindowScissor(left, top, vp.window_scissor_right, vp.window_scissor_bottom,
		                             !window_offset_disable);
	};

	g_hw_ctx_indirect_func[Pm4::PA_SC_WINDOW_SCISSOR_BR] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		const auto& vp    = cp.GetCtx().GetScreenViewport();
		int         right = static_cast<int16_t>(
		    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_WINDOW_SCISSOR_BR, BR_X)));
		int bottom = static_cast<int16_t>(
		    static_cast<uint16_t>(KYTY_PM4_GET(value, PA_SC_WINDOW_SCISSOR_BR, BR_Y)));
		cp.GetCtx().SetWindowScissor(vp.window_scissor_left, vp.window_scissor_top, right, bottom,
		                             vp.window_scissor_window_offset_enable);
	};

	for (uint32_t slot = 0; slot < 8; slot++) {
		g_hw_ctx_indirect_func[Pm4::CB_BLEND0_CONTROL + slot] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			uint32_t param = cmd_offset - Pm4::CB_BLEND0_CONTROL;
			cp.GetCtx().SetBlendControl(param, DecodeBlendControl(value));
		};
	}

	g_hw_ctx_indirect_func[Pm4::PA_SU_SC_MODE_CNTL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetModeControl(DecodeModeControl(value));
	};

	g_hw_ctx_indirect_func[Pm4::PA_SU_POLY_OFFSET_DB_FMT_CNTL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetPolyOffsetRegister(cp, cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SU_POLY_OFFSET_CLAMP] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetPolyOffsetRegister(cp, cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SU_POLY_OFFSET_FRONT_SCALE] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetPolyOffsetRegister(cp, cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SU_POLY_OFFSET_FRONT_OFFSET] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetPolyOffsetRegister(cp, cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SU_POLY_OFFSET_BACK_SCALE] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetPolyOffsetRegister(cp, cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SU_POLY_OFFSET_BACK_OFFSET] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetPolyOffsetRegister(cp, cmd_offset, value);
	};

	g_hw_ctx_indirect_func[Pm4::DB_Z_INFO] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetDepthZInfo(HW::DepthZInfo::Decode(value));
	};

	g_hw_ctx_indirect_func[Pm4::DB_DEPTH_BOUNDS_MIN] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetDepthBoundsRegister(cp, cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::DB_DEPTH_BOUNDS_MAX] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetDepthBoundsRegister(cp, cmd_offset, value);
	};

	g_hw_ctx_indirect_func[Pm4::DB_STENCIL_INFO] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetDepthStencilInfo(HW::DepthStencilInfo::Decode(value));
	};

	g_hw_ctx_indirect_func[Pm4::DB_Z_READ_BASE] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto base = cp.GetCtx().GetDepthRenderTarget().z_read_base_addr;
		base &= 0xFFFFFF00000000FFull;
		base |= static_cast<uint64_t>(value) << 8u;
		cp.GetCtx().SetDepthZReadBase(base);
	};

	g_hw_ctx_indirect_func[Pm4::DB_Z_READ_BASE_HI] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto base = cp.GetCtx().GetDepthRenderTarget().z_read_base_addr;
		base &= 0xFFFF00FFFFFFFFFFull;
		base |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
		cp.GetCtx().SetDepthZReadBase(base);
	};

	g_hw_ctx_indirect_func[Pm4::DB_STENCIL_READ_BASE] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto base = cp.GetCtx().GetDepthRenderTarget().stencil_read_base_addr;
		base &= 0xFFFFFF00000000FFull;
		base |= static_cast<uint64_t>(value) << 8u;
		cp.GetCtx().SetDepthStencilReadBase(base);
	};

	g_hw_ctx_indirect_func[Pm4::DB_STENCIL_READ_BASE_HI] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto base = cp.GetCtx().GetDepthRenderTarget().stencil_read_base_addr;
		base &= 0xFFFF00FFFFFFFFFFull;
		base |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
		cp.GetCtx().SetDepthStencilReadBase(base);
	};

	g_hw_ctx_indirect_func[Pm4::DB_Z_WRITE_BASE] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto base = cp.GetCtx().GetDepthRenderTarget().z_write_base_addr;
		base &= 0xFFFFFF00000000FFull;
		base |= static_cast<uint64_t>(value) << 8u;
		cp.GetCtx().SetDepthZWriteBase(base);
	};

	g_hw_ctx_indirect_func[Pm4::DB_Z_WRITE_BASE_HI] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto base = cp.GetCtx().GetDepthRenderTarget().z_write_base_addr;
		base &= 0xFFFF00FFFFFFFFFFull;
		base |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
		cp.GetCtx().SetDepthZWriteBase(base);
	};

	g_hw_ctx_indirect_func[Pm4::DB_STENCIL_WRITE_BASE] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto base = cp.GetCtx().GetDepthRenderTarget().stencil_write_base_addr;
		base &= 0xFFFFFF00000000FFull;
		base |= static_cast<uint64_t>(value) << 8u;
		cp.GetCtx().SetDepthStencilWriteBase(base);
	};

	g_hw_ctx_indirect_func[Pm4::DB_STENCIL_WRITE_BASE_HI] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto base = cp.GetCtx().GetDepthRenderTarget().stencil_write_base_addr;
		base &= 0xFFFF00FFFFFFFFFFull;
		base |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
		cp.GetCtx().SetDepthStencilWriteBase(base);
	};

	g_hw_ctx_indirect_func[Pm4::DB_HTILE_DATA_BASE] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto base = cp.GetCtx().GetDepthRenderTarget().htile_data_base_addr;
		base &= 0xFFFFFF00000000FFull;
		base |= static_cast<uint64_t>(value) << 8u;
		cp.GetCtx().SetDepthHTileDataBase(base);
	};

	g_hw_ctx_indirect_func[Pm4::DB_HTILE_DATA_BASE_HI] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto base = cp.GetCtx().GetDepthRenderTarget().htile_data_base_addr;
		base &= 0xFFFF00FFFFFFFFFFull;
		base |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
		cp.GetCtx().SetDepthHTileDataBase(base);
	};

	g_hw_ctx_indirect_func[Pm4::DB_SHADING_RATE_ENCODING] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetDepthShadingRateEncodingRegister(cp, value);
	};

	g_hw_ctx_indirect_func[Pm4::DB_DEPTH_VIEW] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HW::DepthDepthView r;
		r.slice_start           = KYTY_PM4_GET(value, DB_DEPTH_VIEW, SLICE_START) +
		                          (KYTY_PM4_GET(value, DB_DEPTH_VIEW, SLICE_START_HI) << 11u);
		r.slice_max             = KYTY_PM4_GET(value, DB_DEPTH_VIEW, SLICE_MAX) +
		                          (KYTY_PM4_GET(value, DB_DEPTH_VIEW, SLICE_MAX_HI) << 11u);
		r.depth_write_disable   = KYTY_PM4_GET(value, DB_DEPTH_VIEW, Z_READ_ONLY) != 0;
		r.stencil_write_disable = KYTY_PM4_GET(value, DB_DEPTH_VIEW, STENCIL_READ_ONLY) != 0;
		r.current_mip_level     = KYTY_PM4_GET(value, DB_DEPTH_VIEW, MIPID);
		cp.GetCtx().SetDepthDepthView(r);
	};

	g_hw_ctx_indirect_func[Pm4::DB_DEPTH_SIZE_XY] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HW::DepthDepthSizeXY r;
		r.x_max = KYTY_PM4_GET(value, DB_DEPTH_SIZE_XY, X_MAX);
		r.y_max = KYTY_PM4_GET(value, DB_DEPTH_SIZE_XY, Y_MAX);
		r.valid = true;
		cp.GetCtx().SetDepthDepthSizeXY(r);
	};
	g_hw_ctx_indirect_func[Pm4::DB_DEPTH_CLEAR] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetDepthClearValue(*reinterpret_cast<const float*>(&value));
	};
	g_hw_ctx_indirect_func[Pm4::DB_STENCIL_CLEAR] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetStencilClearValue(KYTY_PM4_GET(value, DB_STENCIL_CLEAR, CLEAR));
	};

	g_hw_ctx_indirect_func[Pm4::DB_STENCIL_CONTROL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetStencilControl(DecodeStencilControl(value));
	};

	g_hw_ctx_indirect_func[Pm4::DB_RENDER_CONTROL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetRenderControl(DecodeRenderControl(value));
	};

	g_hw_ctx_indirect_func[Pm4::DB_STENCILREFMASK] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto r              = cp.GetCtx().GetStencilMask();
		r.stencil_testval   = KYTY_PM4_GET(value, DB_STENCILREFMASK, STENCILTESTVAL);
		r.stencil_mask      = KYTY_PM4_GET(value, DB_STENCILREFMASK, STENCILMASK);
		r.stencil_writemask = KYTY_PM4_GET(value, DB_STENCILREFMASK, STENCILWRITEMASK);
		r.stencil_opval     = KYTY_PM4_GET(value, DB_STENCILREFMASK, STENCILOPVAL);
		cp.GetCtx().SetStencilMask(r);
	};

	g_hw_ctx_indirect_func[Pm4::DB_STENCILREFMASK_BF] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto r                 = cp.GetCtx().GetStencilMask();
		r.stencil_testval_bf   = KYTY_PM4_GET(value, DB_STENCILREFMASK_BF, STENCILTESTVAL_BF);
		r.stencil_mask_bf      = KYTY_PM4_GET(value, DB_STENCILREFMASK_BF, STENCILMASK_BF);
		r.stencil_writemask_bf = KYTY_PM4_GET(value, DB_STENCILREFMASK_BF, STENCILWRITEMASK_BF);
		r.stencil_opval_bf     = KYTY_PM4_GET(value, DB_STENCILREFMASK_BF, STENCILOPVAL_BF);
		cp.GetCtx().SetStencilMask(r);
	};

	g_hw_ctx_indirect_func[Pm4::PA_CL_CLIP_CNTL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetClipControl(DecodeClipControl(value));
	};

	g_hw_ctx_indirect_func[Pm4::PA_SU_LINE_CNTL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto line_width = KYTY_PM4_GET(value, PA_SU_LINE_CNTL, WIDTH);
		cp.GetCtx().SetLineWidth(line_width == 8 ? 1.0f : static_cast<float>(line_width) / 8.0f);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SC_FOV_WINDOW_LR] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnoreFovWindow(value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SC_FOV_WINDOW_TB] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnoreFovWindow(value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SC_FSR_ENABLE] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnoreFsrRegister(cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::FSR_RECURSIONS0] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnoreFsrRegister(cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::FSR_RECURSIONS1] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnoreFsrRegister(cmd_offset, value);
	};

	g_hw_ctx_indirect_func[Pm4::PA_CL_VTE_CNTL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetViewportTransformControl(value);
	};

	g_hw_ctx_indirect_func[Pm4::PA_SC_MODE_CNTL_0] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetScanModeControl(DecodeScanModeControl(value));
	};
	g_hw_ctx_indirect_func[Pm4::PA_SC_MODE_CNTL_1] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnoreScanModeControl1(value);
	};

	g_hw_ctx_indirect_func[Pm4::PA_SC_AA_CONFIG] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetAaConfig(ParseAaConfig(value));
	};

	for (auto cmd_offset = Pm4::PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0;
	     cmd_offset < Pm4::PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0 + 16; cmd_offset++) {
		g_hw_ctx_indirect_func[cmd_offset] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
			auto r = cp.GetCtx().GetAaSampleControl();
			r.locations[cmd_offset - Pm4::PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0] = value;
			cp.GetCtx().SetAaSampleControl(r);
		};
	}

	g_hw_ctx_indirect_func[Pm4::PA_SC_CENTROID_PRIORITY_0] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto r              = cp.GetCtx().GetAaSampleControl();
		r.centroid_priority = (r.centroid_priority & 0xffffffff00000000ull) | value;
		cp.GetCtx().SetAaSampleControl(r);
	};

	g_hw_ctx_indirect_func[Pm4::PA_SC_CENTROID_PRIORITY_1] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		auto r = cp.GetCtx().GetAaSampleControl();
		r.centroid_priority =
		    (r.centroid_priority & 0x00000000ffffffffull) | (static_cast<uint64_t>(value) << 32u);
		cp.GetCtx().SetAaSampleControl(r);
	};

	g_hw_ctx_indirect_func[Pm4::PA_SC_AA_MASK_X0Y0_X1Y0] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetAaMaskRegister(cp, cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SC_AA_MASK_X0Y1_X1Y1] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetAaMaskRegister(cp, cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SU_VTX_CNTL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnoreVtxControl(value);
	};
	g_hw_ctx_indirect_func[Pm4::PS_SHADER_SAMPLE_EXCLUSION_MASK] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxSetAaMaskRegister(cp, cmd_offset, value); // not an AA mask register: ignored
	};
	g_hw_ctx_indirect_func[Pm4::PA_SC_BINNER_CNTL_0] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnorePaScExtendedControl(cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SC_BINNER_CNTL_1] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		HwCtxIgnorePaScExtendedControl(cmd_offset, value);
	};
	g_hw_ctx_indirect_func[Pm4::PA_SC_CONSERVATIVE_RASTERIZATION_CNTL] =
	    [](KYTY_HW_CTX_INDIRECT_ARGS) { HwCtxIgnorePaScExtendedControl(cmd_offset, value); };
	g_hw_ctx_indirect_func[Pm4::DB_ALPHA_TO_MASK] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetAlphaToMaskEnable(
		    AlphaToMaskHonoured() && KYTY_PM4_GET(value, DB_ALPHA_TO_MASK, ALPHA_TO_MASK_ENABLE) != 0);
	};
	g_hw_ctx_indirect_func[Pm4::CB_COLOR_CONTROL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetColorControl(DecodeColorControl(value));
	};

	g_hw_ctx_indirect_func[Pm4::DB_DEPTH_CONTROL] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetDepthControl(DecodeDepthControl(value));
	};

	g_hw_ctx_indirect_func[Pm4::DB_EQAA] = [](KYTY_HW_CTX_INDIRECT_ARGS) {
		cp.GetCtx().SetEqaaControl(ParseEqaaControl(value));
	};
}

void GraphicsInitJmpTablesShIndirect() {
	for (auto& func: g_hw_sh_indirect_func) {
		func = nullptr;
	}

	g_hw_sh_indirect_func[Pm4::COMPUTE_PGM_LO] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShSetCsRegister(cp, cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::COMPUTE_PGM_HI] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShSetCsRegister(cp, cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::COMPUTE_PGM_RSRC1] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShSetCsRegister(cp, cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::COMPUTE_PGM_RSRC2] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShSetCsRegister(cp, cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::COMPUTE_START_X] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShSetCsRegister(cp, cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::COMPUTE_START_Y] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShSetCsRegister(cp, cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::COMPUTE_START_Z] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShSetCsRegister(cp, cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::COMPUTE_NUM_THREAD_X] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShSetCsRegister(cp, cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::COMPUTE_NUM_THREAD_Y] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShSetCsRegister(cp, cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::COMPUTE_NUM_THREAD_Z] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShSetCsRegister(cp, cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::COMPUTE_RESOURCE_LIMITS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShSetCsRegister(cp, cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::COMPUTE_TMPRING_SIZE] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShSetCsRegister(cp, cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::COMPUTE_PGM_RSRC3] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShSetCsRegister(cp, cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::COMPUTE_PACE_ID] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShSetCsRegister(cp, cmd_offset, value);
	};

	for (uint32_t slot = 0; slot < 16; slot++) {
		g_hw_sh_indirect_func[Pm4::COMPUTE_USER_DATA_0 + slot] = [](KYTY_HW_SH_INDIRECT_ARGS) {
			auto sgpr = cmd_offset - Pm4::COMPUTE_USER_DATA_0;
			cp.GetShCtx().SetCsUserSgpr(sgpr, value, cp.GetUserDataMarker());
			cp.SetUserDataMarker(HW::UserSgprType::Unknown);
		};
	}
	for (uint32_t slot = 0; slot < 4; slot++) {
		g_hw_sh_indirect_func[Pm4::COMPUTE_USER_ACCUM_0 + slot] = [](KYTY_HW_SH_INDIRECT_ARGS) {
			HwShIgnoreUserAccumulatorRegister(cmd_offset, value);
		};
	}
	for (uint32_t slot = 0; slot < 32; slot++) {
		g_hw_sh_indirect_func[Pm4::SPI_SHADER_USER_DATA_PS_0 + slot] =
		    [](KYTY_HW_SH_INDIRECT_ARGS) {
			    auto sgpr = cmd_offset - Pm4::SPI_SHADER_USER_DATA_PS_0;
			    cp.GetShCtx().SetPsUserSgpr(sgpr, value, cp.GetUserDataMarker());
			    cp.SetUserDataMarker(HW::UserSgprType::Unknown);
		    };
		g_hw_sh_indirect_func[Pm4::SPI_SHADER_USER_DATA_GS_0 + slot] =
		    [](KYTY_HW_SH_INDIRECT_ARGS) {
			    auto sgpr = cmd_offset - Pm4::SPI_SHADER_USER_DATA_GS_0;
			    cp.GetShCtx().SetGsUserSgpr(sgpr, value, cp.GetUserDataMarker());
			    cp.SetUserDataMarker(HW::UserSgprType::Unknown);
		    };
		g_hw_sh_indirect_func[Pm4::SPI_SHADER_USER_DATA_HS_0 + slot] =
		    [](KYTY_HW_SH_INDIRECT_ARGS) {
			    auto sgpr = cmd_offset - Pm4::SPI_SHADER_USER_DATA_HS_0;
			    cp.GetShCtx().SetHsUserSgpr(sgpr, value, cp.GetUserDataMarker());
			    cp.SetUserDataMarker(HW::UserSgprType::Unknown);
		    };
	}
	for (uint32_t slot = 0; slot < 4; slot++) {
		g_hw_sh_indirect_func[Pm4::SPI_SHADER_USER_ACCUM_PS_0 + slot] =
		    [](KYTY_HW_SH_INDIRECT_ARGS) {
			    HwShIgnoreUserAccumulatorRegister(cmd_offset, value);
		    };
		g_hw_sh_indirect_func[Pm4::SPI_SHADER_USER_ACCUM_ESGS_0 + slot] =
		    [](KYTY_HW_SH_INDIRECT_ARGS) {
			    HwShIgnoreUserAccumulatorRegister(cmd_offset, value);
		    };
		g_hw_sh_indirect_func[Pm4::SPI_SHADER_USER_ACCUM_LSHS_0 + slot] =
		    [](KYTY_HW_SH_INDIRECT_ARGS) {
			    HwShIgnoreUserAccumulatorRegister(cmd_offset, value);
		    };
	}
	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PACE_ID_PS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShIgnoreShaderRegister(cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::SPI_GRAPHICS_SHADER_CONTROL_PS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShIgnoreShaderRegister(cmd_offset, value);
	};
	for (uint32_t offset = Pm4::SPI_SHADER_USER_DATA_ADDR_LO_PS;
	     offset <= Pm4::SPI_SHADER_USER_DATA_ADDR_HI_PS; offset++) {
		g_hw_sh_indirect_func[offset] = [](KYTY_HW_SH_INDIRECT_ARGS) {
			cp.GetShCtx().SetPsUserDataAddress(cmd_offset - Pm4::SPI_SHADER_USER_DATA_ADDR_LO_PS,
			                                   value);
		};
	}
	for (uint32_t offset = 4; offset <= 5; offset++) {
		g_hw_sh_indirect_func[offset] = [](KYTY_HW_SH_INDIRECT_ARGS) {
			cp.GetShCtx().SetPsAuxiliaryTableAddress(cmd_offset - 4, value);
		};
	}
	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PACE_ID_GS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShIgnoreShaderRegister(cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_RSRC4_GS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShIgnoreShaderRegister(cmd_offset, value);
	};
	// Toolkit state restoration emits the compiler's GS-front allocation
	// metadata here. Native GS resource registers already carry that allocation.
	g_hw_sh_indirect_func[0x0ca] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShIgnoreShaderRegister(cmd_offset, value);
	};
	// The HS-front allocation word (RSRC1_LS, upstream a7491cc66): the fused HS resource registers
	// carry that allocation.
	g_hw_sh_indirect_func[0x14a] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShIgnoreShaderRegister(cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::SPI_GRAPHICS_SHADER_CONTROL_GS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShIgnoreShaderRegister(cmd_offset, value);
	};
	for (uint32_t offset = Pm4::SPI_SHADER_USER_DATA_ADDR_LO_GS;
	     offset <= Pm4::SPI_SHADER_USER_DATA_ADDR_HI_GS; offset++) {
		g_hw_sh_indirect_func[offset] = [](KYTY_HW_SH_INDIRECT_ARGS) {
			cp.GetShCtx().SetGsUserDataAddress(cmd_offset - Pm4::SPI_SHADER_USER_DATA_ADDR_LO_GS,
			                                   value);
		};
	}
	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_CHKSUM_HS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShIgnoreShaderRegister(cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_RSRC4_HS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShIgnoreShaderRegister(cmd_offset, value);
	};
	g_hw_sh_indirect_func[Pm4::SPI_GRAPHICS_SHADER_CONTROL_HS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HwShIgnoreShaderRegister(cmd_offset, value);
	};
	for (uint32_t offset = Pm4::SPI_SHADER_USER_DATA_ADDR_LO_HS;
	     offset <= Pm4::SPI_SHADER_USER_DATA_ADDR_HI_HS; offset++) {
		g_hw_sh_indirect_func[offset] = [](KYTY_HW_SH_INDIRECT_ARGS) {
			cp.GetShCtx().SetHsUserDataAddress(cmd_offset - Pm4::SPI_SHADER_USER_DATA_ADDR_LO_HS,
			                                   value);
		};
	}
	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_LO_HS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		auto base = cp.GetShCtx().GetVs().hs_regs.data_addr;
		base &= 0xFFFFFF00000000FFull;
		base |= static_cast<uint64_t>(value) << 8u;
		cp.GetShCtx().SetHsShaderBase(base);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_HI_HS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		auto base = cp.GetShCtx().GetVs().hs_regs.data_addr;
		base &= 0xFFFF00FFFFFFFFFFull;
		base |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
		cp.GetShCtx().SetHsShaderBase(base);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_RSRC1_HS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HW::HsShaderResource1 r1;
		r1.vgprs      = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_HS, VGPRS);
		r1.priority   = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_HS, PRIORITY);
		r1.float_mode = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_HS, FLOAT_MODE);
		r1.dx10_clamp = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_HS, DX10_CLAMP) != 0;
		r1.debug_mode = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_HS, DEBUG_MODE) != 0;
		r1.ieee_mode  = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_HS, IEEE_MODE) != 0;
		r1.require_forward_progress =
		    KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_HS, FWD_PROGRESS) != 0;
		r1.threadgroup_configuration = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_HS, WGP_MODE) != 0;
		r1.ls_vgpr_component_count = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_HS, LS_VGPR_COMP_CNT);
		r1.fp16_overflow           = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_HS, FP16_OVFL) != 0;
		cp.GetShCtx().SetHsShaderResource1(r1);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_RSRC2_HS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HW::HsShaderResource2 r2;
		r2.scratch_en   = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_HS, SCRATCH_EN) != 0;
		r2.user_sgpr    = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_HS, USER_SGPR) +
		                  (KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_HS, USER_SGPR_MSB) << 5u);
		r2.lds_size     = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_HS, LDS_SIZE);
		r2.shared_vgprs = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_HS, SHARED_VGPR_CNT);
		cp.GetShCtx().SetHsShaderResource2(r2);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_LO_LS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		auto base = cp.GetShCtx().GetVs().ls_regs.data_addr;
		base &= 0xFFFFFF00000000FFull;
		base |= static_cast<uint64_t>(value) << 8u;
		cp.GetShCtx().SetLsShaderBase(base);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_HI_LS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		auto base = cp.GetShCtx().GetVs().ls_regs.data_addr;
		base &= 0xFFFF00FFFFFFFFFFull;
		base |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
		cp.GetShCtx().SetLsShaderBase(base);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_LO_ES] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		auto base = cp.GetShCtx().GetVs().es_regs.data_addr;
		base &= 0xFFFFFF00000000FFull;
		base |= static_cast<uint64_t>(value) << 8u;
		cp.GetShCtx().SetEsShaderBase(base);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_HI_ES] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		auto base = cp.GetShCtx().GetVs().es_regs.data_addr;
		base &= 0xFFFF00FFFFFFFFFFull;
		base |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
		cp.GetShCtx().SetEsShaderBase(base);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_LO_GS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		auto base = cp.GetShCtx().GetVs().gs_regs.data_addr;
		base &= 0xFFFFFF00000000FFull;
		base |= static_cast<uint64_t>(value) << 8u;
		cp.GetShCtx().SetGsShaderBase(base);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_HI_GS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		auto base = cp.GetShCtx().GetVs().gs_regs.data_addr;
		base &= 0xFFFF00FFFFFFFFFFull;
		base |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
		cp.GetShCtx().SetGsShaderBase(base);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_RSRC1_GS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HW::GsShaderResource1 r1;
		r1.vgprs           = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_GS, VGPRS);
		r1.priority        = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_GS, PRIORITY);
		r1.float_mode      = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_GS, FLOAT_MODE);
		r1.dx10_clamp      = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_GS, DX10_CLAMP) != 0;
		r1.debug_mode      = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_GS, DEBUG_MODE) != 0;
		r1.ieee_mode       = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_GS, IEEE_MODE) != 0;
		r1.cu_group_enable = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_GS, CU_GROUP_ENABLE) != 0;
		r1.require_forward_progress =
		    KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_GS, FWD_PROGRESS) != 0;
		r1.threadgroup_configuration = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_GS, WGP_MODE) != 0;
		r1.gs_vgpr_component_count = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_GS, GS_VGPR_COMP_CNT);
		r1.fp16_overflow           = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_GS, FP16_OVFL) != 0;
		cp.GetShCtx().SetGsShaderResource1(r1);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_RSRC2_GS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HW::GsShaderResource2 r2;
		r2.scratch_en = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_GS, SCRATCH_EN) != 0;
		r2.user_sgpr  = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_GS, USER_SGPR) +
		                (KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_GS, USER_SGPR_MSB) << 5u);
		r2.es_vgpr_component_count = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_GS, ES_VGPR_COMP_CNT);
		r2.offchip_lds             = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_GS, OC_LDS_EN) != 0;
		r2.lds_size                = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_GS, LDS_SIZE);
		r2.shared_vgprs            = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_GS, SHARED_VGPR_CNT);
		cp.GetShCtx().SetGsShaderResource2(r2);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_LO_PS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		auto base = cp.GetShCtx().GetPs().ps_regs.data_addr;
		base &= 0xFFFFFF00000000FFull;
		base |= static_cast<uint64_t>(value) << 8u;
		cp.GetShCtx().SetPsShaderBase(base);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_HI_PS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		auto base = cp.GetShCtx().GetPs().ps_regs.data_addr;
		base &= 0xFFFF00FFFFFFFFFFull;
		base |= (static_cast<uint64_t>(value) & 0xffu) << 40u;
		cp.GetShCtx().SetPsShaderBase(base);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_RSRC1_PS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HW::PsShaderResource1 r1;
		r1.vgprs            = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_PS, VGPRS);
		r1.priority         = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_PS, PRIORITY);
		r1.float_mode       = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_PS, FLOAT_MODE);
		r1.dx10_clamp       = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_PS, DX10_CLAMP) != 0;
		r1.debug_mode       = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_PS, DEBUG_MODE) != 0;
		r1.ieee_mode        = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_PS, IEEE_MODE) != 0;
		r1.cu_group_disable = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_PS, CU_GROUP_DISABLE) != 0;
		r1.require_forward_progress =
		    KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_PS, FWD_PROGRESS) != 0;
		r1.fp16_overflow = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC1_PS, FP16_OVFL) != 0;
		cp.GetShCtx().SetPsShaderResource1(r1);
	};

	g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_RSRC2_PS] = [](KYTY_HW_SH_INDIRECT_ARGS) {
		HW::PsShaderResource2 r2;
		r2.scratch_en     = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_PS, SCRATCH_EN);
		r2.user_sgpr      = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_PS, USER_SGPR) +
		                    (KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_PS, USER_SGPR_MSB) << 5u);
		r2.wave_cnt_en    = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_PS, WAVE_CNT_EN);
		r2.extra_lds_size = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_PS, EXTRA_LDS_SIZE);
		r2.raster_ordered_shading =
		    KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_PS, RASTER_ORDERED_SHADING);
		r2.shared_vgprs = KYTY_PM4_GET(value, SPI_SHADER_PGM_RSRC2_PS, SHARED_VGPR_CNT);
		cp.GetShCtx().SetPsShaderResource2(r2);
	};
}

void GraphicsInitJmpTablesUcIndirect() {
	for (auto& func: g_hw_uc_indirect_func) {
		func = nullptr;
	}
	for (uint32_t i = 0; i < 4; ++i) {
		g_hw_uc_indirect_func[Pm4::FSR_CONTROL_POINTS_LEFT_X + i] = [](KYTY_HW_UC_INDIRECT_ARGS) {
			cp.GetUcfg().SetFsrControlPoint(0, cmd_offset - Pm4::FSR_CONTROL_POINTS_LEFT_X, value);
		};
		g_hw_uc_indirect_func[Pm4::FSR_CONTROL_POINTS_LEFT_Y + i] = [](KYTY_HW_UC_INDIRECT_ARGS) {
			cp.GetUcfg().SetFsrControlPoint(1, cmd_offset - Pm4::FSR_CONTROL_POINTS_LEFT_Y, value);
		};
	}
	for (uint32_t i = 0; i < 2; ++i) {
		g_hw_uc_indirect_func[Pm4::FSR_ALPHA_LEFT_X + i] = [](KYTY_HW_UC_INDIRECT_ARGS) {
			cp.GetUcfg().SetFsrAlpha(0, cmd_offset - Pm4::FSR_ALPHA_LEFT_X, value);
		};
		g_hw_uc_indirect_func[Pm4::FSR_ALPHA_LEFT_Y + i] = [](KYTY_HW_UC_INDIRECT_ARGS) {
			cp.GetUcfg().SetFsrAlpha(1, cmd_offset - Pm4::FSR_ALPHA_LEFT_Y, value);
		};
		g_hw_uc_indirect_func[Pm4::FSR_WINDOW_LEFT + i] = [](KYTY_HW_UC_INDIRECT_ARGS) {
			cp.GetUcfg().SetFsrWindow(cmd_offset - Pm4::FSR_WINDOW_LEFT, value);
		};
	}

	g_hw_uc_indirect_func[Pm4::GE_CNTL] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		HW::GeControl r;
		r.primitive_group_size = KYTY_PM4_GET(value, GE_CNTL, PRIM_GRP_SIZE);
		r.vertex_group_size    = KYTY_PM4_GET(value, GE_CNTL, VERT_GRP_SIZE);
		cp.GetUcfg().SetGeControl(r);
	};
	g_hw_uc_indirect_func[Pm4::UC_PARAMETER_OVERSUBSCRIPTION] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		(void)cp;
		(void)cmd_offset;
		(void)value;
	};
	g_hw_uc_indirect_func[Pm4::GE_USER_VGPR_EN] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		HW::GeUserVgprEn r;
		r.vgpr1 = KYTY_PM4_GET(value, GE_USER_VGPR_EN, EN_USER_VGPR1) != 0;
		r.vgpr2 = KYTY_PM4_GET(value, GE_USER_VGPR_EN, EN_USER_VGPR2) != 0;
		r.vgpr3 = KYTY_PM4_GET(value, GE_USER_VGPR_EN, EN_USER_VGPR3) != 0;
		cp.GetUcfg().SetGeUserVgprEn(r);
	};

	g_hw_uc_indirect_func[Pm4::VGT_PRIMITIVE_TYPE] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		uint32_t prim_type = KYTY_PM4_GET(value, VGT_PRIMITIVE_TYPE, PRIM_TYPE);
		cp.GetUcfg().SetPrimitiveType(static_cast<Prospero::PrimitiveType>(prim_type));
	};
	g_hw_uc_indirect_func[Pm4::VGT_INDEX_TYPE] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		cp.SetIndexType(value & 0x3u);
	};
	g_hw_uc_indirect_func[Pm4::VGT_OBJECT_ID] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		cp.GetUcfg().SetObjectId(value);
	};
	g_hw_uc_indirect_func[Pm4::TEXTURE_GRADIENT_FACTORS] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		HwUcIgnoreTextureGradientFactors(value);
	};
	g_hw_uc_indirect_func[Pm4::TEXTURE_GRADIENT_CONTROL] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		HwUcIgnoreTextureGradientFactors(value);
	};
	g_hw_uc_indirect_func[Pm4::IA_MULTI_VGT_PARAM] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		HwUcIgnoreIaMultiVgtParam(value);
	};
	g_hw_uc_indirect_func[Pm4::GE_MULTI_PRIM_IB_RESET_EN] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		cp.GetUcfg().SetPrimitiveResetControl(value);
	};
	g_hw_uc_indirect_func[Pm4::TA_CS_BC_BASE_ADDR] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		HwUcIgnoreBorderColorTableAddr(cmd_offset, value);
	};
	g_hw_uc_indirect_func[Pm4::TA_CS_BC_BASE_ADDR_HI] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		HwUcIgnoreBorderColorTableAddr(cmd_offset, value);
	};

	g_hw_uc_indirect_func[Pm4::GE_INDX_OFFSET] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		cp.GetUcfg().SetIndexOffset(value);
	};
	g_hw_uc_indirect_func[Pm4::GDS_OA_CNTL] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		HwUcSetGdsOaRegister(cp, cmd_offset, value);
	};
	g_hw_uc_indirect_func[Pm4::GDS_OA_COUNTER] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		HwUcSetGdsOaRegister(cp, cmd_offset, value);
	};
	g_hw_uc_indirect_func[Pm4::GDS_OA_ADDRESS] = [](KYTY_HW_UC_INDIRECT_ARGS) {
		HwUcSetGdsOaRegister(cp, cmd_offset, value);
	};

	// Ignored (upstream 5b9749d95 dropped the warning).
	g_hw_uc_indirect_func[Pm4::GE_STEREO_CNTL] = [](CommandProcessor&, uint32_t, uint32_t) {};
}

} // namespace Libs::Graphics
