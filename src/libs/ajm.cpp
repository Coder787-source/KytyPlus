#include "common/assert.h"
#include "common/common.h"
#include "common/logging/log.h"
#include "libs/ajm/aac_decoder.h"
#include "libs/ajm/atrac9_decoder.h"
#include "libs/ajm/decoder.h"
#include "libs/ajm/mp3_decoder.h"
#include "libs/ajm/opus_decoder.h"
#include "libs/ajm/resampler.h"
#include "libs/audio.h"
#include "libs/errno.h"
#include "libs/libs.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace Libs::Audio::Ajm {

LIB_NAME("Ajm", "Ajm");

struct AjmBatchInfo {
	void*       buffer;
	size_t      offset;
	size_t      size;
	void*       last_good_job;
	const void* last_good_job_ra;
};

struct AjmBatchError {
	int         error_code;
	const void* job_addr;
	uint32_t    cmd_offset;
	const void* job_ra;
};

struct AjmBuffer {
	void*  address;
	size_t size;
};

struct AjmSidebandResult {
	int32_t result;
	int32_t internal_result;
};

struct AjmSidebandStream {
	int32_t  size_consumed;
	int32_t  size_produced;
	uint64_t total_decoded_samples;
};

struct AjmSidebandMFrame {
	uint32_t num_frames;
	uint32_t reserved;
};

struct AjmGetStatisticsResult {
	AjmSidebandResult result;
	float             engine_usage_batch;
	float             engine_usage_interval[3];
	uint32_t          memory[6];
};

enum class AjmCodec : uint32_t {
	DecMp3           = 0,
	DecAt9           = 1,
	DecM4aac         = 2,
	DecUnknownNewABI = 14,
	DecOpus          = 24,
};

constexpr int32_t AJM_ERROR_INVALID_CONTEXT     = static_cast<int32_t>(0x80930002u);
constexpr int32_t AJM_ERROR_INVALID_PARAMETER   = static_cast<int32_t>(0x80930005u);
constexpr int32_t AJM_ERROR_CODEC_NOT_SUPPORTED = static_cast<int32_t>(0x80930008u);
constexpr int32_t AJM_ERROR_JOB_CREATION        = static_cast<int32_t>(0x80930012u);
constexpr size_t  AJM_JOB_CONTROL_SIZE          = 48;
constexpr size_t  AJM_JOB_RUN_SIZE              = 64;
constexpr size_t  AJM_JOB_GET_STATISTICS_SIZE =
    sizeof(uint32_t) + sizeof(float) * 3 + 8 + AJM_JOB_RUN_SIZE;
constexpr size_t AJM_JOB_SET_RESAMPLE_PARAMETERS_SIZE =
    sizeof(float) * 2 + sizeof(uint32_t) + 12 + AJM_JOB_CONTROL_SIZE;
constexpr size_t   AJM_SIDEBAND_RESULT_SIZE           = sizeof(AjmSidebandResult);
constexpr size_t   AJM_SIDEBAND_STREAM_SIZE           = sizeof(AjmSidebandStream);
constexpr size_t   AJM_SIDEBAND_MFRAME_SIZE           = sizeof(AjmSidebandMFrame);
constexpr size_t   AJM_SIDEBAND_FORMAT_SIZE           = sizeof(AjmSidebandFormat);
constexpr size_t   AJM_SIDEBAND_GAPLESS_SIZE          = sizeof(AjmSidebandGaplessDecode);
constexpr size_t   AJM_SIDEBAND_RESAMPLE_INFO_SIZE    = sizeof(AjmSidebandResampleInfo);
constexpr uint64_t AJM_FLAG_RUN_GET_CODEC_INFO        = 1ull << 11u;
constexpr uint64_t AJM_FLAG_RUN_MULTIPLE_FRAMES       = 1ull << 12u;
constexpr uint64_t AJM_FLAG_CONTROL_RESET             = 1ull << 13u;
constexpr uint64_t AJM_FLAG_CONTROL_INITIALIZE        = 1ull << 14u;
constexpr uint64_t AJM_FLAG_CONTROL_RESAMPLE          = 1ull << 15u;
constexpr uint64_t AJM_FLAG_CONTROL_RESAMPLE_EX       = 1ull << 16u;
constexpr uint64_t AJM_FLAG_SIDEBAND_RESAMPLE_INFO    = 1ull << 44u;
constexpr uint64_t AJM_FLAG_SIDEBAND_GAPLESS          = 1ull << 45u;
constexpr uint64_t AJM_FLAG_SIDEBAND_FORMAT           = 1ull << 46u;
constexpr uint64_t AJM_FLAG_SIDEBAND_STREAM           = 1ull << 47u;
constexpr uint64_t AJM_INSTANCE_FLAG_FORMAT_OFFSET    = 7u;
constexpr uint64_t AJM_INSTANCE_FLAG_FORMAT_MASK      = 0x7u;
constexpr uint64_t AJM_INSTANCE_FLAG_MAX_CHANNEL_MASK = 0x7fu;

static std::atomic_uint32_t g_ajm_next_instance {1};
static std::atomic_uint32_t g_ajm_next_batch {1};

// Jobs run when their batch starts (sceAjmBatchStart), as on the console, not when they are added: a game may add a
// decode job before the input it names is filled (a streamed file read that completes before the batch starts) -
// decoded at once, that input was silence or stale data. KYTY_AJM_DEFER=1 turns it on (default off in this line, on in the Insomniac title
// presets); unset or 0 runs them as they are added (as before).
static bool AjmDeferJobs() {
	static const bool defer = [] {
		const char* value = std::getenv("KYTY_AJM_DEFER");
		return value != nullptr && *value != '\0' && *value != '0';
	}();
	return defer;
}
static std::mutex                                                        g_ajm_deferred_mutex;
static std::unordered_map<const void*, std::vector<std::function<void()>>> g_ajm_deferred;

static uint32_t AjmGetFlagChannelCount(uint64_t flags) {
	return static_cast<uint32_t>(flags & AJM_INSTANCE_FLAG_MAX_CHANNEL_MASK);
}

static AjmSampleEncoding AjmGetFlagSampleEncoding(uint64_t flags) {
	const auto encoding = static_cast<uint32_t>((flags >> AJM_INSTANCE_FLAG_FORMAT_OFFSET) &
	                                            AJM_INSTANCE_FLAG_FORMAT_MASK);
	switch (encoding) {
		case static_cast<uint32_t>(AjmSampleEncoding::S16): return AjmSampleEncoding::S16;
		case static_cast<uint32_t>(AjmSampleEncoding::S32): return AjmSampleEncoding::S32;
		case static_cast<uint32_t>(AjmSampleEncoding::Float): return AjmSampleEncoding::Float;
		default: EXIT("unsupported AJM PCM sample encoding %u\n", encoding);
	}
	return AjmSampleEncoding::S16;
}

static const char* AjmCodecName(uint32_t codec) {
	switch (codec) {
		case static_cast<uint32_t>(AjmCodec::DecMp3): return "MP3 decoder";
		case static_cast<uint32_t>(AjmCodec::DecAt9): return "ATRAC9 decoder";
		case static_cast<uint32_t>(AjmCodec::DecM4aac): return "MPEG4-AAC decoder";
		case 3: return "CELP8 decoder";
		case 4: return "CELP8 encoder";
		case 12: return "CELP16 decoder";
		case 13: return "CELP16 encoder";
		case 22: return "HE-VAG decoder";
		case 23: return "LPCM decoder";
		case static_cast<uint32_t>(AjmCodec::DecOpus): return "Opus decoder";
		default: return "unknown";
	}
}

static_assert(sizeof(AjmDecAt9ConfigDataInfo) == 20);

int KYTY_SYSV_ABI AjmDecAt9ParseConfigData(const void*              config_data,
                                           AjmDecAt9ConfigDataInfo* config_info) {
	PRINT_NAME();
	if (config_data == nullptr || config_info == nullptr) {
		return AJM_ERROR_INVALID_PARAMETER;
	}

	Atrac9CodecInfo codec_info {};
	if (!AjmAt9GetCodecInfo(static_cast<const uint8_t*>(config_data), codec_info)) {
		return AJM_ERROR_INVALID_PARAMETER;
	}

	config_info->channels                  = static_cast<uint32_t>(codec_info.channels);
	config_info->sample_rate               = static_cast<uint32_t>(codec_info.samplingRate);
	config_info->frame_samples_per_channel = static_cast<uint32_t>(codec_info.frameSamples);
	config_info->superframe_samples_per_channel =
	    static_cast<uint32_t>(codec_info.frameSamples) *
	    static_cast<uint32_t>(codec_info.framesInSuperframe);
	config_info->superframe_size = static_cast<uint32_t>(codec_info.superframeSize);
	return OK;
}

struct AjmInstanceState {
	uint32_t                    context = 0;
	uint32_t                    codec   = 0;
	uint64_t                    flags   = 0;
	AjmGaplessState             gapless;
	std::unique_ptr<AjmDecoder> decoder;
	AjmResampler                resampler;
};

static std::mutex                                     g_ajm_instances_mutex;
static std::unordered_map<uint32_t, AjmInstanceState> g_ajm_instances;

static bool AjmCodecIsSupported(uint32_t codec) {
	return codec == static_cast<uint32_t>(AjmCodec::DecMp3) ||
	       codec == static_cast<uint32_t>(AjmCodec::DecAt9) ||
	       codec == static_cast<uint32_t>(AjmCodec::DecM4aac) ||
	       codec == static_cast<uint32_t>(AjmCodec::DecOpus) ||
	       codec == static_cast<uint32_t>(AjmCodec::DecUnknownNewABI);
}

static bool AjmLogCodecSupport(uint32_t codec) {
	const auto supported = AjmCodecIsSupported(codec);
	if (supported) {
		static std::atomic_bool logged {false};
		if (!logged.exchange(true, std::memory_order_relaxed)) {
			std::printf("AJM codec=%u, name=%s\n", codec, AjmCodecName(codec));
		}
	} else {
		std::printf("AJM codec=%u, name=%s\n", codec, AjmCodecName(codec));
		std::printf("AJM unsupported codec=%u (%s)\n", codec, AjmCodecName(codec));
	}
	return supported;
}

static std::unique_ptr<AjmDecoder> AjmCreateDecoder(uint32_t codec, uint64_t flags) {
	if (!AjmCodecIsSupported(codec)) {
		return {};
	}

	auto channels = AjmGetFlagChannelCount(flags);
	if (channels == 0) {
		channels = 2;
	}

	const auto encoding = AjmGetFlagSampleEncoding(flags);
	switch (codec) {
		case static_cast<uint32_t>(AjmCodec::DecMp3):
			return std::make_unique<AjmMp3Decoder>(channels, 48000, encoding, flags);
		case static_cast<uint32_t>(AjmCodec::DecAt9):
			return std::make_unique<AjmAt9Decoder>(channels, 48000, encoding, flags);
		case static_cast<uint32_t>(AjmCodec::DecM4aac):
			return std::make_unique<AjmAacDecoder>(channels, 48000, encoding, flags);
		case static_cast<uint32_t>(AjmCodec::DecOpus):
			return std::make_unique<AjmOpusDecoder>(channels, encoding);
		default: break;
	}

	return {};
}

static AjmInstanceState* AjmFindInstanceLocked(uint32_t instance) {
	const auto it = g_ajm_instances.find(instance);
	if (it == g_ajm_instances.end()) {
		return nullptr;
	}
	return &it->second;
}

static uint8_t* AjmReserveJob(AjmBatchInfo* info, size_t job_size) {
	EXIT_NOT_IMPLEMENTED(info == nullptr);

	if (info->buffer == nullptr || info->offset > info->size || job_size > info->size - info->offset) {
		return nullptr;
	}

	auto* job              = static_cast<uint8_t*>(info->buffer) + info->offset;
	info->last_good_job    = job;
	info->last_good_job_ra = nullptr;
	info->offset += job_size;

	std::memset(job, 0, job_size);

	return job;
}

static int AjmAppendJob(AjmBatchInfo* info, size_t job_size, const char* name) {
	auto* job = AjmReserveJob(info, job_size);
	if (job == nullptr) {
		LOGF("\t %s: not enough batch space, offset=0x%016" PRIx64 ", size=0x%016" PRIx64
		     ", job=0x%016" PRIx64 "\n",
		     name, static_cast<uint64_t>(info->offset), static_cast<uint64_t>(info->size),
		     static_cast<uint64_t>(job_size));
		return AJM_ERROR_JOB_CREATION;
	}

	return OK;
}

// Decode jobs may run millions of times. Keep first occurrences and periodic samples;
// full tracing is explicitly opt-in so file diagnostics cannot dominate the emulation.
static void AjmLogDecodeResult(const char* name, uint32_t instance, const AjmDecodeResult& result,
                               size_t input, size_t output) {
	static const bool full = [] { const auto* value = std::getenv("KYTY_AJM_FULL_TRACE"); return value != nullptr && std::strcmp(value, "1") == 0; }();
	thread_local uint64_t count = 0;
	thread_local uint32_t seen_results = 0;
	const auto bits = static_cast<uint32_t>(result.result);
	const bool new_error = (bits & ~seen_results) != 0;
	seen_results |= bits;
	++count;
	if (!full && !new_error && count > 32 && (count & 4095u) != 0) return;
	LOGF("\t %s instance = 0x%08" PRIx32 ", result = 0x%08" PRIx32 ", input = %zu, output = %zu\n", name,
	     instance, static_cast<uint32_t>(result.result), input, output);
}

// A job of the batch: its space taken now, its work run when the batch starts (AjmDeferJobs), or now.
static int AjmQueueJob(AjmBatchInfo* info, size_t job_size, const char* name, std::function<void()> work) {
	if (const int result = AjmAppendJob(info, job_size, name); result != OK) return result;
	if (!AjmDeferJobs()) {
		work();
		return OK;
	}
	std::scoped_lock lock(g_ajm_deferred_mutex);
	g_ajm_deferred[info->buffer].push_back(std::move(work));
	return OK;
}

static int32_t AjmClampInt32(size_t value) {
	return static_cast<int32_t>(
	    std::min<size_t>(value, static_cast<size_t>(std::numeric_limits<int32_t>::max())));
}

static void AjmWriteResult(void* result, size_t size, const AjmDecodeResult& decode_result = {}) {
	if (result == nullptr || size == 0) {
		return;
	}

	std::memset(result, 0, size);

	if (size >= AJM_SIDEBAND_RESULT_SIZE) {
		auto* sideband            = static_cast<AjmSidebandResult*>(result);
		sideband->result          = decode_result.result;
		sideband->internal_result = decode_result.internal_result;
	}
}

static void AjmWriteStreamResult(void* result, size_t result_size,
                                 const AjmDecodeResult& decode_result, bool multiple_frames) {
	if (result == nullptr) {
		return;
	}

	AjmWriteResult(result, result_size, decode_result);

	if (result_size >= AJM_SIDEBAND_RESULT_SIZE + AJM_SIDEBAND_STREAM_SIZE) {
		auto* stream          = reinterpret_cast<AjmSidebandStream*>(static_cast<uint8_t*>(result) +
		                                                             AJM_SIDEBAND_RESULT_SIZE);
		stream->size_consumed = AjmClampInt32(decode_result.input_consumed);
		stream->size_produced = AjmClampInt32(decode_result.output_written);
		stream->total_decoded_samples = decode_result.total_decoded_samples;
	}

	if (multiple_frames && result_size >= AJM_SIDEBAND_RESULT_SIZE + AJM_SIDEBAND_STREAM_SIZE +
	                                          AJM_SIDEBAND_MFRAME_SIZE) {
		auto* mframe = reinterpret_cast<AjmSidebandMFrame*>(
		    static_cast<uint8_t*>(result) + AJM_SIDEBAND_RESULT_SIZE + AJM_SIDEBAND_STREAM_SIZE);
		mframe->num_frames = decode_result.frames;
	}
}

static void AjmWriteFormat(void* result, size_t result_size, const AjmSidebandFormat& format,
                           const AjmDecodeResult& decode_result = {}) {
	if (result == nullptr || result_size < AJM_SIDEBAND_RESULT_SIZE + AJM_SIDEBAND_FORMAT_SIZE) {
		AjmWriteResult(result, result_size, decode_result);
		return;
	}

	AjmWriteResult(result, result_size, decode_result);

	auto* format_output = reinterpret_cast<AjmSidebandFormat*>(static_cast<uint8_t*>(result) +
	                                                           AJM_SIDEBAND_RESULT_SIZE);
	*format_output      = format;
}

static void AjmWriteCodecInfo(AjmDecoder* decoder, void* result, size_t result_size,
                              const AjmDecodeResult& decode_result) {
	if (decoder == nullptr || result == nullptr || result_size <= AJM_SIDEBAND_RESULT_SIZE) {
		return;
	}
	decoder->WriteCodecInfo(static_cast<uint8_t*>(result) + AJM_SIDEBAND_RESULT_SIZE,
	                        result_size - AJM_SIDEBAND_RESULT_SIZE, decode_result);
}

static void AjmWriteSideband(uint64_t flags, void* sideband_output, size_t sideband_output_size,
                             AjmDecoder* decoder, const AjmGaplessState* gapless,
                             const AjmDecodeResult& decode_result) {
	if (sideband_output == nullptr || sideband_output_size == 0) {
		return;
	}

	AjmWriteResult(sideband_output, sideband_output_size, decode_result);

	size_t offset = AJM_SIDEBAND_RESULT_SIZE;

	if ((flags & AJM_FLAG_RUN_GET_CODEC_INFO) != 0 && decoder != nullptr) {
		const auto codec_info_size = decoder->CodecInfoSize();
		if (offset + codec_info_size <= sideband_output_size) {
			decoder->WriteCodecInfo(static_cast<uint8_t*>(sideband_output) + offset,
			                        sideband_output_size - offset, decode_result);
			offset += codec_info_size;
		}
	}

	if ((flags & AJM_FLAG_SIDEBAND_RESAMPLE_INFO) != 0 &&
	    offset + AJM_SIDEBAND_RESAMPLE_INFO_SIZE <= sideband_output_size) {
		auto* info = reinterpret_cast<AjmSidebandResampleInfo*>(
		    static_cast<uint8_t*>(sideband_output) + offset);
		*info = decode_result.resample_info;
		offset += AJM_SIDEBAND_RESAMPLE_INFO_SIZE;
	}

	if ((flags & AJM_FLAG_SIDEBAND_GAPLESS) != 0 &&
	    offset + AJM_SIDEBAND_GAPLESS_SIZE <= sideband_output_size) {
		auto* gapless_output = reinterpret_cast<AjmSidebandGaplessDecode*>(
		    static_cast<uint8_t*>(sideband_output) + offset);
		if (gapless != nullptr) {
			*gapless_output = gapless->current;
		}
		offset += AJM_SIDEBAND_GAPLESS_SIZE;
	}

	if ((flags & AJM_FLAG_SIDEBAND_FORMAT) != 0 &&
	    offset + AJM_SIDEBAND_FORMAT_SIZE <= sideband_output_size) {
		auto* format =
		    reinterpret_cast<AjmSidebandFormat*>(static_cast<uint8_t*>(sideband_output) + offset);
		*format = decode_result.format;
		offset += AJM_SIDEBAND_FORMAT_SIZE;
	}

	if ((flags & AJM_FLAG_SIDEBAND_STREAM) != 0 &&
	    offset + AJM_SIDEBAND_STREAM_SIZE <= sideband_output_size) {
		auto* stream =
		    reinterpret_cast<AjmSidebandStream*>(static_cast<uint8_t*>(sideband_output) + offset);
		stream->size_consumed         = AjmClampInt32(decode_result.input_consumed);
		stream->size_produced         = AjmClampInt32(decode_result.output_written);
		stream->total_decoded_samples = decode_result.total_decoded_samples;
		offset += AJM_SIDEBAND_STREAM_SIZE;
	}

	if ((flags & AJM_FLAG_RUN_MULTIPLE_FRAMES) != 0 &&
	    offset + AJM_SIDEBAND_MFRAME_SIZE <= sideband_output_size) {
		auto* mframe =
		    reinterpret_cast<AjmSidebandMFrame*>(static_cast<uint8_t*>(sideband_output) + offset);
		mframe->num_frames = decode_result.frames;
	}
}

static bool AjmCodecIsValid(uint32_t codec) {
	switch (codec) {
		case static_cast<uint32_t>(AjmCodec::DecMp3):
		case static_cast<uint32_t>(AjmCodec::DecAt9):
		case static_cast<uint32_t>(AjmCodec::DecM4aac):
		case 3:
		case 4:
		case 12:
		case 13:
		case static_cast<uint32_t>(AjmCodec::DecUnknownNewABI):
		case 22:
		case 23:
		case static_cast<uint32_t>(AjmCodec::DecOpus): return true;
		default: return false;
	}
}

static AjmDecodeResult AjmDecodeInstanceLocked(uint32_t instance, const void* input, size_t input_size,
                                               void* output, size_t output_size, bool multiple_frames) {
	auto*            state = AjmFindInstanceLocked(instance);
	if (state == nullptr || state->decoder == nullptr) {
		AjmDecodeResult result {};
		result.result = AJM_RESULT_INVALID_PARAMETER;
		return result;
	}

	// The resampler requires one complete decoded packet per decoder call.
	if (state->codec == static_cast<uint32_t>(AjmCodec::DecOpus) &&
	    (state->flags & AJM_INSTANCE_FLAG_RESAMPLE) != 0) {
		return state->resampler.Decode(*state->decoder, state->flags, input, input_size, output,
		                               output_size, multiple_frames, &state->gapless);
	}
	return state->decoder->Decode(input, input_size, output, output_size, multiple_frames,
	                              &state->gapless);
}

static AjmDecodeResult AjmDecodeInstance(uint32_t instance, const void* input, size_t input_size,
                                         void* output, size_t output_size, bool multiple_frames) {
	std::scoped_lock lock(g_ajm_instances_mutex);
	return AjmDecodeInstanceLocked(instance, input, input_size, output, output_size, multiple_frames);
}

static AjmDecodeResult AjmDecodeSplitInstanceLocked(uint32_t instance, const AjmBuffer* input_buffers,
                                              size_t           input_buffers_num,
                                              const AjmBuffer* output_buffers,
                                              size_t output_buffers_num, bool multiple_frames) {
	size_t input_size  = 0;
	size_t output_size = 0;
	for (size_t i = 0; i < input_buffers_num && input_buffers != nullptr; i++) {
		if ((input_buffers[i].size != 0 && input_buffers[i].address == nullptr) ||
		    input_buffers[i].size > SIZE_MAX - input_size - 16) return {.result = AJM_RESULT_INVALID_PARAMETER};
		input_size += input_buffers[i].size;
	}
	for (size_t i = 0; i < output_buffers_num && output_buffers != nullptr; i++) {
		if ((output_buffers[i].size != 0 && output_buffers[i].address == nullptr) ||
		    output_buffers[i].size > SIZE_MAX - output_size) return {.result = AJM_RESULT_INVALID_PARAMETER};
		output_size += output_buffers[i].size;
	}

	// Zeros past the input: LibAtrac9's bit reader takes up to 4 bytes at a time and reads past a
	// frame's last byte. With the input's exact size it read past the allocation, which a heap
	// without slack after its blocks turns into an access violation. The decoder still gets the
	// input's own size.
	constexpr size_t     ReadSlack = 16;
	std::vector<uint8_t> input(input_size + ReadSlack);
	size_t               input_offset = 0;
	for (size_t i = 0; i < input_buffers_num && input_buffers != nullptr; i++) {
		if (input_buffers[i].address != nullptr && input_buffers[i].size != 0) {
			std::memcpy(input.data() + input_offset, input_buffers[i].address,
			            input_buffers[i].size);
		}
		input_offset += input_buffers[i].size;
	}

	std::vector<uint8_t> output(output_size);
	auto result = AjmDecodeInstanceLocked(instance, input.data(), input_size, output.data(),
	                                output.size(), multiple_frames);

	size_t output_offset = 0;
	for (size_t i = 0; i < output_buffers_num && output_buffers != nullptr; i++) {
		const auto bytes = std::min(
		    output_buffers[i].size,
		    (std::min(result.output_written, output.size()) > output_offset ? std::min(result.output_written, output.size()) - output_offset : 0));
		if (output_buffers[i].address != nullptr && bytes != 0) {
			std::memcpy(output_buffers[i].address, output.data() + output_offset, bytes);
		}
		output_offset += output_buffers[i].size;
	}

	return result;
}

static AjmDecodeResult AjmDecodeSplitInstance(uint32_t instance, const AjmBuffer* input_buffers,
                                              size_t input_buffers_num, const AjmBuffer* output_buffers,
                                              size_t output_buffers_num, bool multiple_frames) {
	std::scoped_lock lock(g_ajm_instances_mutex);
	return AjmDecodeSplitInstanceLocked(instance, input_buffers, input_buffers_num, output_buffers,
	                                    output_buffers_num, multiple_frames);
}

static AjmDecodeResult AjmInitializeInstance(uint32_t instance, const void* codec_parameters,
                                             size_t codec_parameters_size) {
	std::scoped_lock lock(g_ajm_instances_mutex);
	auto*            state = AjmFindInstanceLocked(instance);
	if (state == nullptr || state->decoder == nullptr) {
		AjmDecodeResult result {};
		result.result = AJM_RESULT_INVALID_PARAMETER;
		return result;
	}

	state->gapless.Reset();
	return state->decoder->Initialize(codec_parameters, codec_parameters_size);
}

static AjmDecodeResult AjmControlInstanceLocked(uint32_t instance, uint64_t flags,
                                                const void* sideband_input, size_t sideband_input_size,
                                                AjmDecoder** out_decoder, AjmGaplessState** out_gapless) {
	auto*            state = AjmFindInstanceLocked(instance);
	if (state == nullptr || state->decoder == nullptr) {
		AjmDecodeResult result {};
		result.result = AJM_RESULT_INVALID_PARAMETER;
		return result;
	}

	auto* decoder = state->decoder.get();
	if (out_decoder != nullptr) {
		*out_decoder = decoder;
	}
	if (out_gapless != nullptr) {
		*out_gapless = &state->gapless;
	}

	AjmDecodeResult result = decoder->MakeResult();
	if ((flags & AJM_FLAG_SIDEBAND_GAPLESS) != 0) {
		if (sideband_input == nullptr || sideband_input_size < AJM_SIDEBAND_GAPLESS_SIZE) {
			result.result = AJM_RESULT_INVALID_PARAMETER;
			return result;
		}
		state->gapless.Set(*static_cast<const AjmSidebandGaplessDecode*>(sideband_input),
		                   (flags & AJM_FLAG_CONTROL_RESET) != 0);
		sideband_input = static_cast<const uint8_t*>(sideband_input) + AJM_SIDEBAND_GAPLESS_SIZE;
		sideband_input_size -= AJM_SIDEBAND_GAPLESS_SIZE;
	}
	for (const auto flag : {AJM_FLAG_CONTROL_RESAMPLE, AJM_FLAG_CONTROL_RESAMPLE_EX}) {
		if ((flags & flag) == 0) {
			continue;
		}
		const bool   extended = flag == AJM_FLAG_CONTROL_RESAMPLE_EX;
		const size_t size     = extended ? 12 : 8;
		if (sideband_input == nullptr || sideband_input_size < size ||
		    (state->flags & AJM_INSTANCE_FLAG_RESAMPLE) == 0) {
			result.result = AJM_RESULT_INVALID_PARAMETER;
			return result;
		}
		float       ratio, change = 0;
		uint32_t    resample_flags;
		const auto* data = static_cast<const uint8_t*>(sideband_input);
		std::memcpy(&ratio, data, sizeof(ratio));
		if (extended) {
			std::memcpy(&change, data + sizeof(ratio), sizeof(change));
		}
		std::memcpy(&resample_flags, data + size - sizeof(resample_flags), sizeof(resample_flags));
		result.result = state->resampler.SetParameters(ratio, change, resample_flags);
		if (result.result != OK) {
			return result;
		}
		sideband_input = data + size;
		sideband_input_size -= size;
	}
	if ((flags & AJM_FLAG_CONTROL_RESET) != 0) {
		state->gapless.Reset();
		decoder->Reset();
		result = decoder->MakeResult();
	}
	if ((flags & AJM_FLAG_CONTROL_INITIALIZE) != 0) {
		state->gapless.Reset();
		result = decoder->Initialize(sideband_input, sideband_input_size);
	}

	result.resample_info = state->resampler.GetInfo();
	return result;
}

static AjmDecodeResult AjmControlInstance(uint32_t instance, uint64_t flags,
                                          const void* sideband_input, size_t sideband_input_size) {
	std::scoped_lock lock(g_ajm_instances_mutex);
	return AjmControlInstanceLocked(instance, flags, sideband_input, sideband_input_size, nullptr, nullptr);
}

static AjmDecodeResult AjmSetGaplessDecode(uint32_t instance, const void* gapless_decode,
                                           int reset) {
	const auto flags = AJM_FLAG_SIDEBAND_GAPLESS | (reset != 0 ? AJM_FLAG_CONTROL_RESET : 0);
	return AjmControlInstance(instance, flags, gapless_decode, sizeof(AjmSidebandGaplessDecode));
}

static AjmDecodeResult AjmGetGaplessDecode(uint32_t                  instance,
                                           AjmSidebandGaplessDecode* gapless_decode) {
	std::scoped_lock lock(g_ajm_instances_mutex);
	auto*            state = AjmFindInstanceLocked(instance);
	if (state == nullptr || state->decoder == nullptr) {
		AjmDecodeResult result {};
		result.result = AJM_RESULT_INVALID_PARAMETER;
		return result;
	}

	if (gapless_decode != nullptr) {
		*gapless_decode = state->gapless.current;
	}
	return state->decoder->MakeResult();
}

static AjmSidebandFormat AjmGetInstanceFormatLocked(uint32_t instance,
                                                    AjmDecodeResult* out_result = nullptr,
                                                    AjmDecoder** out_decoder = nullptr,
                                                    AjmGaplessState** out_gapless = nullptr) {
	auto*            state = AjmFindInstanceLocked(instance);
	if (state == nullptr || state->decoder == nullptr) {
		if (out_result != nullptr) {
			out_result->result = AJM_RESULT_INVALID_PARAMETER;
		}
		return AjmMakeFormat(2, 48000, AjmSampleEncoding::S16);
	}

	if (out_decoder != nullptr) {
		*out_decoder = state->decoder.get();
	}
	if (out_gapless != nullptr) {
		*out_gapless = &state->gapless;
	}
	if (out_result != nullptr) {
		*out_result        = state->decoder->MakeResult();
		out_result->format = state->decoder->GetFormat();
		out_result->resample_info = state->resampler.GetInfo();
	}
	return state->decoder->GetFormat();
}

static AjmSidebandFormat AjmGetInstanceFormat(uint32_t instance, AjmDecodeResult* out_result = nullptr) {
	std::scoped_lock lock(g_ajm_instances_mutex);
	return AjmGetInstanceFormatLocked(instance, out_result);
}

int KYTY_SYSV_ABI AjmInitialize(int64_t reserved, uint32_t* context) {
	PRINT_NAME();

	EXIT_NOT_IMPLEMENTED(context == nullptr);
	if (reserved != 0) {
		LOGF("\t ignoring reserved = 0x%016" PRIx64 "\n", static_cast<uint64_t>(reserved));
	}

	*context = 1;

	return OK;
}

int KYTY_SYSV_ABI AjmFinalize(uint32_t context) {
	PRINT_NAME();
	LOGF("\t context = %" PRIu32 "\n", context);
	return OK;
}

int KYTY_SYSV_ABI AjmModuleRegister(uint32_t context, uint32_t codec, int64_t reserved) {
	PRINT_NAME();

	if (reserved != 0) {
		LOGF("\t ignoring reserved = 0x%016" PRIx64 "\n", static_cast<uint64_t>(reserved));
	}

	LOGF("\t codec = %u\n", codec);
	LOGF("\t %s\n", AjmCodecName(codec));

	const auto valid     = AjmCodecIsValid(codec);
	const auto supported = valid && AjmLogCodecSupport(codec);
	int        result    = OK;
	if (context != 1) {
		result = AJM_ERROR_INVALID_CONTEXT;
	} else if (!valid) {
		result = AJM_ERROR_INVALID_PARAMETER;
	} else if (!supported) {
		result = AJM_ERROR_CODEC_NOT_SUPPORTED;
	}

	if (!supported) {
		LOGF("\t codec is not implemented\n");
	}

	return result;
}

int KYTY_SYSV_ABI AjmModuleUnregister(uint32_t context, uint32_t codec) {
	PRINT_NAME();
	LOGF("\t context = %" PRIu32 ", codec = %" PRIu32 "\n", context, codec);
	return OK;
}

int KYTY_SYSV_ABI AjmInstanceCreate(uint32_t context, uint32_t codec, uint64_t flags,
                                    uint32_t* instance) {
	PRINT_NAME();

	EXIT_NOT_IMPLEMENTED(instance == nullptr);
	const auto supported = AjmLogCodecSupport(codec);

	const auto slot = (g_ajm_next_instance.fetch_add(1, std::memory_order_relaxed) & 0x3fffu);
	*instance       = (codec << 14u) | slot;

	auto state    = AjmInstanceState {};
	state.context = context;
	state.codec   = codec;
	state.flags   = flags;
	state.decoder = AjmCreateDecoder(codec, flags);

	{
		std::scoped_lock lock(g_ajm_instances_mutex);
		g_ajm_instances[*instance] = std::move(state);
	}

	LOGF("\t context  = %" PRIu32 "\n"
	     "\t codec    = %" PRIu32 "\n"
	     "\t flags    = 0x%016" PRIx64 "\n"
	     "\t instance = 0x%08" PRIx32 "\n",
	     context, codec, flags, *instance);
	if (!supported) {
		LOGF("\t unsupported codec instance created without decoder\n");
	}

	return OK;
}

int KYTY_SYSV_ABI AjmInstanceDestroy(uint32_t context, uint32_t instance) {
	PRINT_NAME();
	LOGF("\t context = %" PRIu32 ", instance = 0x%08" PRIx32 "\n", context, instance);

	std::scoped_lock lock(g_ajm_instances_mutex);
	g_ajm_instances.erase(instance);

	return OK;
}

int KYTY_SYSV_ABI AjmMemoryRegister(uint32_t context, void* ptr, size_t pages) {
	PRINT_NAME();
	LOGF("\t context = %" PRIu32 ", ptr = 0x%016" PRIx64 ", pages = 0x%016" PRIx64 "\n", context,
	     reinterpret_cast<uint64_t>(ptr), static_cast<uint64_t>(pages));
	return OK;
}

int KYTY_SYSV_ABI AjmMemoryUnregister(uint32_t context, void* ptr) {
	PRINT_NAME();
	LOGF("\t context = %" PRIu32 ", ptr = 0x%016" PRIx64 "\n", context,
	     reinterpret_cast<uint64_t>(ptr));
	return OK;
}

int KYTY_SYSV_ABI AjmBatchInitialize(void* buffer, size_t size, AjmBatchInfo* info) {
	PRINT_NAME();

	if (buffer == nullptr || info == nullptr) {
		return AJM_ERROR_INVALID_PARAMETER;
	}

	{
		// (Jobs added to this buffer before and never started are dropped, as a new batch overwrites them.)
		std::scoped_lock lock(g_ajm_deferred_mutex);
		g_ajm_deferred.erase(buffer);
	}
	info->buffer           = buffer;
	info->offset           = 0;
	info->size             = size;
	info->last_good_job    = nullptr;
	info->last_good_job_ra = nullptr;

	return OK;
}

int KYTY_SYSV_ABI AjmBatchStart(uint32_t context, const AjmBatchInfo* info, int priority,
                                AjmBatchError* error, uint32_t* batch) {
	PRINT_NAME();

	EXIT_NOT_IMPLEMENTED(info == nullptr);
	EXIT_NOT_IMPLEMENTED(batch == nullptr);

	(void)context;
	(void)priority;

	if (error != nullptr) {
		std::memset(error, 0, sizeof(AjmBatchError));
	}

	*batch = g_ajm_next_batch.fetch_add(1, std::memory_order_relaxed);

	// The batch's jobs, in order (AjmQueueJob).
	std::vector<std::function<void()>> jobs;
	{
		std::scoped_lock lock(g_ajm_deferred_mutex);
		if (const auto found = g_ajm_deferred.find(info->buffer); found != g_ajm_deferred.end()) {
			jobs = std::move(found->second);
			g_ajm_deferred.erase(found);
		}
	}
	for (auto& job: jobs) job();

	return OK;
}

int KYTY_SYSV_ABI AjmBatchWait(uint32_t context, uint32_t batch, uint32_t timeout,
                               AjmBatchError* error) {
	(void)context;
	(void)batch;
	(void)timeout;

	if (error != nullptr) {
		std::memset(error, 0, sizeof(AjmBatchError));
	}

	return OK;
}

int KYTY_SYSV_ABI AjmBatchCancel(uint32_t context, uint32_t batch) {
	PRINT_NAME();
	LOGF("\t context = %" PRIu32 ", batch = %" PRIu32 "\n", context, batch);
	return OK;
}

int KYTY_SYSV_ABI AjmBatchErrorDump(const AjmBatchInfo* info, AjmBatchError* error) {
	PRINT_NAME();
	if (error != nullptr) {
		std::memset(error, 0, sizeof(AjmBatchError));
	}
	LOGF("\t info = 0x%016" PRIx64 "\n", reinterpret_cast<uint64_t>(info));
	return OK;
}

int KYTY_SYSV_ABI AjmBatchJobInitialize(AjmBatchInfo* info, uint32_t instance,
                                        const void* codec_parameters, size_t codec_parameters_size,
                                        void* result) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	// (The parameters are copied into the batch, as the console's library does.)
	std::vector<uint8_t> parameters;
	if (codec_parameters != nullptr && codec_parameters_size != 0) {
		const auto* bytes = static_cast<const uint8_t*>(codec_parameters);
		parameters.assign(bytes, bytes + codec_parameters_size);
	}
	return AjmQueueJob(info, AJM_JOB_CONTROL_SIZE, "initialize", [instance, parameters = std::move(parameters), result] {
		const auto decode_result =
		    AjmInitializeInstance(instance, parameters.empty() ? nullptr : parameters.data(), parameters.size());
		AjmWriteResult(result, AJM_SIDEBAND_RESULT_SIZE, decode_result);
	});
}

int KYTY_SYSV_ABI AjmBatchJobClearContext(AjmBatchInfo* info, uint32_t instance, void* result) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	LOGF("\t instance = 0x%08" PRIx32 "\n", instance);
	return AjmQueueJob(info, AJM_JOB_CONTROL_SIZE, "clear-context", [instance, result] {
		const auto decode_result =
		    AjmControlInstance(instance, AJM_FLAG_CONTROL_RESET, nullptr, 0);
		AjmWriteResult(result, AJM_SIDEBAND_RESULT_SIZE, decode_result);
	});
}

int KYTY_SYSV_ABI AjmBatchJobDecode(AjmBatchInfo* info, uint32_t instance,
                                    const void* bitstream_input, size_t bitstream_input_size,
                                    void* pcm_output, size_t pcm_output_size, void* result) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	return AjmQueueJob(info, AJM_JOB_RUN_SIZE, "decode",
	                   [instance, bitstream_input, bitstream_input_size, pcm_output, pcm_output_size, result] {
		                   const auto decode_result = AjmDecodeInstance(instance, bitstream_input, bitstream_input_size,
		                                                                pcm_output, pcm_output_size, true);
		                   AjmLogDecodeResult("decode", instance, decode_result, bitstream_input_size, pcm_output_size);
		                   AjmWriteStreamResult(
		                       result, AJM_SIDEBAND_RESULT_SIZE + AJM_SIDEBAND_STREAM_SIZE + AJM_SIDEBAND_MFRAME_SIZE,
		                       decode_result, true);
	                   });
}

int KYTY_SYSV_ABI AjmBatchJobDecodeSingle(AjmBatchInfo* info, uint32_t instance,
                                          const void* bitstream_input, size_t bitstream_input_size,
                                          void* pcm_output, size_t pcm_output_size, void* result) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	return AjmQueueJob(info, AJM_JOB_RUN_SIZE, "decode-single",
	                   [instance, bitstream_input, bitstream_input_size, pcm_output, pcm_output_size, result] {
		                   const auto decode_result = AjmDecodeInstance(instance, bitstream_input, bitstream_input_size,
		                                                                pcm_output, pcm_output_size, false);
		                   AjmLogDecodeResult("decode-single", instance, decode_result, bitstream_input_size,
		                                      pcm_output_size);
		                   AjmWriteStreamResult(result, AJM_SIDEBAND_RESULT_SIZE + AJM_SIDEBAND_STREAM_SIZE,
		                                        decode_result, false);
	                   });
}

int KYTY_SYSV_ABI AjmBatchJobDecodeSplit(AjmBatchInfo* info, uint32_t instance,
                                         const AjmBuffer* input_buffers, size_t input_buffers_num,
                                         const AjmBuffer* output_buffers, size_t output_buffers_num,
                                         void* result) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	// (The buffer lists are copied into the batch: the caller's arrays may be gone when it starts.)
	if ((input_buffers_num && !input_buffers) || (output_buffers_num && !output_buffers) ||
	    input_buffers_num > (SIZE_MAX - 32) / 16 || output_buffers_num > (SIZE_MAX - 32) / 16 - input_buffers_num) {
		return AJM_ERROR_INVALID_PARAMETER;
	}
	const size_t job_size = 16 * (input_buffers_num + output_buffers_num) + 32;
	if (info->offset > info->size || job_size > info->size - info->offset) return AJM_ERROR_JOB_CREATION;
	std::vector<AjmBuffer> inputs;
	std::vector<AjmBuffer> outputs;
	if (input_buffers_num) inputs.assign(input_buffers, input_buffers + input_buffers_num);
	if (output_buffers_num) outputs.assign(output_buffers, output_buffers + output_buffers_num);
	return AjmQueueJob(info, job_size, "decode-split",
	                   [instance, inputs = std::move(inputs), outputs = std::move(outputs), result] {
		                   const auto decode_result = AjmDecodeSplitInstance(instance, inputs.data(), inputs.size(),
		                                                                     outputs.data(), outputs.size(), true);
		                   AjmLogDecodeResult("decode-split", instance, decode_result, inputs.size(), outputs.size());
		                   AjmWriteStreamResult(
		                       result, AJM_SIDEBAND_RESULT_SIZE + AJM_SIDEBAND_STREAM_SIZE + AJM_SIDEBAND_MFRAME_SIZE,
		                       decode_result, true);
	                   });
}

int KYTY_SYSV_ABI AjmBatchJobEncode(AjmBatchInfo* info, uint32_t instance, const void* pcm_input,
                                    size_t pcm_input_size, void* bitstream_output,
                                    size_t bitstream_output_size, void* result) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);

	AjmDecodeResult encode_result {};
	encode_result.input_consumed = pcm_input_size;
	encode_result.output_written = bitstream_output_size;
	encode_result.frames         = (pcm_input_size != 0 || bitstream_output_size != 0 ? 1u : 0u);
	encode_result.total_decoded_samples = bitstream_output_size;
	if (bitstream_output != nullptr && bitstream_output_size != 0) {
		std::memset(bitstream_output, 0, bitstream_output_size);
	}

	AjmWriteStreamResult(
	    result, AJM_SIDEBAND_RESULT_SIZE + AJM_SIDEBAND_STREAM_SIZE + AJM_SIDEBAND_MFRAME_SIZE,
	    encode_result, true);
	LOGF("\t instance = 0x%08" PRIx32 ", input = 0x%016" PRIx64 ", output = 0x%016" PRIx64 "\n",
	     instance, reinterpret_cast<uint64_t>(pcm_input),
	     reinterpret_cast<uint64_t>(bitstream_output));
	return AjmAppendJob(info, AJM_JOB_RUN_SIZE, "encode");
}

int KYTY_SYSV_ABI AjmBatchJobGetInfo(AjmBatchInfo* info, uint32_t instance, void* result) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	return AjmQueueJob(info, AJM_JOB_RUN_SIZE, "get-info", [instance, result] {
		AjmDecodeResult decode_result {};
		const auto      format = AjmGetInstanceFormat(instance, &decode_result);
		AjmWriteFormat(result, AJM_SIDEBAND_RESULT_SIZE + AJM_SIDEBAND_FORMAT_SIZE, format, decode_result);
	});
}

int KYTY_SYSV_ABI AjmBatchJobGetCodecInfo(AjmBatchInfo* info, uint32_t instance, void* result,
                                          size_t result_size) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	return AjmQueueJob(info, AJM_JOB_RUN_SIZE, "get-codec-info", [instance, result, result_size] {
		AjmDecodeResult decode_result {};
		AjmDecoder*     decoder = nullptr;
		std::scoped_lock lock(g_ajm_instances_mutex);
		(void)AjmGetInstanceFormatLocked(instance, &decode_result, &decoder);
		AjmWriteResult(result, result_size, decode_result);
		AjmWriteCodecInfo(decoder, result, result_size, decode_result);
	});
}

int KYTY_SYSV_ABI AjmBatchJobSetGaplessDecode(AjmBatchInfo* info, uint32_t instance,
                                              const void* gapless_decode, int reset, void* result) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	AjmSidebandGaplessDecode gapless {};
	const bool               has_gapless = gapless_decode != nullptr;
	if (has_gapless) std::memcpy(&gapless, gapless_decode, sizeof(gapless));
	return AjmQueueJob(info, AJM_JOB_CONTROL_SIZE, "set-gapless", [instance, gapless, has_gapless, reset, result] {
		const auto decode_result = AjmSetGaplessDecode(instance, has_gapless ? &gapless : nullptr, reset);
		AjmWriteResult(result, AJM_SIDEBAND_RESULT_SIZE, decode_result);
	});
}

int KYTY_SYSV_ABI AjmBatchJobGetGaplessDecode(AjmBatchInfo* info, uint32_t instance, void* result) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	return AjmQueueJob(info, AJM_JOB_RUN_SIZE, "get-gapless", [instance, result] {
		AjmSidebandGaplessDecode gapless_decode {};
		const auto               decode_result = AjmGetGaplessDecode(instance, &gapless_decode);
		AjmWriteResult(result, AJM_SIDEBAND_RESULT_SIZE + AJM_SIDEBAND_GAPLESS_SIZE, decode_result);
		if (result != nullptr) {
			auto* gapless = reinterpret_cast<AjmSidebandGaplessDecode*>(static_cast<uint8_t*>(result) +
			                                                            AJM_SIDEBAND_RESULT_SIZE);
			*gapless      = gapless_decode;
		}
	});
}

int KYTY_SYSV_ABI AjmBatchJobSetResampleParameters(AjmBatchInfo* info, uint32_t instance,
                                                   float ratio, uint32_t flags, void* result) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	const struct {
		float    ratio;
		uint32_t flags;
	} params {ratio, flags};
	const auto decoded = AjmControlInstance(instance, AJM_FLAG_CONTROL_RESAMPLE, &params,
	                                        sizeof(params));
	AjmWriteResult(result, AJM_SIDEBAND_RESULT_SIZE, decoded);
	LOGF("\t instance = 0x%08" PRIx32 ", ratio = %f, flags = 0x%08" PRIx32 "\n", instance,
	     static_cast<double>(ratio), flags);
	return AjmAppendJob(info, AJM_JOB_SET_RESAMPLE_PARAMETERS_SIZE, "set-resample");
}

int KYTY_SYSV_ABI AjmBatchJobSetResampleParametersEx(AjmBatchInfo* info, uint32_t instance,
                                                     float ratio_start,
                                                     float ratio_change_per_sample, uint32_t flags,
                                                     void* result) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	const struct {
		float    ratio;
		float    change;
		uint32_t flags;
	} params {ratio_start, ratio_change_per_sample, flags};
	const auto decoded = AjmControlInstance(instance, AJM_FLAG_CONTROL_RESAMPLE_EX, &params,
	                                        sizeof(params));
	AjmWriteResult(result, AJM_SIDEBAND_RESULT_SIZE, decoded);
	LOGF("\t instance = 0x%08" PRIx32 ", ratio_start = %f, ratio_change = %f, flags = 0x%08" PRIx32
	     "\n",
	     instance, static_cast<double>(ratio_start), static_cast<double>(ratio_change_per_sample),
	     flags);
	return AjmAppendJob(info, AJM_JOB_SET_RESAMPLE_PARAMETERS_SIZE, "set-resample-ex");
}

int KYTY_SYSV_ABI AjmBatchJobGetResampleInfo(AjmBatchInfo* info, uint32_t instance, void* result) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	return AjmQueueJob(info, AJM_JOB_RUN_SIZE, "get-resample-info", [instance, result] {
		AjmDecodeResult decode_result {};
		(void)AjmGetInstanceFormat(instance, &decode_result);
		AjmWriteResult(result, AJM_SIDEBAND_RESULT_SIZE + AJM_SIDEBAND_RESAMPLE_INFO_SIZE, decode_result);
		if (result != nullptr) {
			auto* resample = reinterpret_cast<AjmSidebandResampleInfo*>(static_cast<uint8_t*>(result) +
			                                                            AJM_SIDEBAND_RESULT_SIZE);
			*resample      = decode_result.resample_info;
		}
	});
}

int KYTY_SYSV_ABI AjmBatchJobGetStatistics(AjmBatchInfo* info, float interval, void* result) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	AjmWriteResult(result, sizeof(AjmGetStatisticsResult));
	(void)interval;
	return AjmAppendJob(info, AJM_JOB_GET_STATISTICS_SIZE, "get-statistics");
}

int KYTY_SYSV_ABI AjmBatchJobControl(AjmBatchInfo* info, uint32_t instance, uint64_t flags,
                                     const void* sideband_input, size_t sideband_input_size,
                                     void* sideband_output, size_t sideband_output_size) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	std::vector<uint8_t> input;
	if (sideband_input != nullptr && sideband_input_size != 0) {
		const auto* bytes = static_cast<const uint8_t*>(sideband_input);
		input.assign(bytes, bytes + sideband_input_size);
	}
	return AjmQueueJob(info, AJM_JOB_CONTROL_SIZE, "control",
	                   [instance, flags, input = std::move(input), sideband_output, sideband_output_size] {
		                   AjmDecoder*      decoder = nullptr;
		                   AjmGaplessState* gapless = nullptr;
		                   std::scoped_lock lock(g_ajm_instances_mutex);
		                   const auto decode_result = AjmControlInstanceLocked(instance, flags, input.empty() ? nullptr : input.data(),
		                                                                 input.size(), &decoder, &gapless);
		                   AjmWriteSideband(flags, sideband_output, sideband_output_size, decoder, gapless, decode_result);
	                   });
}

int KYTY_SYSV_ABI AjmBatchJobRun(AjmBatchInfo* info, uint32_t instance, uint64_t flags,
                                 const void* data_input, size_t data_input_size, void* data_output,
                                 size_t data_output_size, void* sideband_output,
                                 size_t sideband_output_size) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	return AjmQueueJob(info, AJM_JOB_RUN_SIZE, "run",
	                   [instance, flags, data_input, data_input_size, data_output, data_output_size, sideband_output,
	                    sideband_output_size] {
		                   std::scoped_lock lock(g_ajm_instances_mutex);
		                   auto decode_result = AjmDecodeInstanceLocked(instance, data_input, data_input_size, data_output,
		                                                          data_output_size, (flags & AJM_FLAG_RUN_MULTIPLE_FRAMES) != 0);
		                   AjmLogDecodeResult("run", instance, decode_result, data_input_size, data_output_size);
		                   AjmDecoder*      decoder = nullptr;
		                   AjmGaplessState* gapless = nullptr;
		                   (void)AjmGetInstanceFormatLocked(instance, nullptr, &decoder, &gapless);
		                   AjmWriteSideband(flags, sideband_output, sideband_output_size, decoder, gapless, decode_result);
	                   });
}

int KYTY_SYSV_ABI AjmBatchJobRunSplit(AjmBatchInfo* info, uint32_t instance, uint64_t flags,
                                      const AjmBuffer* input_buffers, size_t input_buffers_num,
                                      const AjmBuffer* output_buffers, size_t output_buffers_num,
                                      void* sideband_output, size_t sideband_output_size) {
	PRINT_NAME();
	EXIT_NOT_IMPLEMENTED(info == nullptr);
	if ((input_buffers_num && !input_buffers) || (output_buffers_num && !output_buffers) ||
	    input_buffers_num > (SIZE_MAX - 32) / 16 || output_buffers_num > (SIZE_MAX - 32) / 16 - input_buffers_num) {
		return AJM_ERROR_INVALID_PARAMETER;
	}
	const size_t job_size = 16 * (input_buffers_num + output_buffers_num) + 32;
	if (info->offset > info->size || job_size > info->size - info->offset) return AJM_ERROR_JOB_CREATION;
	std::vector<AjmBuffer> inputs;
	std::vector<AjmBuffer> outputs;
	if (input_buffers_num) inputs.assign(input_buffers, input_buffers + input_buffers_num);
	if (output_buffers_num) outputs.assign(output_buffers, output_buffers + output_buffers_num);
	return AjmQueueJob(info, job_size, "run-split",
	                   [instance, flags, inputs = std::move(inputs), outputs = std::move(outputs), sideband_output,
	                    sideband_output_size] {
		                   std::scoped_lock lock(g_ajm_instances_mutex);
		                   auto decode_result = AjmDecodeSplitInstanceLocked(instance, inputs.data(), inputs.size(), outputs.data(),
		                                                               outputs.size(), (flags & AJM_FLAG_RUN_MULTIPLE_FRAMES) != 0);
		                   AjmLogDecodeResult("run-split", instance, decode_result, inputs.size(), outputs.size());
		                   AjmDecoder*      decoder = nullptr;
		                   AjmGaplessState* gapless = nullptr;
		                   (void)AjmGetInstanceFormatLocked(instance, nullptr, &decoder, &gapless);
		                   AjmWriteSideband(flags, sideband_output, sideband_output_size, decoder, gapless, decode_result);
	                   });
}

const char* KYTY_SYSV_ABI AjmStrError(int error) {
	PRINT_NAME();
	LOGF("\t error = %d\n", error);
	return "AJM";
}

} // namespace Libs::Audio::Ajm
