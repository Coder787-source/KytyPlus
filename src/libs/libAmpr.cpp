#include "common/abi.h"
#include "common/assert.h"
#include "common/compileWatch.h"
#include "common/file.h"
#include "common/hangTrace.h"
#include "common/hangWatchdog.h"
#include "common/kytyEvents.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "graphics/host_gpu/watchRange.h"
#include "kernel/eventQueue.h"
#include "kernel/fileSystem.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/amprCounterBank.h"
#include "libs/amprOrder.h"
#include "libs/errno.h"
#include "libs/libs.h"
#include "loader/symbolDatabase.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <limits>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <atomic>
#include <cinttypes>
#include <iterator>
#include <variant>
#include <thread>
#include <vector>

#ifdef min
#undef min
#endif
#ifdef max
#undef max
#endif

namespace Libs {

namespace AprShared {

struct ResultBuffer {
	int32_t  result      = 0;
	uint32_t errorOffset = 0;
};

class LoadingSubmissionDiagnostic {
public:
	LoadingSubmissionDiagnostic(uint64_t kind, uint64_t command_buffer, uint64_t argument,
	                            uint64_t result_address = 0, uint64_t out_id_address = 0,
	                            uint64_t argument2 = 0) {
		m_enabled = Profiler::BeginLoadingAprSubmission(&m_record);
		if (m_enabled) {
			m_record.api_kind = kind;
			m_record.command_buffer = command_buffer;
			m_record.argument1 = argument;
			m_record.argument2 = argument2;
			m_record.result_address = result_address;
			m_record.out_id_address = out_id_address;
		}
	}
	~LoadingSubmissionDiagnostic() {
		if (m_enabled) Profiler::RecordLoadingAprSubmission(m_record);
	}
	Profiler::LoadingAprSubmission* Get() { return m_enabled ? &m_record : nullptr; }
	int Return(int result) {
		if (m_enabled) m_record.api_kernel_result = static_cast<uint32_t>(result);
		return result;
	}
	void SetId(uint32_t id) {
		if (m_enabled) m_record.submission_id = id;
	}
private:
	Profiler::LoadingAprSubmission m_record {};
	bool m_enabled = false;
};

struct SubmissionState {
	uint64_t command_buffer   = 0;
	uint64_t result           = 0;
	int32_t  execution_result = 0;
	uint32_t error_offset     = 0;
	// The buffer still runs on an AMPR engine thread (KYTY_AMPR_ASYNC): its wait blocks until then.
	bool pending = false;
};

struct ResolvedPathInfo {
	int         result    = OK;
	uint32_t    file_id   = 0xffffffffu;
	uint64_t    file_size = 0;
	bool        is_dir    = false;
	std::filesystem::path host_path;
};

static std::mutex                                        g_mutex;
static std::condition_variable                           g_submission_cv;
static uint32_t                                          g_next_submission_id = 1;
static std::unordered_map<uint32_t, SubmissionState>     g_submissions;
static std::unordered_map<uint32_t, std::filesystem::path> g_files;
static std::unordered_map<uint32_t, uint64_t>            g_file_sizes;
static std::unordered_map<std::string, ResolvedPathInfo> g_resolved_paths;

static bool IsValidGuestRange(uint64_t addr, uint64_t size, bool write = false) {
	(void)write;
	if (size == 0) {
		return true;
	}
	return addr != 0 && addr <= std::numeric_limits<uint64_t>::max() - size;
}

static bool ReadGuestBytes(uint64_t addr, void* out, uint64_t size) {
	if (out == nullptr || !IsValidGuestRange(addr, size)) {
		return false;
	}
	std::memcpy(out, reinterpret_cast<const void*>(addr), static_cast<size_t>(size));
	return true;
}

static bool WriteGuestBytes(uint64_t addr, const void* in, uint64_t size) {
	if (in == nullptr || !IsValidGuestRange(addr, size, true)) {
		return false;
	}
	std::memcpy(reinterpret_cast<void*>(addr), in, static_cast<size_t>(size));
	return true;
}

template <typename T>
static bool ReadGuest(uint64_t addr, T* value) {
	return ReadGuestBytes(addr, value, sizeof(T));
}

template <typename T>
static bool WriteGuest(uint64_t addr, const T& value) {
	return WriteGuestBytes(addr, &value, sizeof(T));
}

// APR file ids are given one per resolved path (from chenxiao07 3248e3726). The FNV-1a hash of the
// guest path collided: Astro Bot's 168,875 /app0 entries hold 6 colliding pairs (one is the galaxy
// map's nx_ui_worldmap_bot_icon~~159.odxb with enemy_hand_ghost_anim_mat.anim), Demon's Souls' 13
// pairs drew "?" models; whichever path of a pair was resolved last served the reads of both.
// KYTY_APR_HASHED_IDS=1 restores the hashed ids.
static bool UseHashedFileIds() {
	static const bool hashed = [] {
		const char* v = std::getenv("KYTY_APR_HASHED_IDS");
		return v != nullptr && v[0] != '\0' && v[0] != '0';
	}();
	return hashed;
}

static uint32_t g_next_file_id = 1;

static uint32_t ComputeFileId(const char* guest_path) {
	uint32_t hash = 2166136261u;
	for (auto* p = reinterpret_cast<const uint8_t*>(guest_path); p != nullptr && *p != 0; ++p) {
		hash ^= *p;
		hash *= 16777619u;
	}
	return hash & static_cast<uint32_t>(std::numeric_limits<int32_t>::max());
}

static int ReadGuestCString(uint64_t addr, char* out, size_t out_size) {
	if (addr == 0) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	const auto* src = reinterpret_cast<const char*>(addr);
	for (size_t pos = 0; pos < out_size; pos++) {
		if (addr > std::numeric_limits<uint64_t>::max() - pos) {
			return LibKernel::KERNEL_ERROR_EFAULT;
		}
		out[pos] = src[pos];
		if (out[pos] == '\0') {
			return OK;
		}
	}

	return LibKernel::KERNEL_ERROR_ENAMETOOLONG;
}

static void RegisterHostPathLocked(uint32_t file_id, const std::filesystem::path& host_path,
                                   uint64_t file_size, bool is_dir) {
	g_files[file_id]      = host_path;
	g_file_sizes[file_id] = is_dir ? 0 : file_size;
}

static void RegisterHostPath(uint32_t file_id, const std::filesystem::path& host_path, uint64_t file_size,
                             bool is_dir) {
	std::scoped_lock lock(g_mutex);
	RegisterHostPathLocked(file_id, host_path, file_size, is_dir);
}

static bool TryGetHostPath(uint32_t file_id, std::filesystem::path* out) {
	std::scoped_lock lock(g_mutex);
	const auto       it = g_files.find(file_id);
	if (it == g_files.end()) {
		return false;
	}
	*out = it->second;
	return true;
}

static bool TryGetHostFileSize(uint32_t file_id, uint64_t* out) {
	std::scoped_lock lock(g_mutex);
	const auto       it = g_file_sizes.find(file_id);
	if (it == g_file_sizes.end()) {
		return false;
	}
	*out = it->second;
	return true;
}

// Mounts can appear after a failed lookup (e.g. additional content), so forget negative results.
void InvalidateFailedResolves() {
	std::scoped_lock lock(g_mutex);
	for (auto it = g_resolved_paths.begin(); it != g_resolved_paths.end();) {
		it = it->second.result != OK ? g_resolved_paths.erase(it) : std::next(it);
	}
}

// KYTY_APR_ONE_QUERY=1 (default off; TheCruZ/KytyPS5-GTA 102766ce): a path's first resolution asks
// the host once (File::GetInfo: exists, file or not, size) instead of up to three times. Same result.
static bool AprOneQueryEnabled() {
	static const bool enabled = [] {
		const auto* value = std::getenv("KYTY_APR_ONE_QUERY");
		return value != nullptr && std::strcmp(value, "1") == 0;
	}();
	return enabled;
}

static int ResolveOnePath(const char* guest_path, uint32_t* id, uint64_t* size) {
	if (guest_path == nullptr || guest_path[0] == '\0') {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	ResolvedPathInfo  info {};
	const std::string path(guest_path);
	bool              found = false;
	{
		std::scoped_lock lock(g_mutex);
		const auto       it = g_resolved_paths.find(path);
		if (it != g_resolved_paths.end()) {
			info  = it->second;
			found = true;
		}
	}

	if (!found) {
		const auto real_path = LibKernel::FileSystem::GetRealFilename(path);
		info.file_id         = AprShared::ComputeFileId(guest_path);
		info.host_path       = real_path;

		if (AprOneQueryEnabled()) {
			// One attribute query per path: games resolve every file of their package this way
			// (Demon's Souls ~224,000 at boot, a query each for directory, file and size before).
			// Upstream b0c6b0b0b/1a24e34e8 made the one query the only path; ours keeps the switch.
			if (const auto host = Common::File::GetInfo(real_path); host && host->is_file) {
				info.file_size = host->size;
			} else if (host || Common::File::IsDirectoryExisting(real_path)) {
				info.is_dir    = true;
				info.file_size = 0x10000;
			} else {
				info.result = LibKernel::KERNEL_ERROR_ENOENT;
			}
		} else if (Common::File::IsDirectoryExisting(real_path)) {
			info.is_dir    = true;
			info.file_size = 0x10000;
		} else if (Common::File::IsFileExisting(real_path)) {
			info.file_size = Common::File::Size(real_path);
		} else {
			info.result = LibKernel::KERNEL_ERROR_ENOENT;
		}

		bool log_missing = false;
		{
			std::scoped_lock lock(g_mutex);
			auto [it, inserted] = g_resolved_paths.emplace(path, info);
			if (!inserted) {
				info = it->second;
			} else if (info.result == OK) {
				// Allocate once under the cache lock (upstream e43aadf75 adds the exhaustion check).
				if (!AprShared::UseHashedFileIds()) {
					if (AprShared::g_next_file_id == 0xffffffffu) {
						info.result = it->second.result = LibKernel::KERNEL_ERROR_ENFILE;
					} else {
						info.file_id = it->second.file_id = AprShared::g_next_file_id++;
					}
				}
				if (info.result == OK) {
					RegisterHostPathLocked(info.file_id, info.host_path, info.file_size, info.is_dir);
				}
			} else if (info.result == LibKernel::KERNEL_ERROR_ENOENT) {
				log_missing = true;
			}
		}
		if (!log_missing && info.result == OK && path.starts_with("/addcont")) {
			LOGF("\tAPR resolve: %s -> %s (%" PRIu64 " bytes)\n", guest_path,
			     Common::PathToString(info.host_path).c_str(), info.file_size);
		}
		if (log_missing) {
			LOGF("\tAPR resolve missing path: %s -> %s\n", guest_path, Common::PathToString(info.host_path).c_str());
		}
	} else if (info.result == OK && AprShared::UseHashedFileIds()) {
		// A hashed id is shared by colliding paths: the last resolved one serves its reads.
		AprShared::RegisterHostPath(info.file_id, info.host_path, info.file_size, info.is_dir);
	}

	if (info.result != OK) {
		return info.result;
	}

	if (id != nullptr) {
		if (!AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(id), sizeof(*id), true)) {
			return LibKernel::KERNEL_ERROR_EFAULT;
		}
		*id = info.file_id;
	}

	if (size != nullptr) {
		if (!AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(size), sizeof(*size), true)) {
			return LibKernel::KERNEL_ERROR_EFAULT;
		}
		*size = info.file_size;
	}

	return OK;
}

static int ResolvePathsCommon(const char* const* path_list, uint32_t count, uint32_t* ids,
                              uint64_t* sizes, uint32_t* error_index, const char* prefix, int* results) {
	if (path_list == nullptr || count == 0 || count > 1024 ||
	    (ids == nullptr && sizes == nullptr && results == nullptr)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	if (error_index != nullptr &&
	    !AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(error_index), sizeof(*error_index),
	                                  true)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (ids != nullptr && !AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(ids),
	                                                    count * sizeof(*ids), true)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (sizes != nullptr && !AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(sizes),
	                                                      count * sizeof(*sizes), true)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (results != nullptr && !AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(results),
	                                                        count * sizeof(*results), true)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	if (!IsValidGuestRange(reinterpret_cast<uint64_t>(path_list), count * sizeof(*path_list))) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	char prefix_buf[1024] {};
	if (prefix != nullptr) {
		const int result = ReadGuestCString(reinterpret_cast<uint64_t>(prefix), prefix_buf,
		                                   sizeof(prefix_buf));
		if (result != OK) {
			return result;
		}
	}
	const auto prefix_size   = std::strlen(prefix_buf);
	uint32_t   success_count = 0;
	for (uint32_t i = 0; i < count; i++) {
		char resolved_path[1024] {};
		// Concatenate the prefix literally, including an empty prefix.
		std::memcpy(resolved_path, prefix_buf, prefix_size);
		int result = ReadGuestCString(reinterpret_cast<uint64_t>(path_list[i]),
		                             resolved_path + prefix_size, sizeof(resolved_path) - prefix_size);
		if (result == OK) {
			result = ResolveOnePath(resolved_path, ids != nullptr ? &ids[i] : nullptr,
			                        sizes != nullptr ? &sizes[i] : nullptr);
		}

		if (results != nullptr) {
			results[i] = result;
		}
		if (result == OK) {
			success_count++;
		} else {
			if (ids != nullptr) {
				ids[i] = 0xffffffffu;
			}
			if (sizes != nullptr) {
				sizes[i] = 0;
			}
			if (error_index != nullptr) {
				*error_index = static_cast<uint32_t>(i);
			}
			if (results == nullptr) {
				return result;
			}
		}
	}

	return results != nullptr ? static_cast<int>(success_count) : OK;
}

static uint32_t AllocateSubmissionId(uint64_t command_buffer, uint64_t result) {
	std::scoped_lock lock(g_mutex);

	auto id = g_next_submission_id++;
	if (id == 0) {
		id = g_next_submission_id++;
	}
	g_submissions[id] = SubmissionState {command_buffer, result};
	return id;
}

static void SetSubmissionResult(uint32_t submission_id, int32_t execution_result,
                                uint32_t error_offset) {
	std::scoped_lock lock(g_mutex);
	auto             it = g_submissions.find(submission_id);
	if (it != g_submissions.end()) {
		it->second.execution_result = execution_result;
		it->second.error_offset     = error_offset;
	}
}

// Marks a submission whose buffer continues on an AMPR engine thread.
static void SetSubmissionPending(uint32_t submission_id) {
	std::scoped_lock lock(g_mutex);
	auto             it = g_submissions.find(submission_id);
	if (it != g_submissions.end()) {
		it->second.pending = true;
	}
}

// The engine thread finished the buffer: records its result and wakes waiters.
static void FinishPendingSubmission(uint32_t submission_id, int32_t execution_result,
                                    uint32_t error_offset) {
	{
		std::scoped_lock lock(g_mutex);
		auto             it = g_submissions.find(submission_id);
		if (it != g_submissions.end()) {
			it->second.execution_result = execution_result;
			it->second.error_offset     = error_offset;
			it->second.pending          = false;
		}
	}
	g_submission_cv.notify_all();
}

static bool CompleteSubmission(uint32_t submission_id, SubmissionState* state) {
	std::unique_lock lock(g_mutex);
	auto             it = g_submissions.find(submission_id);
	if (it == g_submissions.end()) {
		return false;
	}
	if (it->second.pending) {
		HangWatchdog::Scope wait("ampr-submission-wait", submission_id, 0);
		// The engine caps each of its waits (AMPR_ENGINE_WAIT_CAP), so this ends; a warning every
		// 10 s names a submission that takes that long.
		const auto pending_done = [&] {
			it = g_submissions.find(submission_id);
			return it == g_submissions.end() || !it->second.pending;
		};
		for (uint32_t waited_s = 10; !g_submission_cv.wait_for(lock, std::chrono::seconds(10), pending_done);
		     waited_s += 10) {
			LOGF("\tAMPR submission %u still pending after %u s (its engine waits on a record)\n",
			     submission_id, waited_s);
		}
		if (it == g_submissions.end()) {
			return false;
		}
	}
	if (state != nullptr) {
		*state = it->second;
	}
	g_submissions.erase(it);
	return true;
}

static int WriteResult(void* result, int32_t execution_result = 0, uint32_t error_offset = 0) {
	if (result == nullptr) {
		return OK;
	}
	ResultBuffer res {};
	res.result      = execution_result;
	res.errorOffset = error_offset;
	if (!WriteGuest(reinterpret_cast<uint64_t>(result), res)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	return OK;
}

} // namespace AprShared

namespace LibAmpr::Ampr {
// KYTY_AMPR_ASYNC (default 1): a submitted buffer runs on the submitting thread until a wait
// record is not yet satisfied; the rest of it then continues on its engine's thread (APR or AMM,
// in submission order per priority) and the submit call returns, as it does on hardware. Later
// submissions of that engine and priority queue behind it; the engine thread waits as long as a
// wait takes. Without this the submitting thread blocked for up to a second per
// unsatisfied wait (a value it would only produce after the submit returned), and the reads after
// the wait ran before the AMM maps they depend on.
enum class AmprEngine : uint8_t { Apr = 0, Amm = 1 };
struct AsyncSubmit {
	AmprEngine engine        = AmprEngine::Apr;
	uint32_t   submission_id = 0; // 0: none (plain submit)
	uint64_t   result        = 0; // guest result buffer written on completion, 0: none
	uint32_t   priority      = 0; // the submission's priority queue on its engine
	bool       deferred      = false;
};
static int ExecuteAprCommandBuffer(uint64_t command_buffer, int32_t* execution_result,
                                   uint32_t* error_offset,
                                   Profiler::LoadingAprSubmission* diagnostic = nullptr,
                                   AsyncSubmit* async = nullptr);
}

namespace LibKernelApr {

LIB_VERSION("libkernel", 1, "libkernel", 1, 1);

namespace Apr {

// TODO: change helper name
static int KernelSyscallResult(int result) {
	if (result >= OK) {
		return result;
	}

	// TODO: actually __error() thread local
	*Posix::GetErrorAddr() = LibKernel::KernelToPosix(result);
	return -1;
}

static int KYTY_SYSV_ABI ResolveFilepathsToIds(const char* const* path_list, uint32_t count, uint32_t* ids,
                                               uint32_t* error_index) {
	PRINT_NAME();

	return KernelSyscallResult(AprShared::ResolvePathsCommon(path_list, count, ids, nullptr,
	                                                         error_index, nullptr, nullptr));
}

static int KYTY_SYSV_ABI GetFileStat(uint32_t file_id, LibKernel::FileSystem::FileStat* st) {
	PRINT_NAME();

	if (st == nullptr) {
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_EINVAL);
	}

	std::filesystem::path host_path;
	if (!AprShared::TryGetHostPath(file_id, &host_path)) {
		LOGF("\tAPR stat failed for unknown file id: 0x%08" PRIx32 "\n", file_id);
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_ENOENT);
	}
	if (!AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(st), sizeof(*st), true)) {
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_EFAULT);
	}

	return KernelSyscallResult(LibKernel::FileSystem::StatHostPath(host_path, st));
}

static int KYTY_SYSV_ABI GetFileSize(uint32_t file_id, uint64_t* size) {
	PRINT_NAME();

	if (size == nullptr) {
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_EINVAL);
	}
	if (!AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(size), sizeof(*size), true)) {
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_EFAULT);
	}

	std::filesystem::path host_path;
	if (!AprShared::TryGetHostPath(file_id, &host_path)) {
		LOGF("\tAPR size failed for unknown file id: 0x%08" PRIx32 "\n", file_id);
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_ENOENT);
	}

	uint64_t cached_size = 0;
	if (AprShared::TryGetHostFileSize(file_id, &cached_size)) {
		*size = cached_size;
		return OK;
	}

	if (Common::File::IsDirectoryExisting(host_path)) {
		*size = 0;
		return OK;
	}
	if (!Common::File::IsFileExisting(host_path)) {
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_ENOENT);
	}

	*size = Common::File::Size(host_path);
	return OK;
}

static int KYTY_SYSV_ABI ResolveFilepathsToIdsAndFileSizes(const char* const* path_list, uint32_t count,
                                                           uint32_t* ids, uint64_t* sizes,
                                                           uint32_t* error_index) {
	PRINT_NAME();

	return KernelSyscallResult(
	    AprShared::ResolvePathsCommon(path_list, count, ids, sizes, error_index, nullptr, nullptr));
}

static int KYTY_SYSV_ABI ResolveFilepathsWithPrefixToIds(const char* prefix, const char* const* path_list,
                                                         uint32_t count, uint32_t* ids,
                                                         uint32_t* error_index) {
	PRINT_NAME();

	return KernelSyscallResult(AprShared::ResolvePathsCommon(path_list, count, ids, nullptr,
	                                                         error_index, prefix, nullptr));
}

static int KYTY_SYSV_ABI ResolveFilepathsWithPrefixToIdsAndFileSizes(const char* prefix,
                                                                     const char* const* path_list,
                                                                     uint32_t count, uint32_t* ids,
                                                                     uint64_t* sizes,
                                                                     uint32_t* error_index) {
	PRINT_NAME();

	return KernelSyscallResult(AprShared::ResolvePathsCommon(path_list, count, ids, sizes,
	                                                         error_index, prefix, nullptr));
}

static int KYTY_SYSV_ABI ResolveFilepathsToIdsForEach(const char* const* path_list, uint32_t count,
                                                      uint32_t* ids, int* results) {
	PRINT_NAME();

	return KernelSyscallResult(
	    AprShared::ResolvePathsCommon(path_list, count, ids, nullptr, nullptr, nullptr, results));
}

static int KYTY_SYSV_ABI ResolveFilepathsToIdsAndFileSizesForEach(const char* const* path_list,
                                                                  uint32_t count, uint32_t* ids,
                                                                  uint64_t* sizes, int* results) {
	PRINT_NAME();

	return KernelSyscallResult(
	    AprShared::ResolvePathsCommon(path_list, count, ids, sizes, nullptr, nullptr, results));
}

static int KYTY_SYSV_ABI ResolveFilepathsWithPrefixToIdsForEach(const char* prefix,
                                                                const char* const* path_list,
                                                                uint32_t count, uint32_t* ids,
                                                                int* results) {
	PRINT_NAME();

	return KernelSyscallResult(AprShared::ResolvePathsCommon(path_list, count, ids, nullptr,
	                                                         nullptr, prefix, results));
}

static int KYTY_SYSV_ABI ResolveFilepathsWithPrefixToIdsAndFileSizesForEach(
    const char* prefix, const char* const* path_list, uint32_t count, uint32_t* ids, uint64_t* sizes,
    int* results) {
	PRINT_NAME();

	return KernelSyscallResult(
	    AprShared::ResolvePathsCommon(path_list, count, ids, sizes, nullptr, prefix, results));
}

static int KYTY_SYSV_ABI SubmitCommandBufferAndGetResult(void*     command_buffer, uint64_t argument,
                                                         void*     result,
                                                         uint32_t* out_submission_id) {
	PRINT_NAME();
	HangTrace::SetGuestCaller(reinterpret_cast<uint64_t>(__builtin_return_address(0)));
	Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprSubmitAndGetResult);
	AprShared::LoadingSubmissionDiagnostic diagnostic(
	    1, reinterpret_cast<uint64_t>(command_buffer), argument, reinterpret_cast<uint64_t>(result),
	    reinterpret_cast<uint64_t>(out_submission_id));

	if (command_buffer == nullptr) {
		return KernelSyscallResult(diagnostic.Return(LibKernel::KERNEL_ERROR_EINVAL));
	}

	const auto command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	const auto id =
	    AprShared::AllocateSubmissionId(command_buffer_addr, reinterpret_cast<uint64_t>(result));
	diagnostic.SetId(id);

	int32_t  execution_result = OK;
	uint32_t error_offset     = 0;
	LibAmpr::Ampr::AsyncSubmit async {LibAmpr::Ampr::AmprEngine::Apr, id,
	                                  reinterpret_cast<uint64_t>(result),
	                                  static_cast<uint32_t>(argument)};
	auto submit_result = LibAmpr::Ampr::ExecuteAprCommandBuffer(command_buffer_addr,
	                                                            &execution_result, &error_offset,
	                                                            diagnostic.Get(), &async);
	if (submit_result != OK) {
		return KernelSyscallResult(diagnostic.Return(submit_result));
	}
	if (!async.deferred) {
		AprShared::SetSubmissionResult(id, execution_result, error_offset);
	}

	if (out_submission_id != nullptr) {
		if (!AprShared::WriteGuest(reinterpret_cast<uint64_t>(out_submission_id), id)) {
			return KernelSyscallResult(diagnostic.Return(LibKernel::KERNEL_ERROR_EFAULT));
		}
	}

	// A deferred buffer's result is written by its engine thread when it completes.
	return KernelSyscallResult(diagnostic.Return(
	    async.deferred ? OK : AprShared::WriteResult(result, execution_result, error_offset)));
}

static int KYTY_SYSV_ABI SubmitCommandBuffer(void* command_buffer, uint64_t argument) {
	PRINT_NAME();
	HangTrace::SetGuestCaller(reinterpret_cast<uint64_t>(__builtin_return_address(0)));
	Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprSubmitPlain);
	AprShared::LoadingSubmissionDiagnostic diagnostic(
	    0, reinterpret_cast<uint64_t>(command_buffer), argument);

	if (command_buffer == nullptr) {
		return KernelSyscallResult(diagnostic.Return(LibKernel::KERNEL_ERROR_EINVAL));
	}

	int32_t                    execution_result = OK;
	uint32_t                   error_offset     = 0;
	LibAmpr::Ampr::AsyncSubmit async {LibAmpr::Ampr::AmprEngine::Apr, 0, 0,
	                                  static_cast<uint32_t>(argument)};
	return KernelSyscallResult(diagnostic.Return(LibAmpr::Ampr::ExecuteAprCommandBuffer(
	    reinterpret_cast<uint64_t>(command_buffer), &execution_result, &error_offset, diagnostic.Get(),
	    &async)));
}

static int KYTY_SYSV_ABI SubmitCommandBufferAndGetId(void*     command_buffer, uint64_t argument,
                                                     uint32_t* out_submission_id) {
	PRINT_NAME();
	HangTrace::SetGuestCaller(reinterpret_cast<uint64_t>(__builtin_return_address(0)));
	Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprSubmitAndGetId);
	AprShared::LoadingSubmissionDiagnostic diagnostic(
	    2, reinterpret_cast<uint64_t>(command_buffer), argument, 0,
	    reinterpret_cast<uint64_t>(out_submission_id));

	if (command_buffer == nullptr || out_submission_id == nullptr) {
		return KernelSyscallResult(diagnostic.Return(LibKernel::KERNEL_ERROR_EINVAL));
	}

	const auto command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	const auto id                  = AprShared::AllocateSubmissionId(command_buffer_addr, 0);
	diagnostic.SetId(id);

	int32_t  execution_result = OK;
	uint32_t error_offset     = 0;
	LibAmpr::Ampr::AsyncSubmit async {LibAmpr::Ampr::AmprEngine::Apr, id, 0,
	                                  static_cast<uint32_t>(argument)};
	auto submit_result = LibAmpr::Ampr::ExecuteAprCommandBuffer(command_buffer_addr,
	                                                            &execution_result, &error_offset,
	                                                            diagnostic.Get(), &async);
	if (submit_result != OK) {
		return KernelSyscallResult(diagnostic.Return(submit_result));
	}
	if (!async.deferred) {
		AprShared::SetSubmissionResult(id, execution_result, error_offset);
	}

	if (!AprShared::WriteGuest(reinterpret_cast<uint64_t>(out_submission_id), id)) {
		return KernelSyscallResult(diagnostic.Return(LibKernel::KERNEL_ERROR_EFAULT));
	}

	return diagnostic.Return(OK);
}

static int KYTY_SYSV_ABI WaitCommandBuffer(uint32_t submission_id) {
	PRINT_NAME();

	AprShared::SubmissionState state {};
	if (!AprShared::CompleteSubmission(submission_id, &state)) {
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprWaitUnknownId);
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_ESRCH);
	}
	Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprWaitCompleted);
	if (state.result != 0) {
		return KernelSyscallResult(AprShared::WriteResult(
		    reinterpret_cast<void*>(state.result), state.execution_result, state.error_offset));
	}
	return OK;
}

} // namespace Apr

LIB_DEFINE(InitLibKernel_1_Apr) {
	LIB_FUNC("WT-5NKy42fw", Apr::ResolveFilepathsToIds);
	LIB_FUNC("ApkYaHb8Sek", Apr::GetFileStat);
	LIB_FUNC("WvEu7yl3Ivg", Apr::GetFileSize);
	LIB_FUNC("gEpBkcwxUjw", Apr::ResolveFilepathsToIdsAndFileSizes);
	LIB_FUNC("i3HWvW35jao", Apr::ResolveFilepathsWithPrefixToIds);
	LIB_FUNC("w5fcCG+t31g", Apr::ResolveFilepathsWithPrefixToIdsAndFileSizes);
	LIB_FUNC("eYAh2vlCY-U", Apr::ResolveFilepathsToIdsForEach);
	LIB_FUNC("QzB4O+bJQyA", Apr::ResolveFilepathsToIdsAndFileSizesForEach);
	LIB_FUNC("VB-BtuIW8Xc", Apr::ResolveFilepathsWithPrefixToIdsForEach);
	LIB_FUNC("C+Khtbbx2g8", Apr::ResolveFilepathsWithPrefixToIdsAndFileSizesForEach);
	LIB_FUNC("ASoW5WE-UPo", Apr::SubmitCommandBufferAndGetResult);
	LIB_FUNC("rqwFKI4PAiM", Apr::WaitCommandBuffer);
	LIB_FUNC("eE4Szl8sil8", Apr::SubmitCommandBuffer);
	LIB_FUNC("qvMUCyyaCSI", Apr::SubmitCommandBufferAndGetId);
}

} // namespace LibKernelApr

namespace LibAmpr {

LIB_VERSION("Ampr", 1, "Ampr", 1, 1);

namespace Ampr {

constexpr uint64_t COMMAND_BUFFER_TYPE_OFFSET    = 0x00;
constexpr uint64_t COMMAND_BUFFER_OFFSET_OFFSET  = 0x04;
constexpr uint64_t COMMAND_BUFFER_NUM_OFFSET     = 0x08;
constexpr uint64_t COMMAND_BUFFER_SIZE_OFFSET    = 0x0c;
constexpr uint64_t COMMAND_BUFFER_DATA_OFFSET    = 0x10;
constexpr uint64_t COMMAND_BUFFER_SIZE           = 0x18;
constexpr uint64_t APR_COMMAND_BUFFER_MAP_OFFSET = 0x18;
constexpr uint64_t APR_COMMAND_BUFFER_SG_OFFSET  = 0x20;
constexpr uint32_t COMMAND_BUFFER_SIZE_MAX       = 64 * 1024 * 1024;
constexpr uint64_t READ_FILE_RECORD_SIZE         = 0x14;
constexpr uint64_t READ_FILE_RECORD_SIZE_EXT     = 0x18;
constexpr uint64_t READ_GATHER_RECORD_SIZE       = 0x08;
constexpr uint64_t READ_GATHER_RECORD_SIZE_EXT   = 0x0c;
constexpr uint64_t READ_SCATTER_RECORD_SIZE      = 0x0c;
constexpr uint64_t READ_GATHER_SCATTER_SIZE      = 0x10;
constexpr uint64_t READ_GATHER_SCATTER_SIZE_EXT  = 0x14;
constexpr uint64_t RESET_GATHER_SCATTER_SIZE     = 0x04;
constexpr uint64_t KERNEL_EVENT_RECORD_SIZE      = 0x20;
constexpr uint64_t APR_MAP_BEGIN_RECORD_SIZE     = 0x0c;
constexpr uint64_t APR_MAP_DIRECT_BEGIN_SIZE     = 0x10;
constexpr uint64_t APR_MAP_END_RECORD_SIZE       = 0x04;
constexpr uint64_t AMM_MAP_RECORD_SIZE           = 0x20;
constexpr uint64_t AMM_MAP_AS_PRT_RECORD_SIZE    = 0x0c;
constexpr int AMM_ERROR_OUT_OF_PA_PAGES = static_cast<int>(0x8191200au);
constexpr uint64_t AMM_MAP_DIRECT_RECORD_SIZE    = 0x30;
constexpr uint64_t AMM_UNMAP_RECORD_SIZE         = 0x20;
constexpr uint64_t AMM_PAGE_SIZE                 = 0x4000;
constexpr int      AMM_MAP_FIXED                 = 0x10;
constexpr int      AMM_USAGE_DIRECT              = 0;
constexpr int      AMM_USAGE_AUTO                = 1;
constexpr int      PROT_CPU_READ                 = 0x01;
constexpr int      PROT_CPU_WRITE                = 0x02;
constexpr int      PROT_CPU_EXEC                 = 0x04;
constexpr int      PROT_GPU_READ                 = 0x10;
constexpr int      PROT_GPU_WRITE                = 0x20;
constexpr int      PROT_AMPR_READ                = 0x40;
constexpr int      PROT_AMPR_WRITE               = 0x80;
constexpr int      PROT_ACP_READ                 = 0x100;
constexpr int      PROT_ACP_WRITE                = 0x200;
constexpr uint64_t AMM_VA_SIZE                   = LibKernel::Memory::kAmmWindowSize;
constexpr uint64_t APR_MAX_READ_LENGTH           = 0x0000000100000000ull;
constexpr uint64_t APR_MAX_FILE_OFFSET           = 0x0000010000000000ull;
constexpr uint64_t APR_MAX_APP_ADDRESS           = 0x0000f00000000000ull;
constexpr uint64_t APR_HOST_READ_CHUNK_SIZE      = 4 * 1024 * 1024;
constexpr uint32_t APR_TYPE_GATHER_SCATTER_VALID = 0x00010000;
constexpr uint32_t APR_TYPE_MAP_ACTIVE           = 0x00020000;

enum class AmmCommandKind : uint32_t {
	MapAuto,
	MapDirect,
	Unmap,
	MapAsPrt,
	AllocatePaForPrt,
};

struct CommandBufferState {
	uint64_t buffer           = 0;
	uint64_t size             = 0;
	uint64_t write_offset     = 0;
	bool     header_validated = false;
	bool     buffer_validated = false;
	// AMM submission order (AmmOrder), set when an AMM buffer is submitted.
	uint64_t submit_seq       = 0;
	uint64_t streaming_seq    = 0;
	// Diagnostic identity only. Mutated under the existing command-buffer mutex;
	// these values never participate in command execution or guest-visible state.
	uint64_t diagnostic_generation = 0;
	uint64_t diagnostic_append_serial = 0;
	uint64_t diagnostic_submits = 0;
	uint64_t diagnostic_last_submit_serial = 0;
	uint64_t diagnostic_unchanged_submits = 0;
	struct ReadFileCommand {
		uint64_t record_offset = 0;
		uint32_t file_id       = 0;
		uint64_t destination   = 0;
		uint64_t size          = 0;
		uint64_t file_offset   = 0;
	};
	struct KernelEventCommand {
		uint64_t record_offset = 0;
		uint64_t eq            = 0;
		int32_t  id            = 0;
		uint64_t data          = 0;
	};
	struct WriteAddressCommand {
		uint64_t record_offset = 0;
		uint64_t address       = 0;
		uint64_t value         = 0;
	};
	struct AmmMapCommand {
		uint64_t       record_offset = 0;
		AmmCommandKind kind          = AmmCommandKind::MapAuto;
		uint64_t       va            = 0;
		uint64_t       dmem_offset   = 0;
		uint64_t       size          = 0;
		int32_t        type          = 0;
		int32_t        prot          = 0;
		uint8_t        gpu_mask_id   = 0;
	};
	// Counter-bank, timestamp and wait commands. Executed in record order together
	// with every other command kind; see ExecuteSyncCommand().
	enum class SyncKind : uint32_t {
		WriteCounter,
		WaitOnCounter,
		WaitOnAddress,
		WriteAddressFromCounter,
		WriteAddressFromCounterPair,
		WriteAddressFromTimeCounter,
	};
	struct SyncCommand {
		uint64_t record_offset = 0;
		SyncKind kind          = SyncKind::WriteCounter;
		uint8_t  counter_index = 0;
		uint8_t  access        = 0; // CounterBank::ACCESS_*
		uint8_t  op            = 0; // CounterBank::WRITE_* or CounterBank::COMPARE_*
		uint8_t  mask_op       = 0; // CounterBank::MASK_*
		uint64_t value         = 0; // write operand or wait reference
		uint64_t mask          = 0; // wait-on-counter AND mask
		uint64_t address       = 0; // guest address read (wait) or written (write-address)
	};
	std::vector<ReadFileCommand>     read_file_commands;
	std::vector<KernelEventCommand>  kernel_event_commands;
	std::vector<WriteAddressCommand> write_address_commands;
	std::vector<AmmMapCommand>       amm_map_commands;
	std::vector<SyncCommand>         sync_commands;
	bool                             gather_scatter_valid       = false;
	uint32_t                         gather_scatter_file_id     = 0;
	uint64_t                         gather_scatter_destination = 0;
	uint64_t                         gather_scatter_file_offset = 0;
};

// Automatic AMM backing (map-auto commands). The pool holds the direct memory given with
// AMM_USAGE_AUTO; a map-auto takes free pieces of it, and an unmap (or a map over the range)
// returns them. Before, the pool was a bump allocator that never took memory back, so streaming
// ran out of direct memory after a few minutes (Miles Morales: map-auto EAGAIN, then an APR read
// into the unmapped range).
struct AmmAutoRun {
	uint64_t dmem = 0;
	uint64_t size = 0;
};

struct AmmVirtualAddressRanges {
	uint64_t va_start          = 0;
	uint64_t va_end            = 0;
	uint64_t multimap_va_start = 0;
	uint64_t multimap_va_end   = 0;
};

struct AmmUsageStatsData {
	uint64_t size_in_bytes                                    = 0;
	uint16_t num_page_table_pool_entries                      = 0;
	uint16_t snapshot_page_table_pool_allocated_entries       = 0;
	uint16_t high_watermark_allocated_page_table_pool_entries = 0;
	uint16_t reserved1                                        = 0;
	uint32_t ring_idle_flags                                  = 0;
};
static_assert(sizeof(AmmUsageStatsData) == 0x18);

static std::mutex                                       g_command_buffer_mutex;
static std::unordered_map<uint64_t, CommandBufferState> g_command_buffers;
static std::unordered_map<uint64_t, uint64_t>           g_command_buffer_aliases;
static std::mutex                                       g_amm_auto_pool_mutex;
static std::map<uint64_t, uint64_t>                     g_amm_auto_free; // dmem start -> size
static std::map<uint64_t, AmmAutoRun>                   g_amm_auto_runs; // va start -> backing
using CommandBufferIterator = std::unordered_map<uint64_t, CommandBufferState>::iterator;
static std::atomic<uint64_t> g_diagnostic_generation {0};

static uint64_t NewDiagnosticGeneration() {
	return Profiler::LoadingEnabled()
	           ? g_diagnostic_generation.fetch_add(1, std::memory_order_relaxed) + 1
	           : 0;
}

static bool HasQueuedCommands(const CommandBufferState& state) {
	return !state.read_file_commands.empty() || !state.kernel_event_commands.empty() ||
	       !state.write_address_commands.empty() || !state.amm_map_commands.empty() ||
	       !state.sync_commands.empty();
}

static void RegisterCommandBufferAliasLocked(uint64_t command_buffer, uint64_t buffer) {
	for (auto it = g_command_buffer_aliases.begin(); it != g_command_buffer_aliases.end();) {
		if (it->second == command_buffer) {
			it = g_command_buffer_aliases.erase(it);
		} else {
			++it;
		}
	}

	if (buffer != 0 && buffer != command_buffer) {
		g_command_buffer_aliases[buffer] = command_buffer;
	}
}

static void EraseCommandBufferStateLocked(uint64_t command_buffer) {
	g_command_buffers.erase(command_buffer);
	for (auto it = g_command_buffer_aliases.begin(); it != g_command_buffer_aliases.end();) {
		if (it->first == command_buffer || it->second == command_buffer) {
			it = g_command_buffer_aliases.erase(it);
		} else {
			++it;
		}
	}
}

static bool AddU64(uint64_t a, uint64_t b, uint64_t* out) {
	if (out == nullptr || std::numeric_limits<uint64_t>::max() - a < b) {
		return false;
	}

	*out = a + b;
	return true;
}

static bool IsValidAprFileOffset(uint64_t file_offset) {
	return file_offset < APR_MAX_FILE_OFFSET;
}

static bool IsValidAprReadSize(uint64_t size) {
	return size != 0 && size <= APR_MAX_READ_LENGTH;
}

static bool IsValidAprReadRange(uint64_t destination, uint64_t size) {
	return IsValidAprReadSize(size) && destination <= APR_MAX_APP_ADDRESS &&
	       APR_MAX_APP_ADDRESS - destination >= size;
}

static uint64_t KernelErrorU64(int error) {
	return static_cast<uint32_t>(error);
}

template <typename T>
static T ReadCommandBufferUnchecked(uint64_t addr) {
	T value {};
	std::memcpy(&value, reinterpret_cast<const void*>(addr), sizeof(value));
	return value;
}

template <typename T>
static void WriteCommandBufferUnchecked(uint64_t addr, const T& value) {
	std::memcpy(reinterpret_cast<void*>(addr), &value, sizeof(value));
}

static bool ValidateCommandBufferHeader(uint64_t            command_buffer,
                                        CommandBufferState* state = nullptr) {
	if (state != nullptr && state->header_validated) {
		return true;
	}
	if (!AprShared::IsValidGuestRange(command_buffer, COMMAND_BUFFER_SIZE, true)) {
		return false;
	}
	if (state != nullptr) {
		state->header_validated = true;
	}
	return true;
}

static bool ValidateCommandBufferBacking(CommandBufferState* state) {
	if (state == nullptr || state->buffer == 0 || state->size == 0) {
		return false;
	}
	if (state->buffer_validated) {
		return true;
	}
	if (!AprShared::IsValidGuestRange(state->buffer, state->size, true)) {
		return false;
	}
	state->buffer_validated = true;
	return true;
}

static bool LoadCommandBufferStateFromGuest(uint64_t command_buffer, CommandBufferState* state) {
	if (state == nullptr || !ValidateCommandBufferHeader(command_buffer)) {
		return false;
	}

	CommandBufferState loaded {};
	loaded.buffer =
	    ReadCommandBufferUnchecked<uint64_t>(command_buffer + COMMAND_BUFFER_DATA_OFFSET);
	loaded.size = ReadCommandBufferUnchecked<uint32_t>(command_buffer + COMMAND_BUFFER_SIZE_OFFSET);
	loaded.write_offset =
	    ReadCommandBufferUnchecked<uint32_t>(command_buffer + COMMAND_BUFFER_OFFSET_OFFSET);
	loaded.header_validated = true;
	loaded.diagnostic_generation = NewDiagnosticGeneration();
	*state                  = loaded;
	return true;
}

static bool GetOrCreateCommandBufferStateLocked(uint64_t               command_buffer,
                                                CommandBufferIterator* out) {
	if (out == nullptr) {
		return false;
	}

	auto it = g_command_buffers.find(command_buffer);
	if (it == g_command_buffers.end()) {
		CommandBufferState state {};
		if (!LoadCommandBufferStateFromGuest(command_buffer, &state)) {
			return false;
		}
		it = g_command_buffers.emplace(command_buffer, state).first;
	}

	*out = it;
	return true;
}

static bool EnsureCommandBufferRecordSpace(uint64_t command_buffer, CommandBufferState* state,
                                           uint64_t record_size) {
	if (state == nullptr || record_size == 0 ||
	    !ValidateCommandBufferHeader(command_buffer, state) || state->buffer == 0 ||
	    record_size > state->size || state->write_offset > state->size - record_size) {
		return false;
	}

	return ValidateCommandBufferBacking(state);
}

static bool CommitCommandBufferRecord(uint64_t command_buffer, CommandBufferState* state,
                                      uint64_t record_size) {
	if (state == nullptr) {
		return false;
	}

	state->write_offset += record_size;
	if (state->write_offset > std::numeric_limits<uint32_t>::max()) {
		return false;
	}

	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_OFFSET_OFFSET,
	                            static_cast<uint32_t>(state->write_offset));
	const auto num =
	    ReadCommandBufferUnchecked<int32_t>(command_buffer + COMMAND_BUFFER_NUM_OFFSET);
	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_NUM_OFFSET, num + 1);
	if (Profiler::LoadingEnabled()) ++state->diagnostic_append_serial;
	return true;
}

static void UpdateCommandBufferTypeFlagsUnchecked(uint64_t command_buffer, uint32_t set_bits,
                                                  uint32_t clear_bits) {
	auto type = ReadCommandBufferUnchecked<uint32_t>(command_buffer + COMMAND_BUFFER_TYPE_OFFSET);
	type |= set_bits;
	type &= ~clear_bits;
	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_TYPE_OFFSET, type);
}

static uint64_t AprReadFileRecordSize(uint64_t file_offset) {
	return (file_offset >> 32u) != 0 ? READ_FILE_RECORD_SIZE_EXT : READ_FILE_RECORD_SIZE;
}

static uint64_t WriteAddressRecordSize(uint64_t value) {
	return value <= 3 ? 8 : value < (uint64_t {1} << 34) ? 12 : 16;
}

static uint64_t AprReadGatherRecordSize(uint64_t file_offset) {
	return file_offset > 0x3ffffu ? READ_GATHER_RECORD_SIZE_EXT : READ_GATHER_RECORD_SIZE;
}

static uint64_t AprReadGatherScatterRecordSize(uint64_t file_offset) {
	return (file_offset >> 32u) != 0 ? READ_GATHER_SCATTER_SIZE_EXT : READ_GATHER_SCATTER_SIZE;
}

static bool UpdateCommandBufferTypeFlags(uint64_t command_buffer, uint32_t set_bits,
                                         uint32_t clear_bits) {
	if (!ValidateCommandBufferHeader(command_buffer)) {
		return false;
	}
	UpdateCommandBufferTypeFlagsUnchecked(command_buffer, set_bits, clear_bits);
	return true;
}

static std::unordered_map<uint64_t, CommandBufferState>::iterator
ResolveCommandBufferStateLocked(uint64_t command_buffer) {
	auto it = g_command_buffers.find(command_buffer);
	if (it != g_command_buffers.end() && HasQueuedCommands(it->second)) {
		return it;
	}

	const auto alias = g_command_buffer_aliases.find(command_buffer);
	if (alias != g_command_buffer_aliases.end()) {
		const auto alias_it = g_command_buffers.find(alias->second);
		if (alias_it != g_command_buffers.end()) {
			return alias_it;
		}
	}

	return it;
}

static bool WriteVisibleCommandBufferPointers(uint64_t command_buffer, uint64_t buffer,
                                              uint64_t size) {
	if (size > std::numeric_limits<uint32_t>::max() ||
	    !ValidateCommandBufferHeader(command_buffer)) {
		return false;
	}

	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_DATA_OFFSET, buffer);
	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_SIZE_OFFSET,
	                            static_cast<uint32_t>(size));
	return true;
}

static bool WriteCommandBufferPointers(uint64_t command_buffer, uint64_t buffer, uint64_t size,
                                       uint64_t write_offset = 0) {
	if (write_offset > std::numeric_limits<uint32_t>::max() ||
	    size > std::numeric_limits<uint32_t>::max() ||
	    !ValidateCommandBufferHeader(command_buffer)) {
		return false;
	}

	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_DATA_OFFSET, buffer);
	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_SIZE_OFFSET,
	                            static_cast<uint32_t>(size));
	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_OFFSET_OFFSET,
	                            static_cast<uint32_t>(write_offset));

	std::scoped_lock lock(g_command_buffer_mutex);
	auto&            state = g_command_buffers[command_buffer];
	state.buffer           = buffer;
	state.size             = size;
	state.write_offset     = write_offset;
	state.header_validated = true;
	state.buffer_validated = false;
	state.diagnostic_generation = NewDiagnosticGeneration();
	state.diagnostic_append_serial = 0;
	state.diagnostic_submits = 0;
	state.diagnostic_last_submit_serial = 0;
	state.diagnostic_unchanged_submits = 0;
	state.read_file_commands.clear();
	state.kernel_event_commands.clear();
	state.write_address_commands.clear();
	state.amm_map_commands.clear();
	state.sync_commands.clear();
	state.gather_scatter_valid       = false;
	state.gather_scatter_file_id     = 0;
	state.gather_scatter_destination = 0;
	state.gather_scatter_file_offset = 0;
	RegisterCommandBufferAliasLocked(command_buffer, buffer);
	return true;
}

static bool TryGetCommandBufferState(uint64_t command_buffer, CommandBufferState* out,
                                    bool for_submission = false,
                                    Profiler::LoadingAprSubmission* diagnostic = nullptr) {
	if (out == nullptr) {
		return false;
	}
	const auto observe = [&](uint64_t object, CommandBufferState& state) {
		if (!for_submission || !Profiler::LoadingEnabled()) return;
		if (state.diagnostic_submits != 0 &&
		    state.diagnostic_last_submit_serial == state.diagnostic_append_serial) {
			++state.diagnostic_unchanged_submits;
		}
		++state.diagnostic_submits;
		state.diagnostic_last_submit_serial = state.diagnostic_append_serial;
		if (diagnostic != nullptr) {
			diagnostic->resolved_object = object;
			diagnostic->generation = state.diagnostic_generation;
			diagnostic->append_serial = state.diagnostic_append_serial;
			diagnostic->submits_in_generation = state.diagnostic_submits;
			diagnostic->unchanged_submits = state.diagnostic_unchanged_submits;
		}
	};

	{
		std::scoped_lock lock(g_command_buffer_mutex);
		const auto       it = ResolveCommandBufferStateLocked(command_buffer);
		if (it != g_command_buffers.end()) {
			observe(it->first, it->second);
			*out = it->second;
			return true;
		}
	}

	CommandBufferState state {};
	if (!LoadCommandBufferStateFromGuest(command_buffer, &state)) {
		return false;
	}

	std::scoped_lock lock(g_command_buffer_mutex);
	observe(command_buffer, state);
	g_command_buffers[command_buffer] = state;
	*out                              = state;
	return true;
}

static bool InitializeBaseCommandBuffer(uint64_t command_buffer) {
	if (!AprShared::IsValidGuestRange(command_buffer, COMMAND_BUFFER_SIZE, true)) {
		return false;
	}

	std::memset(reinterpret_cast<void*>(command_buffer), 0, COMMAND_BUFFER_SIZE);

	std::scoped_lock lock(g_command_buffer_mutex);
	EraseCommandBufferStateLocked(command_buffer);
	return true;
}

static bool WriteGuestZero64Validated(uint64_t addr) {
	if (!AprShared::IsValidGuestRange(addr, sizeof(uint64_t), true)) {
		return false;
	}
	WriteCommandBufferUnchecked(addr, uint64_t {0});
	return true;
}

static bool InitializeAprReservedState(uint64_t command_buffer, uint64_t reserved_state0,
                                       uint64_t reserved_state1) {
	if (reserved_state0 == 0) {
		reserved_state0 = command_buffer + APR_COMMAND_BUFFER_MAP_OFFSET;
	}
	if (reserved_state1 == 0) {
		reserved_state1 = command_buffer + APR_COMMAND_BUFFER_SG_OFFSET;
	}

	if (reserved_state0 == reserved_state1) {
		return WriteGuestZero64Validated(reserved_state0);
	}

	const auto word_size = static_cast<uint64_t>(sizeof(uint64_t));
	const auto span_size = word_size * 2u;
	const bool adjacent  = (reserved_state0 <= std::numeric_limits<uint64_t>::max() - word_size &&
	                        reserved_state0 + word_size == reserved_state1) ||
	                       (reserved_state1 <= std::numeric_limits<uint64_t>::max() - word_size &&
	                        reserved_state1 + word_size == reserved_state0);
	if (adjacent) {
		const auto first = std::min(reserved_state0, reserved_state1);
		if (first > std::numeric_limits<uint64_t>::max() - span_size ||
		    !AprShared::IsValidGuestRange(first, span_size, true)) {
			return false;
		}
		WriteCommandBufferUnchecked(reserved_state0, uint64_t {0});
		WriteCommandBufferUnchecked(reserved_state1, uint64_t {0});
		return true;
	}

	return WriteGuestZero64Validated(reserved_state0) && WriteGuestZero64Validated(reserved_state1);
}

static bool AppendReadFileRecord(uint64_t command_buffer, uint8_t opcode, uint32_t file_id,
                                 uint64_t destination, uint64_t size, uint64_t file_offset,
                                 uint64_t record_size) {
	std::scoped_lock      lock(g_command_buffer_mutex);
	CommandBufferIterator it;
	if (!GetOrCreateCommandBufferStateLocked(command_buffer, &it)) {
		return false;
	}

	auto& state = it->second;
	if (!EnsureCommandBufferRecordSpace(command_buffer, &state, record_size)) {
		return false;
	}

	const auto record_offset = state.write_offset;
	std::memset(reinterpret_cast<void*>(state.buffer + record_offset), 0,
	            static_cast<size_t>(record_size));
	std::memcpy(reinterpret_cast<void*>(state.buffer + record_offset), &opcode, sizeof(opcode));
	state.read_file_commands.push_back({record_offset, file_id, destination, size, file_offset});
	if (!CommitCommandBufferRecord(command_buffer, &state, record_size)) {
		return false;
	}
	Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprReadCommandsAppended);
	state.gather_scatter_valid   = true;
	state.gather_scatter_file_id = file_id;
	if (!AddU64(destination, size, &state.gather_scatter_destination) ||
	    !AddU64(file_offset, size, &state.gather_scatter_file_offset)) {
		state.gather_scatter_valid = false;
		return false;
	}
	UpdateCommandBufferTypeFlagsUnchecked(command_buffer, APR_TYPE_GATHER_SCATTER_VALID, 0);
	return true;
}

static bool AppendKernelEventRecord(uint64_t command_buffer, uint64_t eq, int32_t id,
                                    uint64_t data) {
	std::array<uint8_t, KERNEL_EVENT_RECORD_SIZE> record {};
	const uint32_t                                type = 2;
	std::memcpy(&record[0x00], &type, sizeof(type));
	std::memcpy(&record[0x08], &eq, sizeof(eq));
	std::memcpy(&record[0x10], &id, sizeof(id));
	std::memcpy(&record[0x18], &data, sizeof(data));

	std::scoped_lock      lock(g_command_buffer_mutex);
	CommandBufferIterator it;
	if (!GetOrCreateCommandBufferStateLocked(command_buffer, &it)) {
		return false;
	}

	auto& state = it->second;
	if (!EnsureCommandBufferRecordSpace(command_buffer, &state, KERNEL_EVENT_RECORD_SIZE)) {
		return false;
	}

	const auto record_offset = state.write_offset;
	std::memcpy(reinterpret_cast<void*>(state.buffer + record_offset), record.data(),
	            record.size());
	state.kernel_event_commands.push_back({record_offset, eq, id, data});
	return CommitCommandBufferRecord(command_buffer, &state, KERNEL_EVENT_RECORD_SIZE);
}

static bool AppendWriteAddressRecord(uint64_t command_buffer, uint64_t address, uint64_t value,
                                     uint64_t record_size = 0x20) {
	std::scoped_lock      lock(g_command_buffer_mutex);
	CommandBufferIterator it;
	if (!GetOrCreateCommandBufferStateLocked(command_buffer, &it)) {
		return false;
	}

	auto& state = it->second;
	if (!EnsureCommandBufferRecordSpace(command_buffer, &state, record_size)) {
		return false;
	}

	const auto record_offset = state.write_offset;
	std::memset(reinterpret_cast<void*>(state.buffer + record_offset), 0,
	            static_cast<size_t>(record_size));
	state.write_address_commands.push_back({record_offset, address, value});
	return CommitCommandBufferRecord(command_buffer, &state, record_size);
}

// Other counter and timestamp command sizes retain their existing encoding.
// Address waits use the literal-dependent size measured by the guest.
constexpr uint64_t SYNC_RECORD_SIZE = 0x20;

static bool AppendSyncRecord(uint64_t command_buffer, const CommandBufferState::SyncCommand& cmd,
                             uint64_t record_size = SYNC_RECORD_SIZE) {
	std::scoped_lock      lock(g_command_buffer_mutex);
	CommandBufferIterator it;
	if (!GetOrCreateCommandBufferStateLocked(command_buffer, &it)) {
		return false;
	}

	auto& state = it->second;
	if (!EnsureCommandBufferRecordSpace(command_buffer, &state, record_size)) {
		return false;
	}

	auto record          = cmd;
	record.record_offset = state.write_offset;
	std::memset(reinterpret_cast<void*>(state.buffer + state.write_offset), 0,
	            static_cast<size_t>(record_size));
	state.sync_commands.push_back(record);
	return CommitCommandBufferRecord(command_buffer, &state, record_size);
}

// Process-wide AMPR counter bank and wait machinery.
//
// Execution model: every submission runs synchronously on the submitting guest
// thread (ExecuteAprCommandBuffer), one record at a time, in record order. A
// command therefore only starts after every earlier command in the same buffer
// has fully completed, so the "OnCompletion" variants (which on hardware wait for
// all earlier reads to land before they take effect) and the immediate variants
// behave identically here, and both are exact with respect to the buffer's own
// reads.
//
// Waits: other guest threads submit their own buffers concurrently, and guest CPU
// code may store to a waited address, so an unsatisfied wait can legitimately be
// satisfied later. It is re-evaluated whenever any AMPR submission writes a counter
// or an address (condition variable + epoch), and polled with a backoff capped at
// AMPR_WAIT_MAX_SLICE to observe plain CPU stores. What a synchronous executor
// cannot do is let the *submitting* thread run ahead: on hardware the submit call
// returns at once, so a buffer may wait on a value that the same thread produces
// only after the submit returns (a later submission or a CPU store). Here that
// dependency can never resolve, so each wait is bounded by AMPR_WAIT_TIMEOUT;
// on expiry the wait is logged (rate-limited) and treated as satisfied so the
// buffer completes. Continuing is preferred to failing the submission: hardware
// never reports a wait as an error, and an error result would make streaming code
// retry or abandon the request, whereas a late-satisfied wait only reorders the
// following records relative to a producer that, on this thread, cannot run until
// the submit returns anyway.
constexpr auto AMPR_WAIT_TIMEOUT     = std::chrono::milliseconds(1000);
constexpr auto AMPR_WAIT_FIRST_SLICE = std::chrono::microseconds(50);
constexpr auto AMPR_WAIT_MAX_SLICE   = std::chrono::milliseconds(2);

static std::mutex              g_sync_mutex; // guards g_counter_bank and g_sync_epoch
static std::condition_variable g_sync_cv;
static CounterBank::Bank       g_counter_bank;
static uint64_t                g_sync_epoch = 0;
static std::atomic<uint64_t>   g_sync_wait_timeouts {0};
static std::atomic<uint64_t>   g_sync_unsupported_logged {0};

static void NotifySyncWaiters() {
	{
		std::scoped_lock lock(g_sync_mutex);
		++g_sync_epoch;
	}
	g_sync_cv.notify_all();
}

static uint64_t ReadCounter(const CounterBank::Lane& lane) {
	std::scoped_lock lock(g_sync_mutex);
	return g_counter_bank.Read(lane);
}

static void ApplyCounterWrite(const CounterBank::Lane& lane, uint64_t operand, uint8_t op) {
	{
		std::scoped_lock lock(g_sync_mutex);
		g_counter_bank.Apply(lane, operand, op);
		++g_sync_epoch;
	}
	g_sync_cv.notify_all();
}

static bool ReadGuestWaitValue(uint64_t address, uint64_t* out) {
	if (address != 0 && (address & (sizeof(uint64_t) - 1u)) == 0) {
		*out = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(address))
		           .load(std::memory_order_acquire);
		return true;
	}
	return AprShared::ReadGuest(address, out);
}

// Evaluates `satisfied` (called without g_sync_mutex held) until it returns true
// or AMPR_WAIT_TIMEOUT elapses. Returns whether it was satisfied.
template <typename Satisfied>
static bool WaitBounded(Satisfied&& satisfied, uint64_t* waited_us) {
	HangWatchdog::Scope wait("ampr-bounded-wait", reinterpret_cast<uint64_t>(waited_us), 1000000);
	using Clock = std::chrono::steady_clock;

	uint64_t seen = 0;
	{
		std::scoped_lock lock(g_sync_mutex);
		seen = g_sync_epoch;
	}
	*waited_us = 0;
	if (satisfied()) {
		return true;
	}

	const auto        start    = Clock::now();
	const auto        deadline = start + AMPR_WAIT_TIMEOUT;
	Clock::duration   slice    = AMPR_WAIT_FIRST_SLICE;
	bool              ok       = false;
	for (;;) {
		const auto now = Clock::now();
		if (now >= deadline) {
			break;
		}
		{
			std::unique_lock lock(g_sync_mutex);
			g_sync_cv.wait_for(lock, std::min<Clock::duration>(slice, deadline - now),
			                   [&] { return g_sync_epoch != seen; });
			seen = g_sync_epoch;
		}
		if (satisfied()) {
			ok = true;
			break;
		}
		slice = std::min<Clock::duration>(slice * 2, AMPR_WAIT_MAX_SLICE);
	}
	*waited_us = static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
	return ok;
}

// An abandoned wait runs the records behind it early, which can corrupt guest memory, so it is on the
// console too: LOGF alone reaches nothing unless the printf log is on.
static void PrintAbandonedWait(const CommandBufferState::SyncCommand& command, uint64_t observed,
                               uint64_t waited_us, uint64_t count) {
	if (count > 16 && (count & (count - 1)) != 0) {
		return;
	}
	const bool address = command.kind == CommandBufferState::SyncKind::WaitOnAddress;
	std::printf("AMPR: gave up a wait on %s 0x%" PRIx64 " (expected 0x%" PRIx64 " compare %u, observed 0x%" PRIx64
	            ") after %" PRIu64 " ms; the reads behind it run now and may land too early (#%" PRIu64 ")\n",
	            address ? "address" : "counter",
	            address ? command.address : static_cast<uint64_t>(command.counter_index), command.value,
	            static_cast<uint32_t>(command.op), observed, waited_us / 1000, count);
	std::fflush(stdout);
}

static void ReportWaitTimeout(uint64_t command_buffer, const CommandBufferState::SyncCommand& command,
                              uint64_t observed, uint64_t waited_us) {
	const auto count = g_sync_wait_timeouts.fetch_add(1, std::memory_order_relaxed) + 1;
	PrintAbandonedWait(command, observed, waited_us, count);
	if (count > 16 && (count & 255u) != 0) {
		return;
	}
	if (command.kind == CommandBufferState::SyncKind::WaitOnAddress) {
		LOGF("\tAMPR wait-on-address not satisfied after %" PRIu64
		     " us, continuing (synchronous executor; timeout #%" PRIu64 "): cb=0x%016" PRIx64
		     " record=0x%" PRIx64 " address=0x%016" PRIx64 " compare=%u ref=0x%016" PRIx64
		     " observed=0x%016" PRIx64 "\n",
		     waited_us, count, command_buffer, command.record_offset, command.address,
		     static_cast<uint32_t>(command.op), command.value, observed);
	} else {
		LOGF("\tAMPR wait-on-counter not satisfied after %" PRIu64
		     " us, continuing (synchronous executor; timeout #%" PRIu64 "): cb=0x%016" PRIx64
		     " record=0x%" PRIx64 " index=%u access=%u compare=%u mask_op=%u mask=0x%016" PRIx64
		     " ref=0x%016" PRIx64 " observed=0x%016" PRIx64 "\n",
		     waited_us, count, command_buffer, command.record_offset,
		     static_cast<uint32_t>(command.counter_index), static_cast<uint32_t>(command.access),
		     static_cast<uint32_t>(command.op), static_cast<uint32_t>(command.mask_op), command.mask,
		     command.value, observed);
	}
}

// Executes one counter/timestamp/wait record. Returns OK or the execution error
// to report for this record.
static int ExecuteSyncCommand(uint64_t command_buffer, const CommandBufferState::SyncCommand& command) {
	using Kind = CommandBufferState::SyncKind;

	CounterBank::Lane lane {};
	const bool        uses_counter = command.kind != Kind::WaitOnAddress &&
	                          command.kind != Kind::WriteAddressFromTimeCounter;
	if (uses_counter && !CounterBank::DecodeLane(command.counter_index, command.access, &lane)) {
		// Validated when the record was appended; unreachable unless state is corrupt.
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	switch (command.kind) {
		case Kind::WriteCounter: ApplyCounterWrite(lane, command.value, command.op); return OK;

		case Kind::WriteAddressFromCounter:
		case Kind::WriteAddressFromCounterPair:
		case Kind::WriteAddressFromTimeCounter: {
			// The time counter is the process time counter the guest reads through
			// sceKernelGetProcessTimeCounter(), sampled when the record executes.
			const uint64_t value = command.kind == Kind::WriteAddressFromTimeCounter
			                           ? LibKernel::KernelGetProcessTimeCounter()
			                           : ReadCounter(lane);
			if (!AprShared::WriteGuest(command.address, value)) {
				LOGF("\tAMPR submit write-address-from-counter failed: kind=%u address=0x%016" PRIx64
				     " index=%u\n",
				     static_cast<uint32_t>(command.kind), command.address,
				     static_cast<uint32_t>(command.counter_index));
				return LibKernel::KERNEL_ERROR_EFAULT;
			}
			NotifySyncWaiters();
			return OK;
		}

		case Kind::WaitOnCounter: {
			HangWatchdog::Scope scope("ampr-counter", command.counter_index, command.value, 0,
			                          command.mask, command.op);
			uint64_t   observed  = 0;
			const auto satisfied = [&]() {
				observed = ReadCounter(lane);
				scope.Observed(observed);
				if (command.mask_op == CounterBank::MASK_AND) {
					observed &= command.mask;
				}
				return CounterBank::CompareSatisfied(observed, command.value, command.op, lane.bytes);
			};
			uint64_t waited_us = 0;
			if (!WaitBounded(satisfied, &waited_us)) {
				ReportWaitTimeout(command_buffer, command, observed, waited_us);
			}
			return OK;
		}

		case Kind::WaitOnAddress: {
			HangWatchdog::Scope scope("ampr-address", command.address, command.value, 0, 0,
			                          command.op);
			uint64_t   observed  = 0;
			bool       readable  = true;
			const auto satisfied = [&]() {
				if (!ReadGuestWaitValue(command.address, &observed)) {
					readable = false;
					return true;
				}
				scope.Observed(observed);
				return CounterBank::CompareSatisfied(observed, command.value, command.op,
				                                     sizeof(uint64_t));
			};
			uint64_t waited_us = 0;
			if (!WaitBounded(satisfied, &waited_us)) {
				ReportWaitTimeout(command_buffer, command, observed, waited_us);
			}
			if (!readable) {
				LOGF("\tAMPR wait-on-address read failed: address=0x%016" PRIx64 "\n",
				     command.address);
				return LibKernel::KERNEL_ERROR_EFAULT;
			}
			return OK;
		}
	}
	return LibKernel::KERNEL_ERROR_EINVAL;
}

static bool ValidateAmmMapArgs(uint64_t va, uint64_t size) {
	return va != 0 && size != 0 && (va & (AMM_PAGE_SIZE - 1u)) == 0 &&
	       (size & (AMM_PAGE_SIZE - 1u)) == 0 && va + size >= va;
}

static int KYTY_SYSV_ABI AmmCommandBufferConstructor(void* command_buffer) {
	PRINT_NAME();

	(void)command_buffer;
	return OK;
}

static int KYTY_SYSV_ABI AmmCommandBufferDestructor(void* command_buffer) {
	PRINT_NAME();

	(void)command_buffer;
	return OK;
}

static int NormalizeAmmProtection(int prot) {
	constexpr int cpu_gpu_bits =
	    PROT_CPU_READ | PROT_CPU_WRITE | PROT_CPU_EXEC | PROT_GPU_READ | PROT_GPU_WRITE;

	int normalized = prot & cpu_gpu_bits;

	if ((prot & PROT_AMPR_READ) != 0) {
		normalized |= PROT_CPU_READ;
	}
	if ((prot & PROT_AMPR_WRITE) != 0) {
		normalized |= PROT_CPU_READ | PROT_CPU_WRITE;
	}
	if ((prot & PROT_ACP_READ) != 0) {
		normalized |= PROT_CPU_READ;
	}
	if ((prot & PROT_ACP_WRITE) != 0) {
		normalized |= PROT_CPU_READ | PROT_CPU_WRITE;
	}

	return normalized;
}

// Callers hold g_amm_auto_pool_mutex.
static void AmmAutoFreeAdd(uint64_t start, uint64_t size) {
	auto end  = start + size;
	auto next = g_amm_auto_free.lower_bound(start);
	if (next != g_amm_auto_free.begin()) {
		auto previous = std::prev(next);
		if (previous->first + previous->second >= start) {
			start = previous->first;
			end   = std::max(end, previous->first + previous->second);
			next  = g_amm_auto_free.erase(previous);
		}
	}
	while (next != g_amm_auto_free.end() && next->first <= end) {
		end  = std::max(end, next->first + next->second);
		next = g_amm_auto_free.erase(next);
	}
	g_amm_auto_free.emplace(start, end - start);
}

// Takes `size` bytes of free automatic backing, possibly in several pieces (first fit).
static bool AmmAutoTake(uint64_t size, std::vector<std::pair<uint64_t, uint64_t>>* pieces) {
	pieces->clear();
	uint64_t remaining = size;
	for (const auto& [start, length]: g_amm_auto_free) {
		const auto take = std::min(remaining, length);
		pieces->emplace_back(start, take);
		remaining -= take;
		if (remaining == 0) {
			break;
		}
	}
	if (remaining != 0) {
		pieces->clear();
		return false;
	}
	for (const auto& [start, length]: *pieces) {
		auto it = g_amm_auto_free.find(start);
		EXIT_IF(it == g_amm_auto_free.end() || it->second < length);
		const auto rest = it->second - length;
		g_amm_auto_free.erase(it);
		if (rest != 0) {
			g_amm_auto_free.emplace(start + length, rest);
		}
	}
	return true;
}

// The automatic backing of [va, va + size) is no longer mapped there: back to the pool.
static void AmmAutoRelease(uint64_t va, uint64_t size) {
	const auto end = va + size;
	auto       run = g_amm_auto_runs.upper_bound(va);
	if (run != g_amm_auto_runs.begin()) {
		--run;
	}
	while (run != g_amm_auto_runs.end() && run->first < end) {
		const auto run_va  = run->first;
		const auto backing = run->second;
		const auto run_end = run_va + backing.size;
		if (run_end <= va) {
			++run;
			continue;
		}
		run              = g_amm_auto_runs.erase(run);
		const auto first = std::max(va, run_va);
		const auto last  = std::min(end, run_end);
		AmmAutoFreeAdd(backing.dmem + (first - run_va), last - first);
		if (run_va < first) {
			g_amm_auto_runs.emplace(run_va, AmmAutoRun {backing.dmem, first - run_va});
		}
		if (last < run_end) {
			g_amm_auto_runs.emplace(last, AmmAutoRun {backing.dmem + (last - run_va), run_end - last});
		}
	}
}

// KYTY_AMM_AUTO_ZERO=1 (default off, set by the GTA VI preset): automatic AMM backing comes from a pool
// of recycled pieces that still hold whatever an earlier mapping streamed or wrote into them. Clearing
// each piece as it is mapped gives the guest the empty memory a fresh mapping implies. GTA VI null-checks
// the slots of its tables before using them and faults when a recycled piece hands it file bytes instead.
static bool AmmAutoZeroEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_AMM_AUTO_ZERO");
		const bool  on    = value != nullptr && std::strcmp(value, "1") == 0;
		if (on) LOGF("Kyty AMPR: automatic AMM backing is cleared when mapped (KYTY_AMM_AUTO_ZERO)\n");
		return on;
	}();
	return enabled;
}

static int MapAmmAuto(const CommandBufferState::AmmMapCommand& command) {
	std::scoped_lock lock(g_amm_auto_pool_mutex);
	const bool prt = command.kind == AmmCommandKind::AllocatePaForPrt;
	if (prt && !LibKernel::Memory::IsAmmPrtReserved(command.va, command.size)) {
		return LibKernel::KERNEL_ERROR_EACCES;
	}
	std::vector<std::pair<uint64_t, uint64_t>> pieces;
	if (!AmmAutoTake(command.size, &pieces)) {
		// PRT allocation consumes only automatically donated pages; exhaustion is guest-visible.
		if (prt) return AMM_ERROR_OUT_OF_PA_PAGES;
		// No (or not enough) automatic memory was given: grow the pool from direct memory.
		int64_t allocated = 0;
		if (LibKernel::Memory::KernelAllocateDirectMemory(
		        0, LibKernel::Memory::KernelGetDirectMemorySize(), command.size, AMM_PAGE_SIZE,
		        command.type, &allocated) != OK) {
			return LibKernel::KERNEL_ERROR_EAGAIN;
		}
		AmmAutoFreeAdd(static_cast<uint64_t>(allocated), command.size);
		EXIT_IF(!AmmAutoTake(command.size, &pieces));
	}
	uint64_t mapped = 0;
	for (const auto& [dmem, length]: pieces) {
		void*     addr   = reinterpret_cast<void*>(command.va + mapped);
		const int result = prt
		    ? LibKernel::Memory::MapAmmPrtDirectMemory(command.va + mapped, length, command.type,
		          NormalizeAmmProtection(command.prot), static_cast<int64_t>(dmem))
		    : LibKernel::Memory::KernelMapDirectMemory2(
		          &addr, length, command.type, NormalizeAmmProtection(command.prot), AMM_MAP_FIXED,
		          static_cast<int64_t>(dmem), AMM_PAGE_SIZE);
		if (result != OK) {
			if (mapped != 0) {
				if (prt) {
					LibKernel::Memory::MapPrtMemory(command.va, mapped);
				} else {
					LibKernel::Memory::UnmapAmmMemory(command.va, mapped);
				}
			}
			for (const auto& [start, piece]: pieces) {
				AmmAutoFreeAdd(start, piece);
			}
			// The pieces mapped before the failure replaced earlier runs there.
			AmmAutoRelease(command.va, mapped);
			return result;
		}
		if (!prt && AmmAutoZeroEnabled()) {
			const auto piece_va = command.va + mapped;
			(void)LibKernel::Memory::PrepareHostOverwrite(piece_va, length);
			std::memset(reinterpret_cast<void*>(piece_va), 0, static_cast<size_t>(length));
		}
		mapped += length;
	}
	AmmAutoRelease(command.va, command.size);
	mapped = 0;
	for (const auto& [dmem, length]: pieces) {
		g_amm_auto_runs.emplace(command.va + mapped, AmmAutoRun {dmem, length});
		mapped += length;
	}
	return OK;
}

static int ExecuteAmmMapCommand(const CommandBufferState::AmmMapCommand& command) {
	if (!ValidateAmmMapArgs(command.va, command.size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	if (command.kind == AmmCommandKind::MapAuto ||
	    command.kind == AmmCommandKind::AllocatePaForPrt) {
		return MapAmmAuto(command);
	}
	if (command.kind == AmmCommandKind::MapAsPrt) {
		std::scoped_lock lock(g_amm_auto_pool_mutex);
		const int result = LibKernel::Memory::MapPrtMemory(command.va, command.size);
		if (result == OK) AmmAutoRelease(command.va, command.size);
		return result;
	}

	void*     addr   = reinterpret_cast<void*>(command.va);
	const int result = LibKernel::Memory::KernelMapDirectMemory2(
	    &addr, command.size, command.type, NormalizeAmmProtection(command.prot), AMM_MAP_FIXED,
	    static_cast<int64_t>(command.dmem_offset), AMM_PAGE_SIZE);
	if (result == OK) {
		std::scoped_lock lock(g_amm_auto_pool_mutex);
		AmmAutoRelease(command.va, command.size);
	}
	return result;
}

// An AMM unmap command: the range's automatic backing returns to the pool.

static int ExecuteAmmUnmapCommand(const CommandBufferState::AmmMapCommand& command) {
	const int result = LibKernel::Memory::UnmapAmmMemory(command.va, command.size);
	if (result == OK) {
		std::scoped_lock lock(g_amm_auto_pool_mutex);
		AmmAutoRelease(command.va, command.size);
	}
	return result;
}

static bool AppendAmmMapRecord(uint64_t                                 command_buffer,
                               const CommandBufferState::AmmMapCommand& cmd, uint64_t record_size,
                               const void* packet = nullptr, int* status = nullptr) {
	std::scoped_lock      lock(g_command_buffer_mutex);
	const auto fail = [status](int error) {
		if (status != nullptr) *status = error;
		return false;
	};
	CommandBufferIterator it;
	if (!GetOrCreateCommandBufferStateLocked(command_buffer, &it)) {
		return fail(LibKernel::KERNEL_ERROR_EFAULT);
	}

	auto& state = it->second;
	if (status != nullptr) {
		if (!ValidateCommandBufferHeader(command_buffer, &state)) {
			return fail(LibKernel::KERNEL_ERROR_EFAULT);
		}
		if (state.buffer == 0) return fail(LibKernel::KERNEL_ERROR_EPERM);
	}
	if (!EnsureCommandBufferRecordSpace(command_buffer, &state, record_size)) {
		return fail(LibKernel::KERNEL_ERROR_EBUSY);
	}

	auto record          = cmd;
	record.record_offset = state.write_offset;
	auto* record_addr    = reinterpret_cast<void*>(state.buffer + state.write_offset);
	if (packet != nullptr) {
		std::memcpy(record_addr, packet, static_cast<size_t>(record_size));
	} else {
		std::memset(record_addr, 0, static_cast<size_t>(record_size));
	}
	state.amm_map_commands.push_back(record);
	if (!CommitCommandBufferRecord(command_buffer, &state, record_size)) {
		state.amm_map_commands.pop_back();
		return fail(LibKernel::KERNEL_ERROR_EFAULT);
	}
	if (status != nullptr) *status = OK;
	return true;
}

static int ReadHostFileToGuest(const std::filesystem::path& host_path, uint64_t file_offset,
                               uint64_t destination, uint64_t size, uint64_t* bytes_read,
                               uint32_t file_id, uint64_t submit_seq);

enum class CommandKind {
	ReadFile,
	KernelEvent,
	WriteAddress,
	AmmMap,
	Sync,
};

struct OrderedCommand {
	uint64_t    record_offset = 0;
	CommandKind kind          = CommandKind::ReadFile;
	size_t      index         = 0;
};


// Range-scoped ordering between the independent asynchronous APR and AMM queues.
// Adapted from KytyPS5-Native's QueueOrder; only enabled by the GTA VI title preset.
enum class StreamingKind { Read, Remap };
struct StreamingRange {
	uint64_t start, end;
	size_t position;
	StreamingKind kind;
};
class StreamingOrder {
public:
	uint64_t Register(std::vector<StreamingRange> ranges) {
		if (ranges.empty()) return 0;
		std::scoped_lock lock(m_mutex);
		const auto seq = ++m_sequence;
		m_pending.emplace(seq, Pending {std::move(ranges), 0});
		return seq;
	}

	uint64_t Blocker(uint64_t seq, const StreamingRange& range) {
		if (seq == 0) return 0;
		std::scoped_lock lock(m_mutex);
		const auto end = m_pending.lower_bound(seq);
		for (auto it = m_pending.begin(); it != end; ++it) {
			const auto& pending = it->second;
			for (size_t i = pending.next; i < pending.ranges.size(); ++i) {
				const auto& earlier = pending.ranges[i];
				if (earlier.kind != range.kind && earlier.start < range.end &&
				    range.start < earlier.end) return it->first;
			}
		}
		return 0;
	}

	void Complete(uint64_t seq, size_t position) {
		if (seq == 0) return;
		std::scoped_lock lock(m_mutex);
		auto it = m_pending.find(seq);
		if (it == m_pending.end()) return;
		auto& pending = it->second;
		if (pending.ranges[pending.next].position == position &&
		    ++pending.next == pending.ranges.size()) m_pending.erase(it);
	}

	void Finish(uint64_t seq) {
		if (seq == 0) return;
		std::scoped_lock lock(m_mutex);
		m_pending.erase(seq);
	}

private:
	struct Pending {
		std::vector<StreamingRange> ranges;
		size_t next;
	};
	std::mutex m_mutex;
	uint64_t m_sequence = 0;
	std::map<uint64_t, Pending> m_pending;
};
static StreamingOrder g_streaming_order;
static std::mutex g_streaming_admission;

static bool StreamingOrderEnabled() {
	static const bool enabled = [] {
		const auto* value = std::getenv("KYTY_AMM_APR_ORDER");
		const bool on = value != nullptr && std::strcmp(value, "1") == 0;
		if (on) LOGF("Kyty AMPR: overlapping APR/AMM order enabled (KYTY_AMM_APR_ORDER)\n");
		return on;
	}();
	return enabled;
}

static std::optional<StreamingRange> StreamingRangeOf(const CommandBufferState& state,
                                                       const OrderedCommand& entry, size_t position) {
	uint64_t start = 0, size = 0;
	auto kind = StreamingKind::Read;
	if (entry.kind == CommandKind::ReadFile) {
		const auto& read = state.read_file_commands[entry.index];
		start = read.destination;
		size = read.size;
	} else if (entry.kind == CommandKind::AmmMap) {
		const auto& map = state.amm_map_commands[entry.index];
		start = map.va;
		size = map.size;
		kind = StreamingKind::Remap;
	}
	if (size == 0 || size > UINT64_MAX - start) return {};
	return StreamingRange {start, start + size, position, kind};
}


// Whether a wait record would pass now; records that do not wait always pass.
static bool SyncWaitSatisfiedNow(const CommandBufferState::SyncCommand& command) {
	using Kind = CommandBufferState::SyncKind;
	if (command.kind == Kind::WaitOnAddress) {
		uint64_t observed = 0;
		if (!ReadGuestWaitValue(command.address, &observed)) {
			return true; // ExecuteSyncCommand reports the fault
		}
		return CounterBank::CompareSatisfied(observed, command.value, command.op, sizeof(uint64_t));
	}
	if (command.kind == Kind::WaitOnCounter) {
		CounterBank::Lane lane {};
		if (!CounterBank::DecodeLane(command.counter_index, command.access, &lane)) {
			return true;
		}
		uint64_t observed = ReadCounter(lane);
		if (command.mask_op == CounterBank::MASK_AND) {
			observed &= command.mask;
		}
		return CounterBank::CompareSatisfied(observed, command.value, command.op, lane.bytes);
	}
	return true;
}

static bool AmprAsyncEnabled() {
	static const bool enabled = [] {
		// Default off in this line; the Insomniac title presets turn it on.
		const char* value = std::getenv("KYTY_AMPR_ASYNC");
		const bool  on    = value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
		LOGF("Kyty AMPR: %s (KYTY_AMPR_ASYNC)\n",
		     on ? "a buffer that reaches an unsatisfied wait continues on its engine thread"
		        : "buffers run to completion on the submitting thread");
		return on;
	}();
	return enabled;
}

// Counts every record any AMPR buffer executed (not a blocked wait polled again): the engine's wait cap
// restarts while other buffers still make progress, because a wait on a value an AMM map or another
// buffer produces is slow, not lost, when the engines are busy (Ratchet & Clank's streamer).
static std::atomic<uint64_t> g_ampr_progress {0};

// KYTY_AMM_TRACE=1: one log line per AMM map/unmap record and per APR file read as it executes
// (thread, buffer, submission sequence, range, result), to order reads against the maps that back
// their destinations.
static bool AmmTraceEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_AMM_TRACE");
		return value != nullptr && std::strcmp(value, "1") == 0;
	}();
	return enabled;
}

static void AmmTrace(const char* what, uint64_t command_buffer, uint64_t seq, uint64_t va, uint64_t size,
                     uint64_t extra, int result) {
	char thread_name[64] = "(host)";
	if (auto self = LibKernel::PthreadSelfOrNull(); self != nullptr) {
		if (LibKernel::PthreadGetname(self, thread_name) != 0) {
			std::snprintf(thread_name, sizeof(thread_name), "(unnamed)");
		}
	}
	LOGF("AMM trace: %s thread='%s' cb=0x%016" PRIx64 " seq=%" PRIu64 " va=0x%016" PRIx64 " size=0x%" PRIx64
	     " extra=0x%" PRIx64 " result=0x%08" PRIx32 "\n",
	     what, thread_name, command_buffer, seq, va, size, extra, static_cast<uint32_t>(result));
}

// Runs ordered[start..] of a buffer. With blocked_at, stops before the first wait record that is
// not yet satisfied and stores its position there (SIZE_MAX when the buffer ran to the end).
// Errors are reported through execution_result/error_offset; the return value is always OK.
static int RunOrderedCommands(uint64_t command_buffer, const CommandBufferState& state,
                              const std::vector<OrderedCommand>& ordered, size_t start,
                              int32_t* execution_result, uint32_t* error_offset,
                              Profiler::LoadingAprSubmission* diagnostic, size_t* blocked_at) {
	for (size_t position = start; position < ordered.size(); ++position) {
		const auto& entry = ordered[position];
		if (blocked_at != nullptr && state.streaming_seq != 0) {
			if (const auto range = StreamingRangeOf(state, entry, position);
			    range && g_streaming_order.Blocker(state.streaming_seq, *range) != 0) {
				*blocked_at = position; // ordered submissions always run asynchronously
				return OK;
			}
		}
		switch (entry.kind) {
			case CommandKind::ReadFile: {
				g_ampr_progress.fetch_add(1, std::memory_order_relaxed);
				const auto& command = state.read_file_commands[entry.index];
				std::filesystem::path host_path;
				if (!AprShared::TryGetHostPath(command.file_id, &host_path)) {
					Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprErrors);
					LOGF("\tAPR submit failed for unknown file id: 0x%08" PRIx32 "\n",
					     command.file_id);
					*execution_result = LibKernel::KERNEL_ERROR_ENOENT;
					*error_offset     = static_cast<uint32_t>(command.record_offset);
					return OK;
				}

				HangWatchdog::Scope read("ampr-file", command.destination, command.size,
				                         command.file_id, command.file_offset, command_buffer);
				if (AmmTraceEnabled()) {
					AmmTrace("read", command_buffer, state.submit_seq, command.destination, command.size,
					         command.file_offset, 0);
				}
				uint64_t            bytes_read = 0;
				auto result = ReadHostFileToGuest(host_path, command.file_offset,
				                                  command.destination, command.size, &bytes_read,
				                                  command.file_id, state.submit_seq);
				if (diagnostic != nullptr) diagnostic->read_bytes += bytes_read;
				if (HangTrace::Enabled()) {
					char thread_name[64] = "(host)";
					if (auto self = LibKernel::PthreadSelfOrNull(); self != nullptr) {
						if (LibKernel::PthreadGetname(self, thread_name) != 0) {
							std::snprintf(thread_name, sizeof(thread_name), "(unnamed)");
						}
					}
					HangTrace::RecordAprRead(command.file_id, Common::PathToString(host_path), command.file_offset,
					                         command.size, command.destination, bytes_read, result,
					                         thread_name);
				}
				if (result != OK) {
					Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprErrors);
					LOGF("\tAPR submit read failed: id=0x%08" PRIx32 ", result=0x%08" PRIx32
					     ", path=%s\n",
					     command.file_id, static_cast<uint32_t>(result), Common::PathToString(host_path).c_str());
					*execution_result = result;
					*error_offset     = static_cast<uint32_t>(command.record_offset);
					return OK;
				}
			} break;
			case CommandKind::KernelEvent: {
				g_ampr_progress.fetch_add(1, std::memory_order_relaxed);
				const auto& command = state.kernel_event_commands[entry.index];
				const auto  eq      = static_cast<LibKernel::EventQueue::KernelEqueue>(command.eq);
				auto        result  = LibKernel::EventQueue::KernelTriggerEvent(
				    eq, static_cast<uintptr_t>(command.id),
				    LibKernel::EventQueue::KERNEL_EVFILT_AMPR,
				    reinterpret_cast<void*>(command.data));
				if (result != OK) {
					Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprErrors);
					LOGF("\tAPR submit event failed: eq=0x%016" PRIx64 ", id=%" PRId32
					     ", result=0x%08" PRIx32 "\n",
					     command.eq, command.id, static_cast<uint32_t>(result));
					*execution_result = result;
					*error_offset     = static_cast<uint32_t>(command.record_offset);
					return OK;
				}
			} break;
			case CommandKind::WriteAddress: {
				g_ampr_progress.fetch_add(1, std::memory_order_relaxed);
				const auto& command = state.write_address_commands[entry.index];
				if (!AprShared::WriteGuest(command.address, command.value)) {
					Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprErrors);
					LOGF("\tAMPR submit write-address failed: address=0x%016" PRIx64
					     " value=0x%016" PRIx64 "\n",
					     command.address, command.value);
					*execution_result = LibKernel::KERNEL_ERROR_EFAULT;
					*error_offset     = static_cast<uint32_t>(command.record_offset);
					return OK;
				}
				NotifySyncWaiters();
			} break;
			case CommandKind::Sync: {
				const auto& command = state.sync_commands[entry.index];
				if (blocked_at != nullptr && !SyncWaitSatisfiedNow(command)) {
					// The rest of the buffer continues on the engine thread (KYTY_AMPR_ASYNC).
					*blocked_at = position;
					return OK;
				}
				g_ampr_progress.fetch_add(1, std::memory_order_relaxed);
				const auto result = ExecuteSyncCommand(command_buffer, command);
				if (result != OK) {
					Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprErrors);
					*execution_result = result;
					*error_offset     = static_cast<uint32_t>(command.record_offset);
					return OK;
				}
			} break;
			case CommandKind::AmmMap: {
				g_ampr_progress.fetch_add(1, std::memory_order_relaxed);
				const auto& command = state.amm_map_commands[entry.index];
				int         result  = OK;
				if (command.kind == AmmCommandKind::Unmap) {
					Profiler::ScopedLoadingOperation unmap(Profiler::LoadingOperation::AmmUnmap);
					// Upstream 259a40abf: an AMM unmap accepts holes (KernelMunmap fails on them).
					// AmmOrder: only the parts no later submission mapped.
					uint64_t   kept   = 0;
					const auto pieces = AmmOrder::UnmapPieces(command.va, command.size, state.submit_seq, &kept);
					for (const auto& [piece_va, piece_size]: pieces) {
						if (result == OK) {
							auto piece = command;
							piece.va   = piece_va;
							piece.size = piece_size;
							result     = ExecuteAmmUnmapCommand(piece);
						}
					}
					if (kept != 0) {
						static std::atomic<uint32_t> reported {0};
						if (reported.fetch_add(1, std::memory_order_relaxed) < 32) {
							std::printf("AMM: unmap of 0x%016" PRIx64 "+0x%" PRIx64
							            " keeps 0x%" PRIx64 " bytes a later submission mapped\n",
							            command.va, command.size, kept);
							std::fflush(stdout);
						}
					}
				} else {
					Profiler::ScopedLoadingOperation map(Profiler::LoadingOperation::AmmMap);
					result = ExecuteAmmMapCommand(command);
					if (result == OK) {
						AmmOrder::Mapped(command.va, command.size, state.submit_seq);
					}
				}

				if (AmmTraceEnabled()) {
					AmmTrace(command.kind == AmmCommandKind::Unmap ? "unmap" : "map", command_buffer,
					         state.submit_seq, command.va, command.size, command.dmem_offset, result);
				}
				if (result != OK) {
					Profiler::CountLoadingEvent(Profiler::LoadingEvent::AmmErrors);
					Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprErrors);
					LOGF("\tAMM submit command failed: kind=%u va=0x%016" PRIx64
					     " dmem=0x%016" PRIx64 " size=0x%016" PRIx64 " type=%" PRId32
					     " prot=0x%08" PRIx32 " result=0x%08" PRIx32 "\n",
					     static_cast<uint32_t>(command.kind), command.va, command.dmem_offset,
					     command.size, command.type, static_cast<uint32_t>(command.prot),
					     static_cast<uint32_t>(result));
					*execution_result = result;
					*error_offset     = static_cast<uint32_t>(command.record_offset);
					return OK;
				}
			} break;
		}
		g_streaming_order.Complete(state.streaming_seq, position);
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprRecordsCompleted);
	}

	return OK;
}

struct DeferredBuffer {
	uint64_t                    command_buffer = 0;
	CommandBufferState          state;
	std::vector<OrderedCommand> ordered;
	size_t                      start         = 0;
	uint32_t                    submission_id = 0;
	uint64_t                    result        = 0;
	// When the front record (`start`) was first found blocked (AMPR_ENGINE_WAIT_CAP).
	std::chrono::steady_clock::time_point blocked_since {};
	size_t                                blocked_position = SIZE_MAX;
	uint64_t                              progress_seen    = 0; // g_ampr_progress when blocked_since was set
	std::chrono::steady_clock::time_point first_blocked {};      // blocked_since without progress restarts
};

// Safety cap of one engine wait: a record still unsatisfied after this long is logged and run as a
// bounded synchronous wait (ExecuteSyncCommand: up to AMPR_WAIT_TIMEOUT more, then continues), so a
// value that never arrives cannot stall its priority queue (and CompleteSubmission) forever. Far
// above the waits Miles Morales' streamer needs (an AMM map that runs a few frames later).
constexpr auto AMPR_ENGINE_WAIT_CAP = std::chrono::seconds(10);
// ... restarted while other AMPR buffers keep executing records, up to this long in all.
constexpr auto AMPR_ENGINE_WAIT_HARD_CAP = std::chrono::seconds(120);

// KYTY_AMPR_WAIT_BUSY: what else restarts the cap, up to the hard cap (EngineWait::BusyMode). 1
// (default): a shader or pipeline build in flight. 2 (007 First Light preset): also a submission to
// the GPU in the last second. 0: neither, as before.
static EngineWait::BusyMode EngineWaitBusyMode() {
	static const auto mode = [] {
		const char* value = std::getenv("KYTY_AMPR_WAIT_BUSY");
		if (value == nullptr || value[0] == '\0') return EngineWait::BusyMode::Compiling;
		return static_cast<EngineWait::BusyMode>(std::min(std::strtoul(value, nullptr, 10), 2ul));
	}();
	return mode;
}
// The engine thread's poll interval while every front waits (CPU stores and GPU writes do not
// notify): doubles from the first value to the last while nothing progresses.
constexpr auto AMPR_ENGINE_POLL_FIRST = std::chrono::microseconds(100);
constexpr auto AMPR_ENGINE_POLL_MAX   = std::chrono::milliseconds(4);

// One engine (APR or AMM) with a FIFO per submission priority, as on hardware (upstream's
// CommandEngine: 7 APR and 3 AMM priorities). A buffer blocked on a wait holds back only the later
// buffers of its own priority; the engine thread keeps running the other priorities' fronts. The
// engine waits as on hardware, where the queue stalls until the value arrives (with a 1 s give-up,
// Miles Morales' streamer read into an AMM range before its map command ran), up to
// AMPR_ENGINE_WAIT_CAP.
// A submitter runs its buffer inline only when its priority's queue is empty and no other inline
// run of that priority is in flight (`inline_active`, taken under `mutex`); the remainder of a
// blocked inline run goes to the front of the queue, so no later buffer overtakes it.
struct AmprEngineQueue {
	std::mutex                               mutex;
	std::condition_variable                  cv;
	std::array<std::deque<DeferredBuffer>, 8> queues; // per priority; front() runs, popped when done
	std::array<bool, 8>                      inline_active {};
	bool                                     started = false;
};

static AmprEngineQueue g_engines[2];

static size_t EnginePriorityIndex(uint32_t priority) {
	return std::min<size_t>(priority, std::tuple_size_v<decltype(AmprEngineQueue::queues)> - 1);
}

static void EngineThread(AmprEngineQueue* engine, const char* name) {
	HangWatchdog::SetThreadName(name);
	std::unique_lock lock(engine->mutex);
	std::chrono::steady_clock::duration poll = AMPR_ENGINE_POLL_FIRST;
	for (;;) {
		bool pending  = false;
		bool progress = false;
		for (size_t priority = 0; priority < engine->queues.size(); priority++) {
			auto& queue = engine->queues[priority];
			// An inline run of this priority is in flight: its remainder (if any) goes first.
			if (queue.empty() || engine->inline_active[priority]) {
				continue;
			}
			pending = true;
			// Only this thread pops. push_back/push_front keep references to deque elements valid,
			// and push_front happens only while inline_active (when this thread skips the queue).
			auto& job = queue.front();
			lock.unlock();
			int32_t  execution_result = OK;
			uint32_t error_offset     = 0;
			size_t   blocked_at       = SIZE_MAX;
			auto     start            = job.start;
			const auto now            = std::chrono::steady_clock::now();
			if (job.blocked_position == job.start && now - job.blocked_since >= AMPR_ENGINE_WAIT_CAP) {
				const auto progress_now = g_ampr_progress.load(std::memory_order_relaxed);
				if (EngineWait::KeepWaiting(now - job.first_blocked < AMPR_ENGINE_WAIT_HARD_CAP,
				                            progress_now != job.progress_seen, CompileWatch::Compiling(),
				                            CompileWatch::SubmittedWithin(1000), EngineWaitBusyMode())) {
					if (progress_now == job.progress_seen) {
						// Rate-limited: a wait that would have been given up here before.
						static std::atomic<uint64_t> extended {0};
						const auto count = extended.fetch_add(1, std::memory_order_relaxed) + 1;
						if (count <= 16 || (count & (count - 1)) == 0) {
							std::printf("AMPR: a wait is unsatisfied after %lld s while the renderer is busy; "
							            "still waiting (KYTY_AMPR_WAIT_BUSY, #%" PRIu64 ")\n",
							            static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(
							                                       now - job.first_blocked)
							                                       .count()),
							            count);
							std::fflush(stdout);
						}
					}
					job.progress_seen  = progress_now;
					job.blocked_since  = now;
					lock.lock();
					continue;
				}
				// Preserve the old sync fallback; an overlapping read/map must fail, never be skipped.
				const auto& entry = job.ordered[job.start];
				LOGF("\tAMPR engine wait not satisfied after %lld s (%s): cb=0x%016" PRIx64
				     " record=0x%" PRIx64 " priority=%zu\n",
				     static_cast<long long>(
				         std::chrono::duration_cast<std::chrono::seconds>(now - job.blocked_since).count()),
				     entry.kind == CommandKind::Sync ? "legacy sync fallback" : "overlap dependency timed out",
				     job.command_buffer, entry.record_offset, priority);
				if (entry.kind != CommandKind::Sync) {
					// Never report a file copy or mapping as completed if it did not execute.
					execution_result = LibKernel::KERNEL_ERROR_ETIMEDOUT;
					error_offset = static_cast<uint32_t>(entry.record_offset);
				} else {
					const auto result = ExecuteSyncCommand(job.command_buffer, job.state.sync_commands[entry.index]);
					if (result != OK) {
						execution_result = result;
						error_offset     = static_cast<uint32_t>(entry.record_offset);
					}
				}
				job.start++;
				start = SIZE_MAX; // progress
			}
			if (execution_result == OK) {
				RunOrderedCommands(job.command_buffer, job.state, job.ordered, job.start,
				                   &execution_result, &error_offset, nullptr, &blocked_at);
			}
			const bool done = execution_result != OK || blocked_at == SIZE_MAX;
			if (!done && job.blocked_position != blocked_at) {
				job.blocked_position = blocked_at;
				job.blocked_since    = std::chrono::steady_clock::now();
				job.first_blocked    = job.blocked_since;
				job.progress_seen    = g_ampr_progress.load(std::memory_order_relaxed);
			}
			if (done) {
				g_streaming_order.Finish(job.state.streaming_seq);
				if (job.result != 0) {
					AprShared::WriteResult(reinterpret_cast<void*>(job.result), execution_result,
					                       error_offset);
				}
				if (job.submission_id != 0) {
					AprShared::FinishPendingSubmission(job.submission_id, execution_result,
					                                   error_offset);
				}
			} else {
				job.start = blocked_at;
			}
			progress |= done || blocked_at != start;
			lock.lock();
			if (done) {
				queue.pop_front();
			}
		}
		if (progress) {
			poll = AMPR_ENGINE_POLL_FIRST;
			continue;
		}
		if (pending) {
			// Every front waits: CPU stores and GPU writes do not notify, so poll, backing off while
			// nothing progresses; AMPR counter and address writes, new submissions and the end of
			// an inline run wake the thread early.
			engine->cv.wait_for(lock, poll);
			poll = std::min<std::chrono::steady_clock::duration>(poll * 2, AMPR_ENGINE_POLL_MAX);
		} else {
			engine->cv.wait(lock);
			poll = AMPR_ENGINE_POLL_FIRST;
		}
	}
}

// LibKernel::Memory::PendingAmmMapCovers (the host fault handler): whether a map command of an
// AMM buffer that is queued on the AMM engine, or running there, still has to map the address.
// A CPU write into memory such a map will back waits for it instead of faulting fatally (on the
// hardware the map runs within microseconds; here its queue can sit behind a wait on the GPU).
static bool EnginePendingMapCovers(uint64_t vaddr) {
	auto&            engine = g_engines[static_cast<size_t>(AmprEngine::Amm)];
	std::scoped_lock lock(engine.mutex);
	for (const auto& queue: engine.queues) {
		for (const auto& job: queue) {
			for (size_t position = job.start; position < job.ordered.size(); ++position) {
				const auto& entry = job.ordered[position];
				if (entry.kind != CommandKind::AmmMap) {
					continue;
				}
				const auto& command = job.state.amm_map_commands[entry.index];
				if (command.kind != AmmCommandKind::Unmap && command.kind != AmmCommandKind::MapAsPrt &&
				    vaddr >= command.va &&
				    vaddr - command.va < command.size) {
					return true;
				}
			}
		}
	}
	return false;
}

// Starts an inline run of a buffer of this priority on the submitting thread: only when no earlier
// deferred buffer of the priority is queued and no other inline run of it is in flight (checked and
// marked under the engine lock, so no submission overtakes another). False: queue the buffer.
static bool TryBeginInline(AmprEngine id, uint32_t priority) {
	auto&            engine = g_engines[static_cast<size_t>(id)];
	const auto       index  = EnginePriorityIndex(priority);
	std::scoped_lock lock(engine.mutex);
	if (!engine.queues[index].empty() || engine.inline_active[index]) {
		return false;
	}
	engine.inline_active[index] = true;
	return true;
}

static void EndInline(AmprEngine id, uint32_t priority) {
	auto& engine = g_engines[static_cast<size_t>(id)];
	{
		std::scoped_lock lock(engine.mutex);
		engine.inline_active[EnginePriorityIndex(priority)] = false;
	}
	engine.cv.notify_one();
}

// `front`: the remainder of this priority's inline run (inline_active is set), queued before the
// buffers submitted while it ran.
static void DeferToEngine(AsyncSubmit& async, uint64_t command_buffer, CommandBufferState&& state,
                          std::vector<OrderedCommand>&& ordered, size_t start, bool front = false) {
	auto& engine = g_engines[static_cast<size_t>(async.engine)];
	if (async.submission_id != 0) {
		AprShared::SetSubmissionPending(async.submission_id);
	}
	{
		std::scoped_lock lock(engine.mutex);
		DeferredBuffer   buffer;
		buffer.command_buffer = command_buffer;
		buffer.state          = std::move(state);
		buffer.ordered        = std::move(ordered);
		buffer.start          = start;
		buffer.submission_id  = async.submission_id;
		buffer.result         = async.result;
		auto& queue = engine.queues[EnginePriorityIndex(async.priority)];
		if (front) {
			queue.push_front(std::move(buffer));
		} else {
			queue.push_back(std::move(buffer));
		}
		if (!engine.started) {
			engine.started = true;
			if (async.engine == AmprEngine::Amm) {
				LibKernel::Memory::SetPendingAmmMapHook(EnginePendingMapCovers);
			}
			std::thread(EngineThread, &engine,
			            async.engine == AmprEngine::Apr ? "AMPR APR engine" : "AMPR AMM engine")
			    .detach();
		}
	}
	engine.cv.notify_one();
	async.deferred = true;
}

static int ExecuteAprCommandBuffer(uint64_t command_buffer, int32_t* execution_result,
                                   uint32_t* error_offset,
                                   Profiler::LoadingAprSubmission* diagnostic, AsyncSubmit* async) {
	const bool async_enabled = async != nullptr && AmprAsyncEnabled();
	Profiler::ScopedLoadingOperation loading(Profiler::LoadingOperation::AprSubmit);
	if (diagnostic != nullptr) diagnostic->execution_observed = 1;
	const auto finish = [&](int result) {
		if (diagnostic != nullptr) {
			diagnostic->submit_result = static_cast<uint32_t>(result);
			if (execution_result != nullptr && error_offset != nullptr) {
				diagnostic->execution_result = static_cast<uint32_t>(*execution_result);
				diagnostic->error_offset = *error_offset;
			}
		}
		return result;
	};
	if (execution_result == nullptr || error_offset == nullptr) {
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprErrors);
		return finish(LibKernel::KERNEL_ERROR_EINVAL);
	}

	*execution_result = OK;
	*error_offset     = 0;

	CommandBufferState state {};
	if (!TryGetCommandBufferState(command_buffer, &state, true, diagnostic)) {
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprErrors);
		return finish(LibKernel::KERNEL_ERROR_EFAULT);
	}
	if (async != nullptr && async->engine == AmprEngine::Amm) {
		state.submit_seq = AmmOrder::NextSeq();
	}
	if (diagnostic != nullptr) {
		diagnostic->cached_buffer = state.buffer;
		diagnostic->cached_size = state.size;
		diagnostic->cached_offset = state.write_offset;
		std::array<uint32_t, COMMAND_BUFFER_SIZE / sizeof(uint32_t)> header {};
		// Observe the resolved object's backing without unprotecting pages, invoking
		// fault service, or dereferencing a raw submitted command-stream pointer.
		// This is a nontransactional diagnostic snapshot, not a coherence decision.
		if (LibKernel::Memory::TryReadBacking(diagnostic->resolved_object, header.data(), sizeof(header))) {
			diagnostic->header_valid = 1;
			diagnostic->header_type = header[0];
			diagnostic->header_offset = header[1];
			diagnostic->header_commands = header[2];
			diagnostic->header_size = header[3];
			diagnostic->header_buffer = uint64_t {header[4]} | (uint64_t {header[5]} << 32u);
			diagnostic->header_mismatch = (diagnostic->header_buffer != state.buffer ? 1u : 0u) |
			                              (diagnostic->header_size != state.size ? 2u : 0u) |
			                              (diagnostic->header_offset != state.write_offset ? 4u : 0u);
		}
	}

	std::vector<OrderedCommand> ordered;
	ordered.reserve(state.read_file_commands.size() + state.kernel_event_commands.size() +
	                state.write_address_commands.size() + state.amm_map_commands.size() +
	                state.sync_commands.size());
	for (size_t i = 0; i < state.read_file_commands.size(); i++) {
		if (state.read_file_commands[i].record_offset < state.write_offset) {
			ordered.push_back(
			    {state.read_file_commands[i].record_offset, CommandKind::ReadFile, i});
		}
	}
	for (size_t i = 0; i < state.kernel_event_commands.size(); i++) {
		if (state.kernel_event_commands[i].record_offset < state.write_offset) {
			ordered.push_back(
			    {state.kernel_event_commands[i].record_offset, CommandKind::KernelEvent, i});
		}
	}
	for (size_t i = 0; i < state.write_address_commands.size(); i++) {
		if (state.write_address_commands[i].record_offset < state.write_offset) {
			ordered.push_back(
			    {state.write_address_commands[i].record_offset, CommandKind::WriteAddress, i});
		}
	}
	for (size_t i = 0; i < state.amm_map_commands.size(); i++) {
		if (state.amm_map_commands[i].record_offset < state.write_offset) {
			ordered.push_back({state.amm_map_commands[i].record_offset, CommandKind::AmmMap, i});
		}
	}
	for (size_t i = 0; i < state.sync_commands.size(); i++) {
		if (state.sync_commands[i].record_offset < state.write_offset) {
			ordered.push_back({state.sync_commands[i].record_offset, CommandKind::Sync, i});
		}
	}

	std::sort(ordered.begin(), ordered.end(), [](const OrderedCommand& a, const OrderedCommand& b) {
		return a.record_offset < b.record_offset;
	});
	{
		// Assign the shared ticket and admit the buffer in one critical section. Otherwise
		// two same-priority submitters could register in one order and enqueue in another.
		std::unique_lock admission(g_streaming_admission, std::defer_lock);
		if (async_enabled && StreamingOrderEnabled()) {
			admission.lock();
			std::vector<StreamingRange> ranges;
			for (size_t i = 0; i < ordered.size(); ++i) {
				if (auto range = StreamingRangeOf(state, ordered[i], i)) ranges.push_back(*range);
			}
			state.streaming_seq = g_streaming_order.Register(std::move(ranges));
		}
		if (async_enabled && !TryBeginInline(async->engine, async->priority)) {
			DeferToEngine(*async, command_buffer, std::move(state), std::move(ordered), 0);
			return finish(OK);
		}
	}
	// Ends the inline run on every path below (after its remainder, if any, was queued first).
	struct InlineScope {
		AsyncSubmit* async;
		~InlineScope() {
			if (async != nullptr) {
				EndInline(async->engine, async->priority);
			}
		}
	} inline_scope {async_enabled ? async : nullptr};
	if (diagnostic != nullptr) {
		uint64_t signature = 14695981039346656037ull;
		const auto hash = [&](uint64_t value) {
			for (unsigned byte = 0; byte < 8; ++byte) {
				signature ^= (value >> (byte * 8u)) & 0xffu;
				signature *= 1099511628211ull;
			}
		};
		for (const auto& entry: ordered) {
			hash(static_cast<uint64_t>(entry.kind));
			hash(entry.record_offset);
			switch (entry.kind) {
				case CommandKind::ReadFile: {
					const auto& command = state.read_file_commands[entry.index];
					if (diagnostic->read_count++ == 0) {
						diagnostic->first_read_id = command.file_id;
						diagnostic->first_read_destination = command.destination;
						diagnostic->first_read_size = command.size;
						diagnostic->first_read_offset = command.file_offset;
					}
					hash(command.file_id); hash(command.destination); hash(command.size); hash(command.file_offset);
					break;
				}
				case CommandKind::KernelEvent: {
					++diagnostic->event_count;
					const auto& command = state.kernel_event_commands[entry.index];
					hash(command.eq); hash(static_cast<uint32_t>(command.id)); hash(command.data);
					break;
				}
				case CommandKind::WriteAddress: {
					++diagnostic->write_count;
					const auto& command = state.write_address_commands[entry.index];
					hash(command.address); hash(command.value);
					break;
				}
				case CommandKind::AmmMap: {
					++diagnostic->map_count;
					const auto& command = state.amm_map_commands[entry.index];
					hash(static_cast<uint32_t>(command.kind)); hash(command.va); hash(command.dmem_offset);
					hash(command.size); hash(static_cast<uint32_t>(command.type));
					hash(static_cast<uint32_t>(command.prot)); hash(command.gpu_mask_id);
					break;
				}
				case CommandKind::Sync: {
					const auto& command = state.sync_commands[entry.index];
					if (command.kind == CommandBufferState::SyncKind::WriteAddressFromCounter ||
					    command.kind == CommandBufferState::SyncKind::WriteAddressFromCounterPair ||
					    command.kind == CommandBufferState::SyncKind::WriteAddressFromTimeCounter) {
						++diagnostic->write_count;
					}
					hash(static_cast<uint32_t>(command.kind));
					hash(command.counter_index | (uint32_t {command.access} << 8u) |
					     (uint32_t {command.op} << 16u) | (uint32_t {command.mask_op} << 24u));
					hash(command.value); hash(command.mask); hash(command.address);
					break;
				}
			}
		}
		diagnostic->commands_signature = signature;
	}

	size_t blocked_at = SIZE_MAX;
	RunOrderedCommands(command_buffer, state, ordered, 0, execution_result, error_offset, diagnostic,
	                   async_enabled ? &blocked_at : nullptr);
	if (blocked_at != SIZE_MAX) {
		DeferToEngine(*async, command_buffer, std::move(state), std::move(ordered), blocked_at, true);
	} else {
		g_streaming_order.Finish(state.streaming_seq);
	}
	return finish(OK);
}

static bool AdvanceCommandBuffer(uint64_t command_buffer, uint64_t record_size) {
	std::scoped_lock      lock(g_command_buffer_mutex);
	CommandBufferIterator it;
	if (!GetOrCreateCommandBufferStateLocked(command_buffer, &it)) {
		return false;
	}

	auto& state = it->second;
	if (!EnsureCommandBufferRecordSpace(command_buffer, &state, record_size)) {
		return false;
	}

	std::memset(reinterpret_cast<void*>(state.buffer + state.write_offset), 0,
	            static_cast<size_t>(record_size));
	return CommitCommandBufferRecord(command_buffer, &state, record_size);
}

// KYTY_APR_KEEP_FILES=1 (default off; chenxiao07/KytyPS5 2f9a63da7 and 0fbe46bdf): APR reads go
// through game files kept open for the process (a handle per host path, its size read once), into
// a staging buffer the reading thread keeps, instead of an open, a size query, a read and a close
// per read with a new zero-filled buffer each time. Streams read in small pieces then get the
// file cache's read-ahead, and a first open no longer happens at every piece. The open itself is
// made outside the table's lock, so reads of files open already never wait behind it.
// KYTY_APR_PREPARE_WRITE=1 (default off; chenxiao07/KytyPS5 23011e4c5 and d635d6d70): before the
// bytes are copied in, a destination resource tracking watches is invalidated once (as the
// kernel's file reads do) instead of taking a write fault per 4 KiB page.
// KYTY_APR_IDLE_CLOSE=<seconds> (with KYTY_APR_KEEP_FILES; default 10, 0: never; chenxiao07/KytyPS5
// 88f8b5a05): a kept file closes once no read has used it for that long. While a file is open,
// Windows keeps the file cache's view of what was read through it in the system working set:
// memory in use, not available, given back only at exit (6.6-8 GB after a long Demon's Souls
// session there). Closed, its pages go to the standby list: still cached, but available.
static bool AprEnvOn(const char* name) {
	const auto* value = std::getenv(name);
	return value != nullptr && std::strcmp(value, "1") == 0;
}
static bool AprKeepFilesEnabled() {
	static const bool enabled = AprEnvOn("KYTY_APR_KEEP_FILES");
	return enabled;
}
static bool AprPrepareWriteEnabled() {
	static const bool enabled = AprEnvOn("KYTY_APR_PREPARE_WRITE");
	return enabled;
}

struct KeptAprFile {
	std::mutex   mutex; // one positioned read at a time on the shared handle
	Common::File file;
	uint64_t     size = 0;
	std::atomic<int64_t> last_use_ms {0}; // KYTY_APR_IDLE_CLOSE: when a read last ended
};

static int64_t AprNowMs() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(
	           std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

static int64_t AprIdleCloseMs() {
	static const int64_t ms = [] {
		const auto* value = std::getenv("KYTY_APR_IDLE_CLOSE");
		return value != nullptr && *value != '\0' ? std::strtoll(value, nullptr, 10) * 1000 : int64_t {10000};
	}();
	return ms;
}

static std::shared_ptr<KeptAprFile> OpenKeptAprFile(const std::filesystem::path& host_path) {
	static std::mutex                                                   table_mutex;
	static std::unordered_map<std::string, std::shared_ptr<KeptAprFile>> table;
	constexpr size_t MaxKeptFiles = 16384;
	static int64_t last_sweep_ms = 0;
	auto key = Common::PathToString(host_path);
	{
		std::lock_guard lock(table_mutex);
		// KYTY_APR_IDLE_CLOSE: at most once a second, files no read holds (only the table's
		// reference) and none has used for the idle time are let go (closed with that reference).
		if (const auto idle = AprIdleCloseMs(); idle > 0) {
			const auto now = AprNowMs();
			if (now - last_sweep_ms >= 1000) {
				last_sweep_ms = now;
				for (auto it = table.begin(); it != table.end();) {
					if (it->second.use_count() == 1 &&
					    now - it->second->last_use_ms.load(std::memory_order_relaxed) >= idle) {
						it = table.erase(it);
					} else {
						++it;
					}
				}
			}
		}
		if (auto it = table.find(key); it != table.end()) {
			return it->second;
		}
	}
	auto kept = std::make_shared<KeptAprFile>();
	if (!kept->file.Open(host_path, Common::File::Mode::Read)) {
		return nullptr;
	}
	kept->size = kept->file.Size();
	kept->last_use_ms.store(AprNowMs(), std::memory_order_relaxed);
	std::lock_guard lock(table_mutex);
	if (table.size() >= MaxKeptFiles) {
		// Readers holding an entry keep it alive; the others close with the table's references.
		table.clear();
	}
	// Another thread may have opened it meanwhile: keep one handle.
	return table.emplace(std::move(key), std::move(kept)).first->second;
}

// KYTY_APR_UNMAPPED_WAIT_MS=N (default 30000; 0 off): an APR read whose destination in the AMM
// window is not mapped yet waits up to N ms for the map, then fails with EFAULT instead of
// crashing in the copy. Streaming code (PPSA01474's archive reader) gates such a read on a
// wait-on-address that the thread submitting the AMM map satisfies; when that thread is slow (a
// boot that builds shaders), the synchronous executor's 1 s wait bound and the engine's wait
// cap give up first and the read overtook the map: the copy hit an unmapped page.
static uint64_t AprUnmappedWaitMs() {
	static const uint64_t ms = [] {
		const char* value = std::getenv("KYTY_APR_UNMAPPED_WAIT_MS");
		return value != nullptr && value[0] != '\0' ? std::strtoull(value, nullptr, 10) : uint64_t {30000};
	}();
	return ms;
}

static bool WaitForAmmDestination(uint64_t destination, uint64_t size) {
	const auto amm_base = LibKernel::Memory::GetAmmWindowBase();
	if (destination >= amm_base + AMM_VA_SIZE || destination + size <= amm_base ||
	    LibKernel::Memory::IsCommittedSpan(destination, size)) {
		return true;
	}
	const auto wait_ms = AprUnmappedWaitMs();
	if (wait_ms == 0) {
		return true; // the previous behaviour: copy and fault
	}
	HangWatchdog::Scope scope("apr-unmapped-destination", destination, size);
	const auto start    = std::chrono::steady_clock::now();
	const auto deadline = start + std::chrono::milliseconds(wait_ms);
	auto       poll     = std::chrono::microseconds(100);
	bool       mapped   = false;
	while (!(mapped = LibKernel::Memory::IsCommittedSpan(destination, size)) &&
	       std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(poll);
		poll = std::min(poll * 2, std::chrono::microseconds(2000));
	}
	static std::atomic<uint32_t> reported {0};
	if (!mapped || reported.fetch_add(1, std::memory_order_relaxed) < 32) {
		LOGF("\tAPR read into unmapped AMM memory 0x%016" PRIx64 "+0x%" PRIx64 ": waited %lld ms for its map: %s\n",
		     destination, size,
		     static_cast<long long>(
		         std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()),
		     mapped ? "mapped, reading" : "still unmapped, read fails (EFAULT)");
	}
	return mapped;
}

static int ReadHostFileToGuest(const std::filesystem::path& host_path, uint64_t file_offset,
                               uint64_t destination, uint64_t size, uint64_t* bytes_read,
                               uint32_t file_id, uint64_t submit_seq) {
	Profiler::ScopedLoadingOperation loading(Profiler::LoadingOperation::AprRead);
	Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprRequestedBytes, size);
	KytyEvents::NoteFileRead(size);
	if (bytes_read == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	*bytes_read = 0;
	if (size == 0) {
		return OK;
	}
	if (!AprShared::IsValidGuestRange(destination, size, true)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	const bool                      keep = AprKeepFilesEnabled();
	std::shared_ptr<KeptAprFile>    kept;
	std::unique_lock<std::mutex>    kept_lock;
	Common::File                    own_file;
	Common::File*                   file      = &own_file;
	uint64_t                        file_size = 0;
	if (keep) {
		kept = OpenKeptAprFile(host_path);
		if (kept == nullptr) {
			LOGF("\tAPR read missing host file: %s\n", Common::PathToString(host_path).c_str());
			return LibKernel::KERNEL_ERROR_ENOENT;
		}
		kept_lock = std::unique_lock(kept->mutex);
		file      = &kept->file;
		file_size = kept->size;
	} else {
		if (!own_file.Open(host_path, Common::File::Mode::Read)) {
			LOGF("\tAPR read missing host file: %s\n", Common::PathToString(host_path).c_str());
			return LibKernel::KERNEL_ERROR_ENOENT;
		}
		file_size = own_file.Size();
	}
	const auto close = [&] {
		if (!keep) {
			own_file.Close();
		}
	};
	if (file_offset >= file_size) {
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprShortReads);
		close();
		return OK;
	}
	if (!file->Seek(file_offset)) {
		close();
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	const auto readable = std::min<uint64_t>(size, file_size - file_offset);
	if (readable == 0) {
		close();
		return OK;
	}

	if (!WaitForAmmDestination(destination, readable)) {
		close();
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	if (AprPrepareWriteEnabled()) {
		(void)LibKernel::Memory::PrepareHostOverwrite(destination, readable);
	}

	const auto            buffer_size = static_cast<size_t>(std::min<uint64_t>(APR_HOST_READ_CHUNK_SIZE, readable));
	if (Graphics::WatchRange::Enabled()) {
		// Diagnostic only: which host file and offset fill a watched range (the copy lines carry just
		// the id). Logged only when this read overlaps a KYTY_WATCH_RANGE entry.
		char what[768] {};
		std::snprintf(what, sizeof(what),
		              "APR read id=0x%08x seq=%" PRIu64 " file_offset=0x%" PRIx64 " file_size=0x%" PRIx64 " host=%s",
		              file_id, submit_seq, file_offset, file_size, Common::PathToString(host_path).c_str());
		Graphics::WatchRange::Note(what, destination, readable);
	}
	std::vector<uint8_t>  own_buffer;
	thread_local std::vector<uint8_t> kept_buffer;
	auto&                 buffer = keep ? kept_buffer : own_buffer;
	if (buffer.size() < buffer_size) {
		buffer.resize(buffer_size);
	}
	while (*bytes_read < readable) {
		const auto request =
		    static_cast<uint32_t>(std::min<uint64_t>(buffer_size, readable - *bytes_read));
		uint32_t read = 0;
		{
			Profiler::ScopedLoadingOperation host_read(Profiler::LoadingOperation::AprHostRead);
			HangWatchdog::Scope wait("ampr-host-read", destination + *bytes_read, request,
			                         *bytes_read, file_offset + *bytes_read);
			file->Read(buffer.data(), request, &read);
		}
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprHostReadBytes, read);
		if (read == 0) {
			break;
		}
		{
			Profiler::ScopedLoadingOperation guest_copy(Profiler::LoadingOperation::AprGuestCopy);
			HangWatchdog::Scope copy("ampr-guest-copy", destination + *bytes_read, read);
			std::memcpy(reinterpret_cast<void*>(destination + *bytes_read), buffer.data(), read);
		}
		if (Graphics::WatchRange::Enabled()) {
			Graphics::WatchRange::NoteAprCopy(destination + *bytes_read, buffer.data(), read,
			                                  file_id, file_offset + *bytes_read, submit_seq);
		}
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprGuestCopiedBytes, read);
		*bytes_read += read;
	}

	close();
	if (kept != nullptr) {
		kept->last_use_ms.store(AprNowMs(), std::memory_order_relaxed);
	}
	if (*bytes_read < size) {
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprShortReads);
	}
	return OK;
}

static int KYTY_SYSV_ABI CommandBufferConstructor(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return OK;
	}

	return InitializeBaseCommandBuffer(reinterpret_cast<uint64_t>(command_buffer))
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI AprCommandBufferConstructor(void* command_buffer, void* reserved_state0,
                                                     void* reserved_state1) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return OK;
	}

	return InitializeAprReservedState(reinterpret_cast<uint64_t>(command_buffer),
	                                  reinterpret_cast<uint64_t>(reserved_state0),
	                                  reinterpret_cast<uint64_t>(reserved_state1))
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI AprCommandBufferDestructor(void* command_buffer) {
	PRINT_NAME();

	(void)command_buffer;
	return OK;
}

static int KYTY_SYSV_ABI CommandBufferDestructor(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return OK;
	}

	const auto       command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	std::scoped_lock lock(g_command_buffer_mutex);
	EraseCommandBufferStateLocked(command_buffer_addr);
	return OK;
}

static int KYTY_SYSV_ABI CommandBufferSetBuffer(void* command_buffer, void* buffer, uint32_t size) {
	PRINT_NAME();
	Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprCommandBufferSets);

	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	const auto command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	if (!ValidateCommandBufferHeader(command_buffer_addr)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (buffer == nullptr || (reinterpret_cast<uint64_t>(buffer) & 0x3u) != 0 || size == 0 ||
	    size > COMMAND_BUFFER_SIZE_MAX || (size & 0x3u) != 0) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	const auto old_buffer =
	    ReadCommandBufferUnchecked<uint64_t>(command_buffer_addr + COMMAND_BUFFER_DATA_OFFSET);
	if (old_buffer != 0) {
		return LibKernel::KERNEL_ERROR_EBUSY;
	}

	if (!WriteCommandBufferPointers(command_buffer_addr, reinterpret_cast<uint64_t>(buffer),
	                                size)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	WriteCommandBufferUnchecked(command_buffer_addr + COMMAND_BUFFER_NUM_OFFSET, int32_t {0});
	return OK;
}

static int KYTY_SYSV_ABI CommandBufferReset(void* command_buffer) {
	PRINT_NAME();
	Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprCommandResets);

	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EPERM;
	}

	const auto         command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	CommandBufferState state {};
	if (!TryGetCommandBufferState(command_buffer_addr, &state)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (state.buffer == 0) {
		return LibKernel::KERNEL_ERROR_EPERM;
	}

	if (!WriteCommandBufferPointers(command_buffer_addr, state.buffer, state.size)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	WriteCommandBufferUnchecked(command_buffer_addr + COMMAND_BUFFER_NUM_OFFSET, int32_t {0});
	return OK;
}

static void* KYTY_SYSV_ABI CommandBufferClearBuffer(void* command_buffer) {
	PRINT_NAME();
	Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprCommandBufferClears);

	if (command_buffer == nullptr) {
		return nullptr;
	}

	const auto command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	if (!ValidateCommandBufferHeader(command_buffer_addr)) {
		return nullptr;
	}
	const auto buffer =
	    ReadCommandBufferUnchecked<uint64_t>(command_buffer_addr + COMMAND_BUFFER_DATA_OFFSET);
	const auto size =
	    ReadCommandBufferUnchecked<uint32_t>(command_buffer_addr + COMMAND_BUFFER_SIZE_OFFSET);
	if (buffer == 0 || size == 0) {
		return nullptr;
	}

	if (!WriteVisibleCommandBufferPointers(command_buffer_addr, 0, 0)) {
		return nullptr;
	}

	std::scoped_lock lock(g_command_buffer_mutex);
	EraseCommandBufferStateLocked(command_buffer_addr);
	return reinterpret_cast<void*>(buffer);
}

static int KYTY_SYSV_ABI AprCommandBufferReadFile(void*    command_buffer, uint64_t, uint64_t,
                                                  uint32_t file_id, void* destination,
                                                  uint64_t size, uint64_t file_offset) {
	PRINT_NAME();

	const auto destination_addr = reinterpret_cast<uint64_t>(destination);
	if (command_buffer == nullptr || !IsValidAprReadRange(destination_addr, size) ||
	    !IsValidAprFileOffset(file_offset)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	const auto append_ok = AppendReadFileRecord(reinterpret_cast<uint64_t>(command_buffer), 0x17,
	                                            file_id, destination_addr, size, file_offset,
	                                            AprReadFileRecordSize(file_offset));
	return append_ok ? OK : LibKernel::KERNEL_ERROR_EFAULT;
}

static uint64_t AlignUp4(uint64_t value) {
	return (value + 3u) & ~uint64_t {3};
}

static uint64_t MarkerCommandSize(const char* msg, bool with_color) {
	const uint64_t msg_size = (msg == nullptr ? 0 : std::strlen(msg) + 1);
	return AlignUp4((with_color ? 8u : 4u) + msg_size);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeReadFile(uint64_t, uint64_t destination,
                                                         uint64_t size, uint64_t file_offset) {
	PRINT_NAME();

	return IsValidAprReadRange(destination, size) && IsValidAprFileOffset(file_offset)
	           ? AprReadFileRecordSize(file_offset)
	           : KernelErrorU64(LibKernel::KERNEL_ERROR_EINVAL);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeWriteKernelEventQueue(uint64_t, uint64_t, uint64_t,
                                                                      uint64_t, uint64_t,
                                                                      uint64_t) {
	PRINT_NAME();

	return KERNEL_EVENT_RECORD_SIZE;
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeFixed32(uint64_t, uint64_t, uint64_t, uint64_t,
                                                        uint64_t, uint64_t) {
	PRINT_NAME();

	return 0x20;
}

// Upstream KytyPS5 2b18f08: both exports measure the exact encoded wait length.
static int KYTY_SYSV_ABI MeasureCommandSizeWaitOnAddress(volatile uint64_t* address, uint64_t value,
                                                         uint8_t compare, uint8_t flush) {
	if (address == nullptr || (reinterpret_cast<uint64_t>(address) & 7u) != 0 ||
	    compare > 6u || flush > 1u) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	return value == 0 ? 8 : value <= UINT32_MAX ? 12 : 16;
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeWriteAddress(volatile uint64_t*, uint64_t value) {
	PRINT_NAME();

	return WriteAddressRecordSize(value);
}

static uint64_t KYTY_SYSV_ABI
MeasureCommandSizeWriteAddressFromTimeCounterOnCompletion(volatile uint64_t*) {
	PRINT_NAME();

	return 0x20;
}

static uint64_t KYTY_SYSV_ABI
MeasureCommandSizeWriteAddressFromCounterOnCompletion(volatile uint64_t*, uint8_t) {
	PRINT_NAME();

	return 0x20;
}

static uint64_t KYTY_SYSV_ABI
MeasureCommandSizeWriteAddressFromCounterPairOnCompletion(volatile uint64_t*, uint8_t) {
	PRINT_NAME();

	return 0x20;
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeWriteCounterOnCompletion(uint8_t, uint8_t, uint64_t,
                                                                         uint8_t) {
	PRINT_NAME();

	return 0x20;
}

static int64_t KYTY_SYSV_ABI MeasureAmmCommandSizeMap(uint64_t, uint64_t, int32_t, int32_t) {
	PRINT_NAME();

	return AMM_MAP_RECORD_SIZE;
}

static int64_t KYTY_SYSV_ABI MeasureAmmCommandSizeMapWithGpuMaskId(uint64_t, uint64_t, int32_t,
                                                                   int32_t, uint8_t) {
	PRINT_NAME();

	return AMM_MAP_RECORD_SIZE;
}

static int64_t KYTY_SYSV_ABI MeasureAmmCommandSizeMapDirect(uint64_t, uint64_t, uint64_t, int32_t,
                                                            int32_t) {
	PRINT_NAME();

	return AMM_MAP_DIRECT_RECORD_SIZE;
}

static int64_t KYTY_SYSV_ABI MeasureAmmCommandSizeMapDirectWithGpuMaskId(uint64_t, uint64_t,
                                                                         uint64_t, int32_t, int32_t,
                                                                         uint8_t) {
	PRINT_NAME();

	return AMM_MAP_DIRECT_RECORD_SIZE;
}

static int64_t KYTY_SYSV_ABI MeasureAmmCommandSizeUnmap(uint64_t, uint64_t) {
	PRINT_NAME();

	return AMM_UNMAP_RECORD_SIZE;
}

static int64_t KYTY_SYSV_ABI MeasureAprCommandSizeMapBegin(uint64_t va, uint64_t size, int32_t,
                                                           int32_t) {
	PRINT_NAME();

	return ValidateAmmMapArgs(va, size) ? APR_MAP_BEGIN_RECORD_SIZE
	                                    : LibKernel::KERNEL_ERROR_EINVAL;
}

static int64_t KYTY_SYSV_ABI MeasureAprCommandSizeMapDirectBegin(uint64_t va, uint64_t dmem_offset,
                                                                 uint64_t size, int32_t, int32_t) {
	PRINT_NAME();

	return ValidateAmmMapArgs(va, size) && (dmem_offset & (AMM_PAGE_SIZE - 1u)) == 0
	           ? APR_MAP_DIRECT_BEGIN_SIZE
	           : LibKernel::KERNEL_ERROR_EINVAL;
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeNop(uint32_t num_u32) {
	PRINT_NAME();

	return num_u32 == 0 ? sizeof(uint32_t)
	                    : AlignUp4(static_cast<uint64_t>(num_u32) * sizeof(uint32_t));
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeNopWithData(uint32_t num_u32, const uint32_t*) {
	PRINT_NAME();

	return AlignUp4((static_cast<uint64_t>(num_u32) + 1u) * sizeof(uint32_t));
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeReadFileGather(uint64_t size,
                                                               uint64_t file_offset) {
	PRINT_NAME();

	return IsValidAprReadSize(size) && IsValidAprFileOffset(file_offset)
	           ? AprReadGatherRecordSize(file_offset)
	           : KernelErrorU64(LibKernel::KERNEL_ERROR_EINVAL);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeReadFileScatter(uint64_t destination,
                                                                uint64_t size) {
	PRINT_NAME();

	return IsValidAprReadRange(destination, size) ? READ_SCATTER_RECORD_SIZE
	                                              : KernelErrorU64(LibKernel::KERNEL_ERROR_EINVAL);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeReadFileGatherScatter(uint64_t destination,
                                                                      uint64_t size,
                                                                      uint64_t file_offset) {
	PRINT_NAME();

	return IsValidAprReadRange(destination, size) && IsValidAprFileOffset(file_offset)
	           ? AprReadGatherScatterRecordSize(file_offset)
	           : KernelErrorU64(LibKernel::KERNEL_ERROR_EINVAL);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeMarkerWithColor(const char* msg, uint32_t) {
	PRINT_NAME();

	return MarkerCommandSize(msg, true);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeMarker(const char* msg) {
	PRINT_NAME();

	return MarkerCommandSize(msg, false);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizePopMarker() {
	PRINT_NAME();

	return sizeof(uint32_t);
}

static uint64_t KYTY_SYSV_ABI CommandBufferGetSize(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return 0;
	}

	uint32_t size = 0;
	AprShared::ReadGuest(reinterpret_cast<uint64_t>(command_buffer) + COMMAND_BUFFER_SIZE_OFFSET,
	                     &size);
	return size;
}

static uint64_t KYTY_SYSV_ABI CommandBufferGetCurrentOffset(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return 0;
	}

	uint32_t offset = 0;
	AprShared::ReadGuest(reinterpret_cast<uint64_t>(command_buffer) + COMMAND_BUFFER_OFFSET_OFFSET,
	                     &offset);
	return offset;
}

static int KYTY_SYSV_ABI CommandBufferGetType(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return 0;
	}

	uint32_t type = 0;
	AprShared::ReadGuest(reinterpret_cast<uint64_t>(command_buffer) + COMMAND_BUFFER_TYPE_OFFSET,
	                     &type);
	return static_cast<int>(type);
}

static void* KYTY_SYSV_ABI CommandBufferGetBufferBaseAddress(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return nullptr;
	}

	uint64_t buffer = 0;
	AprShared::ReadGuest(reinterpret_cast<uint64_t>(command_buffer) + COMMAND_BUFFER_DATA_OFFSET,
	                     &buffer);
	return reinterpret_cast<void*>(buffer);
}

static uint32_t KYTY_SYSV_ABI CommandBufferGetNumCommands(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return 0;
	}

	uint32_t num = 0;
	AprShared::ReadGuest(reinterpret_cast<uint64_t>(command_buffer) + COMMAND_BUFFER_NUM_OFFSET,
	                     &num);
	return num;
}

static int AppendNoOpCommand(void* command_buffer, uint64_t size) {
	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	return AdvanceCommandBuffer(reinterpret_cast<uint64_t>(command_buffer), AlignUp4(size))
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI CommandBufferWriteKernelEventQueue(void* command_buffer, uint64_t eq,
                                                            uint64_t id, uint64_t data, uint64_t,
                                                            uint64_t) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	return AppendKernelEventRecord(reinterpret_cast<uint64_t>(command_buffer), eq,
	                               static_cast<int32_t>(id), data)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI CommandBufferNop(void* command_buffer, uint32_t num_u32) {
	PRINT_NAME();

	if (num_u32 == 0 || num_u32 > 16) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	return AppendNoOpCommand(command_buffer, static_cast<uint64_t>(num_u32) * sizeof(uint32_t));
}

static int KYTY_SYSV_ABI CommandBufferNopWithData(void* command_buffer, uint32_t num_u32,
                                                  const uint32_t*) {
	PRINT_NAME();

	if (num_u32 > 15) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	return AppendNoOpCommand(command_buffer,
	                         (static_cast<uint64_t>(num_u32) + 1u) * sizeof(uint32_t));
}

static int KYTY_SYSV_ABI CommandBufferConstructNop(void*    command_buffer, uint32_t, const void*,
                                                   uint32_t bytes, const uint32_t*) {
	PRINT_NAME();

	return AppendNoOpCommand(command_buffer, sizeof(uint32_t) + bytes);
}

static int KYTY_SYSV_ABI CommandBufferConstructMarker(void*       command_buffer, uint32_t,
                                                      const char* msg, const uint32_t* color) {
	PRINT_NAME();

	return AppendNoOpCommand(command_buffer, MarkerCommandSize(msg, color != nullptr));
}

static int KYTY_SYSV_ABI CommandBufferSetMarker(void* command_buffer, const char* msg) {
	PRINT_NAME();

	return AppendNoOpCommand(command_buffer, MarkerCommandSize(msg, false));
}

static int KYTY_SYSV_ABI CommandBufferSetMarkerWithColor(void* command_buffer, const char* msg,
                                                         uint32_t) {
	PRINT_NAME();

	return AppendNoOpCommand(command_buffer, MarkerCommandSize(msg, true));
}

static int KYTY_SYSV_ABI CommandBufferPushMarker(void* command_buffer, const char* msg) {
	PRINT_NAME();

	return AppendNoOpCommand(command_buffer, MarkerCommandSize(msg, false));
}

static int KYTY_SYSV_ABI CommandBufferPushMarkerWithColor(void* command_buffer, const char* msg,
                                                          uint32_t) {
	PRINT_NAME();

	return AppendNoOpCommand(command_buffer, MarkerCommandSize(msg, true));
}

static int KYTY_SYSV_ABI CommandBufferPopMarker(void* command_buffer) {
	PRINT_NAME();

	return AppendNoOpCommand(command_buffer, sizeof(uint32_t));
}

// A counter/wait command whose operand encoding is outside the decoded tables in
// amprCounterBank.h. It keeps the historical behaviour (a 0x20-byte no-op record)
// so an unknown encoding never turns into a new guest-visible error, and is
// counted in AprUnsupportedWaitCommands / AprUnsupportedCounterCommands, which
// therefore only count encodings that are still not implemented.
static int AppendUnsupportedSyncCommand(void* command_buffer, bool is_wait, const char* name,
                                        uint32_t index, uint32_t access, uint32_t op,
                                        uint32_t mask_op) {
	Profiler::CountLoadingEvent(is_wait ? Profiler::LoadingEvent::AprUnsupportedWaitCommands
	                                    : Profiler::LoadingEvent::AprUnsupportedCounterCommands);
	if (g_sync_unsupported_logged.fetch_add(1, std::memory_order_relaxed) < 16) {
		LOGF("\tAMPR %s: unsupported encoding index=%u access=%u op=%u mask_op=%u; recorded as a "
		     "no-op\n",
		     name, index, access, op, mask_op);
	}
	return AppendNoOpCommand(command_buffer, SYNC_RECORD_SIZE);
}

static const char* SyncKindName(CommandBufferState::SyncKind kind) {
	switch (kind) {
		case CommandBufferState::SyncKind::WriteCounter: return "WriteCounter";
		case CommandBufferState::SyncKind::WaitOnCounter: return "WaitOnCounter";
		case CommandBufferState::SyncKind::WaitOnAddress: return "WaitOnAddress";
		case CommandBufferState::SyncKind::WriteAddressFromCounter: return "WriteAddressFromCounter";
		case CommandBufferState::SyncKind::WriteAddressFromCounterPair:
			return "WriteAddressFromCounterPair";
		case CommandBufferState::SyncKind::WriteAddressFromTimeCounter:
			return "WriteAddressFromTimeCounter";
	}
	return "?";
}

// Implemented (decoded) counter/wait commands are not CSV columns (that would
// need new Profiler::LoadingEvent entries); the first recording of each kind is
// logged so a run's log shows which of them a title actually uses.
static std::array<std::atomic<uint64_t>, 6> g_sync_recorded {};

static int AppendSyncCommand(void* command_buffer, const CommandBufferState::SyncCommand& command,
                             int append_error, uint64_t record_size = SYNC_RECORD_SIZE) {
	if (!AppendSyncRecord(reinterpret_cast<uint64_t>(command_buffer), command, record_size)) {
		return append_error;
	}
	const auto kind = static_cast<size_t>(command.kind);
	if (kind < g_sync_recorded.size() &&
	    g_sync_recorded[kind].fetch_add(1, std::memory_order_relaxed) == 0) {
		LOGF("\tAMPR first %s command recorded: cb=%p index=%u access=%u op=%u mask_op=%u "
		     "address=0x%016" PRIx64 "\n",
		     SyncKindName(command.kind), command_buffer,
		     static_cast<uint32_t>(command.counter_index), static_cast<uint32_t>(command.access),
		     static_cast<uint32_t>(command.op), static_cast<uint32_t>(command.mask_op),
		     command.address);
	}
	return OK;
}

static int KYTY_SYSV_ABI CommandBufferWaitOnAddress(void*              command_buffer,
                                                    volatile uint64_t* address, uint64_t reference,
                                                    uint8_t compare, uint8_t flush) {
	PRINT_NAME();

	const auto size = MeasureCommandSizeWaitOnAddress(address, reference, compare, flush);
	if (command_buffer == nullptr || size < 0) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState::SyncCommand command {};
	command.kind    = CommandBufferState::SyncKind::WaitOnAddress;
	command.op      = compare;
	command.value   = reference;
	command.address = reinterpret_cast<uint64_t>(address);
	return AppendSyncCommand(command_buffer, command, LibKernel::KERNEL_ERROR_EFAULT,
	                         static_cast<uint64_t>(size));
}

static int KYTY_SYSV_ABI CommandBufferWaitOnCounter(void* command_buffer, uint8_t counter_index,
                                                    uint8_t access, uint64_t reference,
                                                    uint8_t compare, uint8_t mask_op, uint64_t mask,
                                                    uint8_t /*flush*/) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	if (!CounterBank::DecodeLane(counter_index, access, nullptr) ||
	    !CounterBank::IsValidCompare(compare) || !CounterBank::IsValidMaskOp(mask_op)) {
		return AppendUnsupportedSyncCommand(command_buffer, true, "WaitOnCounter", counter_index,
		                                    access, compare, mask_op);
	}

	CommandBufferState::SyncCommand command {};
	command.kind          = CommandBufferState::SyncKind::WaitOnCounter;
	command.counter_index = counter_index;
	command.access        = access;
	command.op            = compare;
	command.mask_op       = mask_op;
	command.value         = reference;
	command.mask          = mask;
	return AppendSyncCommand(command_buffer, command, LibKernel::KERNEL_ERROR_EFAULT);
}

static int AppendWriteCounterCommand(void* command_buffer, const char* name, uint8_t counter_index,
                                     uint8_t access, uint64_t value, uint8_t op) {
	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	if (!CounterBank::DecodeLane(counter_index, access, nullptr) ||
	    !CounterBank::IsValidWriteOp(op)) {
		return AppendUnsupportedSyncCommand(command_buffer, false, name, counter_index, access, op,
		                                    0);
	}

	CommandBufferState::SyncCommand command {};
	command.kind          = CommandBufferState::SyncKind::WriteCounter;
	command.counter_index = counter_index;
	command.access        = access;
	command.op            = op;
	command.value         = value;
	return AppendSyncCommand(command_buffer, command, LibKernel::KERNEL_ERROR_EFAULT);
}

// WriteAddressFromCounter writes the 32-bit counter zero-extended to 64 bits;
// the Pair form writes counter N in the low word and counter N+1 in the high word;
// the time-counter form writes the process time counter at execution time.
static int AppendWriteAddressFromSyncCommand(void* command_buffer, const char* name,
                                             volatile uint64_t* address,
                                             CommandBufferState::SyncKind kind,
                                             uint8_t counter_index) {
	if (command_buffer == nullptr || address == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState::SyncCommand command {};
	command.kind          = kind;
	command.counter_index = counter_index;
	command.address       = reinterpret_cast<uint64_t>(address);
	if (kind != CommandBufferState::SyncKind::WriteAddressFromTimeCounter) {
		command.access = kind == CommandBufferState::SyncKind::WriteAddressFromCounterPair
		                     ? CounterBank::ACCESS_PAIR_64
		                     : CounterBank::ACCESS_32;
		if (!CounterBank::DecodeLane(counter_index, command.access, nullptr)) {
			return AppendUnsupportedSyncCommand(command_buffer, false, name, counter_index,
			                                    command.access, 0, 0);
		}
	}
	return AppendSyncCommand(command_buffer, command, LibKernel::KERNEL_ERROR_EBUSY);
}

static int AppendWriteAddressCommand(void* command_buffer, volatile uint64_t* address,
                                     uint64_t value, uint64_t record_size) {
	if (command_buffer == nullptr || address == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	return AppendWriteAddressRecord(reinterpret_cast<uint64_t>(command_buffer),
	                                reinterpret_cast<uint64_t>(address), value, record_size)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI CommandBufferWriteAddress(void* command_buffer, volatile uint64_t* address,
                                                   uint64_t value, uint32_t) {
	PRINT_NAME();

	return AppendWriteAddressCommand(command_buffer, address, value, WriteAddressRecordSize(value));
}

static int KYTY_SYSV_ABI CommandBufferWriteAddressOnCompletion(void*              command_buffer,
                                                               volatile uint64_t* address,
                                                               uint64_t           value) {
	PRINT_NAME();

	return AppendWriteAddressCommand(command_buffer, address, value, WriteAddressRecordSize(value));
}

static int KYTY_SYSV_ABI CommandBufferWriteCounter(void* command_buffer, uint8_t counter_index,
                                                   uint8_t access, uint64_t value, uint8_t op,
                                                   uint32_t /*flags*/) {
	PRINT_NAME();

	return AppendWriteCounterCommand(command_buffer, "WriteCounter", counter_index, access, value,
	                                 op);
}

// Takes effect after every earlier record in the buffer has completed, which is
// what the synchronous executor does for every record (see the execution-model
// note above ExecuteSyncCommand).
static int KYTY_SYSV_ABI CommandBufferWriteCounterOnCompletion(void*    command_buffer,
                                                               uint8_t  counter_index,
                                                               uint8_t  access, uint64_t value,
                                                               uint8_t  op) {
	PRINT_NAME();

	return AppendWriteCounterCommand(command_buffer, "WriteCounterOnCompletion", counter_index,
	                                 access, value, op);
}

static int KYTY_SYSV_ABI CommandBufferWriteAddressFromTimeCounter(void*              command_buffer,
                                                                  volatile uint64_t* address,
                                                                  uint32_t /*flags*/) {
	PRINT_NAME();

	return AppendWriteAddressFromSyncCommand(
	    command_buffer, "WriteAddressFromTimeCounter", address,
	    CommandBufferState::SyncKind::WriteAddressFromTimeCounter, 0);
}

static int KYTY_SYSV_ABI CommandBufferWriteAddressFromTimeCounterOnCompletion(
    void* command_buffer, volatile uint64_t* address) {
	PRINT_NAME();

	return AppendWriteAddressFromSyncCommand(
	    command_buffer, "WriteAddressFromTimeCounterOnCompletion", address,
	    CommandBufferState::SyncKind::WriteAddressFromTimeCounter, 0);
}

static int KYTY_SYSV_ABI CommandBufferWriteAddressFromCounter(void*              command_buffer,
                                                              volatile uint64_t* address,
                                                              uint8_t            counter_index,
                                                              uint32_t /*flags*/) {
	PRINT_NAME();

	return AppendWriteAddressFromSyncCommand(command_buffer, "WriteAddressFromCounter", address,
	                                         CommandBufferState::SyncKind::WriteAddressFromCounter,
	                                         counter_index);
}

static int KYTY_SYSV_ABI CommandBufferWriteAddressFromCounterOnCompletion(
    void* command_buffer, volatile uint64_t* address, uint8_t counter_index) {
	PRINT_NAME();

	return AppendWriteAddressFromSyncCommand(
	    command_buffer, "WriteAddressFromCounterOnCompletion", address,
	    CommandBufferState::SyncKind::WriteAddressFromCounter, counter_index);
}

static int KYTY_SYSV_ABI CommandBufferWriteAddressFromCounterPair(void*              command_buffer,
                                                                  volatile uint64_t* address,
                                                                  uint8_t            counter_index,
                                                                  uint32_t /*flags*/) {
	PRINT_NAME();

	return AppendWriteAddressFromSyncCommand(
	    command_buffer, "WriteAddressFromCounterPair", address,
	    CommandBufferState::SyncKind::WriteAddressFromCounterPair, counter_index);
}

static int KYTY_SYSV_ABI CommandBufferWriteAddressFromCounterPairOnCompletion(
    void* command_buffer, volatile uint64_t* address, uint8_t counter_index) {
	PRINT_NAME();

	return AppendWriteAddressFromSyncCommand(
	    command_buffer, "WriteAddressFromCounterPairOnCompletion", address,
	    CommandBufferState::SyncKind::WriteAddressFromCounterPair, counter_index);
}

static int KYTY_SYSV_ABI AprCommandBufferReadFileGather(void*    command_buffer, uint64_t, uint64_t,
                                                        uint64_t size, uint64_t file_offset) {
	PRINT_NAME();

	if (command_buffer == nullptr || !IsValidAprReadSize(size) ||
	    !IsValidAprFileOffset(file_offset)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState state {};
	const auto         command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	if (!TryGetCommandBufferState(command_buffer_addr, &state)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (!state.gather_scatter_valid ||
	    !IsValidAprReadRange(state.gather_scatter_destination, size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	return AppendReadFileRecord(command_buffer_addr, 0x18, state.gather_scatter_file_id,
	                            state.gather_scatter_destination, size, file_offset,
	                            AprReadGatherRecordSize(file_offset))
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI AprCommandBufferReadFileScatter(void* command_buffer, uint64_t, uint64_t,
                                                         void* destination, uint64_t size) {
	PRINT_NAME();

	const auto destination_addr = reinterpret_cast<uint64_t>(destination);
	if (command_buffer == nullptr || !IsValidAprReadRange(destination_addr, size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState state {};
	const auto         command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	if (!TryGetCommandBufferState(command_buffer_addr, &state)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (!state.gather_scatter_valid || !IsValidAprFileOffset(state.gather_scatter_file_offset)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	return AppendReadFileRecord(command_buffer_addr, 0x19, state.gather_scatter_file_id,
	                            destination_addr, size, state.gather_scatter_file_offset,
	                            READ_SCATTER_RECORD_SIZE)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI AprCommandBufferReadFileGatherScatter(void* command_buffer, uint64_t,
                                                               uint64_t, void* destination,
                                                               uint64_t size,
                                                               uint64_t file_offset) {
	PRINT_NAME();

	const auto destination_addr = reinterpret_cast<uint64_t>(destination);
	if (command_buffer == nullptr || !IsValidAprReadRange(destination_addr, size) ||
	    !IsValidAprFileOffset(file_offset)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState state {};
	const auto         command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	if (!TryGetCommandBufferState(command_buffer_addr, &state)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (!state.gather_scatter_valid) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	return AppendReadFileRecord(command_buffer_addr, 0x1a, state.gather_scatter_file_id,
	                            destination_addr, size, file_offset,
	                            AprReadGatherScatterRecordSize(file_offset))
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI AprCommandBufferResetGatherScatterState(void* command_buffer, uint64_t,
                                                                 uint64_t) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	const auto command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	if (AppendNoOpCommand(command_buffer, RESET_GATHER_SCATTER_SIZE) != OK) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	std::scoped_lock lock(g_command_buffer_mutex);
	auto             it = g_command_buffers.find(command_buffer_addr);
	if (it != g_command_buffers.end()) {
		it->second.gather_scatter_valid       = false;
		it->second.gather_scatter_file_id     = 0;
		it->second.gather_scatter_destination = 0;
		it->second.gather_scatter_file_offset = 0;
	}
	UpdateCommandBufferTypeFlags(command_buffer_addr, 0, APR_TYPE_GATHER_SCATTER_VALID);
	return OK;
}

static int KYTY_SYSV_ABI AprCommandBufferMapBegin(void* command_buffer, uint64_t va, uint64_t size,
                                                  int32_t, int32_t) {
	PRINT_NAME();

	if (command_buffer == nullptr || !ValidateAmmMapArgs(va, size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	if (AppendNoOpCommand(command_buffer, APR_MAP_BEGIN_RECORD_SIZE) != OK) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	UpdateCommandBufferTypeFlags(reinterpret_cast<uint64_t>(command_buffer), APR_TYPE_MAP_ACTIVE,
	                             0);
	return OK;
}

static int KYTY_SYSV_ABI AprCommandBufferMapDirectBegin(void* command_buffer, uint64_t va,
                                                        uint64_t dmem_offset, uint64_t size,
                                                        int32_t, int32_t) {
	PRINT_NAME();

	if (command_buffer == nullptr || !ValidateAmmMapArgs(va, size) ||
	    (dmem_offset & (AMM_PAGE_SIZE - 1u)) != 0) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	if (AppendNoOpCommand(command_buffer, APR_MAP_DIRECT_BEGIN_SIZE) != OK) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	UpdateCommandBufferTypeFlags(reinterpret_cast<uint64_t>(command_buffer), APR_TYPE_MAP_ACTIVE,
	                             0);
	return OK;
}

static int KYTY_SYSV_ABI AprCommandBufferMapEnd(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EPERM;
	}

	uint32_t   type                = 0;
	const auto command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	if (!AprShared::ReadGuest(command_buffer_addr + COMMAND_BUFFER_TYPE_OFFSET, &type)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if ((type & APR_TYPE_MAP_ACTIVE) == 0) {
		return LibKernel::KERNEL_ERROR_EPERM;
	}

	if (AppendNoOpCommand(command_buffer, APR_MAP_END_RECORD_SIZE) != OK) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	UpdateCommandBufferTypeFlags(command_buffer_addr, 0, APR_TYPE_MAP_ACTIVE);
	return OK;
}

static int KYTY_SYSV_ABI AmmCommandBufferMap(void* command_buffer, uint64_t va, uint64_t size,
                                             int32_t type, int32_t prot) {
	PRINT_NAME();

	if (command_buffer == nullptr || !ValidateAmmMapArgs(va, size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState::AmmMapCommand command {};
	command.kind = AmmCommandKind::MapAuto;
	command.va   = va;
	command.size = size;
	command.type = type;
	command.prot = prot;

	return AppendAmmMapRecord(reinterpret_cast<uint64_t>(command_buffer), command,
	                          AMM_MAP_RECORD_SIZE)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI AmmCommandBufferMapWithGpuMaskId(void* command_buffer, uint64_t va,
                                                          uint64_t size, int32_t type, int32_t prot,
                                                          uint8_t gpu_mask_id) {
	PRINT_NAME();

	if (command_buffer == nullptr || !ValidateAmmMapArgs(va, size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState::AmmMapCommand command {};
	command.kind        = AmmCommandKind::MapAuto;
	command.va          = va;
	command.size        = size;
	command.type        = type;
	command.prot        = prot;
	command.gpu_mask_id = gpu_mask_id;

	return AppendAmmMapRecord(reinterpret_cast<uint64_t>(command_buffer), command,
	                          AMM_MAP_RECORD_SIZE)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI AmmCommandBufferMapDirect(void* command_buffer, uint64_t va,
                                                   uint64_t dmem_offset, uint64_t size,
                                                   int32_t type, int32_t prot) {
	PRINT_NAME();

	if (command_buffer == nullptr || !ValidateAmmMapArgs(va, size) ||
	    (dmem_offset & (AMM_PAGE_SIZE - 1u)) != 0) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState::AmmMapCommand command {};
	command.kind        = AmmCommandKind::MapDirect;
	command.va          = va;
	command.dmem_offset = dmem_offset;
	command.size        = size;
	command.type        = type;
	command.prot        = prot;

	return AppendAmmMapRecord(reinterpret_cast<uint64_t>(command_buffer), command,
	                          AMM_MAP_DIRECT_RECORD_SIZE)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI AmmCommandBufferMapDirectWithGpuMaskId(void* command_buffer, uint64_t va,
                                                                uint64_t dmem_offset, uint64_t size,
                                                                int32_t type, int32_t prot,
                                                                uint8_t gpu_mask_id) {
	PRINT_NAME();

	if (command_buffer == nullptr || !ValidateAmmMapArgs(va, size) ||
	    (dmem_offset & (AMM_PAGE_SIZE - 1u)) != 0) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState::AmmMapCommand command {};
	command.kind        = AmmCommandKind::MapDirect;
	command.va          = va;
	command.dmem_offset = dmem_offset;
	command.size        = size;
	command.type        = type;
	command.prot        = prot;
	command.gpu_mask_id = gpu_mask_id;

	return AppendAmmMapRecord(reinterpret_cast<uint64_t>(command_buffer), command,
	                          AMM_MAP_DIRECT_RECORD_SIZE)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

// PRT reservation and physical allocation are separate ordered AMM commands.
static bool ValidateAmmPrtArgs(uint64_t va, uint64_t size) {
	const auto amm_base = LibKernel::Memory::GetAmmWindowBase();
	return ValidateAmmMapArgs(va, size) && va >= amm_base &&
	       va - amm_base < AMM_VA_SIZE && size <= AMM_VA_SIZE - (va - amm_base);
}

static int KYTY_SYSV_ABI AmmCommandBufferMapAsPrt(void* command_buffer, uint64_t va,
                                                  uint64_t size) {
	PRINT_NAME();
	if (command_buffer == nullptr || !ValidateAmmPrtArgs(va, size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	CommandBufferState::AmmMapCommand command {};
	command.kind = AmmCommandKind::MapAsPrt;
	command.va = va;
	command.size = size;
	int result = OK;
	AppendAmmMapRecord(reinterpret_cast<uint64_t>(command_buffer), command,
	                   AMM_MAP_AS_PRT_RECORD_SIZE, nullptr, &result);
	return result;
}

// Release the physical pages without removing the partial-residency VA reservation.
static int KYTY_SYSV_ABI AmmCommandBufferUnmapToPrt(void* command_buffer, uint64_t va,
                                                   uint64_t size) {
	PRINT_NAME();
	if (command_buffer == nullptr || !ValidateAmmPrtArgs(va, size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	const uint32_t record[] = {
	    0x228u, static_cast<uint32_t>(va >> 14),
	    static_cast<uint32_t>((size >> 14 << 5) | ((va >> 46) & 3))};
	CommandBufferState::AmmMapCommand command {};
	command.kind = AmmCommandKind::MapAsPrt;
	command.va = va;
	command.size = size;
	int result = OK;
	AppendAmmMapRecord(reinterpret_cast<uint64_t>(command_buffer), command,
	                   sizeof(record), record, &result);
	return result;
}

static int KYTY_SYSV_ABI AmmCommandBufferAllocatePaForPrt(void* command_buffer, uint64_t va,
                                                         uint64_t size, int32_t type, int32_t prot) {
	PRINT_NAME();
	if (command_buffer == nullptr || !ValidateAmmPrtArgs(va, size) ||
	    type < 11 || type > 20 || (prot & ~0x3f3) != 0) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	// A write grants the corresponding CPU, AMPR or ACP read access.
	prot |= (prot >> 1) & 0x141;
	const uint32_t record[] = {
	    0x326u | static_cast<uint32_t>(type) << 27 | static_cast<uint32_t>(prot) << 12,
	    static_cast<uint32_t>(va >> 14),
	    0x40000000u | static_cast<uint32_t>((size >> 12) & 0x1ffffffc) |
	        static_cast<uint32_t>((va >> 46) & 3),
	    0x3fbu};
	CommandBufferState::AmmMapCommand command {};
	command.kind = AmmCommandKind::AllocatePaForPrt;
	command.va = va;
	command.size = size;
	command.type = type;
	command.prot = prot;
	int result = OK;
	AppendAmmMapRecord(reinterpret_cast<uint64_t>(command_buffer), command,
	                   sizeof(record), record, &result);
	return result;
}

static int KYTY_SYSV_ABI AmmCommandBufferUnmap(void* command_buffer, uint64_t va, uint64_t size) {
	PRINT_NAME();

	if (command_buffer == nullptr || !ValidateAmmMapArgs(va, size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState::AmmMapCommand command {};
	command.kind = AmmCommandKind::Unmap;
	command.va   = va;
	command.size = size;

	return AppendAmmMapRecord(reinterpret_cast<uint64_t>(command_buffer), command,
	                          AMM_UNMAP_RECORD_SIZE)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI AmmGiveDirectMemory(int64_t search_start, int64_t search_end,
                                             uint64_t size, uint64_t align, int32_t usage,
                                             int64_t* dmem_offset) {
	PRINT_NAME();

	if (dmem_offset == nullptr || size == 0 ||
	    (usage != AMM_USAGE_DIRECT && usage != AMM_USAGE_AUTO)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	int64_t allocated = 0;
	int     result = LibKernel::Memory::KernelAllocateDirectMemory(search_start, search_end, size,
	                                                               align, 0, &allocated);
	if (result != OK) {
		return result;
	}

	*dmem_offset = allocated;
	if (usage == AMM_USAGE_AUTO) {
		std::scoped_lock lock(g_amm_auto_pool_mutex);
		AmmAutoFreeAdd(static_cast<uint64_t>(allocated), size);
	}

	return OK;
}

static void KYTY_SYSV_ABI AmmGetVirtualAddressRanges(uint64_t* va_start, uint64_t* va_end,
                                                     uint64_t* multimap_va_start,
                                                     uint64_t* multimap_va_end) {
	PRINT_NAME();

	const auto amm_base = LibKernel::Memory::GetAmmWindowBase();
	if (va_start != nullptr) {
		AprShared::WriteGuest(reinterpret_cast<uint64_t>(va_start), amm_base);
	}
	if (va_end != nullptr) {
		AprShared::WriteGuest(reinterpret_cast<uint64_t>(va_end), amm_base + AMM_VA_SIZE);
	}
	if (multimap_va_start != nullptr) {
		AprShared::WriteGuest(reinterpret_cast<uint64_t>(multimap_va_start),
		                      amm_base + AMM_VA_SIZE / 2u);
	}
	if (multimap_va_end != nullptr) {
		AprShared::WriteGuest(reinterpret_cast<uint64_t>(multimap_va_end),
		                      amm_base + AMM_VA_SIZE);
	}
}

static int KYTY_SYSV_ABI AmmGetUsageStatsData(AmmUsageStatsData* stats) {
	PRINT_NAME();
	Profiler::CountLoadingEvent(Profiler::LoadingEvent::AmmUsageStatsQueries);

	if (stats == nullptr || stats->size_in_bytes > sizeof(AmmUsageStatsData)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	AmmUsageStatsData out {};
	out.size_in_bytes               = stats->size_in_bytes;
	out.num_page_table_pool_entries = 512;
	out.ring_idle_flags             = 0x7;
	const auto write_size           = std::min<uint64_t>(stats->size_in_bytes, sizeof(out));
	return AprShared::WriteGuestBytes(reinterpret_cast<uint64_t>(stats), &out, write_size)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI AmmSetPageTablePoolOccupancyNotificationThreshold(uint32_t threshold) {
	PRINT_NAME();
	if (Profiler::LoadingEnabled()) {
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::AmmOccupancyThresholdCalls);
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::AmmOccupancyThresholdSum, threshold);
	}

	return OK;
}

static int KYTY_SYSV_ABI AmmSubmitCommandBuffer(void* command_buffer_base, uint32_t argument1,
                                               uint32_t argument2) {
	PRINT_NAME();
	HangTrace::SetGuestCaller(reinterpret_cast<uint64_t>(__builtin_return_address(0)));
	Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprSubmitPlain);
	AprShared::LoadingSubmissionDiagnostic diagnostic(
	    3, reinterpret_cast<uint64_t>(command_buffer_base), argument1, 0, 0, argument2);

	if (command_buffer_base == nullptr) {
		return diagnostic.Return(LibKernel::KERNEL_ERROR_EINVAL);
	}

	int32_t     execution_result = OK;
	uint32_t    error_offset     = 0;
	AsyncSubmit async {AmprEngine::Amm, 0, 0, argument2};
	return diagnostic.Return(ExecuteAprCommandBuffer(reinterpret_cast<uint64_t>(command_buffer_base),
	                                                &execution_result, &error_offset, diagnostic.Get(),
	                                                &async));
}

static int KYTY_SYSV_ABI AmmSubmitCommandBufferAndGetId(void* command_buffer_base, uint32_t argument1,
                                                        uint32_t argument2, uint32_t* out_submission_id) {
	PRINT_NAME();
	HangTrace::SetGuestCaller(reinterpret_cast<uint64_t>(__builtin_return_address(0)));
	Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprSubmitAndGetId);
	AprShared::LoadingSubmissionDiagnostic diagnostic(
	    5, reinterpret_cast<uint64_t>(command_buffer_base), argument1, 0,
	    reinterpret_cast<uint64_t>(out_submission_id), argument2);

	if (command_buffer_base == nullptr || out_submission_id == nullptr) {
		return diagnostic.Return(LibKernel::KERNEL_ERROR_EINVAL);
	}

	const auto command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer_base);
	const auto id                  = AprShared::AllocateSubmissionId(command_buffer_addr, 0);
	diagnostic.SetId(id);

	int32_t     execution_result = OK;
	uint32_t    error_offset     = 0;
	AsyncSubmit async {AmprEngine::Amm, id, 0, argument2};
	auto        submit_result = ExecuteAprCommandBuffer(command_buffer_addr, &execution_result,
	                                                    &error_offset, diagnostic.Get(), &async);
	if (submit_result != OK) {
		return diagnostic.Return(submit_result);
	}
	if (!async.deferred) {
		AprShared::SetSubmissionResult(id, execution_result, error_offset);
	}

	if (!AprShared::WriteGuest(reinterpret_cast<uint64_t>(out_submission_id), id)) {
		return diagnostic.Return(LibKernel::KERNEL_ERROR_EFAULT);
	}

	return diagnostic.Return(OK);
}

static int KYTY_SYSV_ABI AmmSubmitCommandBufferAndGetResult(void* command_buffer_base, uint32_t argument1,
                                                            uint32_t argument2, void* result,
                                                            uint32_t* out_submission_id) {
	PRINT_NAME();
	HangTrace::SetGuestCaller(reinterpret_cast<uint64_t>(__builtin_return_address(0)));
	Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprSubmitAndGetResult);
	AprShared::LoadingSubmissionDiagnostic diagnostic(
	    4, reinterpret_cast<uint64_t>(command_buffer_base), argument1, reinterpret_cast<uint64_t>(result),
	    reinterpret_cast<uint64_t>(out_submission_id), argument2);

	if (command_buffer_base == nullptr) {
		return diagnostic.Return(LibKernel::KERNEL_ERROR_EINVAL);
	}

	const auto command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer_base);
	const auto id =
	    AprShared::AllocateSubmissionId(command_buffer_addr, reinterpret_cast<uint64_t>(result));
	diagnostic.SetId(id);

	int32_t     execution_result = OK;
	uint32_t    error_offset     = 0;
	AsyncSubmit async {AmprEngine::Amm, id, reinterpret_cast<uint64_t>(result), argument2};
	auto        submit_result = ExecuteAprCommandBuffer(command_buffer_addr, &execution_result,
	                                                    &error_offset, diagnostic.Get(), &async);
	if (submit_result != OK) {
		return diagnostic.Return(submit_result);
	}
	if (!async.deferred) {
		AprShared::SetSubmissionResult(id, execution_result, error_offset);
	}

	if (out_submission_id != nullptr &&
	    !AprShared::WriteGuest(reinterpret_cast<uint64_t>(out_submission_id), id)) {
		return diagnostic.Return(LibKernel::KERNEL_ERROR_EFAULT);
	}

	// A deferred buffer's result is written by its engine thread when it completes.
	return diagnostic.Return(async.deferred ? OK
	                                        : AprShared::WriteResult(result, execution_result, error_offset));
}

static int KYTY_SYSV_ABI AmmWaitCommandBufferCompletion(uint32_t submission_id) {
	PRINT_NAME();

	AprShared::SubmissionState state {};
	if (!AprShared::CompleteSubmission(submission_id, &state)) {
		Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprWaitUnknownId);
		return LibKernel::KERNEL_ERROR_ESRCH;
	}
	Profiler::CountLoadingEvent(Profiler::LoadingEvent::AprWaitCompleted);

	if (state.result != 0) {
		return AprShared::WriteResult(reinterpret_cast<void*>(state.result), state.execution_result,
		                              state.error_offset);
	}

	return OK;
}

} // namespace Ampr

LIB_DEFINE(InitAmpr_1) {
	LIB_FUNC("8aI7R7WaOlc", Ampr::CommandBufferConstructor);
	LIB_FUNC("a8uLzYY--tM", Ampr::AprCommandBufferConstructor);
	LIB_FUNC("Qs1xtplKo0U", Ampr::AprCommandBufferDestructor);
	LIB_FUNC("GuchCTefuZw", Ampr::CommandBufferDestructor);
	LIB_FUNC("N-FSPA4S3nI", Ampr::CommandBufferSetBuffer);
	LIB_FUNC("baQO9ez2gL4", Ampr::CommandBufferReset);
	LIB_FUNC("ULvXMDz56po", Ampr::CommandBufferClearBuffer);
	LIB_FUNC("VEDMaQmJZng", Ampr::CommandBufferGetType);
	LIB_FUNC("RPCAhx-aabE", Ampr::CommandBufferGetBufferBaseAddress);
	LIB_FUNC("gzndltBEzWc", Ampr::CommandBufferGetNumCommands);
	LIB_FUNC("GmOguNIsuKk", Ampr::CommandBufferConstructNop);
	LIB_FUNC("tNn5WBkta60", Ampr::CommandBufferNop);
	LIB_FUNC("pFQ9UHpO52s", Ampr::CommandBufferNopWithData);
	LIB_FUNC("4UkZbYKVF7c", Ampr::CommandBufferConstructMarker);
	LIB_FUNC("sWbST0oQKsc", Ampr::CommandBufferSetMarkerWithColor);
	LIB_FUNC("4quckD2y7Pg", Ampr::CommandBufferSetMarker);
	LIB_FUNC("f12ObAMEi9A", Ampr::CommandBufferPushMarkerWithColor);
	LIB_FUNC("dXPaz65HNmk", Ampr::CommandBufferPushMarker);
	LIB_FUNC("mv0O8Zg0woU", Ampr::CommandBufferPopMarker);
	LIB_FUNC("DLfoNxTFNVk", Ampr::CommandBufferWaitOnAddress);
	LIB_FUNC("V7GQTEeUfhw", Ampr::CommandBufferWaitOnAddress);
	LIB_FUNC("cQb8Zr8Q0Y0", Ampr::CommandBufferWaitOnCounter);
	LIB_FUNC("j0+3uJMxYJY", Ampr::CommandBufferWriteAddress);
	LIB_FUNC("sJXyWHjP-F8", Ampr::CommandBufferWriteAddressOnCompletion);
	LIB_FUNC("jK+yuYCI7MA", Ampr::CommandBufferWriteCounter);
	LIB_FUNC("3wn42MWTzTs", Ampr::CommandBufferWriteCounterOnCompletion);
	LIB_FUNC("bt3LHR9xjK4", Ampr::CommandBufferWriteAddressFromTimeCounter);
	LIB_FUNC("FI2JD0jAHCs", Ampr::CommandBufferWriteAddressFromTimeCounterOnCompletion);
	LIB_FUNC("t4ExS+SwLjs", Ampr::CommandBufferWriteAddressFromCounter);
	LIB_FUNC("gSF5OsXdfIg", Ampr::CommandBufferWriteAddressFromCounterOnCompletion);
	LIB_FUNC("enZm-6GjWqw", Ampr::CommandBufferWriteAddressFromCounterPair);
	LIB_FUNC("ZLWtNUP6R5E", Ampr::CommandBufferWriteAddressFromCounterPairOnCompletion);
	LIB_FUNC("vWU-odnS+fU", Ampr::MeasureCommandSizeReadFile);
	LIB_FUNC("sSAUCCU1dv4", Ampr::MeasureCommandSizeWriteKernelEventQueue);
	LIB_FUNC("Zi3dBUjgyXI", Ampr::MeasureCommandSizeWriteKernelEventQueue);
	LIB_FUNC("C+IEj+BsAFM", Ampr::MeasureCommandSizeWriteAddress);
	LIB_FUNC("x7SQEXfeovg", Ampr::MeasureCommandSizeWriteAddressFromTimeCounterOnCompletion);
	LIB_FUNC("32AcaTaBPSY", Ampr::MeasureCommandSizeWriteAddressFromCounterOnCompletion);
	LIB_FUNC("vxC58+DRk-U", Ampr::MeasureCommandSizeWriteAddressFromCounterPairOnCompletion);
	LIB_FUNC("4muPEJ-x5N8", Ampr::MeasureCommandSizeWriteCounterOnCompletion);
	LIB_FUNC("0BMj1hgG+kE", Ampr::MeasureCommandSizeWaitOnAddress);
	LIB_FUNC("jIlc4p5dSD0", Ampr::MeasureCommandSizeWaitOnAddress);
	LIB_FUNC("ClnsFLLLcss", Ampr::MeasureCommandSizeFixed32);
	LIB_FUNC("4fgtGfXDrFc", Ampr::MeasureCommandSizeWriteAddress);
	LIB_FUNC("gAtc79UTt5E", Ampr::MeasureCommandSizeFixed32);
	LIB_FUNC("JYd9g9L+TmE", Ampr::MeasureCommandSizeFixed32);
	LIB_FUNC("2Hw8gjMdwSY", Ampr::MeasureCommandSizeFixed32);
	LIB_FUNC("I-Qm+MEso5c", Ampr::MeasureCommandSizeFixed32);
	LIB_FUNC("6hbai6KIXkk", Ampr::MeasureAmmCommandSizeMap);
	LIB_FUNC("m+fYyX8oFqw", Ampr::MeasureAmmCommandSizeMapWithGpuMaskId);
	LIB_FUNC("ZFDZoN9IbVU", Ampr::MeasureAmmCommandSizeMapDirect);
	LIB_FUNC("KUjtdPZJo5I", Ampr::MeasureAmmCommandSizeMapDirectWithGpuMaskId);
	LIB_FUNC("Ayg6PIon2wA", Ampr::MeasureAmmCommandSizeUnmap);
	LIB_FUNC("NNIZ-FMyz3M", Ampr::MeasureCommandSizeNop);
	LIB_FUNC("Xp85BP3+BBI", Ampr::MeasureCommandSizeNopWithData);
	LIB_FUNC("qesF88X4DRg", Ampr::MeasureCommandSizeReadFileGather);
	LIB_FUNC("7nXGDGMXSqo", Ampr::MeasureCommandSizeReadFileScatter);
	LIB_FUNC("DXmgc5op8Yw", Ampr::MeasureCommandSizeReadFileGatherScatter);
	LIB_FUNC("rddQYXM0CjM", Ampr::MeasureCommandSizePopMarker);
	LIB_FUNC("kdFImtTD0hc", Ampr::MeasureAprCommandSizeMapBegin);
	LIB_FUNC("qvbdJc7bG+s", Ampr::MeasureAprCommandSizeMapDirectBegin);
	LIB_FUNC("iwTNhyaemnw", Ampr::MeasureCommandSizePopMarker);
	LIB_FUNC("tmfr97+ED5I", Ampr::MeasureCommandSizeMarkerWithColor);
	LIB_FUNC("VGkEj4d6-Kg", Ampr::MeasureCommandSizeMarker);
	LIB_FUNC("3OfeY4pzDV0", Ampr::MeasureCommandSizeMarkerWithColor);
	LIB_FUNC("0RdLmAh7WVo", Ampr::MeasureCommandSizeMarker);
	LIB_FUNC("pbnNnahE8vk", Ampr::MeasureCommandSizePopMarker);
	LIB_FUNC("tZDDEo2tE5k", Ampr::CommandBufferGetSize);
	LIB_FUNC("GnxKOHEawhk", Ampr::CommandBufferGetCurrentOffset);
	LIB_FUNC("H896Pt-yB4I", Ampr::CommandBufferWriteKernelEventQueue);
	LIB_FUNC("o67gODLFpls", Ampr::CommandBufferWriteKernelEventQueue);
	LIB_FUNC("mQ16-QdKv7k", Ampr::AprCommandBufferReadFile);
	LIB_FUNC("mZSbNJVJpV8", Ampr::AprCommandBufferReadFileGather);
	LIB_FUNC("Jg-AgkdJHkk", Ampr::AprCommandBufferReadFileScatter);
	LIB_FUNC("BVmR1H8l+XI", Ampr::AprCommandBufferReadFileGatherScatter);
	LIB_FUNC("YPxkUDhgoNI", Ampr::AprCommandBufferResetGatherScatterState);
	LIB_FUNC("Eul7AGEpjLo", Ampr::AprCommandBufferMapBegin);
	LIB_FUNC("bFEs0Gs6D2A", Ampr::AprCommandBufferMapDirectBegin);
	LIB_FUNC("X169CE6G3Y4", Ampr::AprCommandBufferMapEnd);
	LIB_FUNC("Q07J7XpvhrU", Ampr::AmmGiveDirectMemory);
	LIB_FUNC("wkQR9+xTFKY", Ampr::AmmGetVirtualAddressRanges);
	LIB_FUNC("KqiWXLgCVe0", Ampr::AmmGetUsageStatsData);
	LIB_FUNC("touqMEt6qXQ", Ampr::AmmSetPageTablePoolOccupancyNotificationThreshold);
	LIB_FUNC("EDq5bqCqYpA", Ampr::AmmCommandBufferConstructor);
	LIB_FUNC("pvUFDOHilnE", Ampr::AmmCommandBufferDestructor);
	LIB_FUNC("JEVYGhDc97M", Ampr::AmmCommandBufferMap);
	LIB_FUNC("ojBkmG7+CgE", Ampr::AmmCommandBufferMapWithGpuMaskId);
	LIB_FUNC("8TBE+9XCZbI", Ampr::AmmCommandBufferMapDirect);
	LIB_FUNC("kOfZlhbVAkc", Ampr::AmmCommandBufferMapDirectWithGpuMaskId);
	LIB_FUNC("ZJCgt+aPHAU", Ampr::AmmCommandBufferMapAsPrt);
	LIB_FUNC("d3lKWPM6odc", Ampr::AmmCommandBufferAllocatePaForPrt);
	LIB_FUNC("3A2X6OCHtnA", Ampr::AmmCommandBufferUnmapToPrt);
	LIB_FUNC("M-VFI2DJWQA", Ampr::AmmCommandBufferUnmap);
	LIB_FUNC("lwS-7y3jcBI", Ampr::AmmSubmitCommandBuffer);
	LIB_FUNC("NnKhlMJtIsI", Ampr::AmmSubmitCommandBufferAndGetId);
	LIB_FUNC("OJf3vCckPAM", Ampr::AmmSubmitCommandBufferAndGetResult);
	LIB_FUNC("HXymib4T8gc", Ampr::AmmWaitCommandBufferCompletion);
}

} // namespace LibAmpr

} // namespace Libs
