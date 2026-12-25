#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_REJECTEDSHADER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_REJECTEDSHADER_H_

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <list>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

// The SPIR-V of a compute shader whose pipeline the driver refused to build (issue #30: Metal names
// neither the shader nor the reason in what reaches the log). The code of recently created compute
// modules is kept in memory until their pipeline is built; a refused one is written to
// _PipelineCache/rejected/cs_<guest hash>.spv and summarized in the log.
// KYTY_KEEP_REJECTED_SHADERS=0|1 (default 1 on macOS, 0 elsewhere).
namespace Libs::Graphics::RejectedShader {

[[nodiscard]] inline bool Enabled() {
	static const bool enabled = [] {
		if (const auto* value = std::getenv("KYTY_KEEP_REJECTED_SHADERS"); value != nullptr && value[0] != '\0') {
			return std::strcmp(value, "0") != 0;
		}
#if defined(__APPLE__)
		return true;
#else
		return false;
#endif
	}();
	return enabled;
}

// What a driver's limits usually turn on: the size, workgroup, wave operations, atomics and what the
// module declares. Empty for words that are not a SPIR-V module.
[[nodiscard]] inline std::string Summarize(std::span<const uint32_t> words) {
	constexpr uint32_t Magic = 0x07230203u, OpExecutionMode = 16u, OpCapability = 17u, OpFunctionCall = 57u,
	                   OpVariable = 59u, OpLoopMerge = 246u;
	constexpr uint32_t ModeLocalSize = 17u, StorageWorkgroup = 4u, StorageBuffer = 12u;
	if (words.size() < 5u || words[0] != Magic) {
		return {};
	}
	std::string             capabilities;
	std::array<uint32_t, 3> local {};
	uint32_t loops = 0, calls = 0, subgroup = 0, atomics = 0, workgroup_vars = 0, storage_vars = 0;
	for (size_t at = 5; at < words.size();) {
		const uint32_t length = words[at] >> 16u;
		const uint32_t op     = words[at] & 0xffffu;
		if (length == 0 || length > words.size() - at) {
			return {};
		}
		if (op == OpCapability && length >= 2u) {
			capabilities += (capabilities.empty() ? "" : ",") + std::to_string(words[at + 1u]);
		} else if (op == OpExecutionMode && length >= 6u && words[at + 2u] == ModeLocalSize) {
			local = {words[at + 3u], words[at + 4u], words[at + 5u]};
		} else if (op == OpVariable && length >= 4u) {
			workgroup_vars += words[at + 3u] == StorageWorkgroup ? 1u : 0u;
			storage_vars += words[at + 3u] == StorageBuffer ? 1u : 0u;
		} else if (op == OpLoopMerge) {
			loops++;
		} else if (op == OpFunctionCall) {
			calls++;
		} else if (op >= 333u && op <= 366u) { // OpGroupNonUniform*
			subgroup++;
		} else if (op >= 227u && op <= 242u) { // OpAtomicLoad..OpAtomicXor
			atomics++;
		}
		at += length;
	}
	return "words=" + std::to_string(words.size()) + " local_size=" + std::to_string(local[0]) + "x" +
	       std::to_string(local[1]) + "x" + std::to_string(local[2]) +
	       " workgroup_vars=" + std::to_string(workgroup_vars) + " storage_buffers=" +
	       std::to_string(storage_vars) + " atomics=" + std::to_string(atomics) + " subgroup_ops=" +
	       std::to_string(subgroup) + " loops=" + std::to_string(loops) + " calls=" + std::to_string(calls) +
	       " capabilities=" + capabilities;
}

// Code by module handle, oldest dropped first past the byte limit.
class CodeKeeper {
public:
	explicit CodeKeeper(size_t max_bytes = size_t {64} << 20u): m_max_bytes(max_bytes) {}

	void Keep(uint64_t module, std::span<const uint32_t> words) {
		if (module == 0 || words.size_bytes() > m_max_bytes) return;
		std::scoped_lock lock(m_mutex);
		EraseLocked(module);
		m_order.push_back({module, {words.begin(), words.end()}});
		m_index[module] = std::prev(m_order.end());
		m_bytes += words.size_bytes();
		while (m_bytes > m_max_bytes) EraseLocked(m_order.front().module);
	}
	void Drop(uint64_t module) {
		std::scoped_lock lock(m_mutex);
		EraseLocked(module);
	}
	[[nodiscard]] std::vector<uint32_t> Take(uint64_t module) {
		std::scoped_lock lock(m_mutex);
		const auto       found = m_index.find(module);
		if (found == m_index.end()) return {};
		auto words = std::move(found->second->words);
		m_bytes -= words.size() * sizeof(uint32_t);
		m_order.erase(found->second);
		m_index.erase(found);
		return words;
	}

private:
	struct Entry {
		uint64_t              module = 0;
		std::vector<uint32_t> words;
	};
	void EraseLocked(uint64_t module) {
		const auto found = m_index.find(module);
		if (found == m_index.end()) return;
		m_bytes -= found->second->words.size() * sizeof(uint32_t);
		m_order.erase(found->second);
		m_index.erase(found);
	}
	std::mutex                                               m_mutex;
	std::list<Entry>                                         m_order;
	std::unordered_map<uint64_t, std::list<Entry>::iterator> m_index;
	size_t                                                   m_bytes = 0;
	size_t                                                   m_max_bytes;
};

inline CodeKeeper& Keeper() {
	static CodeKeeper keeper;
	return keeper;
}

// Writes the refused shader's code; the file's path, or empty.
[[nodiscard]] inline std::string Save(uint64_t shader_hash, std::span<const uint32_t> words) {
	std::error_code error;
	const auto      folder = std::filesystem::path("_PipelineCache") / "rejected";
	std::filesystem::create_directories(folder, error);
	std::array<char, 40> name {};
	std::snprintf(name.data(), name.size(), "cs_%016llx.spv", static_cast<unsigned long long>(shader_hash));
	const auto path = (folder / name.data()).string();
	auto*      file = std::fopen(path.c_str(), "wb");
	if (file == nullptr) return {};
	const bool written = std::fwrite(words.data(), sizeof(uint32_t), words.size(), file) == words.size();
	return std::fclose(file) == 0 && written ? path : std::string {};
}

} // namespace Libs::Graphics::RejectedShader

#endif /* EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_REJECTEDSHADER_H_ */
