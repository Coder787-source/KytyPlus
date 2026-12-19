#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/subsystems.h"
#include "common/threads.h"
#include "kernel/memory.h"
#include "kernel/fileSystem.h"
#include "libs/agc.h"
#include "libs/controller.h"
#include "libs/padData.h"
#include "graphics/shader/shader.h"
#include "graphics/guest_gpu/pm4.h"
#include "libs/errno.h"
#include "loader/symbolDatabase.h"
#include "loader/systemContent.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <string_view>

namespace Libs {
void InitUserService_1(Loader::SymbolDatabase* symbols);
}

namespace Libs::LibKernelApr { void InitLibKernel_1_Apr(Loader::SymbolDatabase* symbols); }

namespace Libs::LibAmpr {
void InitAmpr_1(Loader::SymbolDatabase* symbols);
}

namespace {
void Check(bool condition, const char* what) {
	if (!condition) {
		std::fprintf(stderr, "AmmPrtTests: %s\n", what);
		std::exit(1);
	}
}
template <class F>
F Find(Loader::SymbolDatabase& symbols, const char* nid) {
	const auto* symbol = symbols.FindByNid(nid, Loader::SymbolType::Func);
	Check(symbol != nullptr, nid);
	return reinterpret_cast<F>(symbol->vaddr);
}
struct Result {
	int32_t result;
	uint32_t error_offset;
};
}

int main(int argc, char** argv) {
	const bool stream_order = argc == 2 && std::string_view(argv[1]) == "--gta-vi-stream-order";
	const bool gta_vi_window = stream_order || (argc == 2 && std::string_view(argv[1]) == "--gta-vi-window");
	Check(argc == 1 || gta_vi_window, "unexpected test argument");
	using namespace Libs::LibKernel;
	using namespace Libs::LibKernel::Memory;
	Common::InitializeThreads();
	Common::Subsystems subsystems;
	subsystems.Initialize<Config::Lifecycle>();
	Config::ConfigOptions options;
	options.printf_direction = Config::LogDirection::Silent;
	Config::Load(options);
	subsystems.Initialize<Log::Lifecycle>();
	if (gta_vi_window) {
		const auto path = std::filesystem::temp_directory_path() /
		                  ("kyty_gta_vi_amm_" + std::to_string(reinterpret_cast<uintptr_t>(&subsystems)) + ".json");
		constexpr char json[] = R"({"titleId":"PPSA38500"})";
		Common::File file;
		Check(file.Create(path), "create GTA VI metadata fixture");
		uint32_t written = 0;
		file.Write(json, sizeof(json) - 1, &written);
		file.Close();
		Check(written == sizeof(json) - 1, "write GTA VI metadata fixture");
		Loader::SystemContentLoadParamSfo(path);
		Check(Common::File::DeleteFile(path), "delete GTA VI metadata fixture");
	}
	SetFlexibleMemorySize(3072ull * 1024 * 1024);
	subsystems.Initialize<Lifecycle>();

	Loader::SymbolDatabase symbols;
	Libs::LibAmpr::InitAmpr_1(&symbols);
	const auto ranges = Find<void (KYTY_SYSV_ABI*)(uint64_t*, uint64_t*, uint64_t*, uint64_t*)>(
	    symbols, "wkQR9+xTFKY");
	uint64_t va_start = 0, va_end = 0, multi_start = 0, multi_end = 0;
	ranges(&va_start, &va_end, &multi_start, &multi_end);
	const auto expected_base = gta_vi_window ? kAmmWindowBase - kAmmWindowSize : kAmmWindowBase;
	Check(va_start == expected_base && va_end == expected_base + kAmmWindowSize &&
	      multi_start == expected_base + kAmmWindowSize / 2 && multi_end == va_end,
	      "AMM window and multimap range");
	using Unary = int (KYTY_SYSV_ABI*)(void*);
	const auto construct = Find<Unary>(symbols, "8aI7R7WaOlc");
	const auto reset = Find<Unary>(symbols, "baQO9ez2gL4");
	const auto destroy = Find<Unary>(symbols, "GuchCTefuZw");
	const auto set_buffer = Find<int (KYTY_SYSV_ABI*)(void*, void*, uint32_t)>(symbols, "N-FSPA4S3nI");
	const auto offset = Find<uint64_t (KYTY_SYSV_ABI*)(void*)>(symbols, "GnxKOHEawhk");
	const auto map = Find<int (KYTY_SYSV_ABI*)(void*, uint64_t, uint64_t)>(symbols, "ZJCgt+aPHAU");
	const auto allocate = Find<int (KYTY_SYSV_ABI*)(void*, uint64_t, uint64_t, int32_t, int32_t)>(
	    symbols, "d3lKWPM6odc");
	const auto unmap_to_prt = Find<int (KYTY_SYSV_ABI*)(void*, uint64_t, uint64_t)>(symbols, "3A2X6OCHtnA");
	const auto unmap = Find<int (KYTY_SYSV_ABI*)(void*, uint64_t, uint64_t)>(symbols, "M-VFI2DJWQA");
	const auto donate = Find<int (KYTY_SYSV_ABI*)(int64_t,int64_t,uint64_t,uint64_t,int32_t,int64_t*)>(
	    symbols, "Q07J7XpvhrU");
	const auto submit = Find<int (KYTY_SYSV_ABI*)(void*,uint32_t,uint32_t,Result*,uint32_t*)>(
	    symbols, "OJf3vCckPAM");
	const auto wait = Find<int (KYTY_SYSV_ABI*)(uint32_t)>(symbols, "HXymib4T8gc");

	constexpr uint64_t page = 0x4000;
	const uint64_t base = va_start + 0x24000000;
	constexpr int type = 11;
	constexpr int prot = 0x32;
	std::array<uint64_t, 3> header {};
	std::array<uint32_t, 16> data {};
	auto* h = header.data();
	Check(construct(h) == 0, "construct");
	Check(allocate(h, base, page, type, prot) == KERNEL_ERROR_EPERM, "unset buffer");
	Check(set_buffer(h, data.data(), sizeof(data)) == 0, "set buffer");

	int64_t physical = -1;
	Check(donate(0, KernelGetDirectMemorySize(), page * 2, page, 1, &physical) == 0, "donate pages");
	const auto run = [&] {
		Result result {1234, 5678};
		uint32_t id = 0;
		Check(submit(data.data(), static_cast<uint32_t>(offset(h)), 0, &result, &id) == 0, "submit");
		Check(wait(id) == 0, "wait");
		return result;
	};
	if (gta_vi_window) {
		// Model the reported direct AMM map at default window + 16 GiB,
		// then the later 13 MiB fixed no-overwrite CPU reservation.
		constexpr uint64_t fixed_cpu = 0xf000000000ull;
		constexpr uint64_t fixed_startup = 0xfa00000000ull;
		constexpr uint64_t streaming_size = 0x19000000;
		constexpr uint64_t reserve_size = 0xd00000;
		constexpr int reserve_flags = 0x00400090;
		const uint64_t streaming_va = va_start + (fixed_cpu - kAmmWindowBase);
		Check(streaming_va + streaming_size <= va_end && va_end <= fixed_cpu,
		      "streaming and fixed CPU regions do not overlap");
		void* startup = reinterpret_cast<void*>(fixed_startup);
		Check(KernelReserveVirtualRange(&startup, 0x1400000, reserve_flags, 0x10000) == 0,
		      "reserve original 20 MiB startup range");
		int64_t streaming_pa = -1;
		Check(donate(0, KernelGetDirectMemorySize(), streaming_size, 0x200000, 0, &streaming_pa) == 0,
		      "donate direct streaming backing");
		const auto map_direct = Find<int (KYTY_SYSV_ABI*)(void*, uint64_t, uint64_t, uint64_t, int32_t, int32_t)>(
		    symbols, "8TBE+9XCZbI");
		Check(map_direct(h, streaming_va, streaming_pa, streaming_size, 0, 0x33) == 0 &&
		      run().result == 0, "execute original-size AMM streaming map");
		auto* streaming_word = reinterpret_cast<volatile uint64_t*>(streaming_va);
		auto* streaming_end_word = reinterpret_cast<volatile uint64_t*>(streaming_va + streaming_size - page);
		*streaming_word = 0xaacccaa5;
		*streaming_end_word = 0x55444332;


		if (stream_order) {
			using WaitAddress = int (KYTY_SYSV_ABI*)(void*, volatile uint64_t*, uint64_t, uint8_t, uint8_t);
			using Resolve = int (KYTY_SYSV_ABI*)(const char*, const char* const*, uint32_t, uint32_t*, uint64_t*, uint32_t*);
			using Read = int (KYTY_SYSV_ABI*)(void*, uint64_t, uint64_t, uint32_t, void*, uint64_t, uint64_t);
			using SubmitApr = int (KYTY_SYSV_ABI*)(void*, uint32_t, Result*, uint32_t*);
			Libs::LibKernelApr::InitLibKernel_1_Apr(&symbols);
			const auto wait_for = Find<WaitAddress>(symbols, "DLfoNxTFNVk");
			const auto resolve = Find<Resolve>(symbols, "w5fcCG+t31g");
			const auto init_apr = Find<int (KYTY_SYSV_ABI*)(void*, void*, void*)>(symbols, "a8uLzYY--tM");
			const auto read_file = Find<Read>(symbols, "mQ16-QdKv7k");
			const auto submit_apr = Find<SubmitApr>(symbols, "ASoW5WE-UPo");
			const auto wait_apr = Find<int (KYTY_SYSV_ABI*)(uint32_t)>(symbols, "rqwFKI4PAiM");
			using Clock = std::chrono::steady_clock;
			const auto dir = std::filesystem::temp_directory_path() /
			    ("kyty_ampr_remap_" + std::to_string(Clock::now().time_since_epoch().count()));
			Check(std::filesystem::create_directory(dir), "create APR fixture directory");
			FileSystem::Initialize();
			FileSystem::Mount(dir, "/app0");
			constexpr uint64_t payload = 0x2244668833557799;
			Common::File fp;
			Check(fp.Create(dir / "stream.dat"), "create synthetic stream payload");
			fp.Write(&payload, sizeof(payload));
			fp.Close();
			const char* asset = "stream.dat";
			uint32_t file_id = 0, error_index = 0;
			Check(resolve("/app0/", &asset, 1, &file_id, nullptr, &error_index) == 0, "resolve stream payload");

			struct AprBuffer {
				std::array<uint64_t, 5> header {};
				std::array<uint32_t, 64> data {};
			} apr, spare;
			const auto setup_apr = [&](AprBuffer& buffer) {
				auto* hdr = buffer.header.data();
				Check(construct(hdr) == 0 && init_apr(hdr, &buffer.header[3], &buffer.header[4]) == 0 &&
				      set_buffer(hdr, buffer.data.data(), sizeof(buffer.data)) == 0, "initialize APR buffer");
			};
			setup_apr(apr);
			setup_apr(spare);
			const auto record_read = [&](AprBuffer& buffer, uint64_t addr) {
				auto* hdr = buffer.header.data();
				Check(read_file(hdr, reinterpret_cast<uint64_t>(&buffer.header[3]),
				                reinterpret_cast<uint64_t>(&buffer.header[4]), file_id,
				                reinterpret_cast<void*>(addr), sizeof(payload), 0) == 0, "record APR read");
			};
			constexpr uint64_t off0=0x165c0000, len0=0x210000, slot0=0x160418;
			constexpr uint64_t off1=0x167d0000, len1=0xb0000, slot1=0x8c0d8;
			const auto address0 = streaming_va + off0 + slot0;
			const auto address1 = streaming_va + off1 + slot1;
			constexpr uint64_t initial = 0x4433221188776655;
			constexpr uint64_t replacement = 0xabcdef1234567890;
			auto word = [](uint64_t addr) -> volatile uint64_t& { return *reinterpret_cast<volatile uint64_t*>(addr); };
			word(address0) = initial;
			word(address1) = initial;
			std::array<int64_t, 2> new_pa {-1, -1};
			void* new_alias1 = nullptr;
			void* old_alias1 = nullptr;
			Check(KernelAllocateDirectMemory(0, KernelGetDirectMemorySize(), len0, 0x10000, 0, &new_pa[0]) == 0 &&
			      KernelAllocateDirectMemory(0, KernelGetDirectMemorySize(), len1, 0x10000, 0, &new_pa[1]) == 0,
			      "allocate replacement physical data");
			Check(KernelMapDirectMemory(&new_alias1, len1, 3, 0, new_pa[1], 0x10000) == 0 &&
			      KernelMapDirectMemory(&old_alias1, len1, 3, 0, streaming_pa + off1, 0x10000) == 0,
			      "give both physical views independent test aliases");
			word(reinterpret_cast<uint64_t>(new_alias1) + slot1) = replacement;

			// The older mapper is blocked although the previous backing already looks writable.
			alignas(8) volatile uint64_t ticket0 = 0;
			Result map_result {1234, 5678}, read_result {1234, 5678}, spare_result {1234, 5678};
			uint32_t map_id = 0, read_id = 0, spare_id = 0;
			Check(reset(h) == 0 && wait_for(h, &ticket0, 1, 0, 0) == 0 &&
			      map_direct(h, streaming_va+off0, new_pa[0], len0, 0, 0x33) == 0, "record gated remap");
			Check(submit(data.data(), static_cast<uint32_t>(offset(h)), 0, &map_result, &map_id) == 0,
			      "submit gated remap");
			record_read(apr, address0);
			Check(submit_apr(apr.header.data(), 3, &read_result, &read_id) == 0, "submit overlapping read");
			uint64_t spare_word = 0;
			record_read(spare, reinterpret_cast<uint64_t>(&spare_word));
			Check(submit_apr(spare.header.data(), 4, &spare_result, &spare_id) == 0 && wait_apr(spare_id) == 0 &&
			      spare_word == payload && spare_result.result == 0, "nonoverlapping read remains runnable");
			Check(word(address0) == initial && read_result.result == 1234,
			      "later read must not touch old backing while the earlier remap is queued");
			std::atomic_ref(*const_cast<uint64_t*>(&ticket0)).store(1, std::memory_order_release);
			Check(wait(map_id) == 0 && wait_apr(read_id) == 0 && map_result.result == 0 &&
			      read_result.result == 0 && word(address0) == payload, "read lands in replacement backing");

			// Reverse dependency: a later map may not pull the backing out from under an older read.
			alignas(8) volatile uint64_t ticket1 = 0;
			Check(reset(apr.header.data()) == 0 && wait_for(apr.header.data(), &ticket1, 1, 0, 0) == 0,
			      "record gate for earlier read");
			record_read(apr, address1);
			read_result = {1234, 5678};
			map_result = {1234, 5678};
			Check(submit_apr(apr.header.data(), 3, &read_result, &read_id) == 0, "submit gated earlier read");
			Check(reset(h) == 0 && map_direct(h, streaming_va+off1, new_pa[1], len1, 0, 0x33) == 0 &&
			      submit(data.data(), static_cast<uint32_t>(offset(h)), 0, &map_result, &map_id) == 0,
			      "submit later overlapping map");
			Check(word(address1) == initial && map_result.result == 1234, "later remap is held behind earlier read");
			std::atomic_ref(*const_cast<uint64_t*>(&ticket1)).store(1, std::memory_order_release);
			Check(wait_apr(read_id) == 0 && wait(map_id) == 0 && read_result.result == 0 && map_result.result == 0,
			      "both queues complete after the gate");
			Check(word(reinterpret_cast<uint64_t>(old_alias1)+slot1) == payload && word(address1) == replacement,
			      "read lands in older backing, then the later map installs new backing");
			destroy(apr.header.data());
			destroy(spare.header.data());
			destroy(h);
			FileSystem::Shutdown();
			std::filesystem::remove_all(dir);
			std::puts("GTA VI overlapping APR/AMM order: both directions and independent progress passed");
			return 0;
		}

		void* fixed = reinterpret_cast<void*>(fixed_cpu);
		Check(KernelReserveVirtualRange(&fixed, reserve_size, reserve_flags, 0x10000) == 0 &&
		      reinterpret_cast<uint64_t>(fixed) == fixed_cpu, "reported reservation succeeds");
		void* overlap = fixed;
		Check(KernelReserveVirtualRange(&overlap, page, reserve_flags, page) == KERNEL_ERROR_ENOMEM,
		      "NO_OVERWRITE still rejects overlapping reservations");
		int64_t cpu_pa = -1;
		Check(KernelAllocateDirectMemory(0, KernelGetDirectMemorySize(), reserve_size, 0x10000, 11,
		                                 &cpu_pa) == 0, "allocate independent CPU backing");
		Check(KernelMapDirectMemory(&fixed, reserve_size, 3, 0x00400010, cpu_pa, 0x10000) == 0,
		      "map the fixed CPU reservation");
		*reinterpret_cast<volatile uint64_t*>(fixed_cpu) = 0x1234;
		Check(*streaming_word == 0xaacccaa5 && *streaming_end_word == 0x55444332,
		      "fixed CPU map preserves both ends of the existing AMM allocation");
		VirtualQueryInfo info {};
		Check(KernelVirtualQuery(reinterpret_cast<void*>(streaming_va), 0, &info, sizeof(info)) == 0 &&
		      info.is_direct && info.is_committed, "streaming allocation remains committed");
		void* hint = reinterpret_cast<void*>(va_start);
		Check(KernelReserveVirtualRange(&hint, page, 0, page) == 0 &&
		      reinterpret_cast<uint64_t>(hint) < va_start, "ordinary hint avoids relocated AMM window");
		Check(KernelMunmap(reinterpret_cast<uint64_t>(hint), page) == 0, "remove ordinary reservation");
		Check(reset(h) == 0 && map(h, va_start, page) == 0 && run().result == 0,
		      "PRT accepts the relocated AMM window");
		Check(reset(h) == 0 && unmap(h, va_start, page) == 0 && run().result == 0,
		      "unmap relocated PRT");
		Check(reset(h) == 0 && unmap(h, streaming_va, streaming_size) == 0 && run().result == 0,
		      "unmap streaming range");
		Check(KernelReleaseDirectMemory(streaming_pa, streaming_size) == 0, "release streaming backing");
		Check(KernelMunmap(fixed_cpu, reserve_size) == 0 &&
		      KernelReleaseDirectMemory(cpu_pa, reserve_size) == 0, "release fixed CPU backing");
		Check(KernelMunmap(fixed_startup, 0x1400000) == 0, "release startup reservation");
		Check(destroy(h) == 0, "destroy GTA VI command buffer");
		std::puts("GTA VI AMM/fixed-reservation regression passed");
		return 0;
	}
	Check(map(h, base+1, page) == KERNEL_ERROR_EINVAL &&
	      map(h, base, 0) == KERNEL_ERROR_EINVAL &&
	      map(h, kAmmWindowBase-page, 2*page) == KERNEL_ERROR_EINVAL, "reject invalid PRT range");
	Check(allocate(h, base, page, 0, prot) == KERNEL_ERROR_EINVAL &&
	      allocate(h, base, page, type, 4) == KERNEL_ERROR_EINVAL, "reject invalid type/protection");
	Check(offset(h) == 0 && map(h, base, 3*page) == 0 && offset(h) == 12, "append 12-byte reservation");
	Check(run().result == 0, "reserve PRT pages");
	VirtualQueryInfo info {};
	Check(KernelVirtualQuery(reinterpret_cast<const void*>(base), 0, &info, sizeof(info)) == 0 &&
	      info.is_gpu_prt && !info.is_committed && !info.is_direct, "unbacked reservation");
	Check(reset(h) == 0 && allocate(h, base, 2*page, type, prot) == 0 &&
	      offset(h) == 16, "append allocate packet");
	const std::array<uint32_t,4> expected {
		0x326u | (uint32_t(type)<<27) | (0x33u<<12),
		static_cast<uint32_t>(base >> 14), 0x40000000u | ((2*page) >> 12), 0x3fbu};
	Check(data[0] == expected[0] &&
	      data[1] == expected[1] && data[2] == expected[2] && data[3] == expected[3],
	      "upstream allocation encoding");
	Check(run().result == 0, "allocate physical backing");
	auto* word = reinterpret_cast<volatile uint64_t*>(base);
	*word = 0xf00d;
	Check(KernelVirtualQuery(reinterpret_cast<const void*>(base), 0, &info, sizeof(info)) == 0 &&
	      info.is_committed && info.is_direct && info.memory_type == type, "committed PRT query");
	Check(reset(h) == 0 && allocate(h, base+2*page, page, type, prot) == 0, "append exhaustion case");
	Check(run().result == static_cast<int>(0x8191200a) && *word == 0xf00d,
	      "exhaustion preserves mapped neighboring pages");
	Check(reset(h) == 0 && allocate(h, base+3*page, page, type, prot) == 0, "append hole case");
	Check(run().result == KERNEL_ERROR_EACCES, "reject unreserved PRT allocation");
	Check(reset(h) == 0 && unmap_to_prt(h, base + 1, page) == KERNEL_ERROR_EINVAL &&
	      unmap_to_prt(h, base, 0) == KERNEL_ERROR_EINVAL && offset(h) == 0, "reject invalid unmap-to-PRT");
	Check(unmap_to_prt(h, base, page) == 0 && offset(h) == 12 &&
	      data[0] == 0x228u && data[1] == static_cast<uint32_t>(base >> 14) &&
	      data[2] == static_cast<uint32_t>((page >> 14 << 5) | ((base >> 46) & 3)),
	      "encode unmap-to-PRT");
	Check(run().result == 0, "return backed page to PRT");
	Check(KernelVirtualQuery(reinterpret_cast<const void*>(base), 0, &info, sizeof(info)) == 0 &&
	      info.is_gpu_prt && !info.is_committed && !info.is_direct, "unmap keeps unbacked PRT reservation");
	Check(reset(h) == 0 && allocate(h, base+2*page, page, type, prot) == 0 &&
	      run().result == 0, "reuse freed automatic page");
	Check(reset(h) == 0 && unmap(h, base, 3*page) == 0 && run().result == 0, "unmap PRT and backing");
	Check(KernelVirtualQuery(reinterpret_cast<const void*>(base), 0, &info, sizeof(info)) == KERNEL_ERROR_EACCES, "range removed");
	Check(destroy(h) == 0, "destroy buffer");

	uint32_t packet[]{0xc0065800u,0x12345678u};
	Check(Libs::Graphics::Gen5::AgcAcquireMemSetEngine(packet, 1) == 0 &&
	      packet[1] == 0x92345678u &&
	      Libs::Graphics::Gen5::AgcAcquireMemSetEngine(packet, 0) == 0 &&
	      packet[1] == 0x12345678u, "ACQUIRE_MEM engine patch keeps other bits");
	packet[0] = 0;
	Check(Libs::Graphics::Gen5::AgcAcquireMemSetEngine(packet, 1) == static_cast<int>(0x8a6c000cu),
	      "reject wrong PM4 opcode");
	// The TMNT v7.7 error was an AGC INVALID_SHADER_PROGRAM followed by a null
	// shader dereference. Exercise the restored field-relative metadata layout:
	// the register table is valid guest memory beyond the fixed header size.
	using namespace Libs::Graphics;
	int64_t shader_physical = -1;
	void* shader_memory = nullptr;
	Check(KernelAllocateDirectMemory(0, KernelGetDirectMemorySize(), page, page, 0,
	                                 &shader_physical) == 0, "allocate shader fixture");
	Check(KernelMapDirectMemory(&shader_memory, page, 3, 0, shader_physical, page) == 0,
	      "map shader fixture");
	auto* header_shader = static_cast<Shader*>(shader_memory);
	*header_shader = {};
	header_shader->file_header = 0x34333231;
	header_shader->version = 0x18;
	header_shader->type = static_cast<uint8_t>(Prospero::ShaderBinaryType::kPs);
	header_shader->header_size = sizeof(Shader);
	header_shader->shader_size = sizeof(uint32_t);
	header_shader->num_sh_registers = 2;
	auto* regs = reinterpret_cast<ShaderRegister*>(static_cast<uint8_t*>(shader_memory) + 0x200);
	regs[0] = {Pm4::SPI_SHADER_PGM_LO_PS, 0};
	regs[1] = {Pm4::SPI_SHADER_PGM_LO_PS + 1u, 0};
	header_shader->sh_registers = reinterpret_cast<ShaderRegister*>(
	    reinterpret_cast<uintptr_t>(regs) - reinterpret_cast<uintptr_t>(&header_shader->sh_registers));
	auto* code = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(shader_memory) + 0x400);
	*code = 0xbf810000u;
	// WWE submits the same binary header twice, including its nested user
	// data table. Repeated creation must preserve both original pointers and
	// the patched code address, including when code is relocated later.
	auto* user_data = reinterpret_cast<ShaderUserData*>(static_cast<uint8_t*>(shader_memory) + 0x280);
	*user_data = {};
	auto* direct = reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(shader_memory) + 0x340);
	*direct = 3;
	user_data->direct_resource_count = 1;
	user_data->direct_resource_offset = reinterpret_cast<uint16_t*>(
	    reinterpret_cast<uintptr_t>(direct) - reinterpret_cast<uintptr_t>(&user_data->direct_resource_offset));
	header_shader->user_data = reinterpret_cast<ShaderUserData*>(
	    reinterpret_cast<uintptr_t>(user_data) - reinterpret_cast<uintptr_t>(&header_shader->user_data));
	ShaderInit();
	Shader* created = nullptr;
	Check(Gen5::AgcCreateShader(&created, header_shader, code) == 0 && created == header_shader &&
	      created->sh_registers == regs && regs[0].value == (reinterpret_cast<uint64_t>(code) >> 8u),
	      "field-relative pixel shader metadata must not be rejected by fixed header-size bounds");
	Check(created->user_data == user_data && user_data->direct_resource_offset == direct,
	      "first creation relocates nested metadata");
	const auto original_program = regs[0].value;
	Check(Gen5::AgcCreateShader(&created, header_shader, code) == 0 &&
	      created->user_data == user_data && user_data->direct_resource_offset == direct &&
	      created->sh_registers == regs && regs[0].value == original_program,
	      "same shader header can be submitted twice without pointer or code double relocation");
	auto* code2 = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(shader_memory) + 0x500);
	*code2 = *code;
	Check(Gen5::AgcCreateShader(&created, header_shader, code2) == 0 &&
	      regs[0].value == (reinterpret_cast<uint64_t>(code2) >> 8u) &&
	      created->user_data == user_data && user_data->direct_resource_offset == direct,
	      "rebase already relocated program while retaining metadata");

	// TMNT's wrapper calls Update before its explicit UserService initialization.
	// Exercise the actual guest NIDs and the rearmed login notification, then
	// verify the primary user and player number remain consistent.
	Loader::SymbolDatabase users;
	Libs::InitUserService_1(&users);
	using UserEvent = std::array<int, 2>;
	const auto init = Find<int (KYTY_SYSV_ABI*)(const void*)>(users, "j3YMu1MVNNo");
	const auto terminate = Find<int (KYTY_SYSV_ABI*)()>(users, "bwFjS+bX9mA");
	const auto get_event = Find<int (KYTY_SYSV_ABI*)(UserEvent*)>(users, "yH17Q6NWtVg");
	const auto get_foreground = Find<int (KYTY_SYSV_ABI*)(int*)>(users, "eNb53LQJmIM");
	const auto get_registered = Find<int (KYTY_SYSV_ABI*)(int*)>(users, "5EiQCnL2G1Y");
	const auto user_number = Find<int (KYTY_SYSV_ABI*)(int, int*)>(users, "qbwy0Ub8b3M");
	const int user = Config::GetUserId();
	UserEvent event {};
	Check(terminate() == 0 && get_event(&event) == 0 && event[0] == 0 && event[1] == user,
	      "early login event matches configured user");
	Check(init(nullptr) == 0 && get_event(&event) == 0 && event[0] == 0 && event[1] == user,
	      "initialize after early poll rearms login");
	Check(init(nullptr) == 0 && get_event(&event) == Libs::UserService::USER_SERVICE_ERROR_NO_EVENT,
	      "repeated initialization does not duplicate login");
	int foreground = -1, number = -1;
	Check(get_foreground(&foreground) == 0 && foreground == user &&
	      user_number(user, &number) == 0 && number == 1, "foreground user and player number");
	std::array<int, 21> registered {};
	registered.back() = 0x1234567;
	Check(get_registered(registered.data()) == 0 && registered[0] == user &&
	      registered[19] == -1 && registered.back() == 0x1234567,
	      "registered user ABI fills exactly twenty slots");
	Check(terminate() == 0 && init(nullptr) == 0 && get_event(&event) == 0 && event[1] == user,
	      "termination restarts login event lifecycle");
	using namespace Libs::Controller;
	subsystems.Initialize<Libs::Controller::Lifecycle>();
	Connect(2);
	Check(IsPlayerConnected(0) && PadInit() == 0, "host controller on primary player");
	const int handle = PadOpen(user, 0, 0, nullptr);
	Check(handle >= 0, "primary user pad handle");
	SetButton(2, PAD_BUTTON_CROSS, true);
	PadData pad {};
	Check(PadReadState(handle, &pad) == 0 && pad.connected &&
	      (pad.buttons & PAD_BUTTON_CROSS) != 0, "host cross press reaches primary player's pad");
	SetButton(2, PAD_BUTTON_CROSS, false);
	Check(PadReadState(handle, &pad) == 0 && (pad.buttons & PAD_BUTTON_CROSS) == 0,
	      "host cross release reaches primary player's pad");
	Check(PadClose(handle) == 0, "close primary pad");
	Disconnect(2);
	std::puts("AmmPrtTests: PRT, AGC acquire engine, pixel shader relocation, user service and controller delivery passed");
	return 0;
}
