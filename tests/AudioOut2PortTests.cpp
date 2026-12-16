#include "libs/audio.h"
#include "libs/audio_internal.h"
#include "libs/errno.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

namespace {

namespace AudioOut2 = Libs::Audio::AudioOut2;
constexpr int kAudioOut2InvalidParam = -2144960511; // 0x80268001
constexpr int kAudioOut2NotReady     = -2144960504; // 0x80268008

AudioOut2::AudioOut2UserHandle     g_user_handle = 0;
std::mutex                        g_device_mutex;
std::condition_variable           g_device_cv;
std::vector<int>                  g_live_devices;
std::vector<int>                  g_device_backed_handles;
std::vector<bool>                 g_output_blocking;
std::vector<std::vector<uint8_t>> g_output_pcm;
std::vector<std::array<float, 2>> g_output_gains;
size_t                            g_capture_bytes = 0;
int                               g_next_device  = 1;
int                               g_open_waiters = 0;
bool                              g_block_opens  = false;
float                             g_objects_gain = 1.0f;
bool                              g_objects_on   = true;
std::atomic_uint64_t              g_process_time {0};
std::atomic_bool                  g_process_time_frozen {false};

void Check(bool value, const char* text) {
	if (!value) {
		std::fprintf(stderr, "AudioOut2PortTests: failed: %s\n", text);
		std::abort();
	}
}

struct PortParam {
	uint16_t port_type;
	uint16_t pad;
	uint32_t data_format;
	uint32_t sampling_freq;
	uint32_t flags;
	uint64_t user_handle;
	uint32_t reserved[10];
};

struct ContextParam {
	uint32_t max_ports;
	uint32_t max_object_ports;
	uint32_t guarantee_object_ports;
	uint32_t queue_depth;
	uint32_t num_grains;
	uint32_t flags;
	uint32_t reserved[10];
};

struct PortState {
	uint16_t output;
	uint8_t  num_channels;
	uint8_t  pad1;
	int16_t  volume;
	uint16_t reroute_counter;
	uint32_t flags;
	uint32_t pad2;
	uint64_t reserved[6];
};

struct Attribute {
	uint32_t    attribute_id;
	int32_t     reserved;
	const void* value;
	size_t      value_size;
};

struct Pcm {
	const void* data;
};

const auto* AsParam(const PortParam* param) {
	return reinterpret_cast<const AudioOut2::AudioOut2PortParam*>(param);
}

const auto* AsParam(const ContextParam* param) {
	return reinterpret_cast<const AudioOut2::AudioOut2ContextParam*>(param);
}

auto* AsState(PortState* state) {
	return reinterpret_cast<AudioOut2::AudioOut2PortState*>(state);
}

const auto* AsAttribute(const Attribute* attribute) {
	return reinterpret_cast<const AudioOut2::AudioOut2Attribute*>(attribute);
}

PortParam MakeParam(uint32_t data_format = 0x200) {
	PortParam param {};
	param.data_format   = data_format;
	param.sampling_freq = 48000;
	param.user_handle   = g_user_handle;
	return param;
}

AudioOut2::AudioOut2ContextHandle CreateContext(uint32_t queue_depth = 4, uint32_t max_object_ports = 0) {
	ContextParam param {};
	param.max_object_ports                    = max_object_ports;
	param.queue_depth                         = queue_depth;
	param.num_grains                          = 512;
	AudioOut2::AudioOut2ContextHandle context = 0;
	Check(AudioOut2::AudioOut2ContextCreate(AsParam(&param), nullptr, 0, &context) == OK,
	      "context create failed");
	return context;
}

AudioOut2::AudioOut2PortHandle CreatePort(AudioOut2::AudioOut2ContextHandle context, const PortParam& param) {
	AudioOut2::AudioOut2PortHandle port = 0;
	Check(AudioOut2::AudioOut2PortCreate(context, AsParam(&param), &port) == OK, "port create failed");
	return port;
}

void TestUserSupportedAttributes() {
	constexpr int invalid_param = static_cast<int32_t>(0x80268001u);
	constexpr int busy          = static_cast<int32_t>(0x80268007u);
	AudioOut2::AudioOut2UserHandle user = 0;
	Check(AudioOut2::AudioOut2UserCreate(1000, nullptr) == invalid_param,
	      "null user handle output was accepted");
	Check(AudioOut2::AudioOut2UserCreate(1000, &user) == OK, "user create failed");
	uint32_t context_attributes = UINT32_MAX;
	uint32_t port_attributes    = UINT32_MAX;
	Check(AudioOut2::AudioOut2UserGetSupportedAttributes(user, &context_attributes,
	                                                    &port_attributes) == OK &&
	          context_attributes == 0 && port_attributes == 1,
	      "user capabilities do not match implemented PCM support");

	context_attributes = port_attributes = UINT32_MAX;
	Check(AudioOut2::AudioOut2UserGetSupportedAttributes(user, nullptr, &port_attributes) ==
	          invalid_param &&
	          AudioOut2::AudioOut2UserGetSupportedAttributes(user, &context_attributes, nullptr) ==
	              invalid_param &&
	          context_attributes == UINT32_MAX && port_attributes == UINT32_MAX,
	      "null capability outputs were accepted or modified");
	for (const auto invalid: {AudioOut2::AudioOut2UserHandle {0}, UINTPTR_MAX}) {
		Check(AudioOut2::AudioOut2UserGetSupportedAttributes(invalid, &context_attributes,
		                                                    &port_attributes) == invalid_param &&
		          context_attributes == UINT32_MAX && port_attributes == UINT32_MAX,
		      "invalid user capabilities succeeded or modified outputs");
	}

	const auto context = CreateContext();
	auto param = MakeParam();
	param.user_handle = user;
	AudioOut2::AudioOut2PortHandle port = 0;
	Check(AudioOut2::AudioOut2PortCreate(context, AsParam(&param), &port) == OK,
	      "user port create failed");
	Check(AudioOut2::AudioOut2UserDestroy(user) == busy,
	      "user was destroyed while owning a port");
	AudioOut2::AudioOut2ContextDestroy(context);
	Check(AudioOut2::AudioOut2UserDestroy(user) == OK, "unused user destroy failed");
	Check(AudioOut2::AudioOut2UserGetSupportedAttributes(user, &context_attributes,
	                                                    &port_attributes) == invalid_param &&
	          context_attributes == UINT32_MAX && port_attributes == UINT32_MAX &&
	          AudioOut2::AudioOut2UserDestroy(user) == invalid_param,
	      "destroyed user remained valid");

	const auto new_context = CreateContext();
	Check(AudioOut2::AudioOut2PortCreate(new_context, AsParam(&param), &port) == invalid_param,
	      "destroyed user acquired a port");
	AudioOut2::AudioOut2ContextDestroy(new_context);
}

void BlockDeviceOpens() {
	std::lock_guard lock(g_device_mutex);
	g_open_waiters = 0;
	g_block_opens  = true;
}

void WaitForDeviceOpens(int count) {
	std::unique_lock lock(g_device_mutex);
	g_device_cv.wait(lock, [count]() { return g_open_waiters >= count; });
}

void ReleaseDeviceOpens() {
	std::lock_guard lock(g_device_mutex);
	g_block_opens = false;
	g_device_cv.notify_all();
}

int LiveDeviceCount() {
	std::lock_guard lock(g_device_mutex);
	return static_cast<int>(g_live_devices.size());
}

void SetPcm(AudioOut2::AudioOut2PortHandle port, const void* data) {
	const Pcm       pcm {data};
	const Attribute attribute {0, 0, &pcm, sizeof(pcm)};
	Check(AudioOut2::AudioOut2PortSetAttributes(port, AsAttribute(&attribute), 1) == OK,
	      "setting PCM failed");
}

template <typename T>
void SetAttribute(AudioOut2::AudioOut2PortHandle port, uint32_t id, const T& value) {
	const Attribute attribute {id, 0, &value, sizeof(value)};
	Check(AudioOut2::AudioOut2PortSetAttributes(port, AsAttribute(&attribute), 1) == OK,
	      "setting attribute failed");
}

void ResetOutputCalls() {
	std::lock_guard lock(g_device_mutex);
	g_output_blocking.clear();
}

std::vector<bool> OutputCalls() {
	std::lock_guard lock(g_device_mutex);
	return g_output_blocking;
}

void CaptureOutputPcm(size_t bytes) {
	std::lock_guard lock(g_device_mutex);
	g_capture_bytes = bytes;
	g_output_pcm.clear();
}

std::vector<std::vector<uint8_t>> OutputPcm() {
	std::lock_guard lock(g_device_mutex);
	return g_output_pcm;
}

std::vector<std::vector<uint8_t>> PushPcm(AudioOut2::AudioOut2ContextHandle context, size_t bytes) {
	CaptureOutputPcm(bytes);
	Check(AudioOut2::AudioOut2ContextPush(context, 1) == OK, "PCM push failed");
	auto output = OutputPcm();
	CaptureOutputPcm(0);
	return output;
}

void CheckSamples(const std::vector<uint8_t>& pcm, std::initializer_list<float> frame, const char* message) {
	Check(!pcm.empty() && pcm.size() % (frame.size() * sizeof(float)) == 0, "incorrect PCM size");
	for (size_t i = 0; i < pcm.size() / sizeof(float); i++) {
		float sample;
		std::memcpy(&sample, pcm.data() + i * sizeof(float), sizeof(float));
		Check(std::abs(sample - *(frame.begin() + i % frame.size())) < 0.000001f, message);
	}
}

void TestSlotReuse() {
	const auto context = CreateContext();
	const auto param   = MakeParam();
	for (int i = 0; i < 300; i++) {
		AudioOut2::AudioOut2PortHandle port = 0;
		Check(AudioOut2::AudioOut2PortCreate(context, AsParam(&param), &port) == OK,
		      "port slot was not reusable");
		Check(port != 0, "port handle is zero");
		AudioOut2::AudioOut2PortDestroy(port);
	}
	AudioOut2::AudioOut2ContextDestroy(context);
}

void TestFullTableRecovers() {
	const auto                                  context = CreateContext();
	const auto                                  param   = MakeParam();
	std::vector<AudioOut2::AudioOut2PortHandle> ports;
	ports.reserve(4096);

	// The table grows to its limit (KYTY_AUDIO_OUT2_MAX_PORTS, 4096 by default) and then refuses.
	constexpr int port_full = static_cast<int32_t>(0x80268012u);
	int           result    = OK;
	for (int i = 0; i < 70000; i++) {
		AudioOut2::AudioOut2PortHandle port = 0;
		result = AudioOut2::AudioOut2PortCreate(context, AsParam(&param), &port);
		if (result != OK) {
			break;
		}
		ports.push_back(port);
	}
	Check(result == port_full, "full port table accepted another port or failed with another code");
	Check(ports.size() == 4096, "port table limit is not 4096");

	for (auto port: ports) {
		AudioOut2::AudioOut2PortDestroy(port);
	}

	AudioOut2::AudioOut2PortHandle port = 0;
	Check(AudioOut2::AudioOut2PortCreate(context, AsParam(&param), &port) == OK,
	      "port table did not recover");
	AudioOut2::AudioOut2PortDestroy(port);
	AudioOut2::AudioOut2ContextDestroy(context);
}

// Astro Bot: max ports 20, a bed, a BGM bed, pad speaker and vibration ports, and one object port
// per 3D voice. With the library's 256 object ports on top of its plain ports the old fixed table of
// 256 slots answered PORT_FULL (0x80268012, detail 0x100) mid-game. Objects come and go in bursts.
void TestObjectPortsBeyond256() {
	ContextParam context_param {};
	context_param.max_ports        = 20;
	context_param.max_object_ports = 256;
	context_param.queue_depth      = 1;
	context_param.num_grains       = 512;
	AudioOut2::AudioOut2ContextHandle context = 0;
	Check(AudioOut2::AudioOut2ContextCreate(AsParam(&context_param), nullptr, 0, &context) == OK,
	      "context create failed");
	std::vector<AudioOut2::AudioOut2PortHandle> plain;
	for (const uint16_t type: {uint16_t {0}, uint16_t {1}, uint16_t {3}, uint16_t {6}}) {
		auto param      = MakeParam(type == 6 ? 0x200 : (type == 3 ? 0x100 : 0x800));
		param.port_type = type;
		plain.push_back(CreatePort(context, param));
	}
	auto object_param      = MakeParam(0x100);
	object_param.port_type = 0x100;
	std::vector<AudioOut2::AudioOut2PortHandle> objects;
	for (int i = 0; i < 300; i++) {
		objects.push_back(CreatePort(context, object_param));
	}
	// Churn: destroy every other object and create new ones, many times over.
	for (int round = 0; round < 20; round++) {
		for (size_t i = round % 2; i < objects.size(); i += 2) {
			AudioOut2::AudioOut2PortDestroy(objects[i]);
			objects[i] = CreatePort(context, object_param);
		}
	}
	// Every handle still resolves to its own port.
	for (const auto port: objects) {
		PortState state {};
		AudioOut2::AudioOut2PortGetState(port, AsState(&state));
		Check(state.num_channels == 1, "object port lost after churn");
	}
	for (const auto port: plain) {
		AudioOut2::AudioOut2PortDestroy(port);
	}
	for (const auto port: objects) {
		AudioOut2::AudioOut2PortDestroy(port);
	}
	AudioOut2::AudioOut2ContextDestroy(context);
	Check(LiveDeviceCount() == 0, "object port test leaked a device");
}

void TestConcurrentCreates() {
	constexpr int                               thread_count = 8;
	const auto                                  context      = CreateContext();
	const auto                                  param        = MakeParam(0x800);
	std::vector<AudioOut2::AudioOut2PortHandle> ports(thread_count);
	std::vector<int>                            results(thread_count);
	std::vector<std::thread>                    threads;

	BlockDeviceOpens();
	for (int i = 0; i < thread_count; i++) {
		threads.emplace_back([&, i]() {
			results[i] = AudioOut2::AudioOut2PortCreate(context, AsParam(&param), &ports[i]);
		});
	}
	WaitForDeviceOpens(thread_count);
	ReleaseDeviceOpens();
	for (auto& thread: threads) {
		thread.join();
	}

	for (int i = 0; i < thread_count; i++) {
		Check(results[i] == OK, "concurrent port create failed");
		PortState state {};
		AudioOut2::AudioOut2PortGetState(ports[i], AsState(&state));
		Check(state.num_channels == 8, "concurrent create lost its reserved slot");
		AudioOut2::AudioOut2PortDestroy(ports[i]);
	}
	Check(LiveDeviceCount() == 0, "concurrent create leaked a device");
	AudioOut2::AudioOut2ContextDestroy(context);
}

void TestContextDestroyCancelsPendingCreate() {
	const auto                     context = CreateContext();
	const auto                     param   = MakeParam();
	AudioOut2::AudioOut2PortHandle port    = 0;
	int                            result  = OK;

	BlockDeviceOpens();
	std::thread creator(
	    [&]() { result = AudioOut2::AudioOut2PortCreate(context, AsParam(&param), &port); });
	WaitForDeviceOpens(1);
	AudioOut2::AudioOut2ContextDestroy(context);
	ReleaseDeviceOpens();
	creator.join();

	Check(result != OK, "destroyed context retained a pending port create");
	Check(LiveDeviceCount() == 0, "cancelled port create leaked a device");
}

void TestSynchronousDevicePushBypassesModelledQueue() {
	const auto context = CreateContext(1);
	const auto param   = MakeParam();
	AudioOut2::AudioOut2PortHandle port = 0;
	Check(AudioOut2::AudioOut2PortCreate(context, AsParam(&param), &port) == OK,
	      "device port create failed");

	uint32_t pcm[512] {};
	SetPcm(port, pcm);
	ResetOutputCalls();

	Check(AudioOut2::AudioOut2ContextPush(context, 1) == OK, "first sync push failed");
	Check(AudioOut2::AudioOut2ContextPush(context, 1) == OK,
	      "device-paced sync push was blocked by modelled queue");
	const auto calls = OutputCalls();
	Check(calls.size() == 2, "sync pushes did not reach the device backend");
	Check(calls[0] && calls[1], "sync pushes lost their blocking mode");

	AudioOut2::AudioOut2PortDestroy(port);
	AudioOut2::AudioOut2ContextDestroy(context);
}

void TestFloat12ChannelPortOutputsPcm() {
	const auto context = CreateContext();
	const auto param   = MakeParam(0x0c00);
	AudioOut2::AudioOut2PortHandle port = 0;
	Check(AudioOut2::AudioOut2PortCreate(context, AsParam(&param), &port) == OK,
	      "12-channel port create failed");
	Check(LiveDeviceCount() == 1, "12-channel port did not open an audio device");

	PortState state {};
	Check(AudioOut2::AudioOut2PortGetState(port, AsState(&state)) == OK,
	      "12-channel port state query failed");
	Check(state.num_channels == 12, "12-channel port lost its guest channel count");

	float pcm[512 * 12] {};
	SetPcm(port, pcm);
	ResetOutputCalls();
	Check(AudioOut2::AudioOut2ContextPush(context, 1) == OK, "12-channel PCM push failed");
	const auto calls = OutputCalls();
	Check(calls.size() == 1 && calls[0], "12-channel PCM did not reach the device backend");

	AudioOut2::AudioOut2PortDestroy(port);
	Check(LiveDeviceCount() == 0, "12-channel port leaked its audio device");
	AudioOut2::AudioOut2ContextDestroy(context);
}

void TestAsynchronousDevicePushKeepsQueueBounded() {
	g_process_time_frozen = true;
	const auto context = CreateContext(1);
	const auto param   = MakeParam();
	AudioOut2::AudioOut2PortHandle port = 0;
	Check(AudioOut2::AudioOut2PortCreate(context, AsParam(&param), &port) == OK,
	      "device port create failed");

	uint32_t pcm[512] {};
	SetPcm(port, pcm);
	ResetOutputCalls();

	Check(AudioOut2::AudioOut2ContextPush(context, 0) == OK, "first async push failed");
	Check(AudioOut2::AudioOut2ContextPush(context, 0) != OK,
	      "full async queue accepted another buffer");
	const auto calls = OutputCalls();
	Check(calls.size() == 1 && !calls[0], "rejected async push reached the device backend");

	uint32_t queued    = 0;
	uint32_t available = 0;
	Check(AudioOut2::AudioOut2ContextGetQueueLevel(context, &queued, &available) == kAudioOut2NotReady,
	      "queue-level query failed");
	Check(queued == 1 && available == 0, "async queue level does not match accepted pushes");

	AudioOut2::AudioOut2PortDestroy(port);
	AudioOut2::AudioOut2ContextDestroy(context);
	g_process_time_frozen = false;
}

void TestUpstreamAdvancePushSequence() {
	g_process_time_frozen = true;
	const auto start = g_process_time.load();
	const auto context = CreateContext(1);
	const auto port = CreatePort(context, MakeParam());
	std::array<float, 512 * 2> pcm {};
	pcm.fill(0.25f);
	ResetOutputCalls();
	CaptureOutputPcm(sizeof(pcm));

	uint32_t level = 99;
	uint32_t available = 99;
	Check(AudioOut2::AudioOut2ContextGetQueueLevel(0, &level, &available) ==
	          kAudioOut2InvalidParam && level == 99 && available == 99,
	      "invalid queue modified outputs or reported readiness");
	Check(AudioOut2::AudioOut2ContextGetQueueLevel(context, nullptr, nullptr) ==
	          kAudioOut2InvalidParam,
	      "empty queue query was accepted");
	Check(AudioOut2::AudioOut2ContextAdvance(0) == kAudioOut2InvalidParam &&
	          AudioOut2::AudioOut2ContextPush(0, 1) == kAudioOut2InvalidParam &&
	          AudioOut2::AudioOut2ContextPush(context, 2) == kAudioOut2InvalidParam,
	      "invalid advance or push was accepted");
	Check(AudioOut2::AudioOut2ContextAdvance(context) == OK, "first reservation failed");
	Check(AudioOut2::AudioOut2ContextGetQueueLevel(context, &level, &available) ==
	          kAudioOut2NotReady && level == 1 && available == 0,
	      "reservation was not counted in queue level");
	Check(AudioOut2::AudioOut2ContextAdvance(context) == kAudioOut2NotReady,
	      "full queue accepted a second reservation");
	g_process_time = start + 32000;
	Check(AudioOut2::AudioOut2ContextAdvance(context) == kAudioOut2NotReady,
	      "an uncommitted reservation drained with the playback clock");

	SetPcm(port, pcm.data());
	Check(AudioOut2::AudioOut2ContextPush(context, 0) == OK, "reserved push failed");
	const auto calls = OutputCalls();
	Check(calls.size() == 1 && !calls[0], "reserved push did not submit audio");
	const auto audio = OutputPcm();
	Check(audio.size() == 1, "reserved push did not capture PCM");
	CheckSamples(audio[0], {0.25f, 0.25f}, "reserved push submitted the wrong PCM");
	CaptureOutputPcm(0);
	Check(AudioOut2::AudioOut2ContextPush(context, 0) == OK && OutputCalls().size() == 1,
	      "push without a new reservation replayed PCM");
	g_process_time = start + 64000;
	Check(AudioOut2::AudioOut2ContextAdvance(context) == OK, "played grain did not free queue");
	Check(AudioOut2::AudioOut2ContextPush(context, 1) == OK, "synchronous push failed");
	Check(AudioOut2::AudioOut2ContextGetQueueLevel(context, &level, &available) == OK &&
	          level == 0 && available == 1,
	      "device-paced synchronous push failed to leave a free queue entry");
	AudioOut2::AudioOut2PortDestroy(port);
	AudioOut2::AudioOut2ContextDestroy(context);
	g_process_time_frozen = false;
}

void TestHandleWithoutPcmDoesNotBypassQueue() {
	const auto context = CreateContext(1);
	const auto param   = MakeParam();
	AudioOut2::AudioOut2PortHandle port = 0;
	Check(AudioOut2::AudioOut2PortCreate(context, AsParam(&param), &port) == OK,
	      "device port create failed");
	ResetOutputCalls();

	Check(AudioOut2::AudioOut2ContextPush(context, 1) == OK, "empty sync push failed");
	Check(AudioOut2::AudioOut2ContextPush(context, 0) != OK,
	      "handle without PCM bypassed queue backpressure");
	Check(OutputCalls().empty(), "empty push reached the device backend");

	AudioOut2::AudioOut2PortDestroy(port);
	AudioOut2::AudioOut2ContextDestroy(context);
}

void TestPcmCopiedBeforeScratchBufferReuse() {
	const auto context = CreateContext();
	const auto param   = MakeParam();
	AudioOut2::AudioOut2PortHandle first = 0;
	AudioOut2::AudioOut2PortHandle second = 0;
	Check(AudioOut2::AudioOut2PortCreate(context, AsParam(&param), &first) == OK,
	      "first port create failed");
	Check(AudioOut2::AudioOut2PortCreate(context, AsParam(&param), &second) == OK,
	      "second port create failed");

	std::vector<float> scratch(512 * 2);
	std::vector<float> first_pcm(scratch.size(), 0.25f);
	std::vector<float> second_pcm(scratch.size(), -0.5f);
	std::copy(first_pcm.begin(), first_pcm.end(), scratch.begin());
	SetPcm(first, scratch.data());
	std::copy(second_pcm.begin(), second_pcm.end(), scratch.begin());
	SetPcm(second, scratch.data());
	std::fill(scratch.begin(), scratch.end(), 0.0f);

	const auto pcm_bytes = scratch.size() * sizeof(float);
	CaptureOutputPcm(pcm_bytes);
	Check(AudioOut2::AudioOut2ContextPush(context, 1) == OK, "shared-buffer push failed");
	const auto output = OutputPcm();
	Check(output.size() == 2, "shared-buffer push did not output both ports");
	Check(std::memcmp(output[0].data(), first_pcm.data(), pcm_bytes) == 0,
	      "first port lost PCM when scratch buffer was reused");
	Check(std::memcmp(output[1].data(), second_pcm.data(), pcm_bytes) == 0,
	      "second port lost PCM when scratch buffer was reused");

	CaptureOutputPcm(0);
	AudioOut2::AudioOut2PortDestroy(first);
	AudioOut2::AudioOut2PortDestroy(second);
	AudioOut2::AudioOut2ContextDestroy(context);
}

void SetObject(AudioOut2::AudioOut2PortHandle port, const float* pcm_data, const float* position,
               float gain) {
	const Pcm       pcm {pcm_data};
	const Attribute attributes[3] {{0, 0, &pcm, sizeof(pcm)},
	                               {3, 0, position, 3 * sizeof(float)},
	                               {1, 0, &gain, sizeof(gain)}};
	Check(AudioOut2::AudioOut2PortSetAttributes(port, AsAttribute(attributes), 3) == OK,
	      "setting object attributes failed");
}

void TestObjectPortsMixIntoBed() {
	const auto context   = CreateContext();
	auto       bed_param = MakeParam(0x0800); // 8 ch float main bed
	AudioOut2::AudioOut2PortHandle bed = 0;
	Check(AudioOut2::AudioOut2PortCreate(context, AsParam(&bed_param), &bed) == OK,
	      "bed create failed");
	auto object_param      = MakeParam(0x0100); // mono float
	object_param.port_type = 0x100;
	AudioOut2::AudioOut2PortHandle object = 0;
	Check(AudioOut2::AudioOut2PortCreate(context, AsParam(&object_param), &object) == OK,
	      "object create failed");
	Check(LiveDeviceCount() == 1, "object port opened an output of its own");

	std::vector<float> bed_pcm(512 * 8, 0.125f);
	std::vector<float> mono(512, 0.5f);
	const float        right[3] {1.0f, 0.0f, 0.0f};
	SetPcm(bed, bed_pcm.data());
	SetObject(object, mono.data(), right, 0.5f);

	const auto bytes = bed_pcm.size() * sizeof(float);
	CaptureOutputPcm(bytes);
	Check(AudioOut2::AudioOut2ContextPush(context, 1) == OK, "push failed");
	auto output = OutputPcm();
	Check(output.size() == 1, "the object was output on its own");
	const auto* mixed = reinterpret_cast<const float*>(output[0].data());
	Check(std::abs(mixed[0] - 0.125f) < 1e-5f, "object on the right reached the front left");
	// At 90 degrees right on a 7.1 bed: half the power on the front right, the rest on the right
	// surrounds (5 and 7).
	const float front = 0.125f + 0.25f * 0.70710677f;
	const float side  = 0.125f + 0.25f * 0.5f;
	Check(std::abs(mixed[1] - front) < 1e-5f, "object missing from the front right");
	Check(std::abs(mixed[5] - side) < 1e-5f && std::abs(mixed[7] - side) < 1e-5f &&
	          std::abs(mixed[4] - 0.125f) < 1e-5f,
	      "object missing from the right surrounds");
	Check(std::abs(mixed[2] - 0.125f) < 1e-5f && std::abs(mixed[8 * 511 + 1] - front) < 1e-5f,
	      "object mixed into the wrong channels or frames");

	// Not fed again: the object is silent, its last block is not repeated.
	CaptureOutputPcm(bytes);
	Check(AudioOut2::AudioOut2ContextPush(context, 1) == OK, "second push failed");
	output = OutputPcm();
	Check(output.size() == 1 && std::memcmp(output[0].data(), bed_pcm.data(), bytes) == 0,
	      "a stale object block was mixed again");

	// The objects mix level scales it; 0 mutes it.
	g_objects_gain = 0.0f;
	SetPcm(bed, bed_pcm.data());
	SetObject(object, mono.data(), right, 0.5f);
	CaptureOutputPcm(bytes);
	Check(AudioOut2::AudioOut2ContextPush(context, 1) == OK, "muted push failed");
	output = OutputPcm();
	Check(output.size() == 1 && std::memcmp(output[0].data(), bed_pcm.data(), bytes) == 0,
	      "objects volume 0 did not mute");
	g_objects_gain = 1.0f;

	// Switched off: the bed is played unchanged, and the dropped block is not mixed later either.
	g_objects_on = false;
	SetPcm(bed, bed_pcm.data());
	SetObject(object, mono.data(), right, 0.5f);
	CaptureOutputPcm(bytes);
	Check(AudioOut2::AudioOut2ContextPush(context, 1) == OK, "objects-off push failed");
	output = OutputPcm();
	Check(output.size() == 1 && std::memcmp(output[0].data(), bed_pcm.data(), bytes) == 0,
	      "objects off still mixed the object");
	g_objects_on = true;
	SetPcm(bed, bed_pcm.data());
	CaptureOutputPcm(bytes);
	Check(AudioOut2::AudioOut2ContextPush(context, 1) == OK, "objects-on push failed");
	output = OutputPcm();
	Check(output.size() == 1 && std::memcmp(output[0].data(), bed_pcm.data(), bytes) == 0,
	      "a block dropped while objects were off was mixed later");

	CaptureOutputPcm(0);
	AudioOut2::AudioOut2PortDestroy(object);
	AudioOut2::AudioOut2PortDestroy(bed);
	AudioOut2::AudioOut2ContextDestroy(context);
}

void TestPortGainAndValidation() {
	const auto context = CreateContext();
	const auto port = CreatePort(context, MakeParam());
	std::vector<float> pcm(512 * 2, 0.25f);
	SetPcm(port, pcm.data());
	auto check_output = [&](const std::array<float, 2>& gain, float expected_pcm) {
		CheckSamples(PushPcm(context, pcm.size() * sizeof(float)).at(0), {expected_pcm},
		             "gain modified stored PCM");
		std::lock_guard lock(g_device_mutex);
		Check(g_output_gains.size() == 1 && g_output_gains[0] == gain,
		      "incorrect per-channel gain forwarded to backend");
	};
	check_output({1.0f, 1.0f}, 0.25f);
	for (const std::array<float, 2> gain: {std::array {2.0f, 0.5f}, {0.0f, 0.0f}, {1.0f, 1.0f}}) {
		SetAttribute(port, 1, gain);
		check_output(gain, 0.25f);
		check_output(gain, 0.25f);
	}

	const std::array gain {0.5f, 0.25f};
	SetAttribute(port, 1, gain);
	std::fill(pcm.begin(), pcm.end(), 0.75f);
	SetPcm(port, pcm.data());
	check_output(gain, 0.75f);

	// Kyty keeps returning OK for a gain it cannot use (upstream returns INVALID_PARAM and drops the
	// whole call): the last valid gains stay in place.
	for (const float invalid: {-1.0f, std::numeric_limits<float>::infinity(),
	                           std::numeric_limits<float>::quiet_NaN()}) {
		const std::array invalid_gain {1.0f, invalid};
		const Attribute  attribute {1, 0, &invalid_gain, sizeof(invalid_gain)};
		Check(AudioOut2::AudioOut2PortSetAttributes(port, AsAttribute(&attribute), 1) == OK,
		      "invalid gain failed the call");
		check_output(gain, 0.75f);
	}
	for (const Attribute attribute: {Attribute {1, 0, nullptr, sizeof(gain)},
	                                Attribute {1, 0, &gain, sizeof(float)}}) {
		Check(AudioOut2::AudioOut2PortSetAttributes(port, AsAttribute(&attribute), 1) == OK,
		      "malformed gain failed the call");
		check_output(gain, 0.75f);
	}
	AudioOut2::AudioOut2ContextDestroy(context);
}

} // namespace

namespace Libs::Audio::AudioInternal {

int AudioOutOpen(int type, uint32_t /*samples_num*/, uint32_t /*freq*/, Format /*format*/) {
	std::unique_lock lock(g_device_mutex);
	const int        handle = g_next_device++;
	g_live_devices.push_back(handle);
	if (type != 10) {
		g_device_backed_handles.push_back(handle);
	}
	g_open_waiters++;
	g_device_cv.notify_all();
	g_device_cv.wait(lock, []() { return !g_block_opens; });
	return handle;
}

void AudioOutClose(int handle) {
	std::lock_guard lock(g_device_mutex);
	const auto      it = std::find(g_live_devices.begin(), g_live_devices.end(), handle);
	if (it != g_live_devices.end()) {
		g_live_devices.erase(it);
	}
	const auto device_it =
	    std::find(g_device_backed_handles.begin(), g_device_backed_handles.end(), handle);
	if (device_it != g_device_backed_handles.end()) {
		g_device_backed_handles.erase(device_it);
	}
}

bool AudioOutHasDevice(int handle) {
	std::lock_guard lock(g_device_mutex);
	return std::find(g_device_backed_handles.begin(), g_device_backed_handles.end(), handle) !=
	       g_device_backed_handles.end();
}

uint32_t AudioOutOutputs(const OutputParam* params, uint32_t num, bool blocking) {
	std::lock_guard lock(g_device_mutex);
	g_output_blocking.push_back(blocking);
	g_output_gains.clear();
	if (g_capture_bytes != 0) {
		for (uint32_t i = 0; i < num; i++) {
			const auto* bytes = static_cast<const uint8_t*>(params[i].data);
			g_output_pcm.emplace_back(bytes, bytes + g_capture_bytes);
			g_output_gains.push_back(params[i].gains != nullptr
			                             ? std::array {params[i].gains[0], params[i].gains[1]}
			                             : std::array {1.0f, 1.0f});
		}
	}
	return 0;
}

float AudioOutObjectsGain() {
	return g_objects_gain;
}

bool AudioOutObjectsEnabled() {
	return g_objects_on;
}

} // namespace Libs::Audio::AudioInternal

namespace Libs::LibKernel {

uint64_t KYTY_SYSV_ABI KernelGetProcessTime() {
	return g_process_time_frozen ? g_process_time.load() : g_process_time.fetch_add(1000);
}

} // namespace Libs::LibKernel

namespace {

// With KYTY_AUDIO_TRACE on: a bed whose PCM is never set again replays its last block (BUZZ), then
// recovers when fresh blocks arrive. Exercises the trace path; the output itself is checked here.
void TestRepeatedBlockTrace() {
	const auto context = CreateContext(1);
	const auto port    = CreatePort(context, MakeParam(0x200));
	std::array<float, 512 * 2> pcm {};
	pcm.fill(0.25f);
	SetPcm(port, pcm.data());
	for (int i = 0; i < 12; i++) {
		const auto output = PushPcm(context, sizeof(pcm));
		Check(output.size() == 1, "repeated block was not played");
		CheckSamples(output[0], {0.25f, 0.25f}, "repeated block changed");
	}
	for (int i = 0; i < 4; i++) {
		pcm.fill(0.1f * static_cast<float>(i + 1));
		SetPcm(port, pcm.data());
		const auto output = PushPcm(context, sizeof(pcm));
		CheckSamples(output[0], {0.1f * static_cast<float>(i + 1), 0.1f * static_cast<float>(i + 1)},
		             "fresh block not played");
	}
	AudioOut2::AudioOut2PortDestroy(port);
	AudioOut2::AudioOut2ContextDestroy(context);
}

// The BUZZ detector watches only ports that carry game audio to the main device, and needs a second
// of identical blocks.
void TestBuzzDetectorScope() {
	namespace AI = Libs::Audio::AudioInternal;
	for (const uint16_t type: {uint16_t {0}, uint16_t {1}, uint16_t {2}, uint16_t {4}}) {
		Check(AI::AudioOut2BuzzWatchesPortType(type), "game audio port type is not watched");
	}
	for (const uint16_t type: {uint16_t {3}, uint16_t {5}, uint16_t {6}, uint16_t {0x100}, uint16_t {0x1ff}}) {
		Check(!AI::AudioOut2BuzzWatchesPortType(type), "pad speaker, aux, vibration or object port is watched");
	}
	Check(AI::AudioOut2BuzzThresholdBlocks(48000, 512) == 94, "1 s threshold at 48 kHz is not 94 blocks");
	Check(AI::AudioOut2BuzzThresholdBlocks(24000, 512) == 47, "1 s threshold at 24 kHz is not 47 blocks");
	Check(AI::AudioOut2BuzzThresholdBlocks(48000, 256) == 188, "1 s threshold at 256 frames is not 188 blocks");
	Check(AI::AudioOut2BuzzThresholdBlocks(48000, 0) >= 1, "zero frame block threshold is not clamped");
}

// A steady tone on a watched port for more than a second, a pad speaker port repeating the same
// block, then a fresh block: only the output is checked here, the episode report is a trace line.
void TestLongRepeatEpisode() {
	const auto context = CreateContext(1);
	auto       pad     = MakeParam(0x200);
	pad.port_type      = 3;
	const auto main_port = CreatePort(context, MakeParam(0x200));
	const auto pad_port  = CreatePort(context, pad);
	std::array<float, 512 * 2> pcm {};
	pcm.fill(0.25f);
	SetPcm(main_port, pcm.data());
	SetPcm(pad_port, pcm.data());
	for (int i = 0; i < 100; i++) {
		const auto output = PushPcm(context, sizeof(pcm));
		Check(!output.empty(), "repeated block was not played");
	}
	pcm.fill(0.5f);
	SetPcm(main_port, pcm.data());
	SetPcm(pad_port, pcm.data());
	const auto output = PushPcm(context, sizeof(pcm));
	Check(!output.empty(), "fresh block not played after a long repeat");
	AudioOut2::AudioOut2PortDestroy(pad_port);
	AudioOut2::AudioOut2PortDestroy(main_port);
	AudioOut2::AudioOut2ContextDestroy(context);
}

// KYTY_AUDIO2_CONSUME_PCM (upstream 64a554dea): a push consumes its ports' PCM, so a port the game
// stops feeding falls silent instead of replaying its last block.
void TestPushConsumesPcm() {
	namespace AI = Libs::Audio::AudioInternal;
	AI::AudioOut2SetSwitchesForTest({.consume_pcm = true});
	const auto context = CreateContext(1);
	const auto port    = CreatePort(context, MakeParam(0x200));
	std::array<float, 512 * 2> pcm {};
	pcm.fill(0.25f);
	SetPcm(port, pcm.data());
	auto output = PushPcm(context, sizeof(pcm));
	Check(output.size() == 1, "fed port was not played");
	CheckSamples(output[0], {0.25f, 0.25f}, "fed port played other PCM");
	Check(PushPcm(context, sizeof(pcm)).empty(), "a port without new PCM replayed its last block");
	pcm.fill(0.5f);
	SetPcm(port, pcm.data());
	output = PushPcm(context, sizeof(pcm));
	Check(output.size() == 1, "re-fed port was not played");
	CheckSamples(output[0], {0.5f, 0.5f}, "re-fed port played other PCM");
	AudioOut2::AudioOut2PortDestroy(port);
	AudioOut2::AudioOut2ContextDestroy(context);
	AI::AudioOut2SetSwitchesForTest({});
}

// KYTY_AUDIO2_EXACT_GRAIN (upstream 7ff8aff5e): three 512-sample grains play in exactly 32000 us
// (the microsecond grain of 10666 us drained them 2 us early).
void TestQueueDrainsAtExactGrainRate() {
	namespace AI = Libs::Audio::AudioInternal;
	AI::AudioOut2SetSwitchesForTest({.exact_grain = true});
	const auto context    = CreateContext();
	g_process_time_frozen = true;
	const auto start      = g_process_time.load();
	for (int push = 0; push < 3; push++) {
		Check(AudioOut2::AudioOut2ContextPush(context, 0) == OK, "async push failed");
	}
	const auto queued_after = [&](uint64_t micros) {
		g_process_time  = start + micros;
		uint32_t queued = 0;
		Check(AudioOut2::AudioOut2ContextGetQueueLevel(context, &queued, nullptr) == OK,
		      "queue-level query failed");
		return queued;
	};
	Check(queued_after(31999) == 1, "the third grain drained before it finished playing");
	Check(queued_after(32000) == 0, "three grains did not drain in their playing time");
	g_process_time_frozen = false;
	AudioOut2::AudioOut2ContextDestroy(context);
	AI::AudioOut2SetSwitchesForTest({});
}

// KYTY_AUDIO2_SDK_DEFAULTS (upstream 2efd31443): the library's context defaults.
void TestSdkContextDefaults() {
	namespace AI = Libs::Audio::AudioInternal;
	ContextParam param {};
	Check(AudioOut2::AudioOut2ContextResetParam(
	          reinterpret_cast<AudioOut2::AudioOut2ContextParam*>(&param)) == OK &&
	          param.max_ports == 256 && param.num_grains == 512 && param.queue_depth == 4,
	      "default reset changed with the switch off");
	AI::AudioOut2SetSwitchesForTest({.sdk_defaults = true});
	Check(AudioOut2::AudioOut2ContextResetParam(
	          reinterpret_cast<AudioOut2::AudioOut2ContextParam*>(&param)) == OK &&
	          param.max_ports == 8 && param.max_object_ports == 0 && param.queue_depth == 1 &&
	          param.num_grains == 256 && param.flags == 0,
	      "SDK reset defaults differ");
	AI::AudioOut2SetSwitchesForTest({});
}

} // namespace

int main() {
#ifdef _WIN32
	_putenv("KYTY_AUDIO_TRACE=1");
#else
	setenv("KYTY_AUDIO_TRACE", "1", 1);
#endif
	Check(AudioOut2::AudioOut2UserCreate(1000, &g_user_handle) == OK, "test user create failed");
	TestObjectPortsBeyond256();
	TestRepeatedBlockTrace();
	TestBuzzDetectorScope();
	TestLongRepeatEpisode();
	TestUserSupportedAttributes();
	TestSlotReuse();
	TestFullTableRecovers();
	TestConcurrentCreates();
	TestContextDestroyCancelsPendingCreate();
	TestSynchronousDevicePushBypassesModelledQueue();
	TestFloat12ChannelPortOutputsPcm();
	TestAsynchronousDevicePushKeepsQueueBounded();
	TestUpstreamAdvancePushSequence();
	TestHandleWithoutPcmDoesNotBypassQueue();
	TestPcmCopiedBeforeScratchBufferReuse();
	TestObjectPortsMixIntoBed();
	TestPortGainAndValidation();
	TestPushConsumesPcm();
	TestQueueDrainsAtExactGrainRate();
	TestSdkContextDefaults();
	Check(AudioOut2::AudioOut2UserDestroy(g_user_handle) == OK, "test user destroy failed");
	std::printf("AudioOut2PortTests: all cases passed\n");
	return 0;
}
