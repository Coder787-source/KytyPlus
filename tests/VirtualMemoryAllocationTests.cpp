#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/subsystems.h"
#include "common/threads.h"
#include "common/virtualMemory.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/errno.h"
#include "loader/guestInstructionPatcher.h"
#include "loader/jit.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"
#include "loader/x64InstructionEmulator.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cinttypes>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <semaphore>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#if defined(__linux__) || KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <csignal>
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
#include <Zydis/Zydis.h>
#include <xbyak/xbyak.h>
#include <xbyak/xbyak_util.h>
#endif

#if defined(__linux__)
#include <asm/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>
#endif

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#ifdef DeleteFile
#undef DeleteFile
#endif
#endif

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
namespace Libs::LibKernel::Memory {
bool TestWindowsBackingViewModes();
}
#endif

namespace Libs::Fiber {
struct FiberObject;
struct FiberOptParam;
using FiberEntry = KYTY_SYSV_ABI void (*)(uint64_t, uint64_t);
int32_t KYTY_SYSV_ABI FiberInitialize(FiberObject*, const char*, FiberEntry, uint64_t, void*,
                                     uint64_t, const FiberOptParam*, uint32_t);
int32_t KYTY_SYSV_ABI FiberFinalize(FiberObject*);
int32_t KYTY_SYSV_ABI FiberRun(FiberObject*, uint64_t, uint64_t*);
int32_t KYTY_SYSV_ABI FiberSwitch(FiberObject*, uint64_t, uint64_t*);
int32_t KYTY_SYSV_ABI FiberGetSelf(FiberObject**);
int32_t KYTY_SYSV_ABI FiberReturnToThread(uint64_t, uint64_t*);
} // namespace Libs::Fiber

namespace {

using Libs::LibKernel::Memory::VirtualQueryInfo;

// Prospero ABI?
constexpr uint64_t SceKernelPageSize             = 0x4000;
constexpr uint64_t SceKernelTotalPhysicalSize    = 13824ull * 1024ull * 1024ull;
constexpr uint64_t TestFlexibleMemorySize        = 3072ull * 1024ull * 1024ull;
constexpr int      SceKernelProtCpuRead          = 0x01;
constexpr int      SceKernelProtCpuRw            = 0x02;
constexpr int      SceKernelProtCpuExec          = 0x04;
constexpr int      SceKernelMapFixed             = 0x10;
constexpr int      SceKernelMapNoOverwrite       = 0x80;
constexpr int      SceKernelMapDmemCompat        = 0x400;
constexpr int      SceKernelMapNoCoalesce        = 0x400000;
constexpr int      SceKernelMapAligned64Kb       = 16 << 24;
constexpr int      SceKernelVqFindNext           = 1;
constexpr int      SceKernelMtypeC               = 11;
constexpr uint64_t SceKernelDirectMemoryStart    = 0;
constexpr uint64_t SceKernelMemoryPoolReserveLen = 0x200000;
constexpr uint64_t SceKernelMemoryPoolCommitLen  = 0x10000;
constexpr uint64_t SceKernelMemoryPoolExpandLen  = 0x400000;
constexpr uint64_t SceKernelMemoryPoolAlignment  = 0x10000;
constexpr int      ErrorAccess                   = Libs::LibKernel::KERNEL_ERROR_EACCES;

struct TestFailure {};

int g_failed_tests = 0;

struct GpuRangeEvent {
	bool mapped;
	uint64_t address;
	size_t size;
	bool operator==(const GpuRangeEvent&) const = default;
};
std::vector<GpuRangeEvent> g_gpu_range_events;

void ObserveGpuRange(bool mapped, uint64_t address, size_t size) {
	g_gpu_range_events.push_back({mapped, address, size});
}

[[noreturn]] void Fail(const char* test, const std::string& message) {
	std::fflush(stdout);
	std::fprintf(stderr, "VirtualMemoryAllocationTests: %s failed: %s\n", test, message.c_str());
	g_failed_tests++;
	throw TestFailure {};
}

void Check(const char* test, bool value, const std::string& message) {
	if (!value) {
		Fail(test, message);
	}
}

void CheckOk(const char* test, int result, const char* action) {
	if (result != OK) {
		char buffer[256] = {};
		std::snprintf(buffer, sizeof(buffer), "%s returned 0x%08" PRIx32, action,
		              static_cast<uint32_t>(result));
		Fail(test, buffer);
	}
}

void CheckFailed(const char* test, int result, const char* action) {
	if (result >= OK) {
		char buffer[256] = {};
		std::snprintf(buffer, sizeof(buffer), "%s returned success, expected negative error",
		              action);
		Fail(test, buffer);
	}
}

void InitSubsystems() {
	static bool initialized = false;
	if (initialized) {
		return;
	}

	static Common::Subsystems subsystems;
	Common::InitializeThreads();
	subsystems.Initialize<Config::Lifecycle>();

	Config::ConfigOptions options;
	options.printf_direction = Config::LogDirection::Silent;
	Config::Load(options);

	subsystems.Initialize<Log::Lifecycle>();

	const auto param_json = std::filesystem::temp_directory_path() /
	                        ("kyty_virtual_memory_" +
	                         std::to_string(reinterpret_cast<uintptr_t>(&initialized)) + ".json");
	constexpr char json[] = R"({"kernel":{"flexibleMemorySize":3221225472}})";
	Common::File   param_file;
	Check("InitSubsystems", param_file.Create(param_json), "failed to create temporary param.json");
	uint32_t bytes_written = 0;
	param_file.Write(json, sizeof(json) - 1, &bytes_written);
	param_file.Close();
	Check("InitSubsystems", bytes_written == sizeof(json) - 1,
	      "failed to write temporary param.json");

	Loader::SystemContentLoadParamSfo(param_json);
	const auto flexible_memory_size = Loader::SystemContentGetMemoryParams().flexible_size;
	Check("InitSubsystems", Common::File::DeleteFile(param_json),
	      "failed to remove temporary param.json");
	Check("InitSubsystems", flexible_memory_size == TestFlexibleMemorySize,
	      "failed to read flexible memory size from param.json");
	Libs::LibKernel::Memory::SetFlexibleMemorySize(flexible_memory_size);

	subsystems.Initialize<Libs::LibKernel::Memory::Lifecycle>();

	initialized = true;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
void* g_red_zone_fault_page = nullptr;

LONG CALLBACK RedZoneFaultHandler(EXCEPTION_POINTERS* exception) {
	if (exception == nullptr || exception->ExceptionRecord == nullptr ||
	    exception->ContextRecord == nullptr ||
	    exception->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
	    reinterpret_cast<void*>(exception->ExceptionRecord->ExceptionInformation[1]) !=
	        g_red_zone_fault_page) {
		return EXCEPTION_CONTINUE_SEARCH;
	}

	// Model the Windows exception stack footprint that prompted the static patch:
	// data below the interrupted RSP is not part of the Windows ABI contract.
	*reinterpret_cast<uint64_t*>(exception->ContextRecord->Rsp - 0x18) = 0;
	DWORD old_protection = 0;
	if (VirtualProtect(g_red_zone_fault_page, 0x1000, PAGE_READWRITE, &old_protection) == FALSE) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	return EXCEPTION_CONTINUE_EXECUTION;
}

void TestWindowsGuestRedZoneStaticPatcher() {
	const char* test = "WindowsGuestRedZoneStaticPatcher";
	constexpr uint64_t SENTINEL = 0x1122334455667788ull;
	constexpr uint64_t CODE_SIZE = 0x4000;
	constexpr uint64_t TRAMPOLINE_SIZE = 0x4000;
	const auto mapping = Libs::LibKernel::Memory::AllocateProgramMemory(
	    0x0000000902000000ull, CODE_SIZE + TRAMPOLINE_SIZE,
	    Common::VirtualMemory::Mode::ExecuteReadWrite, "red_zone_patcher_test");
	Check(test, mapping != 0, "failed to allocate patch test code");

	g_red_zone_fault_page = VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
	Check(test, g_red_zone_fault_page != nullptr, "failed to allocate fault page");
	auto* handler = AddVectoredExceptionHandler(1, RedZoneFaultHandler);
	Check(test, handler != nullptr, "failed to install test exception handler");

	using GuestFunction = uint64_t(KYTY_SYSV_ABI*)(const uint64_t*);
	const auto function = reinterpret_cast<GuestFunction>(mapping);
	const std::array<uintptr_t, 1> function_starts = {static_cast<uintptr_t>(mapping)};
	const auto run_fault = [&] {
		DWORD old_protection = 0;
		Check(test, VirtualProtect(g_red_zone_fault_page, 0x1000, PAGE_NOACCESS, &old_protection) != FALSE,
		      "failed to reset fault page protection");
		return function(static_cast<const uint64_t*>(g_red_zone_fault_page)) == 1;
	};
	bool reproduced = true;
	bool covered = true;
	bool preserved = true;
	// The partial excursions discard opposite halves of [rsp-24, rsp-16). Repair
	// only the retained half before moving RSP, leaving the discarded half live
	// across the fault. The zero excursion retains the original fixed-stack case.
	for (const auto [excursion, live]: {std::pair {0, true}, {0, false}, {8, true}, {20, true},
	                                    {128, true}, {256, true}, {-108, true}, {-128, true},
	                                    {-256, true}}) {
		Xbyak::CodeGenerator code(CODE_SIZE, reinterpret_cast<void*>(mapping));
		code.mov(code.rax, SENTINEL);
		code.mov(code.qword[code.rsp - 24], code.rax);
		code.mov(code.rax, code.ptr[code.rdi]); // Faultable three-byte instruction.
		if (!live) {
			code.mov(code.rax, SENTINEL);
			code.mov(code.qword[code.rsp - 24], code.rax);
		} else if (excursion < 0) {
			code.mov(code.dword[code.rsp - 20], static_cast<uint32_t>(SENTINEL >> 32));
		} else if (excursion > 0) {
			code.mov(code.dword[code.rsp - 24], static_cast<uint32_t>(SENTINEL));
		}
		if (excursion != 0) {
			code.lea(code.rsp, code.ptr[code.rsp - excursion]);
			code.lea(code.rsp, code.ptr[code.rsp + excursion]);
		}
		code.mov(code.rax, code.qword[code.rsp - 24]);
		code.mov(code.rcx, SENTINEL);
		code.cmp(code.rax, code.rcx);
		code.sete(code.al);
		code.movzx(code.eax, code.al);
		code.ret();
		Check(test, Xbyak::GetError() == 0, "failed to generate red-zone patch fixture");
		Check(test, Common::VirtualMemory::FlushInstructionCache(mapping, code.getSize()),
		      "failed to flush generated test code");
		reproduced &= run_fault() == !live;
		Loader::RegisterGuestInstructionPatchModule(
		    reinterpret_cast<void*>(mapping), CODE_SIZE, reinterpret_cast<void*>(mapping + CODE_SIZE),
		    TRAMPOLINE_SIZE);
		const auto result = Loader::PatchGuestInstructions(
		    mapping, code.getSize(), function_starts, true, false);
		const bool intact = run_fault();
		const uint64_t expected_patches = live ? 1 : 0;
		covered &= result.red_zone_function_count == 1 &&
		           result.memory_instruction_count == expected_patches &&
		           result.patched_memory_instruction_count == expected_patches &&
		           result.unrelocatable_memory_instruction_count == 0;
		preserved &= intact;
		std::printf("[host]    red-zone excursion=%d live=%d patched=%llu preserved=%d\n", excursion, live,
		            static_cast<unsigned long long>(result.patched_memory_instruction_count), intact);
	}

	Loader::UnregisterGuestInstructionPatchModule(reinterpret_cast<void*>(mapping));
	RemoveVectoredExceptionHandler(handler);
	VirtualFree(g_red_zone_fault_page, 0, MEM_RELEASE);
	g_red_zone_fault_page = nullptr;
	const bool freed = Libs::LibKernel::Memory::FreeGuestMemory(mapping, CODE_SIZE + TRAMPOLINE_SIZE);

	Check(test, reproduced, "test harness did not reproduce red-zone corruption");
	Check(test, covered, "static patcher did not cover the faultable instruction");
	Check(test, preserved, "patched fault still corrupted the guest red zone");
	Check(test, freed, "failed to free patch test code");
	std::printf("[host]    %-48s ok\n", test);
}
#else
void TestWindowsGuestRedZoneStaticPatcher() {
	std::printf("[host]    %-48s skipped\n", "WindowsGuestRedZoneStaticPatcher");
}
#endif

void RunTest(void (*test_func)()) {
	if (g_failed_tests != 0) {
		return;
	}
	try {
		test_func();
	} catch (const TestFailure&) {
	}
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
struct MisalignedSysvHostEntryState {
	uintptr_t sysv_entry_rsp = 0;
	bool      called         = false;
	uintptr_t sysv_body_rsp  = 0;
	uintptr_t ms_entry_rsp   = 0;
};
[[gnu::naked]] static KYTY_MS_ABI uintptr_t CaptureMsAbiEntryRsp() {
	asm volatile("movq %rsp, %rax\n\t"
	             "retq");
}

[[gnu::noinline]] static KYTY_SYSV_ABI void MisalignedSysvHostEntryTarget(
    MisalignedSysvHostEntryState* state) {
	asm volatile("movq %%rsp, %0" : "=r"(state->sysv_body_rsp) : : "memory");
	state->ms_entry_rsp = CaptureMsAbiEntryRsp();
	asm volatile("" : : : "memory");
	state->called = true;
}

void TestWindowsMisalignedSysvHostEntry() {
	const char*        test      = "WindowsMisalignedSysvHostEntry";
	constexpr uint64_t code_size = 0x4000;

	const auto mapping = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    0, code_size, Common::VirtualMemory::Mode::ExecuteReadWrite,
	    "misaligned_sysv_host_entry_test");
	Check(test, mapping != 0, "failed to allocate executable trampoline");

	Xbyak::CodeGenerator code(code_size, reinterpret_cast<void*>(mapping));

	constexpr int xmm_save_size = 10 * 16;

	// This trampoline itself is entered with the Windows x64 ABI. Preserve Windows
	// nonvolatile state that a SysV callee may clobber while keeping the total stack
	// reservation a multiple of 16. RSP remains 8 mod 16 before CALL, so CALL enters
	// the SysV target at 0 mod 16 instead of the expected 8 mod 16.
	code.push(code.rdi);
	code.push(code.rsi);
	code.sub(code.rsp, xmm_save_size);
	code.movdqu(code.ptr[code.rsp + 0x00], code.xmm6);
	code.movdqu(code.ptr[code.rsp + 0x10], code.xmm7);
	code.movdqu(code.ptr[code.rsp + 0x20], code.xmm8);
	code.movdqu(code.ptr[code.rsp + 0x30], code.xmm9);
	code.movdqu(code.ptr[code.rsp + 0x40], code.xmm10);
	code.movdqu(code.ptr[code.rsp + 0x50], code.xmm11);
	code.movdqu(code.ptr[code.rsp + 0x60], code.xmm12);
	code.movdqu(code.ptr[code.rsp + 0x70], code.xmm13);
	code.movdqu(code.ptr[code.rsp + 0x80], code.xmm14);
	code.movdqu(code.ptr[code.rsp + 0x90], code.xmm15);

	code.mov(code.rdi, code.rcx);
	code.mov(code.rax, code.rsp);
	code.sub(code.rax, 8);
	code.mov(code.qword[code.rdi], code.rax);
	code.mov(code.rax, reinterpret_cast<uint64_t>(&MisalignedSysvHostEntryTarget));
	code.call(code.rax);

	code.movdqu(code.xmm6, code.ptr[code.rsp + 0x00]);
	code.movdqu(code.xmm7, code.ptr[code.rsp + 0x10]);
	code.movdqu(code.xmm8, code.ptr[code.rsp + 0x20]);
	code.movdqu(code.xmm9, code.ptr[code.rsp + 0x30]);
	code.movdqu(code.xmm10, code.ptr[code.rsp + 0x40]);
	code.movdqu(code.xmm11, code.ptr[code.rsp + 0x50]);
	code.movdqu(code.xmm12, code.ptr[code.rsp + 0x60]);
	code.movdqu(code.xmm13, code.ptr[code.rsp + 0x70]);
	code.movdqu(code.xmm14, code.ptr[code.rsp + 0x80]);
	code.movdqu(code.xmm15, code.ptr[code.rsp + 0x90]);
	code.add(code.rsp, xmm_save_size);
	code.pop(code.rsi);
	code.pop(code.rdi);
	code.ret();

	Check(test, Common::VirtualMemory::FlushInstructionCache(mapping, code.getSize()),
	      "failed to flush generated trampoline");

	using Trampoline = void (*)(MisalignedSysvHostEntryState*);
	MisalignedSysvHostEntryState state {};
	reinterpret_cast<Trampoline>(mapping)(&state);

	const bool freed = Libs::LibKernel::Memory::FreeGuestMemory(mapping, code_size);

	Check(test, state.called, "misaligned SysV target was not called");
	Check(test, (state.sysv_entry_rsp & 0x0f) == 0x00,
	      "trampoline did not enter the SysV target with a misaligned stack");
	Check(test, (state.ms_entry_rsp & 0x0f) == 0x08,
	      "SysV host entry propagated a misaligned stack into an MS ABI call");
	Check(test, freed, "failed to free generated trampoline");

	std::printf("[host]    %-48s entry_mod16=%zu body_mod16=%zu ms_mod16=%zu ok\n", test,
	            static_cast<size_t>(state.sysv_entry_rsp & 0x0f),
	            static_cast<size_t>(state.sysv_body_rsp & 0x0f),
	            static_cast<size_t>(state.ms_entry_rsp & 0x0f));
}
#else
void TestWindowsMisalignedSysvHostEntry() {
	std::printf("[host]    %-48s skipped\n", "WindowsMisalignedSysvHostEntry");
}
#endif

void TestGuestBackingCommitPolicy() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	namespace Memory = Libs::LibKernel::Memory;
	const char* test = "GuestBackingCommitPolicy";
	const auto* flag = std::getenv("KYTY_GUEST_BACKING_LAZY_COMMIT");
	const bool lazy = flag != nullptr && std::strcmp(flag, "1") == 0;
	const auto backing = Memory::TestGuestBackingBase();
	const auto direct_end = Memory::KernelGetDirectMemorySize();
	const auto offset = direct_end - 3 * SceKernelPageSize;
	const auto state_at = [&](uint64_t physical) {
		MEMORY_BASIC_INFORMATION info {};
		Check(test, VirtualQuery(reinterpret_cast<void*>(backing + physical), &info,
		                         sizeof(info)) == sizeof(info), "VirtualQuery backing failed");
		return info.State;
	};
	Check(test, state_at(offset) == (lazy ? MEM_RESERVE : MEM_COMMIT),
	      "unused backing has the wrong commitment state");
	int64_t physical = 0;
	CheckOk(test, Memory::KernelAllocateDirectMemory(offset, direct_end, SceKernelPageSize,
	                                                SceKernelPageSize, SceKernelMtypeC, &physical),
	        "allocate unused physical page");
	Check(test, physical == offset, "physical allocation moved unexpectedly");
	Check(test, state_at(offset) == (lazy ? MEM_RESERVE : MEM_COMMIT),
	      "physical allocation alone committed host pages");
	void* address = nullptr;
	CheckOk(test, Memory::KernelMapDirectMemory(&address, SceKernelPageSize, SceKernelProtCpuRw,
	                                          0, physical, SceKernelPageSize), "map physical page");
	Check(test, state_at(offset) == MEM_COMMIT, "mapped physical page was not committed");
	Check(test, state_at(offset + SceKernelPageSize) == (lazy ? MEM_RESERVE : MEM_COMMIT),
	      "mapping committed an unrelated physical page");
	Check(test, *static_cast<uint64_t*>(address) == 0, "fresh physical page was not zero-filled");
	constexpr uint64_t sentinel = 0x52414d434f4d4d49ull;
	*static_cast<uint64_t*>(address) = sentinel;
	Check(test, *reinterpret_cast<uint64_t*>(backing + offset) == sentinel,
	      "guest and backing alias bytes disagree");
	CheckOk(test, Memory::KernelMunmap(reinterpret_cast<uint64_t>(address), SceKernelPageSize),
	        "unmap physical page");
	address = nullptr;
	CheckOk(test, Memory::KernelMapDirectMemory(&address, SceKernelPageSize, SceKernelProtCpuRw,
	                                          0, physical, SceKernelPageSize), "remap physical page");
	Check(test, *static_cast<uint64_t*>(address) == sentinel, "recommit erased physical bytes");
	CheckOk(test, Memory::KernelMunmap(reinterpret_cast<uint64_t>(address), SceKernelPageSize),
	        "unmap remapped page");
	CheckOk(test, Memory::KernelReleaseDirectMemory(physical, SceKernelPageSize),
	        "release physical page");
	std::printf("[host]    %-48s %s ok\n", test, lazy ? "lazy" : "eager");
#endif
}

void TestFlexibleBackingDemandZero() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	namespace Memory = Libs::LibKernel::Memory;
	const char* test = "FlexibleBackingDemandZero";
	const auto* lazy_flag = std::getenv("KYTY_GUEST_BACKING_LAZY_COMMIT");
	const auto* zero_flag = std::getenv("KYTY_GUEST_BACKING_LAZY_ZERO");
	const bool demand_zero = lazy_flag != nullptr && std::strcmp(lazy_flag, "1") == 0 &&
	                         zero_flag != nullptr && std::strcmp(zero_flag, "1") == 0;
	constexpr uint64_t length = 8 * SceKernelPageSize;
	void* address = nullptr;
	CheckOk(test, Memory::KernelMapNamedFlexibleMemory(&address, length, SceKernelProtCpuRw, 0,
	                                                  "demand_zero"), "map fresh flexible range");
	const auto base = reinterpret_cast<uint64_t>(address);
	const auto backing = reinterpret_cast<uint64_t>(Memory::GuestBackingAlias(base, length));
	Check(test, backing != 0, "flexible range has no backing alias");
	std::array<PSAPI_WORKING_SET_EX_INFORMATION, length / 0x1000> pages {};
	for (size_t i = 0; i < pages.size(); i++) {
		pages[i].VirtualAddress = reinterpret_cast<void*>(backing + i * 0x1000);
	}
	Check(test, QueryWorkingSetEx(GetCurrentProcess(), pages.data(), sizeof(pages)) != FALSE,
	      "QueryWorkingSetEx backing failed");
	for (const auto& page: pages) {
		Check(test, bool(page.VirtualAttributes.Valid) != demand_zero,
		      "fresh flexible backing residency disagrees with the zero policy");
	}
	for (uint64_t i = 0; i < length; i++) {
		Check(test, static_cast<uint8_t*>(address)[i] == 0, "fresh flexible memory is not zero");
	}
	std::memset(address, 0xa5, length);
	CheckOk(test, Memory::KernelMunmap(base, length), "unmap dirty flexible range");
	address = nullptr;
	CheckOk(test, Memory::KernelMapNamedFlexibleMemory(&address, length, SceKernelProtCpuRw, 0,
	                                                  "demand_zero_reuse"), "reuse flexible range");
	for (uint64_t i = 0; i < length; i++) {
		Check(test, static_cast<uint8_t*>(address)[i] == 0, "reused flexible memory leaked bytes");
	}
	CheckOk(test, Memory::KernelMunmap(reinterpret_cast<uint64_t>(address), length), "unmap reuse");
	std::printf("[host]    %-48s %s ok\n", test, demand_zero ? "demand" : "eager");
#endif
}

VirtualQueryInfo Query(const char* test, uint64_t addr, int flags = 0) {
	VirtualQueryInfo info {};
	const int ret = Libs::LibKernel::Memory::KernelVirtualQuery(reinterpret_cast<const void*>(addr),
	                                                            flags, &info, sizeof(info));
	CheckOk(test, ret, "KernelVirtualQuery");
	return info;
}

int QueryResult(uint64_t addr, int flags = 0) {
	VirtualQueryInfo info {};
	return Libs::LibKernel::Memory::KernelVirtualQuery(reinterpret_cast<const void*>(addr), flags,
	                                                   &info, sizeof(info));
}

size_t AvailableFlexibleMemory(const char* test) {
	size_t    size = 0;
	const int ret  = Libs::LibKernel::Memory::KernelAvailableFlexibleMemorySize(&size);
	CheckOk(test, ret, "KernelAvailableFlexibleMemorySize");
	return size;
}

size_t ConfiguredFlexibleMemory(const char* test) {
	size_t size = 0;
	CheckOk(test, Libs::LibKernel::Memory::KernelConfiguredFlexibleMemorySize(&size),
	        "KernelConfiguredFlexibleMemorySize");
	return size;
}

uint64_t MapNamedFlexible(const char* test, uint64_t size, int prot, const char* name) {
	void*     addr = nullptr;
	const int ret =
	    Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(&addr, size, prot, 0, name);
	CheckOk(test, ret, "KernelMapNamedFlexibleMemory");
	Check(test, addr != nullptr, "flexible mapping returned null");
	return reinterpret_cast<uint64_t>(addr);
}

void ExpectRange(const char* test, const VirtualQueryInfo& info, uint64_t start, uint64_t end,
                 int prot, uint32_t flexible, uint32_t direct, uint32_t pooled, uint32_t committed,
                 const char* name = nullptr, uint64_t offset = 0) {
	Check(test, info.start == start, "unexpected range start");
	Check(test, info.end == end, "unexpected range end");
	Check(test, info.protection == prot, "unexpected range protection");
	Check(test, info.is_flexible == flexible, "unexpected flexible flag");
	Check(test, info.is_direct == direct, "unexpected direct flag");
	Check(test, info.is_pooled == pooled, "unexpected pooled flag");
	Check(test, info.is_committed == committed, "unexpected committed flag");
	Check(test, info.offset == offset, "unexpected range offset");
	if (name != nullptr) {
		Check(test,
		      std::strncmp(info.name, name, Libs::LibKernel::Memory::KERNEL_MAXIMUM_NAME_LENGTH) ==
		          0,
		      "unexpected range name");
	}
}

void ExpectUnmapped(const char* test, uint64_t addr) {
	const int ret = QueryResult(addr);
	if (ret != ErrorAccess) {
		char buffer[256] = {};
		std::snprintf(buffer, sizeof(buffer), "KernelVirtualQuery(unmapped) returned 0x%08" PRIx32,
		              static_cast<uint32_t>(ret));
		Fail(test, buffer);
	}
}

void ExpectHostReadOnly(const char* test, uint64_t address) {
#if defined(__linux__)
	uint64_t value = 0;
	iovec    local {&value, sizeof(value)};
	iovec    remote {reinterpret_cast<void*>(address), sizeof(value)};
	Check(test, process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == -1,
	      "host protection is not read-only");
#elif KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	MEMORY_BASIC_INFORMATION info {};
	Check(test,
	      VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) != 0 &&
	          info.Protect == PAGE_READONLY,
	      "host protection is not read-only");
#endif
}

void TestProsperoArgumentAndInfoSizeContracts() {
	const char* test = "ProsperoArgumentAndInfoSizeContracts";
	void*       addr = nullptr;

	Check(test, sizeof(VirtualQueryInfo) == 72, "SceKernelVirtualQueryInfo layout drifted");
	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(&addr, 0, SceKernelProtCpuRw,
	                                                                  0, "zero_len"),
	            "KernelMapNamedFlexibleMemory(len=0)");
	CheckFailed(test, QueryResult(0), "KernelVirtualQuery(null)");

	VirtualQueryInfo info {};
	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelVirtualQuery(nullptr, 0, &info, sizeof(info) - 1),
	            "KernelVirtualQuery(short info)");
	CheckFailed(test, Libs::LibKernel::Memory::KernelVirtualQuery(nullptr, 2, &info, sizeof(info)),
	            "KernelVirtualQuery(unknown flags)");

	std::printf("[host]    %-48s ok\n", test);
}

void TestGuestAddressSpaceOwnsReservationsBeforeBacking() {
	const char* test = "GuestAddressSpaceOwnsReservationsBeforeBacking";
	void*       addr = nullptr;

	Check(test, Libs::LibKernel::Memory::TestGuestBackingOutsideAddressSpace(),
	      "boot-time shared backing alias overlaps an owned guest interval");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(&addr, SceKernelPageSize, 0,
	                                                           SceKernelPageSize),
	        "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(addr);
	Check(test, Libs::LibKernel::Memory::TestGuestAddressRangeIsOwned(base, SceKernelPageSize),
	      "guest reservation was allocated outside the early owner");
	Check(test, Libs::LibKernel::Memory::TestPlaceholderRangeIsFree(base, SceKernelPageSize),
	      "semantic reservation replaced the owner's placeholder");
	Check(test,
	      Libs::LibKernel::Memory::ProtectGuestHostMemory(base, SceKernelPageSize,
	                                                      Common::VirtualMemory::Mode::NoAccess),
	      "owner rejected a sparse placeholder protection no-op");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize), "KernelMunmap");
	Check(test, Libs::LibKernel::Memory::TestPlaceholderRangeIsFree(base, SceKernelPageSize),
	      "released semantic reservation escaped owner control");

	std::printf("[host]    %-48s ok\n", test);
}

// KYTY_BACKING_INPLACE: CompareGpuCleanBacking / HashGpuCleanBacking see exactly the bytes a
// copying backing read returns: inside one mapping (translated under the mapping lock once, then
// lock-free from the per-thread mapping record), across two adjacent mappings whose backing is not
// contiguous (gathered in guest order), and not at all once a mapping is gone.
void TestBackingInPlaceInspection() {
	namespace Memory  = Libs::LibKernel::Memory;
	const char* test  = "BackingInPlaceInspection";
	const auto  end   = Memory::KernelGetDirectMemorySize();
	int64_t     first = 0;
	int64_t     second = 0;
	CheckOk(test,
	        Memory::KernelAllocateDirectMemory(0, end, SceKernelPageSize, SceKernelPageSize,
	                                           SceKernelMtypeC, &first),
	        "KernelAllocateDirectMemory(first)");
	CheckOk(test,
	        Memory::KernelAllocateDirectMemory(0, end, SceKernelPageSize, SceKernelPageSize,
	                                           SceKernelMtypeC, &second),
	        "KernelAllocateDirectMemory(second)");
	void* addr = nullptr;
	CheckOk(test, Memory::KernelReserveVirtualRange(&addr, SceKernelPageSize * 2, 0, SceKernelPageSize),
	        "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(addr);
	// The lower page maps the second allocation, the upper one the first.
	void* low  = addr;
	void* high = reinterpret_cast<void*>(base + SceKernelPageSize);
	CheckOk(test,
	        Memory::KernelMapNamedDirectMemory(&low, SceKernelPageSize, SceKernelProtCpuRw,
	                                           SceKernelMapFixed, second, SceKernelPageSize,
	                                           "inplace_low"),
	        "KernelMapNamedDirectMemory(low)");
	CheckOk(test,
	        Memory::KernelMapNamedDirectMemory(&high, SceKernelPageSize, SceKernelProtCpuRw,
	                                           SceKernelMapFixed, first, SceKernelPageSize,
	                                           "inplace_high"),
	        "KernelMapNamedDirectMemory(high)");
	Check(test, low == addr && high == reinterpret_cast<void*>(base + SceKernelPageSize),
	      "fixed mappings moved");
	auto* bytes = static_cast<uint8_t*>(addr);
	for (uint64_t i = 0; i < SceKernelPageSize * 2; i++) {
		bytes[i] = static_cast<uint8_t>(i * 131u + 7u);
	}
	const std::vector<uint8_t> expected(bytes, bytes + SceKernelPageSize * 2);
	const auto digest_of = [&](uint64_t address, uint64_t size) {
		std::vector<uint8_t> copy(size);
		uint64_t             digest = 0;
		Check(test, Memory::TryReadGpuCleanBackingDigest(address, copy.data(), size, digest),
		      "copying digest read failed");
		return digest;
	};

	Memory::InPlaceStats inside;
	Check(test,
	      Memory::CompareGpuCleanBacking(base + 0x100, expected.data() + 0x100, 0x1000, &inside) ==
	              Memory::BackingCompare::Equal &&
	          inside.inspected == 1,
	      "inside one mapping: equal bytes did not compare equal");
	Memory::InPlaceStats remembered;
	Check(test,
	      Memory::CompareGpuCleanBacking(base + 0x200, expected.data() + 0x200, 0x2000,
	                                     &remembered) == Memory::BackingCompare::Equal &&
	          remembered.inspected == 1 && remembered.locked == 0,
	      "a second inspection inside a remembered mapping was not lock-free");
	bytes[0x10ff] ^= 0x01u;
	Check(test,
	      Memory::CompareGpuCleanBacking(base + 0x100, expected.data() + 0x100, 0x1000) ==
	          Memory::BackingCompare::Different,
	      "a changed last byte compared equal");
	bytes[0x10ff] ^= 0x01u;

	const auto spanning = base + SceKernelPageSize - 0x80;
	Memory::InPlaceStats gathered;
	Check(test,
	      Memory::CompareGpuCleanBacking(spanning, expected.data() + SceKernelPageSize - 0x80,
	                                     0x100, &gathered) == Memory::BackingCompare::Equal &&
	          gathered.locked == 1,
	      "across two mappings: equal bytes did not compare equal under the mapping lock");
	bytes[SceKernelPageSize + 0x10] ^= 0x20u;
	Check(test,
	      Memory::CompareGpuCleanBacking(spanning, expected.data() + SceKernelPageSize - 0x80,
	                                     0x100) == Memory::BackingCompare::Different,
	      "across two mappings: a changed byte of the second mapping compared equal");
	uint64_t digest = 0;
	Check(test,
	      Memory::HashGpuCleanBacking(spanning, 0x100, digest) && digest == digest_of(spanning, 0x100),
	      "across two mappings: the in-place digest differs from the copying one");
	bytes[SceKernelPageSize + 0x10] ^= 0x20u;
	Check(test,
	      Memory::HashGpuCleanBacking(base, SceKernelPageSize * 2, digest) &&
	          digest == digest_of(base, SceKernelPageSize * 2) &&
	          Memory::HashGpuCleanBacking(base + 0x300, 0x40, digest) &&
	          digest == digest_of(base + 0x300, 0x40),
	      "the in-place digest differs from the copying one");

	CheckOk(test, Memory::KernelMunmap(base + SceKernelPageSize, SceKernelPageSize),
	        "KernelMunmap(high)");
	std::vector<uint8_t> probe(0x100);
	Check(test,
	      Memory::CompareGpuCleanBacking(spanning, expected.data() + SceKernelPageSize - 0x80,
	                                     0x100) == Memory::BackingCompare::Unavailable &&
	          !Memory::HashGpuCleanBacking(spanning, 0x100, digest) &&
	          !Memory::TryReadBacking(spanning, probe.data(), probe.size()),
	      "a range reaching an unmapped page was inspected");
	Check(test,
	      Memory::CompareGpuCleanBacking(base + 0x100, expected.data() + 0x100, 0x1000) ==
	          Memory::BackingCompare::Equal,
	      "the remaining mapping no longer compares after its neighbor was unmapped");

	CheckOk(test, Memory::KernelMunmap(base, SceKernelPageSize), "KernelMunmap(low)");
	CheckOk(test, Memory::KernelReleaseDirectMemory(second, SceKernelPageSize),
	        "KernelReleaseDirectMemory(second)");
	CheckOk(test, Memory::KernelReleaseDirectMemory(first, SceKernelPageSize),
	        "KernelReleaseDirectMemory(first)");
	std::printf("[host]    %-48s ok\n", test);
}

void TestSparseBackingReadPreservesResidency() {
	const char*        test        = "SparseBackingReadPreservesResidency";
	constexpr uint64_t commit_size = SceKernelMemoryPoolCommitLen;
	constexpr uint64_t sparse_size = commit_size * 3;
	int64_t            pool_offset = -1;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolExpand(
	            0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), commit_size * 2,
	            SceKernelMemoryPoolAlignment, &pool_offset),
	        "KernelMemoryPoolExpand");

	void* arena = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolReserve(
	            reinterpret_cast<void*>(0x1000000000ull), SceKernelMemoryPoolReserveLen, 0, 0,
	            &arena),
	        "KernelMemoryPoolReserve");
	const auto base = reinterpret_cast<uint64_t>(arena);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolCommit(
	            arena, commit_size, SceKernelMtypeC, SceKernelProtCpuRw, 0),
	        "KernelMemoryPoolCommit(first)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolCommit(
	            reinterpret_cast<void*>(base + commit_size * 2), commit_size, SceKernelMtypeC,
	            SceKernelProtCpuRw, 0),
	        "KernelMemoryPoolCommit(third)");
	std::memset(reinterpret_cast<void*>(base), 0x3c, commit_size);
	std::memset(reinterpret_cast<void*>(base + commit_size * 2), 0xa7, commit_size);

	std::vector<uint8_t> bytes(sparse_size, 0x5a);
	Check(test, !Libs::LibKernel::Memory::TryReadBacking(base, bytes.data(), bytes.size()),
	      "dense backing read accepted a nonresident span");
	Check(test, std::all_of(bytes.begin(), bytes.end(), [](uint8_t value) { return value == 0x5a; }),
	      "failed dense backing read modified its destination");
	Check(test, Libs::LibKernel::Memory::TryReadSparseBacking(base, bytes.data(), bytes.size()),
	      "sparse backing read rejected a partly committed memory pool");
	Check(test,
	      std::all_of(bytes.begin(), bytes.begin() + commit_size,
	                  [](uint8_t value) { return value == 0x3c; }) &&
	          std::all_of(bytes.begin() + commit_size, bytes.begin() + commit_size * 2,
	                      [](uint8_t value) { return value == 0; }) &&
	          std::all_of(bytes.begin() + commit_size * 2, bytes.end(),
	                      [](uint8_t value) { return value == 0xa7; }),
	      "sparse backing read did not copy resident pages and zero nonresident pages");
	std::fill(bytes.begin(), bytes.end(), 0x5a);
	Check(test, Libs::LibKernel::Memory::TryReadSparseBacking(base + commit_size, bytes.data(),
	                                                        bytes.size()),
	      "sparse backing read rejected leading and trailing reservations");
	Check(test,
	      std::all_of(bytes.begin(), bytes.begin() + commit_size,
	                  [](uint8_t value) { return value == 0; }) &&
	          std::all_of(bytes.begin() + commit_size, bytes.begin() + commit_size * 2,
	                      [](uint8_t value) { return value == 0xa7; }) &&
	          std::all_of(bytes.begin() + commit_size * 2, bytes.end(),
	                      [](uint8_t value) { return value == 0; }),
	      "sparse backing read did not preserve resident data between reserved gaps");
	constexpr size_t prefix = 37, suffix = 53;
	constexpr size_t clipped_size = prefix + commit_size + suffix;
	std::fill(bytes.begin(), bytes.end(), 0x5a);
	Check(test,
	      Libs::LibKernel::Memory::TryReadSparseBacking(
	          base + commit_size - prefix, bytes.data() + 1, clipped_size),
	      "sparse backing read rejected unaligned resident edges around a hole");
	Check(test, bytes.front() == 0x5a && bytes[clipped_size + 1] == 0x5a,
	      "clipped sparse backing read overwrote destination canaries");
	Check(test,
	      std::all_of(bytes.begin() + 1, bytes.begin() + 1 + prefix,
	                  [](uint8_t value) { return value == 0x3c; }) &&
	          std::all_of(bytes.begin() + 1 + prefix, bytes.begin() + 1 + prefix + commit_size,
	                      [](uint8_t value) { return value == 0; }) &&
	          std::all_of(bytes.begin() + 1 + prefix + commit_size,
	                      bytes.begin() + 1 + clipped_size,
	                      [](uint8_t value) { return value == 0xa7; }),
	      "clipped sparse backing read misplaced resident bytes or the intervening hole");
	Check(test,
	      !Libs::LibKernel::Memory::TryReadSparseBacking(
	          base + SceKernelMemoryPoolReserveLen - commit_size, bytes.data(), commit_size * 2),
	      "sparse backing read crossed the owned reservation");

	constexpr uint64_t unowned = 0x5000000000ull;
	Check(test, !Libs::LibKernel::Memory::TryReadSparseBacking(unowned, bytes.data(), commit_size),
	      "sparse backing read accepted an unowned virtual range");

	CheckOk(test, Libs::LibKernel::Memory::KernelMemoryPoolDecommit(arena, commit_size, 0),
	        "KernelMemoryPoolDecommit(first)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolDecommit(
	            reinterpret_cast<void*>(base + commit_size * 2), commit_size, 0),
	        "KernelMemoryPoolDecommit(third)");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelMemoryPoolReserveLen),
	        "KernelMunmap(pool reserve)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReleaseDirectMemory(pool_offset, commit_size * 2),
	        "KernelReleaseDirectMemory(pool expansion)");

	std::printf("[host]    %-48s ok\n", test);
}

void TestSparseReadDuringDirectCommit() {
	const char*        test       = "SparseReadDuringDirectCommit";
	constexpr uint64_t chunk_size = SceKernelMemoryPoolCommitLen;
	constexpr uint64_t chunks     = 32;
	constexpr uint64_t size       = chunk_size * chunks;
	int64_t            physical   = -1;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), size, chunk_size,
	            SceKernelMtypeC, &physical),
	        "KernelAllocateDirectMemory");
	// Upstream 650dc1e0a reserves at 0x80180000000 with MapFixed | MapNoOverwrite, which our
	// address space refuses (ENOMEM); the read needs no PRT aperture any more, so any reservation.
	void* arena = reinterpret_cast<void*>(0x1000000000ull);
	CheckOk(test, Libs::LibKernel::Memory::KernelReserveVirtualRange(&arena, size, 0, size),
	        "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(arena);
	const auto map_chunk = [&](uint64_t index) {
		void* address = reinterpret_cast<void*>(base + index * chunk_size);
		return Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
		    &address, chunk_size, SceKernelProtCpuRw, SceKernelMapFixed,
		    physical + static_cast<int64_t>(index * chunk_size), chunk_size, "sparse_direct");
	};
	CheckOk(test, map_chunk(0), "KernelMapNamedDirectMemory(first)");
	CheckOk(test, map_chunk(chunks - 1), "KernelMapNamedDirectMemory(last)");
	std::memset(reinterpret_cast<void*>(base), 0x3c, chunk_size);
	std::memset(reinterpret_cast<void*>(base + (chunks - 1) * chunk_size), 0xa7, chunk_size);

	std::vector<uint8_t> bytes(size, 0x5a);
	Check(test, Libs::LibKernel::Memory::TryReadSparseBacking(base, bytes.data(), size),
	      "sparse read rejected a partly committed direct mapping");
	Check(test, bytes.front() == 0x3c && bytes[chunk_size] == 0 && bytes.back() == 0xa7,
	      "sparse read lost resident bytes or sparse zeros");

	std::atomic<bool>     started {false};
	std::atomic<bool>     stop {false};
	std::atomic<bool>     read_failed {false};
	std::atomic<uint32_t> reads {0};
	std::thread reader([&] {
		std::vector<uint8_t> snapshot(size);
		started.store(true, std::memory_order_release);
		while (!stop.load(std::memory_order_acquire)) {
			if (!Libs::LibKernel::Memory::TryReadSparseBacking(base, snapshot.data(), size) ||
			    snapshot.front() != 0x3c || snapshot.back() != 0xa7) {
				read_failed.store(true, std::memory_order_relaxed);
			}
			reads.fetch_add(1, std::memory_order_relaxed);
		}
	});
	while (!started.load(std::memory_order_acquire)) {
		std::this_thread::yield();
	}
	int map_result = OK;
	for (uint64_t index = 1; index + 1 < chunks; ++index) {
		map_result = map_chunk(index);
		if (map_result != OK) {
			break;
		}
	}
	stop.store(true, std::memory_order_release);
	reader.join();

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, size), "KernelMunmap");
	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(physical, size),
	        "KernelReleaseDirectMemory");
	CheckOk(test, map_result, "KernelMapNamedDirectMemory(middle)");
	Check(test, reads.load(std::memory_order_relaxed) != 0 &&
	                !read_failed.load(std::memory_order_relaxed),
	      "sparse read observed a gap while direct backing was committed");
	std::printf("[host]    %-48s ok\n", test);
}

std::counting_semaphore<2>* g_backing_reads_entered  = nullptr;
std::counting_semaphore<2>* g_continue_backing_reads = nullptr;

void ParkBackingRead(uintptr_t, size_t) {
	g_backing_reads_entered->release();
	g_continue_backing_reads->acquire();
}

void TestConcurrentBackingReads() {
	using namespace Libs::LibKernel::Memory;
	const char*        test     = "ConcurrentBackingReads";
	constexpr uint64_t original = 0x123456789abcdef0ull;
	// TryReadSparseBacking's reads are TestTryReadSparseBacking's (the store-level read).
	for (const auto& readers: {std::pair {&TryReadBacking, &TryReadBacking},
	                           std::pair {&TryReadBacking, &TestTryReadSparseBacking},
	                           std::pair {&TestTryReadSparseBacking, &TestTryReadSparseBacking},
	                           std::pair {&CopySparseMemory, &CopySparseMemory}}) {
		const auto base = MapNamedFlexible(test, SceKernelPageSize, SceKernelProtCpuRw,
		                                   "concurrent_backing_reads");
		std::memcpy(reinterpret_cast<void*>(base), &original, sizeof(original));
		std::counting_semaphore<2> entered {0};
		std::counting_semaphore<2> resume {0};
		g_backing_reads_entered  = &entered;
		g_continue_backing_reads = &resume;
		TestSetBackingReadCallback(ParkBackingRead);
		std::array<uint64_t, 2> values {};
		std::array<bool, 2>     results {};
		std::thread first([&] { results[0] = readers.first(base, &values[0], sizeof(values[0])); });
		std::thread second(
		    [&] { results[1] = readers.second(base, &values[1], sizeof(values[1])); });
		const bool concurrent = entered.try_acquire_for(std::chrono::seconds(5)) &&
		                        entered.try_acquire_for(std::chrono::seconds(5));
		// Release both threads even if an exclusive read lock prevents the second
		// entry.
		resume.release(2);
		first.join();
		second.join();
		TestSetBackingReadCallback(nullptr);
		CheckOk(test, KernelMunmap(base, SceKernelPageSize), "KernelMunmap");
		Check(test, concurrent, "backing reads could not hold their locks concurrently");
		Check(test, results[0] && results[1] && values[0] == original && values[1] == original,
		      "concurrent backing reads returned different contents");
	}
	std::printf("[host]    %-48s ok\n", test);
}

void TestBackingReadExcludesWritesAndUnmap() {
	using namespace Libs::LibKernel::Memory;
	const char*        test        = "BackingReadExcludesWritesAndUnmap";
	constexpr uint64_t original    = 0x123456789abcdef0ull;
	constexpr uint64_t replacement = 0xfedcba9876543210ull;
	for (const auto read: {&TryReadBacking, &TestTryReadSparseBacking, &CopySparseMemory}) {
		for (const bool unmap: {false, true}) {
			const auto base = MapNamedFlexible(test, SceKernelPageSize, SceKernelProtCpuRw,
			                                   "backing_read_exclusion");
			std::memcpy(reinterpret_cast<void*>(base), &original, sizeof(original));
			std::counting_semaphore<2> entered {0};
			std::counting_semaphore<2> resume {0};
			g_backing_reads_entered  = &entered;
			g_continue_backing_reads = &resume;
			TestSetBackingReadCallback(ParkBackingRead);
			uint64_t    snapshot = 0;
			bool        read_ok  = false;
			std::thread reader([&] { read_ok = read(base, &snapshot, sizeof(snapshot)); });
			const bool  reader_parked = entered.try_acquire_for(std::chrono::seconds(5));
			std::binary_semaphore started {0};
			std::binary_semaphore finished {0};
			bool                  write_ok     = false;
			int                   unmap_result = OK;
			std::thread           mutation([&] {
				started.release();
				if (unmap) {
					unmap_result = KernelMunmap(base, SceKernelPageSize);
				} else {
					write_ok = TryWriteBacking(base, &replacement, sizeof(replacement));
				}
				finished.release();
			});
			started.acquire();
			const bool excluded = !finished.try_acquire_for(std::chrono::milliseconds(100));
			resume.release();
			reader.join();
			mutation.join();
			TestSetBackingReadCallback(nullptr);
			uint64_t   after        = 0;
			const bool still_backed = TryReadBacking(base, &after, sizeof(after));
			if (!unmap) {
				CheckOk(test, KernelMunmap(base, SceKernelPageSize), "KernelMunmap");
			}
			Check(test, reader_parked && excluded,
			      "backing write or unmap completed while a backing read held its "
			      "lock");
			Check(test, read_ok && snapshot == original,
			      "backing mutation changed an in-progress read");
			Check(test,
			      unmap ? unmap_result == OK && !still_backed
			            : write_ok && still_backed && after == replacement,
			      "backing mutation failed after the reader released its lock");
		}
	}
	std::printf("[host]    %-48s ok\n", test);
}

void TestGuestAddressSpaceHasNoFixedFallback() {
	const char* test            = "GuestAddressSpaceHasNoFixedFallback";
	const auto  unowned_address = reinterpret_cast<void*>(0x10000);
	void*       addr            = unowned_address;

	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelReserveVirtualRange(
	                &addr, SceKernelPageSize, SceKernelMapFixed | SceKernelMapNoOverwrite,
	                SceKernelPageSize),
	            "KernelReserveVirtualRange(unowned fixed address)");
	Check(test, reinterpret_cast<uint64_t>(addr) == 0x10000,
	      "failed fixed reservation unexpectedly moved");

	addr = unowned_address;
	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	                &addr, SceKernelPageSize, SceKernelProtCpuRw,
	                SceKernelMapFixed | SceKernelMapNoOverwrite, "unowned_flexible"),
	            "KernelMapNamedFlexibleMemory(unowned fixed address)");

	int64_t phys_addr = -1;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), SceKernelPageSize,
	            SceKernelPageSize, SceKernelMtypeC, &phys_addr),
	        "KernelAllocateDirectMemory");
	addr = unowned_address;
	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
	                &addr, SceKernelPageSize, SceKernelProtCpuRw,
	                SceKernelMapFixed | SceKernelMapNoOverwrite, phys_addr, SceKernelPageSize,
	                "unowned_direct"),
	            "KernelMapNamedDirectMemory(unowned fixed address)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelCheckedReleaseDirectMemory(phys_addr, SceKernelPageSize),
	        "KernelCheckedReleaseDirectMemory");

	std::printf("[host]    %-48s ok\n", test);
}

void TestGuestFreeRangeSearchDoesNotUnderflow() {
	const char* test = "GuestFreeRangeSearchDoesNotUnderflow";

	Check(test, Libs::LibKernel::Memory::TestGuestFreeRangeBounds(),
	      "free-range containment accepted a candidate beyond the range end");

	std::printf("[host]    %-48s ok\n", test);
}

void TestFlexibleMemoryCapacityIsBootFixed() {
	const char* test       = "FlexibleMemoryCapacityIsBootFixed";
	const auto  configured = ConfiguredFlexibleMemory(test);
	const auto  baseline   = AvailableFlexibleMemory(test);
	const auto  backing    = Libs::LibKernel::Memory::TestGuestBackingSize();

	Check(test, configured == TestFlexibleMemorySize,
	      "boot flexible pool did not use the param.json value");
	Check(test, configured == baseline, "boot flexible pool did not start at configured capacity");
	Check(test, backing == SceKernelTotalPhysicalSize,
	      "boot backing is not the single 13.5 GiB physical file");
	Check(test, backing == Libs::LibKernel::Memory::KernelGetDirectMemorySize() + configured,
	      "direct and flexible regions do not partition the boot backing");

	const auto address =
	    MapNamedFlexible(test, SceKernelPageSize, SceKernelProtCpuRw, "boot_fixed_flexible");
	Check(test, ConfiguredFlexibleMemory(test) == configured,
	      "configured flexible capacity changed after allocation");
	Check(test, Libs::LibKernel::Memory::TestGuestBackingSize() == backing,
	      "shared backing size changed after allocation");
	Check(test, AvailableFlexibleMemory(test) == baseline - SceKernelPageSize,
	      "flexible allocation did not consume the boot-time pool");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(address, SceKernelPageSize),
	        "KernelMunmap");
	Check(test, ConfiguredFlexibleMemory(test) == configured,
	      "configured flexible capacity changed after release");
	Check(test, AvailableFlexibleMemory(test) == baseline,
	      "flexible release did not restore the boot-time pool");

	std::printf("[host]    %-48s ok\n", test);
}

void TestFlexibleMemoryUsesSharedBacking() {
	const char* test     = "FlexibleMemoryUsesSharedBacking";
	const auto  baseline = AvailableFlexibleMemory(test);
	void*       address  = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &address, SceKernelPageSize * 2, SceKernelProtCpuRw, 0, "shared_flexible"),
	        "KernelMapNamedFlexibleMemory");
	const auto base = reinterpret_cast<uint64_t>(address);
	Check(test, Libs::LibKernel::Memory::TestGuestAddressRangeIsOwned(base, SceKernelPageSize * 2),
	      "flexible mapping escaped the guest owner");

	constexpr uint64_t first_value     = 0x464c45584241434bull; // "FLEXBACK"
	constexpr uint64_t second_value    = 0x534841524544464cull; // "SHAREDFL"
	*reinterpret_cast<uint64_t*>(base) = first_value;
	uint64_t value                     = 0;
	Check(test, Libs::LibKernel::Memory::TryReadBacking(base, &value, sizeof(value)),
	      "TryReadBacking did not resolve flexible memory");
	Check(test, value == first_value, "backing did not observe a flexible-memory CPU write");
	Check(test,
	      Libs::LibKernel::Memory::TryWriteBacking(base + SceKernelPageSize, &second_value,
	                                               sizeof(second_value)),
	      "TryWriteBacking did not resolve flexible memory");
	Check(test, *reinterpret_cast<uint64_t*>(base + SceKernelPageSize) == second_value,
	      "flexible-memory view did not observe a backing write");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize * 2),
	        "KernelMunmap");
	Check(test, AvailableFlexibleMemory(test) == baseline,
	      "flexible backing offsets were not returned to the boot-time pool");
	Check(test, !Libs::LibKernel::Memory::TryReadBacking(base, &value, sizeof(value)),
	      "unmapped flexible memory remained registered in the backing owner");

	std::printf("[host]    %-48s ok\n", test);
}

void TestFlexibleDmemCompatAndAlignmentFlags() {
	const char* test     = "FlexibleDmemCompatAndAlignmentFlags";
	const auto  baseline = AvailableFlexibleMemory(test);
	void*       address  = nullptr;

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &address, SceKernelPageSize, SceKernelProtCpuRw,
	            SceKernelMapDmemCompat | SceKernelMapAligned64Kb, "dmem_compat"),
	        "KernelMapNamedFlexibleMemory(DMEM_COMPAT|ALIGNED_64KB)");
	const auto base = reinterpret_cast<uint64_t>(address);
	Check(test, (base & (0x10000 - 1u)) == 0, "Requested alignment flag was not honored");
	const auto info = Query(test, base);
	Check(test, info.is_flexible == 1 && info.is_stack == 0,
	      "SCE_KERNEL_MAP_DMEM_COMPAT was misclassified as MAP_STACK");
	Check(test, AvailableFlexibleMemory(test) + SceKernelPageSize == baseline,
	      "DMEM_COMPAT mapping did not consume boot-time flexible backing");

	void* stack_start = reinterpret_cast<void*>(UINT64_MAX);
	void* stack_end   = reinterpret_cast<void*>(UINT64_MAX);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelIsStack(reinterpret_cast<void*>(base), &stack_start,
	                                               &stack_end),
	        "KernelIsStack");
	Check(test, stack_start == nullptr && stack_end == nullptr,
	      "DMEM_COMPAT flexible mapping was reported as a stack");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize), "KernelMunmap");
	Check(test, AvailableFlexibleMemory(test) == baseline,
	      "DMEM_COMPAT cleanup did not restore flexible capacity");

	void* opaque = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &opaque, SceKernelPageSize, SceKernelProtCpuRw, 0x8000, "opaque_runtime_flag"),
	        "KernelMapNamedFlexibleMemory(opaque runtime flag)");
	Check(test, AvailableFlexibleMemory(test) + SceKernelPageSize == baseline,
	      "opaque runtime flag mapping did not consume boot-time flexible backing");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(opaque),
	                                              SceKernelPageSize),
	        "KernelMunmap(opaque runtime flag)");
	Check(test, AvailableFlexibleMemory(test) == baseline,
	      "opaque runtime flag cleanup did not restore flexible capacity");

	void* invalid_flag = nullptr;
	CheckFailed(
	    test,
	    Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	        &invalid_flag, SceKernelPageSize, SceKernelProtCpuRw, 0x10000, "unsupported_flag"),
	    "KernelMapNamedFlexibleMemory(unsupported flag)");

	void* invalid_alignment = nullptr;
	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	                &invalid_alignment, SceKernelPageSize, SceKernelProtCpuRw, 13 << 24,
	                "invalid_alignment"),
	            "KernelMapNamedFlexibleMemory(invalid alignment)");

	std::printf("[host]    %-48s ok\n", test);
}

void TestFlexibleNoCoalescePreservesBoundaries() {
	const char* test     = "FlexibleNoCoalescePreservesBoundaries";
	const auto  baseline = AvailableFlexibleMemory(test);
	void*       reserve  = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(&reserve, SceKernelPageSize * 2, 0,
	                                                           SceKernelPageSize),
	        "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(reserve);

	void* left = reinterpret_cast<void*>(base);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &left, SceKernelPageSize, SceKernelProtCpuRw,
	            SceKernelMapFixed | SceKernelMapNoCoalesce, "no_coalesce"),
	        "KernelMapNamedFlexibleMemory(left)");
	void* right = reinterpret_cast<void*>(base + SceKernelPageSize);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &right, SceKernelPageSize, SceKernelProtCpuRw,
	            SceKernelMapFixed | SceKernelMapNoCoalesce, "no_coalesce"),
	        "KernelMapNamedFlexibleMemory(right)");

	ExpectRange(test, Query(test, base), base, base + SceKernelPageSize, SceKernelProtCpuRw, 1, 0,
	            0, 1, "no_coalesce");
	ExpectRange(test, Query(test, base + SceKernelPageSize), base + SceKernelPageSize,
	            base + SceKernelPageSize * 2, SceKernelProtCpuRw, 1, 0, 0, 1, "no_coalesce");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize * 2),
	        "KernelMunmap");
	Check(test, AvailableFlexibleMemory(test) == baseline,
	      "NO_COALESCE cleanup did not restore flexible capacity");

	std::printf("[host]    %-48s ok\n", test);
}

// The committed parts of a range with holes in its mappings: what a GPU write over sparse memory
// lands in (KYTY_SPARSE_FILLS, KYTY_SPARSE_WRITES); the clamp stops at the first hole.
void TestCommittedSpansAcrossHoles() {
	const char* test = "CommittedSpansAcrossHoles";
	void*       addr = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(&addr, SceKernelPageSize * 4, 0,
	                                                           SceKernelPageSize),
	        "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(addr);
	for (const uint64_t page: {uint64_t {0}, uint64_t {2}}) {
		void* fixed = reinterpret_cast<void*>(base + SceKernelPageSize * page);
		CheckOk(test,
		        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
		            &fixed, SceKernelPageSize, SceKernelProtCpuRw, SceKernelMapFixed, "span"),
		        "KernelMapNamedFlexibleMemory(fixed)");
	}
	Check(test,
	      Libs::LibKernel::Memory::ClampRangeSizeQuiet(base, SceKernelPageSize * 4) ==
	          SceKernelPageSize,
	      "the clamp did not stop at the first hole");
	std::vector<std::pair<uint64_t, uint64_t>> spans;
	Check(test,
	      Libs::LibKernel::Memory::CommittedSpans(base, SceKernelPageSize * 4, 8, &spans) &&
	          spans.size() == 2 && spans[0].first == base && spans[0].second == SceKernelPageSize &&
	          spans[1].first == base + SceKernelPageSize * 2 && spans[1].second == SceKernelPageSize,
	      "the committed spans are not the two mapped pages");
	Check(test,
	      Libs::LibKernel::Memory::CommittedSpans(base + SceKernelPageSize, SceKernelPageSize * 2, 8,
	                                              &spans) &&
	          spans.size() == 1 && spans[0].first == base + SceKernelPageSize * 2,
	      "a range starting in a hole lost its mapped page");
	Check(test,
	      !Libs::LibKernel::Memory::CommittedSpans(base, SceKernelPageSize * 4, 1, &spans) &&
	          spans.empty(),
	      "more spans than asked for were not refused");
	Check(test,
	      Libs::LibKernel::Memory::CommittedExtent(base, SceKernelPageSize * 4) ==
	              SceKernelPageSize * 3 &&
	          Libs::LibKernel::Memory::CommittedExtent(base + SceKernelPageSize,
	                                                   SceKernelPageSize * 2) == SceKernelPageSize * 2 &&
	          Libs::LibKernel::Memory::CommittedExtent(base + SceKernelPageSize, SceKernelPageSize) == 0 &&
	          Libs::LibKernel::Memory::CommittedExtent(base + SceKernelPageSize * 3, SceKernelPageSize) == 0,
	      "the committed extent does not end at the last mapped byte");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize * 4),
	        "KernelMunmap(cleanup)");
	std::printf("[host]    %-48s ok\n", test);
}

void TestFlexibleMemoryReuseIsZeroFilled() {
	const char* test     = "FlexibleMemoryReuseIsZeroFilled";
	const auto  baseline = AvailableFlexibleMemory(test);
	const auto  first =
	    MapNamedFlexible(test, SceKernelPageSize, SceKernelProtCpuRw, "flexible_zero_source");
	std::memset(reinterpret_cast<void*>(first), 0xa5, SceKernelPageSize);
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(first, SceKernelPageSize),
	        "KernelMunmap(source)");

	const auto reused =
	    MapNamedFlexible(test, SceKernelPageSize, SceKernelProtCpuRw, "flexible_zero_reuse");
	const auto* bytes = reinterpret_cast<const uint8_t*>(reused);
	Check(test,
	      std::all_of(bytes, bytes + SceKernelPageSize, [](uint8_t value) { return value == 0; }),
	      "reused flexible backing exposed stale bytes");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(reused, SceKernelPageSize),
	        "KernelMunmap(reuse)");
	Check(test, AvailableFlexibleMemory(test) == baseline,
	      "zero-fill test leaked flexible backing capacity");

	std::printf("[host]    %-48s ok\n", test);
}

void TestSmallerFlexibleMapReusesReleasedHole() {
	const char*        test       = "SmallerFlexibleMapReusesReleasedHole";
	const auto         baseline   = AvailableFlexibleMemory(test);
	constexpr uint64_t SmallSize  = SceKernelPageSize * 12;
	constexpr uint64_t LargeSize  = SceKernelPageSize * 16;
	constexpr uint64_t BlockSize  = SceKernelPageSize * 4;
	constexpr int      RuntimeMap = 0x8000;

	// Leave a 0x30000 hole before an allocated backing block. The large mapping must then be
	// assembled from two flexible-backing extents, matching the allocation that exposed the
	// PPSA30528 regression.
	void* seed_hole = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &seed_hole, SmallSize, SceKernelProtCpuRw, RuntimeMap, "backing_seed_hole"),
	        "KernelMapNamedFlexibleMemory(seed hole)");
	void* seed_blocker = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &seed_blocker, BlockSize, SceKernelProtCpuRw, RuntimeMap, "backing_seed_blocker"),
	        "KernelMapNamedFlexibleMemory(seed blocker)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(seed_hole), SmallSize),
	        "KernelMunmap(seed hole)");
	void* virtual_blocker = seed_hole;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(&virtual_blocker, SmallSize, 0,
	                                                           SceKernelPageSize),
	        "KernelReserveVirtualRange(seed virtual blocker)");
	Check(test, virtual_blocker == seed_hole, "seed virtual hole was not reserved in place");

	void* large = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &large, LargeSize, SceKernelProtCpuRw, RuntimeMap, "released_large_hole"),
	        "KernelMapNamedFlexibleMemory(large)");
	void* blocker = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &blocker, SmallSize, SceKernelProtCpuRw, RuntimeMap, "adjacent_blocker"),
	        "KernelMapNamedFlexibleMemory(blocker)");
	const auto large_base   = reinterpret_cast<uint64_t>(large);
	const auto blocker_base = reinterpret_cast<uint64_t>(blocker);
	Check(test, blocker_base == large_base + LargeSize,
	      "hint-less flexible maps were not adjacent");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(large_base, LargeSize),
	        "KernelMunmap(large)");

	void* reused = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &reused, SmallSize, SceKernelProtCpuRw, RuntimeMap, "smaller_hole_reuse"),
	        "KernelMapNamedFlexibleMemory(smaller reuse)");
	Check(test, reinterpret_cast<uint64_t>(reused) == large_base,
	      "smaller flexible map did not reuse the released hole");
	*reinterpret_cast<uint64_t*>(reused) = 0x4b59545952455553ull; // "KYTYREUS"
	Check(test, *reinterpret_cast<const uint64_t*>(reused) == 0x4b59545952455553ull,
	      "reused flexible hole is not writable");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(reused), SmallSize),
	        "KernelMunmap(reused)");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(blocker_base, SmallSize),
	        "KernelMunmap(blocker)");
	CheckOk(
	    test,
	    Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(seed_blocker), BlockSize),
	    "KernelMunmap(seed blocker)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(virtual_blocker),
	                                              SmallSize),
	        "KernelMunmap(seed virtual blocker)");
	Check(test, AvailableFlexibleMemory(test) == baseline,
	      "released-hole reuse leaked flexible memory capacity");

	std::printf("[host]    %-48s ok\n", test);
}

void TestGuestStackUsesPrivateOwnerMemoryAndCache() {
	const char* test     = "GuestStackUsesPrivateOwnerMemoryAndCache";
	const auto  baseline = AvailableFlexibleMemory(test);
	uint64_t    first    = 0;
	uint64_t    second   = 0;
	uint64_t    map_size = 0;

	Check(test, Libs::LibKernel::TestGuestStackOwnerLifecycle(&first, &second, &map_size),
	      "guest stack owner lifecycle failed");
	Check(test, first != 0 && first == second, "guest stack cache did not reuse its owner mapping");
	Check(test, map_size != 0 && (map_size & (SceKernelPageSize - 1u)) == 0,
	      "guest stack mapping is not 16 KiB aligned");
	Check(test, AvailableFlexibleMemory(test) == baseline,
	      "private guest stack changed flexible backing capacity");

	std::printf("[host]    %-48s ok\n", test);
}

void TestGuestStackExitLifecycle() {
	const char* test = "GuestStackExitLifecycle";
	Check(test, Libs::LibKernel::TestGuestStackExitLifecycle(),
	      "normal return or explicit pthread exit lost its host frame/TLS/return value");
	std::printf("[host]    %-48s ok\n", test);
}

void TestMainEntryUsesGuestStackAndDisablesHostChecks() {
	const char* test = "MainEntryUsesGuestStackAndDisablesHostChecks";

	Check(test, Loader::TestMainEntryUsesGuestStack(),
	      "main-entry stack switch did not preserve the guest/host stack invariants");

	std::printf("[host]    %-48s ok\n", test);
}

void TestRuntimeMemoryOwnerLifecycle() {
	const char* test = "RuntimeMemoryOwnerLifecycle";
	Check(test,
	      Libs::LibKernel::Memory::AllocateRuntimeMemory(0x10000, SceKernelPageSize,
	                                                     Common::VirtualMemory::Mode::ReadWrite,
	                                                     "runtime_outside_owner", true) == 0,
	      "fixed runtime allocation escaped the guest owner");

	const auto base = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    0, SceKernelPageSize * 2, Common::VirtualMemory::Mode::ReadWrite, "runtime_lifecycle");
	Check(test, base != 0, "runtime allocation failed");
	Check(test, Libs::LibKernel::Memory::TestGuestAddressRangeIsOwned(base, SceKernelPageSize * 2),
	      "runtime allocation is outside the owner");
	*reinterpret_cast<uint64_t*>(base) = 0x52554e54494d454full; // "RUNTIMEO"
	Check(test,
	      Libs::LibKernel::Memory::ProtectGuestMemory(base, SceKernelPageSize,
	                                                  Common::VirtualMemory::Mode::Read),
	      "runtime protection failed");
	Check(test, Libs::LibKernel::Memory::FreeGuestMemory(base, SceKernelPageSize * 2),
	      "runtime free failed");
	Check(test, Libs::LibKernel::Memory::TestPlaceholderRangeIsFree(base, SceKernelPageSize * 2),
	      "runtime free did not restore the owner placeholder");

	const auto reused = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    base, SceKernelPageSize * 2, Common::VirtualMemory::Mode::ReadWrite, "runtime_reuse", true);
	Check(test, reused == base, "fixed runtime allocation did not reuse the owner placeholder");
	Check(test, Libs::LibKernel::Memory::FreeGuestMemory(reused, SceKernelPageSize * 2),
	      "reused runtime free failed");

	const auto adjacent_first = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    0, SceKernelPageSize, Common::VirtualMemory::Mode::ReadWrite, "runtime_adjacent_first");
	Check(test, adjacent_first != 0, "first adjacent runtime allocation failed");
	const auto adjacent_second = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    adjacent_first + SceKernelPageSize, SceKernelPageSize,
	    Common::VirtualMemory::Mode::ReadWrite, "runtime_adjacent_second", true);
	Check(test, adjacent_second == adjacent_first + SceKernelPageSize,
	      "second adjacent runtime allocation failed");
	Check(test, Libs::LibKernel::Memory::FreeGuestMemory(adjacent_first, SceKernelPageSize * 2),
	      "combined adjacent runtime free failed");
	Check(
	    test,
	    Libs::LibKernel::Memory::TestPlaceholderRangeIsFree(adjacent_first, SceKernelPageSize * 2),
	    "combined adjacent runtime free did not restore one owner placeholder");
	const auto adjacent_reused = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    adjacent_first, SceKernelPageSize, Common::VirtualMemory::Mode::ReadWrite,
	    "runtime_adjacent_reuse", true);
	Check(test, adjacent_reused == adjacent_first,
	      "combined adjacent runtime placeholder could not be split for reuse");
	Check(test, Libs::LibKernel::Memory::FreeGuestMemory(adjacent_reused, SceKernelPageSize),
	      "adjacent runtime reuse cleanup failed");

	std::printf("[host]    %-48s ok\n", test);
}

void TestCopySparseMemoryMappings() {
	using namespace Libs::LibKernel::Memory;
	const char* test = "CopySparseMemoryMappings";
	constexpr uint64_t size = SceKernelPageSize * 5;
	const auto base = AllocateRuntimeMemory(0, size, Common::VirtualMemory::Mode::ReadWrite,
	                                        "sparse_copy_private");
	Check(test, base != 0, "private allocation failed");
	for (const auto page : {0u, 2u, 4u}) {
		Check(test, FreeGuestMemory(base + page * SceKernelPageSize, SceKernelPageSize),
		      "private page release failed");
	}
	void* shared = reinterpret_cast<void*>(base);
	CheckOk(test, KernelMapNamedFlexibleMemory(&shared, SceKernelPageSize, SceKernelProtCpuRw,
	                                           SceKernelMapFixed, "sparse_copy_shared"),
	        "map shared first page");
	constexpr std::array<uint8_t, 5> values {0x3c, 0xa7, 0, 0x5d, 0};
	for (const auto page : {0u, 1u, 3u}) {
		std::memset(reinterpret_cast<void*>(base + page * SceKernelPageSize), values[page],
		            SceKernelPageSize);
	}
	CheckOk(test, KernelMprotect(shared, SceKernelPageSize, 0), "protect shared first page");
	constexpr uint64_t prefix = 29, suffix = 17, copied = size - prefix - suffix;
	std::vector<uint8_t> bytes(copied + 2, 0x55);
	Check(test, !TryReadSparseBacking(base + prefix, bytes.data() + 1, copied) &&
	                std::all_of(bytes.begin(), bytes.end(), [](uint8_t value) { return value == 0x55; }),
	      "strict backing read accepted private memory or changed its destination");
	Check(test, CopySparseMemory(base + prefix, bytes.data() + 1, copied),
	      "sparse copy rejected mixed shared, private and unbacked pages");
	Check(test, bytes.front() == 0x55 && bytes.back() == 0x55,
	      "sparse copy overwrote destination canaries");
	for (uint64_t i = 0; i < copied; ++i) {
		Check(test, bytes[i + 1] == values[(prefix + i) / SceKernelPageSize],
		      "sparse copy misplaced mapped data or an unbacked gap");
	}
	uint64_t canary = UINT64_MAX;
	Check(test, !CopySparseMemory(0x10000, &canary, sizeof(canary)) &&
	                !CopySparseMemory(UINT64_MAX - 3, &canary, sizeof(canary)) &&
	                !CopySparseMemory(base, &canary, 0) &&
	                !CopySparseMemory(base, nullptr, sizeof(canary)) && canary == UINT64_MAX,
	      "invalid sparse copy accepted its range or changed its destination");
	Check(test, !TryReadBacking(UINT64_MAX - 3, &canary, sizeof(canary)) &&
	                !TryReadBacking(base, &canary, 0) && canary == UINT64_MAX,
	      "invalid backing read accepted its range or changed its destination");
	Check(test, !TryWriteBacking(UINT64_MAX - 3, &canary, sizeof(canary)) &&
	                !TryWriteBacking(base, &canary, 0),
	      "invalid backing write accepted its range");
	CheckOk(test, KernelMunmap(base, SceKernelPageSize), "unmap shared first page");
	for (const auto page : {1u, 3u}) {
		Check(test, FreeGuestMemory(base + page * SceKernelPageSize, SceKernelPageSize),
		      "private page cleanup failed");
	}
	std::printf("[host]    %-48s ok\n", test);
}

void TestFlexibleMapQueryAndWholeMunmap() {
	const char* test     = "FlexibleMapQueryAndWholeMunmap";
	const auto  baseline = AvailableFlexibleMemory(test);
	const auto  size     = SceKernelPageSize * 2;
	const auto  base     = MapNamedFlexible(test, size, SceKernelProtCpuRw, "prospero_flex");

	ExpectRange(test, Query(test, base), base, base + size, SceKernelProtCpuRw, 1, 0, 0, 1,
	            "prospero_flex");
	Check(test, AvailableFlexibleMemory(test) + size == baseline,
	      "flexible allocation should consume Prospero-reported flexible budget");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, size), "KernelMunmap");
	ExpectUnmapped(test, base);
	Check(test, AvailableFlexibleMemory(test) == baseline,
	      "whole munmap should return flexible memory to Prospero-reported budget");

	std::printf("[host]    %-48s ok\n", test);
}

void TestPartialFlexibleMunmapAndFindNext() {
	const char* test     = "PartialFlexibleMunmapAndFindNext";
	const auto  baseline = AvailableFlexibleMemory(test);
	const auto  base =
	    MapNamedFlexible(test, SceKernelPageSize * 3, SceKernelProtCpuRw, "prospero_part");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(base + SceKernelPageSize, SceKernelPageSize),
	        "KernelMunmap(middle page)");

	ExpectRange(test, Query(test, base), base, base + SceKernelPageSize, SceKernelProtCpuRw, 1, 0,
	            0, 1, "prospero_part");
	ExpectUnmapped(test, base + SceKernelPageSize);
	ExpectRange(test, Query(test, base + SceKernelPageSize, SceKernelVqFindNext),
	            base + SceKernelPageSize * 2, base + SceKernelPageSize * 3, SceKernelProtCpuRw, 1,
	            0, 0, 1, "prospero_part");
	Check(test, AvailableFlexibleMemory(test) + SceKernelPageSize * 2 == baseline,
	      "partial munmap should return only the unmapped flexible page");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize),
	        "KernelMunmap(left cleanup)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(base + SceKernelPageSize * 2, SceKernelPageSize),
	        "KernelMunmap(right cleanup)");
	Check(test, AvailableFlexibleMemory(test) == baseline,
	      "cleanup should return all flexible memory to Prospero-reported budget");

	std::printf("[host]    %-48s ok\n", test);
}

void TestReserveMapFixedAndNoOverwrite() {
	const char* test = "ReserveMapFixedAndNoOverwrite";
	void*       addr = nullptr;

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(&addr, SceKernelPageSize * 3, 0,
	                                                           SceKernelPageSize),
	        "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(addr);

	ExpectRange(test, Query(test, base), base, base + SceKernelPageSize * 3, 0, 0, 0, 0, 0);

	void* fixed = reinterpret_cast<void*>(base + SceKernelPageSize);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &fixed, SceKernelPageSize, SceKernelProtCpuRead, SceKernelMapFixed, "fixed_mid"),
	        "KernelMapNamedFlexibleMemory(fixed)");
	Check(test, reinterpret_cast<uint64_t>(fixed) == base + SceKernelPageSize,
	      "MAP_FIXED mapping moved");

	ExpectRange(test, Query(test, base), base, base + SceKernelPageSize, 0, 0, 0, 0, 0);
	ExpectRange(test, Query(test, base + SceKernelPageSize), base + SceKernelPageSize,
	            base + SceKernelPageSize * 2, SceKernelProtCpuRead, 1, 0, 0, 1, "fixed_mid");
	ExpectRange(test, Query(test, base + SceKernelPageSize * 2), base + SceKernelPageSize * 2,
	            base + SceKernelPageSize * 3, 0, 0, 0, 0, 0);

	void* blocked = reinterpret_cast<void*>(base + SceKernelPageSize);
	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	                &blocked, SceKernelPageSize, SceKernelProtCpuRw,
	                SceKernelMapFixed | SceKernelMapNoOverwrite, "blocked"),
	            "KernelMapNamedFlexibleMemory(MAP_FIXED|MAP_NO_OVERWRITE)");
	ExpectRange(test, Query(test, base + SceKernelPageSize), base + SceKernelPageSize,
	            base + SceKernelPageSize * 2, SceKernelProtCpuRead, 1, 0, 0, 1, "fixed_mid");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize),
	        "KernelMunmap(left reserve cleanup)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(base + SceKernelPageSize, SceKernelPageSize),
	        "KernelMunmap(fixed cleanup)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(base + SceKernelPageSize * 2, SceKernelPageSize),
	        "KernelMunmap(right reserve cleanup)");

	std::printf("[host]    %-48s ok\n", test);
}

void TestFixedNoOverwriteRejectsReservedRange() {
	const char* test = "FixedNoOverwriteRejectsReservedRange";
	void*       addr = nullptr;

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(&addr, SceKernelPageSize, 0,
	                                                           SceKernelPageSize),
	        "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(addr);

	ExpectRange(test, Query(test, base), base, base + SceKernelPageSize, 0, 0, 0, 0, 0);

	void*     fixed = reinterpret_cast<void*>(base);
	const int ret   = Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	    &fixed, SceKernelPageSize, SceKernelProtCpuRw, SceKernelMapFixed | SceKernelMapNoOverwrite,
	    "reserved_blocked");
	const bool rejected = ret < OK;

	if (ret == OK) {
		CheckOk(test,
		        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(fixed),
		                                              SceKernelPageSize),
		        "KernelMunmap(unexpected fixed map cleanup)");
		if (reinterpret_cast<uint64_t>(fixed) != base) {
			CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize),
			        "KernelMunmap(reserve cleanup)");
		}
	} else {
		CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize),
		        "KernelMunmap(reserve cleanup)");
	}

	Check(test, rejected,
	      "MAP_FIXED|MAP_NO_OVERWRITE should reject an already reserved virtual "
	      "range");

	std::printf("[host]    %-48s ok\n", test);
}

void TestDirectMapQueryOffsetAndPartialMunmap() {
	const char* test = "DirectMapQueryOffsetAndPartialMunmap";

	int64_t phys_addr = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            SceKernelDirectMemoryStart, Libs::LibKernel::Memory::KernelGetDirectMemorySize(),
	            SceKernelPageSize * 4, SceKernelPageSize, SceKernelMtypeC, &phys_addr),
	        "KernelAllocateDirectMemory");

	void* addr = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
	            &addr, SceKernelPageSize * 4, SceKernelProtCpuRw, 0, phys_addr, SceKernelPageSize,
	            "prospero_direct"),
	        "KernelMapNamedDirectMemory");
	const auto base = reinterpret_cast<uint64_t>(addr);
	const auto phys = static_cast<uint64_t>(phys_addr);
	Check(test, Libs::LibKernel::Memory::TestGuestAddressRangeIsOwned(base, SceKernelPageSize * 4),
	      "direct mapping escaped the guest owner");
	void* alias = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
	            &alias, SceKernelPageSize * 4, SceKernelProtCpuRw, 0, phys_addr, SceKernelPageSize,
	            "prospero_direct_alias"),
	        "KernelMapNamedDirectMemory(alias)");
	const auto alias_base = reinterpret_cast<uint64_t>(alias);

	constexpr uint64_t alias_test_value = 0x4b595459444d454dull; // "KYTYDMEM"
	*reinterpret_cast<uint64_t*>(base)  = alias_test_value;
	Check(test, *reinterpret_cast<const uint64_t*>(alias_base) == alias_test_value,
	      "direct mappings of the same physical offset must share backing storage");
	uint64_t backing_read = 0;
	Check(test, Libs::LibKernel::Memory::TryReadBacking(base, &backing_read, sizeof(backing_read)),
	      "TryReadBacking should resolve a direct mapping");
	Check(test, backing_read == alias_test_value,
	      "TryReadBacking should observe the physical backing bytes");
	constexpr uint64_t backing_write = 0x524541444241434bull; // "READBACK"
	Check(test,
	      Libs::LibKernel::Memory::TryWriteBacking(alias_base + sizeof(uint64_t), &backing_write,
	                                               sizeof(backing_write)),
	      "TryWriteBacking should resolve a direct alias");
	backing_read = 0;
	Check(test,
	      Libs::LibKernel::Memory::TryReadBacking(base + sizeof(uint64_t), &backing_read,
	                                              sizeof(backing_read)),
	      "TryReadBacking should resolve an aliased physical offset");
	Check(test, backing_read == backing_write,
	      "backing reads and writes should preserve direct-memory aliasing");

	auto info = Query(test, base);
	ExpectRange(test, info, base, base + SceKernelPageSize * 4, SceKernelProtCpuRw, 0, 1, 0, 1,
	            "prospero_direct", phys);
	Check(test, info.memory_type == SceKernelMtypeC, "unexpected direct memory type");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(base + SceKernelPageSize, SceKernelPageSize),
	        "KernelMunmap(direct middle page)");
	ExpectUnmapped(test, base + SceKernelPageSize);

	constexpr uint64_t transaction_sentinel = 0x5452414e53414354ull; // "TRANSACT"
	constexpr uint64_t sparse_write         = 0x4e4f504152544941ull; // "NOPARTIA"
	constexpr uint64_t backed_prefix_mask   = 0xffffffffull;
	const auto         crossing_address     = base + SceKernelPageSize - sizeof(uint32_t);
	std::memcpy(reinterpret_cast<void*>(alias_base + SceKernelPageSize - sizeof(uint32_t)),
	            &transaction_sentinel, sizeof(transaction_sentinel));
	Check(test,
	      Libs::LibKernel::Memory::TryWriteBacking(crossing_address, &sparse_write,
	                                               sizeof(sparse_write)),
	      "TryWriteBacking should write a range crossing an unmapped span");
	uint64_t backing_after_sparse_write = 0;
	std::memcpy(&backing_after_sparse_write,
	            reinterpret_cast<const void*>(alias_base + SceKernelPageSize - sizeof(uint32_t)),
	            sizeof(backing_after_sparse_write));
	Check(test,
	      backing_after_sparse_write == ((sparse_write & backed_prefix_mask) |
	                                     (transaction_sentinel & ~backed_prefix_mask)),
	      "sparse backing writes must fill the backed prefix and skip the unmapped span");
	uint64_t rejected_read = transaction_sentinel;
	Check(test,
	      !Libs::LibKernel::Memory::TryReadBacking(crossing_address, &rejected_read,
	                                               sizeof(rejected_read)),
	      "TryReadBacking should reject a range crossing an unmapped span");
	Check(test, rejected_read == transaction_sentinel,
	      "failed backing reads must not modify a destination prefix");
	Check(test,
	      Libs::LibKernel::Memory::ClampRangeSize(base + SceKernelPageSize - 0xf30, 0x1560) ==
	          0xf30,
	      "ClampRangeSize did not stop at an unmapped span");

	info = Query(test, base + SceKernelPageSize, SceKernelVqFindNext);
	ExpectRange(test, info, base + SceKernelPageSize * 2, base + SceKernelPageSize * 4,
	            SceKernelProtCpuRw, 0, 1, 0, 1, "prospero_direct", phys + SceKernelPageSize * 2);
	Check(test, info.memory_type == SceKernelMtypeC, "unexpected right direct memory type");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize),
	        "KernelMunmap(direct left cleanup)");
	CheckOk(
	    test,
	    Libs::LibKernel::Memory::KernelMunmap(base + SceKernelPageSize * 2, SceKernelPageSize * 2),
	    "KernelMunmap(direct right cleanup)");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(alias_base, SceKernelPageSize * 4),
	        "KernelMunmap(direct alias cleanup)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReleaseDirectMemory(phys_addr, SceKernelPageSize * 4),
	        "KernelReleaseDirectMemory");

	std::printf("[host]    %-48s ok\n", test);
}

void TestDirectPartialProtectUnmapPreservesNeighbors() {
	const char* test      = "DirectPartialProtectUnmapPreservesNeighbors";
	const auto  size      = SceKernelPageSize * 3;
	int64_t     phys_addr = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), size, SceKernelPageSize,
	            SceKernelMtypeC, &phys_addr),
	        "KernelAllocateDirectMemory");

	void* address = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(&address, size, SceKernelProtCpuRw,
	                                                            0, phys_addr, SceKernelPageSize,
	                                                            "partial_protect_direct"),
	        "KernelMapNamedDirectMemory");
	const auto base = reinterpret_cast<uint64_t>(address);
	CheckOk(
	    test,
	    Libs::LibKernel::Memory::KernelMprotect(reinterpret_cast<void*>(base + SceKernelPageSize),
	                                            SceKernelPageSize, SceKernelProtCpuRead),
	    "KernelMprotect(middle)");
	Check(test,
	      Libs::LibKernel::Memory::ProtectGuestHostMemory(base, size,
	                                                      Common::VirtualMemory::Mode::Read),
	      "owner could not protect fragmented backing views");
	Check(test,
	      Libs::LibKernel::Memory::ProtectGuestHostMemory(base, size,
	                                                      Common::VirtualMemory::Mode::ReadWrite),
	      "owner could not restore fragmented backing views");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(base + SceKernelPageSize, SceKernelPageSize),
	        "KernelMunmap(middle)");

	// Access the neighbors without changing their host permissions first.
	auto* left  = reinterpret_cast<volatile uint64_t*>(base);
	auto* right = reinterpret_cast<volatile uint64_t*>(base + SceKernelPageSize * 2);
	*left       = 0x4c45465450524f54ull; // "LEFTPROT"
	*right      = 0x5247485450524f54ull; // "RGHTPROT"
	Check(test, *left == 0x4c45465450524f54ull, "partial unmap changed the left neighbor access");
	Check(test, *right == 0x5247485450524f54ull, "partial unmap changed the right neighbor access");

	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(phys_addr, size),
	        "KernelReleaseDirectMemory");
	ExpectUnmapped(test, base);
	ExpectUnmapped(test, base + SceKernelPageSize * 2);

	std::printf("[host]    %-48s ok\n", test);
}

void TestPartialUnmapPreservesHostPermissions() {
	const char* test = "PartialUnmapPreservesHostPermissions";
	const auto base = MapNamedFlexible(test, SceKernelPageSize * 3, SceKernelProtCpuRw,
	                                   "unmap_host_permissions");
	using Common::VirtualMemory::Mode;
	Check(test, Libs::LibKernel::Memory::ProtectGuestHostMemory(base, SceKernelPageSize, Mode::Read),
	      "could not protect the left survivor from writes");
	Check(test,
	      Libs::LibKernel::Memory::ProtectGuestHostMemory(base + SceKernelPageSize * 2,
	                                                      SceKernelPageSize, Mode::NoAccess),
	      "could not protect the right survivor from reads");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(base + SceKernelPageSize, SceKernelPageSize),
	        "KernelMunmap(middle)");

	ExpectHostReadOnly(test, base);
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	MEMORY_BASIC_INFORMATION right {};
	Check(test,
	      VirtualQuery(reinterpret_cast<void*>(base + SceKernelPageSize * 2), &right,
	                   sizeof(right)) != 0 &&
	          right.Protect == PAGE_NOACCESS,
	      "partial unmap removed the right survivor's read protection");
#else
	// Probe actual host access without taking a signal or changing the page protections.
	uint64_t value = 0;
	iovec local {&value, sizeof(value)};
	iovec left {reinterpret_cast<void*>(base), sizeof(value)};
	iovec right {reinterpret_cast<void*>(base + SceKernelPageSize * 2), sizeof(value)};
	Check(test, process_vm_readv(getpid(), &local, 1, &left, 1, 0) == sizeof(value),
	      "partial unmap removed read access to the left survivor");
	Check(test, process_vm_readv(getpid(), &local, 1, &right, 1, 0) == -1,
	      "partial unmap removed the right survivor's read protection");
#endif

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize),
	        "KernelMunmap(left cleanup)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(base + SceKernelPageSize * 2, SceKernelPageSize),
	        "KernelMunmap(right cleanup)");
	std::printf("[host]    %-48s ok\n", test);
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
void TestWindowsBackingViewPermissions() {
	const char* test = "WindowsBackingViewPermissions";
	Check(test, Libs::LibKernel::Memory::TestWindowsBackingViewModes(),
	      "backing view permissions differ from the requested mode");
	std::printf("[host]    %-48s ok\n", test);
}
#endif

void TestDirectMappingNamesTypesAndValidation() {
	using namespace Libs::LibKernel::Memory;
	const char* test = "DirectMappingNamesTypesAndValidation";
	constexpr auto page = SceKernelPageSize;
	int64_t physical = -1;
	CheckOk(test, KernelAllocateDirectMemory(0, KernelGetDirectMemorySize(), page * 2, page,
	                                         SceKernelMtypeC, &physical),
	        "KernelAllocateDirectMemory");
	void* named = nullptr;
	const std::string long_name(KERNEL_MAXIMUM_NAME_LENGTH, 'x');
	Check(test,
	      KernelMapNamedDirectMemory(nullptr, 0, SceKernelProtCpuExec, 0, -1, 0, long_name.c_str()) ==
	          Libs::LibKernel::KERNEL_ERROR_ENAMETOOLONG,
	      "named-map validation no longer checks the name first");
	Check(test, KernelMapNamedDirectMemory(&named, page, SceKernelProtCpuRw, 0, physical, page,
	                                       nullptr) == Libs::LibKernel::KERNEL_ERROR_EFAULT && !named,
	      "null-name failure changed the output");
	CheckOk(test, KernelReserveVirtualRange(&named, page * 2, 0, page), "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(named);
	const auto name = long_name.substr(1);
	CheckOk(test, KernelMapNamedDirectMemory(&named, page, SceKernelProtCpuRw, SceKernelMapFixed,
	                                         physical, page, name.c_str()),
	        "KernelMapNamedDirectMemory");
	void* second = reinterpret_cast<void*>(base + page);
	CheckOk(test, KernelMapNamedDirectMemory(&second, page, SceKernelProtCpuRw, SceKernelMapFixed,
	                                         physical + page, page, "second"),
	        "KernelMapNamedDirectMemory(adjacent)");
	ExpectRange(test, Query(test, base), base, base + page, SceKernelProtCpuRw,
	            0, 1, 0, 1, name.c_str(), physical);
	ExpectRange(test, Query(test, base + page), base + page, base + page * 2, SceKernelProtCpuRw,
	            0, 1, 0, 1, "second", physical + page);
	void* typed = nullptr;
	constexpr int type = 2;
	CheckOk(test, KernelMapDirectMemory2(&typed, page, type, SceKernelProtCpuRw, 0, physical, page),
	        "KernelMapDirectMemory2");
	Check(test, Query(test, reinterpret_cast<uint64_t>(typed)).memory_type == type &&
	                Query(test, base).memory_type == SceKernelMtypeC,
	      "typed alias changed another mapping's type");
	*static_cast<volatile uint64_t*>(typed) = 0x12345678;
	Check(test, *static_cast<volatile uint64_t*>(named) == 0x12345678,
	      "typed mapping stopped aliasing its backing");
	void* unchanged_type = nullptr;
	CheckOk(test, KernelMapDirectMemory2(&unchanged_type, page, -1, SceKernelProtCpuRw, 0,
	                                     physical, page),
	        "KernelMapDirectMemory2(unchanged type)");
	Check(test, Query(test, reinterpret_cast<uint64_t>(unchanged_type)).memory_type == SceKernelMtypeC,
	      "type -1 did not preserve the allocation's memory type");
	void* plain = nullptr;
	CheckOk(test, KernelMapDirectMemory(&plain, page, SceKernelProtCpuRw, 0, physical, page),
	        "KernelMapDirectMemory");
	const auto plain_info = Query(test, reinterpret_cast<uint64_t>(plain));
	Check(test, plain_info.memory_type == SceKernelMtypeC && plain_info.name[0] == '\0',
	      "plain mapping inherited another alias's type or name");
	CheckOk(test, KernelReleaseDirectMemory(physical, page * 2), "KernelReleaseDirectMemory");
	ExpectUnmapped(test, base);
	ExpectUnmapped(test, reinterpret_cast<uint64_t>(typed));
	ExpectUnmapped(test, reinterpret_cast<uint64_t>(plain));
	ExpectUnmapped(test, reinterpret_cast<uint64_t>(unchanged_type));
	std::printf("[host]    %-48s ok\n", test);
}

void TestBatchMappingOperationsAndPartialFailure() {
	using namespace Libs::LibKernel::Memory;
	const char* test = "BatchMappingOperationsAndPartialFailure";
	constexpr auto page = SceKernelPageSize;
	int64_t physical = -1;
	CheckOk(test, KernelAllocateDirectMemory(0, KernelGetDirectMemorySize(), page, page,
	                                         SceKernelMtypeC, &physical),
	        "KernelAllocateDirectMemory");
	void* reservation = nullptr;
	CheckOk(test, KernelReserveVirtualRange(&reservation, page * 2, 0, page), "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(reservation);
	void* flexible = reinterpret_cast<void*>(base + page);
	std::array<KernelBatchMapEntry, 4> entries {{
	    {reservation, static_cast<uint64_t>(physical), page, SceKernelProtCpuRw, 0, 0, 0},
	    {flexible, 0, page, SceKernelProtCpuRw, 0, 0, 3},
	    {reservation, 0, page, SceKernelProtCpuRead, 0, 0, 2},
	    {flexible, 0, page, SceKernelProtCpuRead, 2, 0, 4},
	}};
	int processed = -1;
	CheckOk(test, KernelBatchMap(entries.data(), entries.size(), &processed), "KernelBatchMap");
	Check(test, processed == entries.size(), "batch did not process every operation");
	ExpectRange(test, Query(test, base), base, base + page, SceKernelProtCpuRead,
	            0, 1, 0, 1, "anon", physical);
	ExpectRange(test, Query(test, base + page), base + page, base + page * 2, SceKernelProtCpuRead,
	            1, 0, 0, 1, "anon");
	std::array<KernelBatchMapEntry, 3> partial {{
	    {reservation, 0, page, 0, 0, 0, 1},
	    {nullptr, static_cast<uint64_t>(physical), page, SceKernelProtCpuRw, 0, 0, 0},
	    {flexible, 0, page, 0, 0, 0, 1},
	}};
	Check(test, KernelBatchMap(partial.data(), partial.size(), &processed) ==
	                Libs::LibKernel::KERNEL_ERROR_EINVAL && processed == 1,
	      "failed fixed mapping did not preserve the completed prefix count");
	ExpectUnmapped(test, base);
	Check(test, Query(test, base + page).is_flexible == 1, "batch processed an entry after failure");
	CheckOk(test, KernelBatchMap2(&partial.back(), 1, &processed, 0), "KernelBatchMap2(unmap)");
	Check(test, processed == 1, "batch unmap count is wrong");
	ExpectUnmapped(test, base + page);
	CheckOk(test, KernelReleaseDirectMemory(physical, page), "KernelReleaseDirectMemory");
	std::printf("[host]    %-48s ok\n", test);
}

void TestDirectMapValidationBeforeOwnerMutation() {
	const char* test    = "DirectMapValidationBeforeOwnerMutation";
	int64_t     invalid = -1;
	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	                0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), SceKernelPageSize + 1,
	                SceKernelPageSize, SceKernelMtypeC, &invalid),
	            "KernelAllocateDirectMemory(unaligned size)");
	Check(test, invalid == -1, "invalid direct allocation changed the output address");
	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	                0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), SceKernelPageSize,
	                0x1000, SceKernelMtypeC, &invalid),
	            "KernelAllocateDirectMemory(sub-page alignment)");
	Check(test, invalid == -1, "invalid alignment changed the output address");

	int64_t phys_addr = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), SceKernelPageSize * 2,
	            SceKernelPageSize, SceKernelMtypeC, &phys_addr),
	        "KernelAllocateDirectMemory");

	auto expect_invalid = [&](size_t len, int prot, int flags, int64_t phys, size_t alignment,
	                          const char* action) {
		void* address = nullptr;
		CheckFailed(test,
		            Libs::LibKernel::Memory::KernelMapDirectMemory(&address, len, prot, flags, phys,
		                                                           alignment),
		            action);
		Check(test, address == nullptr, "invalid direct map changed the output address");
	};
	expect_invalid(SceKernelPageSize + 1, SceKernelProtCpuRw, 0, phys_addr, SceKernelPageSize,
	               "KernelMapDirectMemory(unaligned size)");
	expect_invalid(SceKernelPageSize, SceKernelProtCpuRw, 0, phys_addr + 1, SceKernelPageSize,
	               "KernelMapDirectMemory(unaligned physical address)");
	expect_invalid(SceKernelPageSize, SceKernelProtCpuExec, 0, phys_addr, SceKernelPageSize,
	               "KernelMapDirectMemory(executable)");

	void* aligned = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapDirectMemory(
	            &aligned, SceKernelPageSize, SceKernelProtCpuRw, 0, phys_addr, 0xc000),
	        "KernelMapDirectMemory(16K-multiple alignment)");
	Check(test, reinterpret_cast<uint64_t>(aligned) % 0xc000 == 0,
	      "non-power-of-two 16K alignment was not honored");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(aligned),
	                                              SceKernelPageSize),
	        "KernelMunmap(16K-multiple alignment)");

	void* ignored_flag = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapDirectMemory(&ignored_flag, SceKernelPageSize,
	                                                       SceKernelProtCpuRw, 0x08, phys_addr,
	                                                       SceKernelPageSize),
	        "KernelMapDirectMemory(ignored flag)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(ignored_flag),
	                                              SceKernelPageSize),
	        "KernelMunmap(ignored flag)");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReleaseDirectMemory(phys_addr, SceKernelPageSize * 2),
	        "KernelReleaseDirectMemory");
	std::printf("[host]    %-48s ok\n", test);
}

void TestDirectReleaseContracts() {
	const char* test = "DirectReleaseContracts";
	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(0, 0),
	        "KernelReleaseDirectMemory(zero length)");
	CheckOk(test, Libs::LibKernel::Memory::KernelCheckedReleaseDirectMemory(0, 0),
	        "KernelCheckedReleaseDirectMemory(zero length)");
	CheckFailed(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(1, SceKernelPageSize),
	            "KernelReleaseDirectMemory(unaligned start)");
	CheckFailed(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(0, SceKernelPageSize + 1),
	            "KernelReleaseDirectMemory(unaligned size)");

	const auto free_offset = static_cast<int64_t>(
	    Libs::LibKernel::Memory::KernelGetDirectMemorySize() - SceKernelPageSize);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReleaseDirectMemory(free_offset, SceKernelPageSize),
	        "KernelReleaseDirectMemory(unallocated range)");
	Check(test,
	      Libs::LibKernel::Memory::KernelCheckedReleaseDirectMemory(
	          free_offset, SceKernelPageSize) == Libs::LibKernel::KERNEL_ERROR_ENOENT,
	      "checked release did not report an unallocated range");

	std::printf("[host]    %-48s ok\n", test);
}

void TestReleasedReserveCanBeReused() {
	const char* test = "ReleasedReserveCanBeReused";
	void*       addr = nullptr;

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(&addr, SceKernelPageSize, 0,
	                                                           SceKernelPageSize),
	        "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(addr);
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize), "KernelMunmap");

	void* reused = reinterpret_cast<void*>(base);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(
	            &reused, SceKernelPageSize, SceKernelMapFixed | SceKernelMapNoOverwrite,
	            SceKernelPageSize),
	        "KernelReserveVirtualRange(reuse)");
	Check(test, reinterpret_cast<uint64_t>(reused) == base,
	      "released host reservation was not reusable at the same address");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize),
	        "KernelMunmap(reuse cleanup)");

	std::printf("[host]    %-48s ok\n", test);
}

void TestMunmapAcrossAdjacentFlexibleMappings() {
	const char* test     = "MunmapAcrossAdjacentFlexibleMappings";
	const auto  baseline = AvailableFlexibleMemory(test);
	void*       reserve  = nullptr;

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(&reserve, SceKernelPageSize * 2, 0,
	                                                           SceKernelPageSize),
	        "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(reserve);

	void* left  = reinterpret_cast<void*>(base);
	void* right = reinterpret_cast<void*>(base + SceKernelPageSize);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &left, SceKernelPageSize, SceKernelProtCpuRw, SceKernelMapFixed, "adjacent_left"),
	        "KernelMapNamedFlexibleMemory(left)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &right, SceKernelPageSize, SceKernelProtCpuRw, SceKernelMapFixed, "adjacent_right"),
	        "KernelMapNamedFlexibleMemory(right)");

	Check(test,
	      Libs::LibKernel::Memory::ClampRangeSize(base + SceKernelPageSize - 0x100, 0x200) == 0x200,
	      "ClampRangeSize did not cross adjacent committed mappings");
	Check(test,
	      Libs::LibKernel::Memory::ProtectGuestHostMemory(base, SceKernelPageSize * 2,
	                                                      Common::VirtualMemory::Mode::Read),
	      "owner could not protect adjacent backing mappings");
	Check(test,
	      Libs::LibKernel::Memory::ProtectGuestHostMemory(base, SceKernelPageSize * 2,
	                                                      Common::VirtualMemory::Mode::ReadWrite),
	      "owner could not restore adjacent backing mappings");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize * 2),
	        "KernelMunmap(adjacent mappings)");
	Check(test, AvailableFlexibleMemory(test) == baseline,
	      "multi-range unmap leaked flexible-memory budget");
	ExpectUnmapped(test, base);
	ExpectUnmapped(test, base + SceKernelPageSize);

	std::printf("[host]    %-48s ok\n", test);
}

// KYTY_CLAMP_RANGE_BITMAP: ClampRangeSize answers from the committed-page bitmap, which follows
// every map, unmap and replacement (the answers equal the locked lookup's).
void TestClampRangeBitmapFollowsMappings() {
	const char* test = "ClampRangeBitmapFollowsMappings";
	Libs::LibKernel::Memory::TestSetClampRangeBitmap(true);
	void* reserve = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(&reserve, SceKernelPageSize * 3, 0,
	                                                           SceKernelPageSize),
	        "KernelReserveVirtualRange");
	const auto base  = reinterpret_cast<uint64_t>(reserve);
	void*      left  = reinterpret_cast<void*>(base);
	void*      right = reinterpret_cast<void*>(base + SceKernelPageSize);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &left, SceKernelPageSize, SceKernelProtCpuRw, SceKernelMapFixed, "bitmap_left"),
	        "KernelMapNamedFlexibleMemory(left)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &right, SceKernelPageSize, SceKernelProtCpuRw, SceKernelMapFixed, "bitmap_right"),
	        "KernelMapNamedFlexibleMemory(right)");
	using Libs::LibKernel::Memory::ClampRangeSize;
	using Libs::LibKernel::Memory::ClampRangeSizeQuiet;
	const auto crossing = base + SceKernelPageSize - 0x100;

	Check(test, ClampRangeSize(crossing, 0x200) == 0x200,
	      "a range across two adjacent committed mappings was clamped");
	Check(test, ClampRangeSize(base + 0x10, 0x20) == 0x20, "a range inside a mapping was clamped");
	Check(test, ClampRangeSize(base + SceKernelPageSize, SceKernelPageSize * 2) == SceKernelPageSize,
	      "a range into a reserved page was not clamped at the committed run's end");
	Check(test, ClampRangeSizeQuiet(base + SceKernelPageSize * 2, 0x10) == 0,
	      "a reserved page counted as committed");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base + SceKernelPageSize, SceKernelPageSize),
	        "KernelMunmap(right)");
	Check(test, ClampRangeSize(crossing, 0x200) == 0x100, "a lookup after an unmap used the old run");
	Check(test, ClampRangeSizeQuiet(base + SceKernelPageSize, 0x10) == 0,
	      "an unmapped page counted as committed");
	right = reinterpret_cast<void*>(base + SceKernelPageSize);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &right, SceKernelPageSize, SceKernelProtCpuRw, SceKernelMapFixed, "bitmap_right"),
	        "KernelMapNamedFlexibleMemory(right again)");
	Check(test, ClampRangeSize(crossing, 0x200) == 0x200, "a lookup after a map used the old run");
	// MAP_FIXED over a committed page keeps it committed.
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &right, SceKernelPageSize, SceKernelProtCpuRw, SceKernelMapFixed, "bitmap_right"),
	        "KernelMapNamedFlexibleMemory(right replaced)");
	Check(test, ClampRangeSize(crossing, 0x200) == 0x200, "a replaced mapping lost its pages");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMprotect(reinterpret_cast<void*>(base), SceKernelPageSize,
	                                                SceKernelProtCpuRead),
	        "KernelMprotect(left)");
	Check(test, ClampRangeSize(crossing, 0x200) == 0x200, "a protection change altered the run");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize * 2), "KernelMunmap(both)");
	Check(test, ClampRangeSizeQuiet(base, 0x10) == 0 && ClampRangeSizeQuiet(crossing, 0x200) == 0,
	      "pages unmapped together still counted as committed");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(base + SceKernelPageSize * 2, SceKernelPageSize),
	        "KernelMunmap(reserved page)");
	Libs::LibKernel::Memory::TestSetClampRangeBitmap(false);
	std::printf("[host]    %-48s ok\n", test);
}

// KYTY_CLAMP_RANGE_MEMO: ClampRangeSize answers repeated lookups from the calling thread's cache
// of committed runs, and every change of the ranges (unmap, map, protection) retires it: the
// answers always equal the locked lookup's (verify mode counts no mismatch).
void TestClampRangeMemoFollowsMappings() {
	const char* test    = "ClampRangeMemoFollowsMappings";
	const auto* setting = std::getenv("KYTY_CLAMP_RANGE_MEMO");
	const bool  memo    = setting == nullptr || std::strcmp(setting, "0") != 0;
	void*       reserve = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(&reserve, SceKernelPageSize * 3, 0,
	                                                           SceKernelPageSize),
	        "KernelReserveVirtualRange");
	const auto base  = reinterpret_cast<uint64_t>(reserve);
	void*      left  = reinterpret_cast<void*>(base);
	void*      right = reinterpret_cast<void*>(base + SceKernelPageSize);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &left, SceKernelPageSize, SceKernelProtCpuRw, SceKernelMapFixed, "clamp_left"),
	        "KernelMapNamedFlexibleMemory(left)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &right, SceKernelPageSize, SceKernelProtCpuRw, SceKernelMapFixed, "clamp_right"),
	        "KernelMapNamedFlexibleMemory(right)");
	using Libs::LibKernel::Memory::ClampRangeSize;
	const auto totals = [] { return Libs::LibKernel::Memory::TestClampRangeMemoTotals(); };
	const auto crossing = base + SceKernelPageSize - 0x100;

	Check(test, ClampRangeSize(crossing, 0x200) == 0x200,
	      "a range across two adjacent committed mappings was clamped");
	const auto first = totals();
	Check(test,
	      ClampRangeSize(crossing, 0x200) == 0x200 && ClampRangeSize(base + 0x10, 0x20) == 0x20,
	      "a repeated lookup changed its answer");
	Check(test, !memo || totals().hits == first.hits + 2,
	      "repeated lookups in an unchanged run were not answered from the cache");
	// The third page is only reserved: the run ends at base + 2 pages.
	Check(test, ClampRangeSize(base + SceKernelPageSize, SceKernelPageSize * 2) == SceKernelPageSize,
	      "a range into a reserved page was not clamped at the committed run's end");

	// Unmapping the right page ends the run there.
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base + SceKernelPageSize, SceKernelPageSize),
	        "KernelMunmap(right)");
	Check(test, ClampRangeSize(crossing, 0x200) == 0x100,
	      "a lookup after an unmap used the run from before it");
	// Mapping it again joins the run.
	right = reinterpret_cast<void*>(base + SceKernelPageSize);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &right, SceKernelPageSize, SceKernelProtCpuRw, SceKernelMapFixed, "clamp_right"),
	        "KernelMapNamedFlexibleMemory(right again)");
	Check(test, ClampRangeSize(crossing, 0x200) == 0x200,
	      "a lookup after a map used the run from before it");
	// A protection change keeps the pages committed.
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMprotect(reinterpret_cast<void*>(base), SceKernelPageSize,
	                                                SceKernelProtCpuRead),
	        "KernelMprotect(left)");
	Check(test, ClampRangeSize(crossing, 0x200) == 0x200,
	      "a protection change altered the committed run");
	Check(test, totals().verify_mismatches == 0,
	      "the verify mode found a cached answer that differs from the locked lookup");

	// ClampRangeSize exits on an address outside every committed range, so the last lookup maps
	// the left page alone again: the run is that page, not the two pages from before the unmap.
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize * 2),
	        "KernelMunmap(both)");
	left = reinterpret_cast<void*>(base);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &left, SceKernelPageSize, SceKernelProtCpuRw, SceKernelMapFixed, "clamp_left"),
	        "KernelMapNamedFlexibleMemory(left again)");
	Check(test, ClampRangeSize(crossing, 0x200) == 0x100,
	      "a lookup after unmapping both pages used the run from before it");
	Check(test, totals().verify_mismatches == 0,
	      "the verify mode found a cached answer that differs from the locked lookup");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize),
	        "KernelMunmap(left)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(base + SceKernelPageSize * 2, SceKernelPageSize),
	        "KernelMunmap(reserved page)");
	std::printf("[host]    %-48s ok (memo %s)\n", test, memo ? "on" : "off");
}

void TestNonzeroDirectOffsetAliasesSharedBacking() {
	const char* test = "NonzeroDirectOffsetAliasesSharedBacking";

	int64_t first  = 0;
	int64_t second = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), SceKernelPageSize,
	            SceKernelPageSize, SceKernelMtypeC, &first),
	        "KernelAllocateDirectMemory(first)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), SceKernelPageSize,
	            SceKernelPageSize, SceKernelMtypeC, &second),
	        "KernelAllocateDirectMemory(second)");
	Check(test, second == first + static_cast<int64_t>(SceKernelPageSize),
	      "second allocation should use a nonzero 16 KiB offset");

	void* first_alias  = nullptr;
	void* second_alias = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
	            &first_alias, SceKernelPageSize, SceKernelProtCpuRw, 0, second, SceKernelPageSize,
	            "prospero_nonzero_a"),
	        "KernelMapNamedDirectMemory(first alias)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
	            &second_alias, SceKernelPageSize, SceKernelProtCpuRw, 0, second, SceKernelPageSize,
	            "prospero_nonzero_b"),
	        "KernelMapNamedDirectMemory(second alias)");

	*reinterpret_cast<uint64_t*>(first_alias) = 0x4b59545931364b42ull; // "KYTY16KB"
	Check(test, *reinterpret_cast<const uint64_t*>(second_alias) == 0x4b59545931364b42ull,
	      "nonzero-offset mappings must share backing storage");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(first_alias),
	                                              SceKernelPageSize),
	        "KernelMunmap(first alias)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(second_alias),
	                                              SceKernelPageSize),
	        "KernelMunmap(second alias)");
	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(second, SceKernelPageSize),
	        "KernelReleaseDirectMemory(second)");
	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(first, SceKernelPageSize),
	        "KernelReleaseDirectMemory(first)");

	std::printf("[host]    %-48s ok\n", test);
}

void TestDirectMapAcrossContiguousAllocations() {
	const char* test   = "DirectMapAcrossContiguousAllocations";
	const auto  end    = Libs::LibKernel::Memory::KernelGetDirectMemorySize();
	int64_t     first  = 0;
	int64_t     second = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, end, SceKernelPageSize, SceKernelPageSize, SceKernelMtypeC, &first),
	        "KernelAllocateDirectMemory(first)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, end, SceKernelPageSize, SceKernelPageSize, SceKernelMtypeC, &second),
	        "KernelAllocateDirectMemory(second)");
	Check(test, second == first + static_cast<int64_t>(SceKernelPageSize),
	      "test allocations are not physically contiguous");

	void* mapping = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
	            &mapping, SceKernelPageSize * 2, SceKernelProtCpuRw, 0, first, SceKernelPageSize,
	            "contiguous_allocations"),
	        "KernelMapNamedDirectMemory");
	auto* words = reinterpret_cast<uint64_t*>(mapping);
	words[0]    = 0x434f4e5449474c46ull; // "CONTIGLF"
	*reinterpret_cast<uint64_t*>(reinterpret_cast<uint64_t>(mapping) + SceKernelPageSize) =
	    0x434f4e5449475254ull; // "CONTIGRT"

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelCheckedReleaseDirectMemory(first, SceKernelPageSize * 2),
	        "KernelCheckedReleaseDirectMemory(contiguous span)");
	ExpectUnmapped(test, reinterpret_cast<uint64_t>(mapping));

	int64_t reclaimed = -1;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, end, SceKernelPageSize * 2, SceKernelPageSize, SceKernelMtypeC, &reclaimed),
	        "KernelAllocateDirectMemory(reclaimed)");
	Check(test, reclaimed == first, "released contiguous span was not coalesced");
	CheckOk(
	    test,
	    Libs::LibKernel::Memory::KernelCheckedReleaseDirectMemory(reclaimed, SceKernelPageSize * 2),
	    "KernelCheckedReleaseDirectMemory(reclaimed)");

	std::printf("[host]    %-48s ok\n", test);
}

void TestDirectPhysicalFreeRangeReuseAndCoalescing() {
	const char* test = "DirectPhysicalFreeRangeReuseAndCoalescing";
	const auto  end  = Libs::LibKernel::Memory::KernelGetDirectMemorySize();

	int64_t first = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, end, SceKernelPageSize * 3, SceKernelPageSize, SceKernelMtypeC, &first),
	        "KernelAllocateDirectMemory(first)");
	const auto middle = first + static_cast<int64_t>(SceKernelPageSize);
	const auto last   = middle + static_cast<int64_t>(SceKernelPageSize);

	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(middle, SceKernelPageSize),
	        "KernelReleaseDirectMemory(middle split)");
	int64_t reused = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, end, SceKernelPageSize, SceKernelPageSize, SceKernelMtypeC, &reused),
	        "KernelAllocateDirectMemory(reused)");
	Check(test, reused == middle, "released physical gap was not reused");

	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(first, SceKernelPageSize),
	        "KernelReleaseDirectMemory(left split)");
	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(reused, SceKernelPageSize),
	        "KernelReleaseDirectMemory(reused)");
	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(last, SceKernelPageSize),
	        "KernelReleaseDirectMemory(right split)");

	int64_t coalesced = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, end, SceKernelPageSize * 3, SceKernelPageSize, SceKernelMtypeC, &coalesced),
	        "KernelAllocateDirectMemory(coalesced)");
	Check(test, coalesced == first, "adjacent released physical ranges were not coalesced");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReleaseDirectMemory(coalesced, SceKernelPageSize * 3),
	        "KernelReleaseDirectMemory(coalesced)");

	std::printf("[host]    %-48s ok\n", test);
}

void TestDirectAlignmentStaysWithinSearchRange() {
	const char*        test         = "DirectAlignmentStaysWithinSearchRange";
	constexpr int64_t  search_start = SceKernelPageSize * 2;
	constexpr uint64_t alignment    = SceKernelPageSize * 3;
	const auto         search_end   = Libs::LibKernel::Memory::KernelGetDirectMemorySize();

	int64_t phys_addr = -1;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(search_start, search_end,
	                                                            SceKernelPageSize, alignment,
	                                                            SceKernelMtypeC, &phys_addr),
	        "KernelAllocateDirectMemory(non-power-of-two alignment)");
	Check(test, phys_addr >= search_start, "aligned allocation escaped below search_start");
	Check(test, static_cast<uint64_t>(phys_addr) % alignment == 0,
	      "allocation did not honor the requested alignment");
	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(phys_addr, SceKernelPageSize),
	        "KernelReleaseDirectMemory");

	constexpr size_t out_of_range_alignment = UINT64_MAX - (SceKernelPageSize - 1);
	phys_addr                               = -1;
	const int result                        = Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	    search_start, search_end, SceKernelPageSize, out_of_range_alignment, SceKernelMtypeC,
	    &phys_addr);
	CheckFailed(test, result, "KernelAllocateDirectMemory(out-of-range alignment)");
	Check(test, phys_addr == -1, "failed allocation modified physAddrOut");

	std::printf("[host]    %-48s ok\n", test);
}

void TestDefaultDirectMapUsesSystemAddressRange() {
	const char* test = "DefaultDirectMapUsesSystemAddressRange";

	int64_t phys_addr = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), SceKernelPageSize,
	            SceKernelPageSize, SceKernelMtypeC, &phys_addr),
	        "KernelAllocateDirectMemory");

	void* address = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(&address, SceKernelPageSize,
	                                                            SceKernelProtCpuRw, 0, phys_addr,
	                                                            SceKernelPageSize, "system_direct"),
	        "KernelMapNamedDirectMemory");
	Check(test, address != nullptr, "direct mapping returned null");
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	constexpr uint64_t SystemManagedMin = 0x0000040000ull;
	constexpr uint64_t SystemManagedMax = 0x07fffeffffull;
	const auto         mapped           = reinterpret_cast<uint64_t>(address);
	Check(test, mapped >= SystemManagedMin && mapped + SceKernelPageSize - 1 <= SystemManagedMax,
	      "default direct mapping fell outside the system-managed host range");
#endif

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(address),
	                                              SceKernelPageSize),
	        "KernelMunmap");
	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(phys_addr, SceKernelPageSize),
	        "KernelReleaseDirectMemory");

	std::printf("[host]    %-48s ok\n", test);
}

void TestLargeDirectMapAliasesAcrossChunks() {
	const char*        test     = "LargeDirectMapAliasesAcrossChunks";
	constexpr uint64_t size     = 0x400000;
	constexpr uint64_t boundary = 0x200000;

	int64_t phys_addr = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), size, 0x10000,
	            SceKernelMtypeC, &phys_addr),
	        "KernelAllocateDirectMemory");

	void* first_alias  = nullptr;
	void* second_alias = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
	            &first_alias, size, SceKernelProtCpuRw, 0, phys_addr, 0x10000, "large_direct_a"),
	        "KernelMapNamedDirectMemory(first alias)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
	            &second_alias, size, SceKernelProtCpuRw, 0, phys_addr, 0x10000, "large_direct_b"),
	        "KernelMapNamedDirectMemory(second alias)");

	auto* first                                        = static_cast<uint8_t*>(first_alias);
	auto* second                                       = static_cast<uint8_t*>(second_alias);
	*reinterpret_cast<uint64_t*>(first)                = 0x1111222233334444ull;
	*reinterpret_cast<uint64_t*>(first + boundary - 8) = 0x5555666677778888ull;
	*reinterpret_cast<uint64_t*>(first + boundary)     = 0x9999aaaabbbbccccull;
	*reinterpret_cast<uint64_t*>(first + size - 8)     = 0xddddeeeeffff0001ull;
	Check(test,
	      *reinterpret_cast<const uint64_t*>(second) == 0x1111222233334444ull &&
	          *reinterpret_cast<const uint64_t*>(second + boundary - 8) == 0x5555666677778888ull &&
	          *reinterpret_cast<const uint64_t*>(second + boundary) == 0x9999aaaabbbbccccull &&
	          *reinterpret_cast<const uint64_t*>(second + size - 8) == 0xddddeeeeffff0001ull,
	      "large direct aliases diverged at a mapping chunk boundary");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(first_alias), size),
	        "KernelMunmap(first alias)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(second_alias), size),
	        "KernelMunmap(second alias)");
	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(phys_addr, size),
	        "KernelReleaseDirectMemory");

	std::printf("[host]    %-48s ok\n", test);
}

void TestHintlessDirectMapUsesCanonicalGuestBase() {
	// Mirrors the allocation Sony's libc.prx makes for its internal heap: 4 MiB of
	// direct memory, 2 MiB aligned, mapped with no address hint. The PS5 kernel never
	// places hint-less user mappings below 0x200000000 and guest code relies on that
	// (libc fails its mspace setup for a lower heap address, and the first malloc then
	// dereferences a null mspace). Writes through the mapping must also stick.
	const char* test = "HintlessDirectMapUsesCanonicalGuestBase";

	constexpr uint64_t Len   = 0x400000;
	constexpr uint64_t Align = 0x200000;

	int64_t phys_addr = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(0, 0x260000000ull, Len, Align, 12,
	                                                            &phys_addr),
	        "KernelAllocateDirectMemory");

	void* address = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(&address, Len, SceKernelProtCpuRw,
	                                                            0, phys_addr, Align, "libc_heap"),
	        "KernelMapNamedDirectMemory");
	const auto base = reinterpret_cast<uint64_t>(address);
	{
		char message[128] = {};
		std::snprintf(message, sizeof(message),
		              "hint-less direct map landed below the PS5 base: 0x%016" PRIx64, base);
		Check(test, base >= 0x200000000ull, message);
	}

	auto* header = reinterpret_cast<uint64_t*>(base);
	header[0]    = 0x4d53504143453030ull; // "MSPACE00"
	header[7]    = 0x58585858ull;         // magic at +0x38, like the libc mspace
	*reinterpret_cast<uint64_t*>(base + Len - 8) = 0x454e444d41524bull;

	Check(test, header[0] == 0x4d53504143453030ull, "immediate readback of header[0] failed");
	Check(test, header[7] == 0x58585858ull, "immediate readback of header[7] failed");
	Check(test, *reinterpret_cast<const uint64_t*>(base + Len - 8) == 0x454e444d41524bull,
	      "immediate readback of tail failed");

	uint64_t backing = 0;
	Check(test, Libs::LibKernel::Memory::TryReadBacking(base + 0x38, &backing, sizeof(backing)),
	      "TryReadBacking(header+0x38)");
	Check(test, backing == 0x58585858ull, "backing store does not see the guest write at +0x38");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, Len), "KernelMunmap");
	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(phys_addr, Len),
	        "KernelReleaseDirectMemory");

	std::printf("[host]    %-48s ok\n", test);
}

void TestDirectMemoryContentPersistsAcrossRemap() {
	const char* test = "DirectMemoryContentPersistsAcrossRemap";

	constexpr uint64_t MapSize = SceKernelPageSize * 4;

	int64_t phys_addr = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            SceKernelDirectMemoryStart, Libs::LibKernel::Memory::KernelGetDirectMemorySize(),
	            MapSize, SceKernelPageSize, SceKernelMtypeC, &phys_addr),
	        "KernelAllocateDirectMemory");

	// Direct memory is physical: contents must survive unmapping and remapping, including
	// a remap of a sub-range at a nonzero physical offset.
	void* address = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(&address, MapSize,
	                                                            SceKernelProtCpuRw, 0, phys_addr,
	                                                            SceKernelPageSize, "persist_a"),
	        "KernelMapNamedDirectMemory(first)");
	const auto base = reinterpret_cast<uint64_t>(address);
	for (uint64_t offset = 0; offset < MapSize; offset += sizeof(uint64_t)) {
		*reinterpret_cast<uint64_t*>(base + offset) = offset ^ 0x4b5954595045525aull; // "KYTYPERZ"
	}
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, MapSize), "KernelMunmap(first)");

	void* remap = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(&remap, MapSize,
	                                                            SceKernelProtCpuRw, 0, phys_addr,
	                                                            SceKernelPageSize, "persist_b"),
	        "KernelMapNamedDirectMemory(remap)");
	const auto remap_base = reinterpret_cast<uint64_t>(remap);
	for (uint64_t offset = 0; offset < MapSize; offset += sizeof(uint64_t)) {
		const auto expected = offset ^ 0x4b5954595045525aull;
		const auto actual   = *reinterpret_cast<const uint64_t*>(remap_base + offset);
		if (actual != expected) {
			char message[160] = {};
			std::snprintf(message, sizeof(message),
			              "content lost across remap at offset 0x%" PRIx64 ": expected 0x%016" PRIx64
			              ", read 0x%016" PRIx64,
			              offset, expected, actual);
			Fail(test, message);
		}
	}
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(remap_base, MapSize), "KernelMunmap(remap)");

	// Sub-range remap at a nonzero physical offset: page 2 of the original allocation.
	void* partial = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
	            &partial, SceKernelPageSize, SceKernelProtCpuRw, 0,
	            phys_addr + static_cast<int64_t>(SceKernelPageSize * 2), SceKernelPageSize,
	            "persist_c"),
	        "KernelMapNamedDirectMemory(partial)");
	const auto partial_base = reinterpret_cast<uint64_t>(partial);
	for (uint64_t offset = 0; offset < SceKernelPageSize; offset += sizeof(uint64_t)) {
		const auto expected = (SceKernelPageSize * 2 + offset) ^ 0x4b5954595045525aull;
		const auto actual   = *reinterpret_cast<const uint64_t*>(partial_base + offset);
		if (actual != expected) {
			char message[160] = {};
			std::snprintf(message, sizeof(message),
			              "content lost in partial remap at offset 0x%" PRIx64
			              ": expected 0x%016" PRIx64 ", read 0x%016" PRIx64,
			              offset, expected, actual);
			Fail(test, message);
		}
	}
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(partial_base, SceKernelPageSize),
	        "KernelMunmap(partial)");

	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(phys_addr, MapSize),
	        "KernelReleaseDirectMemory");

	std::printf("[host]    %-48s ok\n", test);
}

void TestDirectMapUnmapReusesHostAddress() {
	const char* test = "DirectMapUnmapReusesHostAddress";

	int64_t phys_addr = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            SceKernelDirectMemoryStart, Libs::LibKernel::Memory::KernelGetDirectMemorySize(),
	            SceKernelPageSize, SceKernelPageSize, SceKernelMtypeC, &phys_addr),
	        "KernelAllocateDirectMemory");

	uint64_t first_address = 0;
	for (int iteration = 0; iteration < 64; iteration++) {
		void* address = nullptr;
		CheckOk(test,
		        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
		            &address, SceKernelPageSize, SceKernelProtCpuRw, 0, phys_addr,
		            SceKernelPageSize, "reuse_direct"),
		        "KernelMapNamedDirectMemory");
		const auto current_address = reinterpret_cast<uint64_t>(address);
		if (iteration == 0) {
			first_address = current_address;
		} else {
			char message[160] = {};
			std::snprintf(message, sizeof(message),
			              "direct map address changed from 0x%016" PRIx64 " to 0x%016" PRIx64,
			              first_address, current_address);
			Check(test, current_address == first_address, message);
		}
		CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(current_address, SceKernelPageSize),
		        "KernelMunmap");
	}

	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(phys_addr, SceKernelPageSize),
	        "KernelReleaseDirectMemory");

	std::printf("[host]    %-48s ok\n", test);
}

// Backing reads may translate through a per-thread mapping cache. A remap of the same guest
// address to other physical memory must retire it, and an unmapped range must stay unreadable.
void TestBackingReadCacheFollowsRemap() {
	const char* test = "BackingReadCacheFollowsRemap";

	int64_t first_phys = 0;
	int64_t second_phys = 0;
	const auto direct_size = Libs::LibKernel::Memory::KernelGetDirectMemorySize();
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            SceKernelDirectMemoryStart, direct_size, SceKernelPageSize, SceKernelPageSize,
	            SceKernelMtypeC, &first_phys),
	        "KernelAllocateDirectMemory(first)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            SceKernelDirectMemoryStart, direct_size, SceKernelPageSize, SceKernelPageSize,
	            SceKernelMtypeC, &second_phys),
	        "KernelAllocateDirectMemory(second)");

	void* address = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(&address, SceKernelPageSize,
	                                                            SceKernelProtCpuRw, 0, first_phys,
	                                                            SceKernelPageSize, "cache_first"),
	        "KernelMapNamedDirectMemory(first)");
	const auto base = reinterpret_cast<uint64_t>(address);
	constexpr uint64_t first_value  = 0x4649525354424b47ull;
	constexpr uint64_t second_value = 0x5345434f4e44424bull;
	Check(test,
	      Libs::LibKernel::Memory::TryWriteBacking(base + 0x40, &first_value, sizeof(first_value)),
	      "TryWriteBacking(first)");
	for (int read = 0; read < 2; read++) {
		uint64_t value = 0;
		Check(test, Libs::LibKernel::Memory::TryReadBacking(base + 0x40, &value, sizeof(value)),
		      "TryReadBacking(first)");
		Check(test, value == first_value, "backing read did not return the first mapping");
	}
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize),
	        "KernelMunmap(first)");
	uint64_t rejected = second_value;
	Check(test, !Libs::LibKernel::Memory::TryReadBacking(base + 0x40, &rejected, sizeof(rejected)),
	      "backing read resolved an unmapped range through a cached translation");
	Check(test, rejected == second_value, "failed backing read modified its destination");

	void* remap = reinterpret_cast<void*>(base);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
	            &remap, SceKernelPageSize, SceKernelProtCpuRw, SceKernelMapFixed, second_phys,
	            SceKernelPageSize, "cache_second"),
	        "KernelMapNamedDirectMemory(second)");
	Check(test, reinterpret_cast<uint64_t>(remap) == base, "fixed remap moved");
	Check(test,
	      Libs::LibKernel::Memory::TryWriteBacking(base + 0x40, &second_value, sizeof(second_value)),
	      "TryWriteBacking(second)");
	uint64_t value = 0;
	Check(test, Libs::LibKernel::Memory::TryReadBacking(base + 0x40, &value, sizeof(value)),
	      "TryReadBacking(second)");
	Check(test, value == second_value, "backing read used a stale cached translation");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelPageSize),
	        "KernelMunmap(second)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReleaseDirectMemory(first_phys, SceKernelPageSize),
	        "KernelReleaseDirectMemory(first)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReleaseDirectMemory(second_phys, SceKernelPageSize),
	        "KernelReleaseDirectMemory(second)");

	std::printf("[host]    %-48s ok\n", test);
}

#if defined(__linux__)
void TestFixedDirectReplacementPreservesAccess() {
	using namespace Libs::LibKernel::Memory;
	using Common::VirtualMemory::Mode;
	const char* test = "FixedDirectReplacementPreservesAccess";
	constexpr uint64_t page = SceKernelPageSize;
	int64_t physical = 0;
	CheckOk(test, KernelAllocateDirectMemory(0, KernelGetDirectMemorySize(), page * 4, page,
	                                        SceKernelMtypeC, &physical),
	        "KernelAllocateDirectMemory");
	void* alias = nullptr;
	void* address = nullptr;
	CheckOk(test, KernelMapNamedDirectMemory(&alias, page * 4, SceKernelProtCpuRw, 0, physical,
	                                        page, "replacement_alias"),
	        "KernelMapNamedDirectMemory(alias)");
	CheckOk(test, KernelMapNamedDirectMemory(&address, page * 3, SceKernelProtCpuRw, 0, physical,
	                                        page, "replacement_original"),
	        "KernelMapNamedDirectMemory(original)");
	const auto base = reinterpret_cast<uint64_t>(address);
	const auto alias_base = reinterpret_cast<uint64_t>(alias);
	for (uint64_t i = 0; i < 4; ++i) {
		*reinterpret_cast<uint64_t*>(alias_base + i * page) = (i + 1) * 0x11;
	}
	const auto replace = [&](uint64_t offset, uint64_t size, int protection, const char* name) {
		void* middle = reinterpret_cast<void*>(base + page);
		const int result = KernelMapNamedDirectMemory(&middle, size, protection, SceKernelMapFixed,
		                                             physical + offset, page, name);
		if (result == OK) {
			Check(test, reinterpret_cast<uint64_t>(middle) == base + page,
			      "fixed replacement moved the destination");
		}
		return result;
	};
	static unsigned observations = 0;
	observations = 0;
	const auto observe_old_mapping = [](uintptr_t start, size_t size) {
		++observations;
		uint64_t value = 0;
		ssize_t bytes = -1;
		std::thread reader([&] {
			iovec local {&value, sizeof(value)};
			iovec remote {reinterpret_cast<void*>(start), sizeof(value)};
			bytes = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
		});
		reader.join();
		Check("FixedDirectReplacementPreservesAccess",
		      size == SceKernelPageSize && bytes == sizeof(value) && value == 0x22,
		      "fixed replacement exposed an inaccessible or changed old mapping before mmap");
	};
	Check(test, ProtectGuestHostMemory(base, page, Mode::Read) &&
	                ProtectGuestHostMemory(base + page * 2, page, Mode::NoAccess),
	      "could not protect neighboring pages");
	TestBeforeNextBackingMap(observe_old_mapping);
	CheckOk(test, replace(page, page, SceKernelProtCpuRead, "replacement_same"),
	        "KernelMapNamedDirectMemory(same backing)");
	ExpectRange(test, Query(test, base + page), base + page, base + page * 2,
	            SceKernelProtCpuRead, 0, 1, 0, 1, "replacement_same", physical + page);
	TestBeforeNextBackingMap(observe_old_mapping);
	CheckOk(test, replace(page * 3, page, SceKernelProtCpuRw, "replacement_changed"),
	        "KernelMapNamedDirectMemory(different backing)");
	Check(test, observations == 2, "pre-map observations did not execute");
	Check(test, *reinterpret_cast<uint64_t*>(base + page) == 0x44,
	      "replacement did not select the new physical offset");
	*reinterpret_cast<uint64_t*>(base + page) = 0x45;
	Check(test, *reinterpret_cast<uint64_t*>(alias_base + page * 3) == 0x45 &&
	                *reinterpret_cast<uint64_t*>(alias_base + page) == 0x22,
	      "replacement lost aliasing or changed the previous backing");
	uint64_t value = 0;
	iovec local {&value, sizeof(value)};
	iovec left {reinterpret_cast<void*>(base), sizeof(value)};
	iovec right {reinterpret_cast<void*>(base + page * 2), sizeof(value)};
	Check(test, process_vm_readv(getpid(), &local, 1, &left, 1, 0) == sizeof(value) &&
	                value == 0x11 && process_vm_writev(getpid(), &local, 1, &left, 1, 0) == -1 &&
	                process_vm_readv(getpid(), &local, 1, &right, 1, 0) == -1,
	      "middle replacement changed a neighboring page's bytes or host protection");
	Check(test, ProtectGuestHostMemory(base, page * 3, Mode::ReadWrite),
	      "could not restore neighboring permissions");
	// Upstream dcdef60bd: a failed replacement after validation exits, so the injected
	// removal and publication failures this test made are gone.
	CheckOk(test, replace(page, page * 2, SceKernelProtCpuRead, "replacement_span"),
	        "KernelMapNamedDirectMemory(multiple backing views)");
	Check(test, *reinterpret_cast<uint64_t*>(base) == 0x11 &&
	                *reinterpret_cast<uint64_t*>(base + page) == 0x22 &&
	                *reinterpret_cast<uint64_t*>(base + page * 2) == 0x33,
	      "multi-view replacement changed the prefix or chose incorrect backing offsets");
	ExpectRange(test, Query(test, base + page), base + page, base + page * 3,
	            SceKernelProtCpuRead, 0, 1, 0, 1, "replacement_span", physical + page);
	CheckOk(test, KernelMunmap(base, page * 3), "KernelMunmap(replacement)");
	CheckOk(test, KernelMunmap(alias_base, page * 4), "KernelMunmap(alias)");
	CheckOk(test, KernelReleaseDirectMemory(physical, page * 4), "KernelReleaseDirectMemory");
	std::printf("[host]    %-48s ok\n", test);
}
#endif

void TestFixedReserveReplacesPartialDirectMapping() {
	const char*        test         = "FixedReserveReplacesPartialDirectMapping";
	constexpr uint64_t page_count   = 13;
	constexpr uint64_t keep_pages   = 5;
	constexpr uint64_t total_size   = SceKernelPageSize * page_count;
	constexpr uint64_t keep_size    = SceKernelPageSize * keep_pages;
	constexpr uint64_t replace_size = total_size - keep_size;

	int64_t phys_addr = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            SceKernelDirectMemoryStart, Libs::LibKernel::Memory::KernelGetDirectMemorySize(),
	            total_size, SceKernelPageSize, SceKernelMtypeC, &phys_addr),
	        "KernelAllocateDirectMemory");
	void* alias = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
	            &alias, total_size, SceKernelProtCpuRw, 0, phys_addr, SceKernelPageSize,
	            "partial_replace_alias"),
	        "KernelMapNamedDirectMemory(alias)");
	*reinterpret_cast<uint64_t*>(reinterpret_cast<uint64_t>(alias) + keep_size) =
	    0x4b595459414c4941ull; // "KYTYALIA"

	void* reserve = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(&reserve, total_size, 0,
	                                                           SceKernelPageSize),
	        "KernelReserveVirtualRange(container)");
	const auto base = reinterpret_cast<uint64_t>(reserve);

	void* mapped = reserve;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
	            &mapped, total_size, SceKernelProtCpuRw, SceKernelMapFixed | SceKernelMapNoCoalesce,
	            phys_addr, SceKernelPageSize, "partial_replace_direct"),
	        "KernelMapNamedDirectMemory");
	Check(test, mapped == reserve, "fixed direct mapping moved");
	*reinterpret_cast<uint64_t*>(base) = 0x4b5954594b454550ull; // "KYTYKEEP"

	void* replacement = reinterpret_cast<void*>(base + keep_size);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(
	            &replacement, replace_size, SceKernelMapFixed | SceKernelMapNoCoalesce,
	            SceKernelPageSize),
	        "KernelReserveVirtualRange(partial replacement)");
	Check(test, reinterpret_cast<uint64_t>(replacement) == base + keep_size,
	      "partial fixed reservation moved");
	Check(test, *reinterpret_cast<uint64_t*>(base) == 0x4b5954594b454550ull,
	      "partial replacement damaged the neighboring direct mapping");
	ExpectRange(test, Query(test, base), base, base + keep_size, SceKernelProtCpuRw, 0, 1, 0, 1,
	            "partial_replace_direct");
	ExpectRange(test, Query(test, base + keep_size), base + keep_size, base + total_size, 0, 0, 0,
	            0, 0);

	void* remapped = replacement;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
	            &remapped, replace_size, SceKernelProtCpuRw,
	            SceKernelMapFixed | SceKernelMapNoCoalesce, phys_addr + keep_size,
	            SceKernelPageSize, "partial_replace_remap"),
	        "KernelMapNamedDirectMemory(replacement reuse)");
	Check(test, remapped == replacement, "replacement reservation was not reusable in place");
	Check(test, *reinterpret_cast<uint64_t*>(remapped) == 0x4b595459414c4941ull,
	      "replacement remap did not preserve its direct-memory backing offset");
	*reinterpret_cast<uint64_t*>(remapped) = 0x4b59545952455553ull; // "KYTYREUS"
	Check(test,
	      *reinterpret_cast<uint64_t*>(reinterpret_cast<uint64_t>(alias) + keep_size) ==
	          0x4b59545952455553ull,
	      "replacement remap did not alias the original direct-memory backing");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, keep_size),
	        "KernelMunmap(direct remainder)");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base + keep_size, replace_size),
	        "KernelMunmap(reused replacement)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(alias), total_size),
	        "KernelMunmap(alias)");
	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(phys_addr, total_size),
	        "KernelReleaseDirectMemory");

	std::printf("[host]    %-48s ok\n", test);
}

void TestFragmentedBackingPublication() {
	using namespace Libs::LibKernel::Memory;
	const char*        test     = "FragmentedBackingPublication";
	constexpr uint64_t page     = SceKernelPageSize;
	const auto         baseline = AvailableFlexibleMemory(test);
	const auto left    = MapNamedFlexible(test, 2 * page, SceKernelProtCpuRw, "backing_hole_left");
	const auto blocker = MapNamedFlexible(test, page, SceKernelProtCpuRw, "backing_blocker");
	const auto right   = MapNamedFlexible(test, 2 * page, SceKernelProtCpuRw, "backing_hole_right");
	std::memset(reinterpret_cast<void*>(left), 0xa5, 2 * page);
	std::memset(reinterpret_cast<void*>(right), 0x5a, 2 * page);
	*reinterpret_cast<uint64_t*>(blocker) = 0x424c4f434b455231ull;
	CheckOk(test, KernelMunmap(left, 2 * page), "KernelMunmap(left hole)");
	CheckOk(test, KernelMunmap(right, 2 * page), "KernelMunmap(right hole)");
	void* target = nullptr;
	CheckOk(test, KernelReserveVirtualRange(&target, 4 * page, 0, page),
	        "reserve fragmented publication target");
	const auto fragmented = reinterpret_cast<uint64_t>(target);
	CheckOk(test,
	        KernelMapNamedFlexibleMemory(&target, 4 * page, SceKernelProtCpuRw, SceKernelMapFixed,
	                                     "fragmented_backing"),
	        "publish fragmented flexible mapping");
	const auto* bytes = reinterpret_cast<const uint8_t*>(fragmented);
	Check(test,
	      std::all_of(bytes, bytes + 4 * page, [](uint8_t byte) { return byte == 0; }) &&
	          *reinterpret_cast<uint64_t*>(blocker) == 0x424c4f434b455231ull,
	      "fragmented publication exposed stale bytes or changed the live gap");
	CheckOk(test, KernelMunmap(fragmented, 4 * page), "KernelMunmap(fragmented backing)");
	CheckOk(test, KernelMunmap(blocker, page), "KernelMunmap(blocker)");
	Check(test, AvailableFlexibleMemory(test) == baseline,
	      "fragmented publication test leaked flexible capacity");
	std::printf("[host]    %-48s ok\n", test);
}

void TestMunmapGpuRuns() {
	using namespace Libs::LibKernel::Memory;
	const char*        test     = "MunmapGpuRuns";
	constexpr uint64_t page     = SceKernelPageSize;
	const auto         baseline = AvailableFlexibleMemory(test);
	void*              reserve  = nullptr;
	CheckOk(test, KernelReserveVirtualRange(&reserve, 4 * page, 0, page),
	        "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(reserve);
	for (const auto [offset, prot, name]:
	     {std::tuple {0 * page, SceKernelProtCpuRw, "run_a"},
	      {2 * page, SceKernelProtCpuRw, "run_b"}, {3 * page, SceKernelProtCpuRead, "run_c"}}) {
		void* address = reinterpret_cast<void*>(base + offset);
		CheckOk(test, KernelMapNamedFlexibleMemory(&address, page, prot, SceKernelMapFixed, name),
		        "KernelMapNamedFlexibleMemory");
	}
	g_gpu_range_events.clear();
	TestSetGpuRangeCallback(ObserveGpuRange);
	CheckOk(test, KernelMunmap(base, 4 * page), "KernelMunmap(reserved gap)");
	TestSetGpuRangeCallback(nullptr);
	Check(test,
	      g_gpu_range_events ==
	          std::vector<GpuRangeEvent> {{false, base, page}, {false, base + 2 * page, 2 * page}},
	      "munmap did not unmap each run of committed ranges from the GPU once");
	for (uint64_t i = 0; i < 4; ++i)
		ExpectUnmapped(test, base + i * page);
	Check(test, AvailableFlexibleMemory(test) == baseline, "munmap leaked flexible-memory budget");
	std::printf("[host]    %-48s ok\n", test);
}

void TestMprotectSkipsUncommittedRanges() {
	using namespace Libs::LibKernel::Memory;
	const char*        test    = "MprotectSkipsUncommittedRanges";
	constexpr uint64_t page    = SceKernelPageSize;
	void*              reserve = nullptr;
	CheckOk(test, KernelReserveVirtualRange(&reserve, 4 * page, 0, page),
	        "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(reserve);
	for (const auto offset: {0 * page, 2 * page}) {
		void* address = reinterpret_cast<void*>(base + offset);
		CheckOk(test,
		        KernelMapNamedFlexibleMemory(&address, page, SceKernelProtCpuRw, SceKernelMapFixed,
		                                     "protect"),
		        "KernelMapNamedFlexibleMemory");
	}
	CheckOk(test, KernelMunmap(base + 3 * page, page), "leave a hole after the mappings");
	CheckOk(test, KernelMprotect(reserve, 4 * page, SceKernelProtCpuRead),
	        "protect across a reservation and a hole");
	for (const auto offset: {0 * page, 2 * page}) {
		ExpectRange(test, Query(test, base + offset), base + offset, base + offset + page,
		            SceKernelProtCpuRead, 1, 0, 0, 1, "protect");
		ExpectHostReadOnly(test, base + offset);
	}
	ExpectRange(test, Query(test, base + page), base + page, base + 2 * page, 0, 0, 0, 0, 0);
	Check(test,
	      KernelMprotect(reinterpret_cast<void*>(page), page, SceKernelProtCpuRead) ==
	          Libs::LibKernel::KERNEL_ERROR_EINVAL,
	      "mprotect accepted a range outside the address space");
	Check(test,
	      KernelMprotect(reserve, UINT64_MAX, SceKernelProtCpuRead) ==
	          Libs::LibKernel::KERNEL_ERROR_EINVAL,
	      "mprotect accepted an overflowing length");
	CheckOk(test, KernelMunmap(base, 3 * page), "KernelMunmap");
#if defined(__linux__)
	void* straddle = reinterpret_cast<void*>(0x1000000000ull - page);
	CheckOk(test,
	        KernelMapNamedFlexibleMemory(&straddle, 2 * page, SceKernelProtCpuRw,
	                                     SceKernelMapFixed | SceKernelMapNoOverwrite, "straddle"),
	        "map across the host user-space boundary");
	CheckOk(test, KernelMprotect(straddle, 2 * page, SceKernelProtCpuRead),
	        "protect across the host user-space boundary");
	CheckOk(test, KernelMunmap(reinterpret_cast<uint64_t>(straddle), 2 * page),
	        "unmap across the host user-space boundary");
#endif
	std::printf("[host]    %-48s ok\n", test);
}

void TestFixedReplacementGpuUnmaps() {
	using namespace Libs::LibKernel::Memory;
	const char*        test    = "FixedReplacementGpuUnmaps";
	constexpr uint64_t page    = SceKernelPageSize;
	void*              reserve = nullptr;
	CheckOk(test, KernelReserveVirtualRange(&reserve, 4 * page, 0, page),
	        "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(reserve);
	for (const auto offset: {0 * page, 2 * page}) {
		void* address = reinterpret_cast<void*>(base + offset);
		CheckOk(test,
		        KernelMapNamedFlexibleMemory(&address, offset == 0 ? page : 2 * page,
		                                     SceKernelProtCpuRw, SceKernelMapFixed, "replaced"),
		        "KernelMapNamedFlexibleMemory");
	}
	g_gpu_range_events.clear();
	TestSetGpuRangeCallback(ObserveGpuRange);
	CheckOk(test, KernelReserveVirtualRange(&reserve, 4 * page, SceKernelMapFixed, page),
	        "reserve over mappings and a reserved gap");
	TestSetGpuRangeCallback(nullptr);
	Check(test,
	      g_gpu_range_events ==
	          std::vector<GpuRangeEvent> {{false, base, page}, {false, base + 2 * page, 2 * page}},
	      "reserve-fixed did not unmap each run of committed ranges from the GPU once");
	ExpectRange(test, Query(test, base), base, base + 4 * page, 0, 0, 0, 0, 0);
	g_gpu_range_events.clear();
	TestSetGpuRangeCallback(ObserveGpuRange);
	for (const auto size: {page, 2 * page}) {
		void* address = reserve;
		CheckOk(test,
		        KernelMapNamedFlexibleMemory(&address, size, SceKernelProtCpuRw, SceKernelMapFixed,
		                                     "fixed_map"),
		        "map into a reservation, then over a mapping and a reservation");
	}
	TestSetGpuRangeCallback(nullptr);
	Check(test,
	      g_gpu_range_events == std::vector<GpuRangeEvent> {{false, base, page},
	                                                        {true, base, page},
	                                                        {false, base, page},
	                                                        {false, base, 2 * page},
	                                                        {true, base, 2 * page}},
	      "fixed flexible maps did not unmap their whole target from the GPU");
	CheckOk(test, KernelMunmap(base, 4 * page), "KernelMunmap");
	std::printf("[host]    %-48s ok\n", test);
}

void TestFixedReserveValidatesBeforeUnmapping() {
	using namespace Libs::LibKernel::Memory;
	const char*        test = "FixedReserveValidatesBeforeUnmapping";
	constexpr uint64_t page = SceKernelPageSize;
	constexpr uint64_t top  = 0xfc00000000ull - page;
	Check(test,
	      AllocateRuntimeMemory(top, page, Common::VirtualMemory::Mode::ReadWrite, "top_runtime",
	                            true) == top,
	      "fixed runtime allocation at the top of the user area failed");
	*reinterpret_cast<uint64_t*>(top) = 0x544f5052554e5449ull;
	void* past_end                    = reinterpret_cast<void*>(top);
	Check(test,
	      KernelReserveVirtualRange(&past_end, 2 * page, SceKernelMapFixed, page) ==
	          Libs::LibKernel::KERNEL_ERROR_EINVAL,
	      "reserve-fixed accepted a span past the user area");
	Check(test, *reinterpret_cast<const uint64_t*>(top) == 0x544f5052554e5449ull,
	      "rejected reserve-fixed changed runtime memory");
	Check(test, FreeGuestMemory(top, page), "free top runtime memory");
	std::printf("[host]    %-48s ok\n", test);
}

void TestMunmapRoundsToPages() {
	using namespace Libs::LibKernel::Memory;
	const char*        test     = "MunmapRoundsToPages";
	constexpr uint64_t page     = SceKernelPageSize;
	const auto         baseline = AvailableFlexibleMemory(test);
	const auto         base     = MapNamedFlexible(test, 2 * page, SceKernelProtCpuRw, "round");
	Check(test, KernelMunmap(base + page / 4, page) == Libs::LibKernel::KERNEL_ERROR_EINVAL,
	      "munmap accepted an unaligned address");
	CheckOk(test, KernelMunmap(base, 0x100), "unmap part of the first page");
	ExpectUnmapped(test, base + 0x100);
	ExpectRange(test, Query(test, base + page), base + page, base + 2 * page, SceKernelProtCpuRw, 1,
	            0, 0, 1, "round");
	CheckOk(test, KernelMunmap(base + page, 1), "unmap one byte of the second page");
	ExpectUnmapped(test, base + page);
	Check(test, AvailableFlexibleMemory(test) == baseline, "munmap leaked flexible budget");
	std::printf("[host]    %-48s ok\n", test);
}

void TestRangeNamesCoverWholePages() {
	using namespace Libs::LibKernel::Memory;
	const char*        test     = "RangeNamesCoverWholePages";
	constexpr uint64_t page     = SceKernelPageSize;
	const auto         baseline = AvailableFlexibleMemory(test);
	const auto         base     = MapNamedFlexible(test, 3 * page, SceKernelProtCpuRw, "names");
	CheckOk(test,
	        KernelSetVirtualRangeName(reinterpret_cast<void*>(base + page + 0x100), 0x200, "inner"),
	        "name part of the middle page");
	ExpectRange(test, Query(test, base + page), base + page, base + 2 * page, SceKernelProtCpuRw, 1,
	            0, 0, 1, "inner");
	CheckOk(test, KernelClearVirtualRangeName(reinterpret_cast<void*>(base + page - 1), 2),
	        "clear names across a page boundary");
	ExpectRange(test, Query(test, base), base, base + 2 * page, SceKernelProtCpuRw, 1, 0, 0, 1, "");
	ExpectRange(test, Query(test, base + 2 * page), base + 2 * page, base + 3 * page,
	            SceKernelProtCpuRw, 1, 0, 0, 1, "names");
	CheckOk(test, KernelMunmap(base, 3 * page), "unmap the renamed pages");
	Check(test, AvailableFlexibleMemory(test) == baseline, "renamed pages leaked flexible budget");
	std::printf("[host]    %-48s ok\n", test);
}

void TestDirectReleaseUnmapsGpuRuns() {
	using namespace Libs::LibKernel::Memory;
	const char*        test     = "DirectReleaseUnmapsGpuRuns";
	constexpr uint64_t page     = SceKernelPageSize;
	int64_t            physical = -1;
	CheckOk(test,
	        KernelAllocateDirectMemory(0, KernelGetDirectMemorySize(), 4 * page, page,
	                                   SceKernelMtypeC, &physical),
	        "KernelAllocateDirectMemory");
	void* reserve = nullptr;
	CheckOk(test, KernelReserveVirtualRange(&reserve, 4 * page, 0, page),
	        "KernelReserveVirtualRange");
	const auto base = reinterpret_cast<uint64_t>(reserve);
	for (const auto offset: {0 * page, 2 * page}) {
		void* address = reinterpret_cast<void*>(base + offset);
		CheckOk(test,
		        KernelMapDirectMemory(&address, 2 * page, SceKernelProtCpuRw, SceKernelMapFixed,
		                              physical + offset, page),
		        "KernelMapDirectMemory");
	}
	g_gpu_range_events.clear();
	TestSetGpuRangeCallback(ObserveGpuRange);
	CheckOk(test, KernelCheckedReleaseDirectMemory(physical, 4 * page),
	        "release memory behind two adjacent views");
	TestSetGpuRangeCallback(nullptr);
	Check(test, g_gpu_range_events == std::vector<GpuRangeEvent> {{false, base, 4 * page}},
	      "release did not unmap adjacent views from the GPU once");
	for (uint64_t i = 0; i < 4; ++i)
		ExpectUnmapped(test, base + i * page);
	std::printf("[host]    %-48s ok\n", test);
}

void TestMemoryPoolReserveInsideReservation() {
	const char*        test  = "MemoryPoolReserveInsideReservation";
	constexpr uint64_t len   = SceKernelMemoryPoolReserveLen;
	void*              outer = nullptr;
	CheckOk(test, Libs::LibKernel::Memory::KernelReserveVirtualRange(&outer, 5 * len, 0, len),
	        "KernelReserveVirtualRange(outer)");
	// Free gaps on both sides keep the outer reservation from merging with other ranges.
	const auto base = reinterpret_cast<uint64_t>(outer) + len;
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base - len, len), "KernelMunmap(front)");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base + 3 * len, len), "KernelMunmap(back)");
	void* pool = reinterpret_cast<void*>(base + len);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolReserve(pool, len, 0, SceKernelMapFixed, &pool),
	        "KernelMemoryPoolReserve(inside a reservation)");
	ExpectRange(test, Query(test, base), base, base + len, 0, 0, 0, 0, 0, "anon");
	ExpectRange(test, Query(test, base + len), base + len, base + 2 * len, 0, 0, 0, 1, 0, "anon");
	ExpectRange(test, Query(test, base + 2 * len), base + 2 * len, base + 3 * len, 0, 0, 0, 0, 0,
	            "anon");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, 3 * len), "KernelMunmap(outer)");
	std::printf("[host]    %-48s ok\n", test);
}

void TestLargeHintedReserveHostsSmallDirectMap() {
	const char* test = "LargeHintedReserveHostsSmallDirectMap";

	constexpr uint64_t arena_base  = 0x1000000000ull;
	constexpr uint64_t arena_size  = 0x04000000ull;
	constexpr uint64_t window_size = 0x00200000ull;

	void* arena = reinterpret_cast<void*>(arena_base);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(&arena, arena_size, 0, 0x200000),
	        "KernelReserveVirtualRange(arena)");
	const auto actual_arena = reinterpret_cast<uint64_t>(arena);
	Check(test, actual_arena >= arena_base && (actual_arena & (0x200000 - 1u)) == 0,
	      "large hinted reserve violated its search start or alignment");

	void* window = reinterpret_cast<void*>(arena_base);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReserveVirtualRange(&window, window_size, 0,
	                                                           SceKernelPageSize),
	        "KernelReserveVirtualRange(window)");
	Check(test, reinterpret_cast<uint64_t>(window) >= actual_arena + arena_size,
	      "second hinted reserve overlaps the large arena");

	int64_t phys = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), SceKernelPageSize * 2,
	            SceKernelPageSize, SceKernelMtypeC, &phys),
	        "KernelAllocateDirectMemory");

	void* mapped = window;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(
	            &mapped, SceKernelPageSize * 2, SceKernelProtCpuRw,
	            SceKernelMapFixed | SceKernelMapNoCoalesce, phys, 0, "prospero_large_reserve"),
	        "KernelMapNamedDirectMemory");
	Check(test, mapped == window, "fixed direct mapping moved away from the reserved window");
	*reinterpret_cast<uint64_t*>(mapped) = 0x4b59545952455356ull; // "KYTYRESV"

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(mapped),
	                                              SceKernelPageSize * 2),
	        "KernelMunmap(direct)");
	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(phys, SceKernelPageSize * 2),
	        "KernelReleaseDirectMemory");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(window) +
	                                                  SceKernelPageSize * 2,
	                                              window_size - SceKernelPageSize * 2),
	        "KernelMunmap(window reserve remainder)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(reinterpret_cast<uint64_t>(arena), arena_size),
	        "KernelMunmap(arena reserve)");

	std::printf("[host]    %-48s ok\n", test);
}

// Upstream 259a40abf, adapted: this line has no automatic AMM backing (MapAutomaticMemory), so
// the AMM unmap is checked on an ordinary direct mapping: holes are accepted, and the mapped run
// between them is unmapped from the GPU with one call (upstream d384084e3; an owner failure exits
// since e2777436f).
void TestAmmUnmapAcceptsHolesAndRestoresGpuRange() {
	using namespace Libs::LibKernel::Memory;
	const char*        test = "AmmUnmapAcceptsHolesAndRestoresGpuRange";
	constexpr uint64_t page = SceKernelPageSize;
	int64_t            phys = 0;
	CheckOk(test,
	        KernelAllocateDirectMemory(SceKernelDirectMemoryStart, KernelGetDirectMemorySize(),
	                                   page * 4, page, SceKernelMtypeC, &phys),
	        "KernelAllocateDirectMemory");
	void* addr = nullptr;
	CheckOk(test,
	        KernelMapNamedDirectMemory(&addr, page * 4, SceKernelProtCpuRw, 0, phys, page,
	                                   "amm_unmap_holes"),
	        "KernelMapNamedDirectMemory");
	const auto base = reinterpret_cast<uint64_t>(addr);
	CheckOk(test, KernelMunmap(base, page), "KernelMunmap(first page)");
	CheckOk(test, KernelMunmap(base + page * 3, page), "KernelMunmap(last page)");
	Check(test, KernelMunmap(base, page * 4) == ErrorAccess,
	      "kernel unmap unexpectedly accepted a range with holes");
	for (const auto [address, size]: {std::pair {base + 1, page}, {base, page - 1}, {base, 0}}) {
		Check(test, UnmapAmmMemory(address, size) == Libs::LibKernel::KERNEL_ERROR_EINVAL,
		      "AMM unmap accepted an unaligned or empty range");
	}

	g_gpu_range_events.clear();
	TestSetGpuRangeCallback(ObserveGpuRange);
	const int unmap_result = UnmapAmmMemory(base, page * 4);
	TestSetGpuRangeCallback(nullptr);
	CheckOk(test, unmap_result, "AMM unmap with leading and trailing holes");
	Check(test, g_gpu_range_events == std::vector<GpuRangeEvent> {{false, base + page, page * 2}},
	      "AMM unmap did not unmap the mapped run from the GPU once");
	ExpectUnmapped(test, base + page);
	ExpectUnmapped(test, base + page * 2);
	CheckOk(test, UnmapAmmMemory(base, page * 4), "AMM unmap of a completely unmapped range");
	CheckOk(test, KernelReleaseDirectMemory(phys, page * 4), "KernelReleaseDirectMemory");
	std::printf("[host]    %-48s ok\n", test);
}

void TestOrdinaryMappingsAvoidAmmWindow() {
	// The AMM window (sceAmprAmmGetVirtualAddressRanges) belongs to AMM map commands, which map at
	// fixed addresses. A direct map hinted at the window, or at 0x1000000000 (where Miles Morales
	// maps its heap; the old window started there), must stay out of the window, and a fixed map
	// inside it must still work.
	using namespace Libs::LibKernel::Memory;
	const char*        test = "OrdinaryMappingsAvoidAmmWindow";
	constexpr uint64_t page = SceKernelPageSize;
	int64_t            phys = 0;
	CheckOk(test,
	        KernelAllocateDirectMemory(SceKernelDirectMemoryStart, KernelGetDirectMemorySize(),
	                                   page * 2, page, SceKernelMtypeC, &phys),
	        "KernelAllocateDirectMemory");
	const auto outside = [](uint64_t address, uint64_t size) {
		return address + size <= kAmmWindowBase || address >= kAmmWindowBase + kAmmWindowSize;
	};
	for (const uint64_t hint: {uint64_t {0}, uint64_t {0x1000000000ull}, kAmmWindowBase,
	                           kAmmWindowBase + kAmmWindowSize - page}) {
		void* addr = reinterpret_cast<void*>(hint);
		CheckOk(test, KernelMapDirectMemory(&addr, page, SceKernelProtCpuRw, 0, phys, page),
		        "KernelMapDirectMemory(hint)");
		const auto base         = reinterpret_cast<uint64_t>(addr);
		char       message[128] = {};
		std::snprintf(message, sizeof(message),
		              "hint 0x%016" PRIx64 " mapped inside the AMM window at 0x%016" PRIx64, hint,
		              base);
		Check(test, base != 0 && outside(base, page), message);
		CheckOk(test, KernelMunmap(base, page), "KernelMunmap(hinted)");
	}
	void* reserved = nullptr;
	CheckOk(test, KernelReserveVirtualRange(&reserved, page, 0, page), "KernelReserveVirtualRange");
	Check(test, outside(reinterpret_cast<uint64_t>(reserved), page),
	      "a hint-less reservation landed inside the AMM window");
	CheckOk(test, KernelMunmap(reinterpret_cast<uint64_t>(reserved), page), "KernelMunmap(reserved)");

	constexpr int MapFixed = 0x10;
	void*         fixed    = reinterpret_cast<void*>(kAmmWindowBase + page * 4);
	CheckOk(test,
	        KernelMapDirectMemory(&fixed, page, SceKernelProtCpuRw, MapFixed, phys + page, page),
	        "KernelMapDirectMemory(fixed inside the AMM window)");
	Check(test, reinterpret_cast<uint64_t>(fixed) == kAmmWindowBase + page * 4,
	      "fixed map inside the AMM window moved");
	*static_cast<volatile uint64_t*>(fixed) = 0x0123456789abcdefull;
	Check(test, *static_cast<volatile uint64_t*>(fixed) == 0x0123456789abcdefull,
	      "fixed map inside the AMM window is not writable");
	// A streamed texture maps only its resident part: a read across the unmapped rest gets the
	// mapped bytes and zeros (ReadPartlyUnmappedImageBacking, StagingCopier).
	{
		std::vector<uint8_t> bytes(page * 2, 0xcd);
		Check(test, CopySparseMemory(kAmmWindowBase + page * 4, bytes.data(), bytes.size()),
		      "a read across a mapped and an unmapped AMM page succeeds");
		uint64_t first = 0;
		std::memcpy(&first, bytes.data(), sizeof(first));
		Check(test,
		      first == 0x0123456789abcdefull &&
		          std::all_of(bytes.begin() + static_cast<std::ptrdiff_t>(page), bytes.end(),
		                      [](uint8_t b) { return b == 0; }),
		      "the mapped page reads its bytes and the unmapped page reads zeros");
	}
	CheckOk(test, UnmapAmmMemory(kAmmWindowBase + page * 4, page), "UnmapAmmMemory");
	CheckOk(test, KernelReleaseDirectMemory(phys, page * 2), "KernelReleaseDirectMemory");
	std::printf("[host]    %-48s ok\n", test);
}

void TestMemoryPoolAlignmentContracts() {
	const char* test = "MemoryPoolAlignmentContracts";
	void*       addr = nullptr;

	CheckFailed(
	    test,
	    Libs::LibKernel::Memory::KernelMemoryPoolReserve(nullptr, SceKernelPageSize, 0, 0, &addr),
	    "KernelMemoryPoolReserve(16KiB len)");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolReserve(nullptr, SceKernelMemoryPoolReserveLen,
	                                                         0, 0, &addr),
	        "KernelMemoryPoolReserve");
	const auto base = reinterpret_cast<uint64_t>(addr);

	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelMemoryPoolCommit(reinterpret_cast<void*>(base),
	                                                            SceKernelPageSize, SceKernelMtypeC,
	                                                            SceKernelProtCpuRw, 0),
	            "KernelMemoryPoolCommit(16KiB len)");
	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelMemoryPoolDecommit(reinterpret_cast<void*>(base),
	                                                              SceKernelPageSize, 0),
	            "KernelMemoryPoolDecommit(16KiB len)");

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelMemoryPoolReserveLen),
	        "KernelMunmap(pool reserve cleanup)");

	std::printf("[host]    %-48s ok\n", test);
}

void TestProsperoSampleMemoryPoolExpandCommit() {
	const char* test = "ProsperoSampleMemoryPoolExpandCommit";

	int64_t pool_offset = -1;
	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelMemoryPoolExpand(
	                0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), SceKernelPageSize,
	                SceKernelMemoryPoolAlignment, &pool_offset),
	            "KernelMemoryPoolExpand(16KiB len)");
	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelMemoryPoolExpand(
	                0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(),
	                SceKernelMemoryPoolExpandLen, SceKernelPageSize, &pool_offset),
	            "KernelMemoryPoolExpand(16KiB alignment)");
	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelMemoryPoolExpand(
	                0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(),
	                SceKernelMemoryPoolExpandLen, SceKernelMemoryPoolAlignment * 3, &pool_offset),
	            "KernelMemoryPoolExpand(non-power-of-two alignment)");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolExpand(
	            0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(),
	            SceKernelMemoryPoolExpandLen, SceKernelMemoryPoolAlignment, &pool_offset),
	        "KernelMemoryPoolExpand");
	Check(test,
	      pool_offset >= 0 &&
	          (static_cast<uint64_t>(pool_offset) & (SceKernelMemoryPoolAlignment - 1u)) == 0,
	      "expanded physical range is not 64 KiB aligned");
	void* direct_alias = nullptr;
	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelMapDirectMemory(
	                &direct_alias, SceKernelMemoryPoolCommitLen, SceKernelProtCpuRw, 0, pool_offset,
	                SceKernelMemoryPoolAlignment),
	            "KernelMapDirectMemory(pool expansion)");

	Libs::LibKernel::Memory::KernelMemoryPoolBlockStats stats {};
	CheckOk(test, Libs::LibKernel::Memory::KernelMemoryPoolGetBlockStats(&stats, sizeof(stats)),
	        "KernelMemoryPoolGetBlockStats(expanded)");
	Check(test,
	      stats.available_flushed_blocks ==
	          static_cast<int32_t>(SceKernelMemoryPoolExpandLen / SceKernelMemoryPoolAlignment),
	      "expanded pages were not added to the pool budget");

	void* arena = reinterpret_cast<void*>(0x1000000000ull);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolReserve(arena, SceKernelMemoryPoolReserveLen,
	                                                         0, 0, &arena),
	        "KernelMemoryPoolReserve");
	const auto base              = reinterpret_cast<uint64_t>(arena);
	const auto flexible_baseline = AvailableFlexibleMemory(test);
	const auto commit_len        = SceKernelMemoryPoolCommitLen * 2;

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolCommit(arena, commit_len, SceKernelMtypeC,
	                                                        SceKernelProtCpuRw, 0),
	        "KernelMemoryPoolCommit");
	ExpectRange(test, Query(test, base), base, base + commit_len, SceKernelProtCpuRw, 0, 0, 1, 1);
	Check(test, Libs::LibKernel::Memory::TestGuestAddressRangeIsOwned(base, commit_len),
	      "pooled commit escaped the guest owner");
	Check(test, AvailableFlexibleMemory(test) == flexible_baseline,
	      "pooled commit consumed flexible memory instead of expanded direct "
	      "backing");
	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelCheckedReleaseDirectMemory(
	                pool_offset, SceKernelMemoryPoolExpandLen),
	            "KernelCheckedReleaseDirectMemory(committed pool expansion)");

	constexpr uint64_t first_value     = 0x504f4f4c4241434bull; // "POOLBACK"
	constexpr uint64_t second_value    = 0x5348415245444d45ull; // "SHAREDME"
	*reinterpret_cast<uint64_t*>(base) = first_value;
	*reinterpret_cast<uint64_t*>(base + SceKernelMemoryPoolCommitLen) = second_value;
	uint64_t backing_read                                             = 0;
	Check(test, Libs::LibKernel::Memory::TryReadBacking(base, &backing_read, sizeof(backing_read)),
	      "TryReadBacking did not resolve pooled memory");
	Check(test, backing_read == first_value,
	      "shared backing did not observe a pooled-memory CPU write");

	CheckOk(
	    test,
	    Libs::LibKernel::Memory::KernelMemoryPoolDecommit(arena, SceKernelMemoryPoolCommitLen, 0),
	    "KernelMemoryPoolDecommit(first page)");
	ExpectRange(test, Query(test, base), base, base + SceKernelMemoryPoolCommitLen, 0, 0, 0, 1, 0);
	ExpectRange(test, Query(test, base + SceKernelMemoryPoolCommitLen),
	            base + SceKernelMemoryPoolCommitLen, base + commit_len, SceKernelProtCpuRw, 0, 0, 1,
	            1);
	CheckOk(test, Libs::LibKernel::Memory::KernelMemoryPoolGetBlockStats(&stats, sizeof(stats)),
	        "KernelMemoryPoolGetBlockStats(partially decommitted)");
	Check(test,
	      stats.available_flushed_blocks ==
	              static_cast<int32_t>(SceKernelMemoryPoolExpandLen / SceKernelMemoryPoolAlignment -
	                                   1) &&
	          stats.allocated_flushed_blocks == 1,
	      "partial decommit returned the wrong number of pages to the expanded "
	      "pool");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolCommit(arena, SceKernelMemoryPoolCommitLen,
	                                                        SceKernelMtypeC, SceKernelProtCpuRw, 0),
	        "KernelMemoryPoolCommit(first-page recommit)");
	Check(test,
	      *reinterpret_cast<const uint64_t*>(base) == first_value &&
	          *reinterpret_cast<const uint64_t*>(base + SceKernelMemoryPoolCommitLen) ==
	              second_value,
	      "partially recommitted pooled pages did not retain shared-backing "
	      "contents");

	CheckOk(test, Libs::LibKernel::Memory::KernelMemoryPoolDecommit(arena, commit_len, 0),
	        "KernelMemoryPoolDecommit(cleanup)");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelMemoryPoolReserveLen),
	        "KernelMunmap(pool reserve cleanup)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReleaseDirectMemory(pool_offset,
	                                                           SceKernelMemoryPoolExpandLen),
	        "KernelReleaseDirectMemory(pool expansion)");
	CheckOk(test, Libs::LibKernel::Memory::KernelMemoryPoolGetBlockStats(&stats, sizeof(stats)),
	        "KernelMemoryPoolGetBlockStats(released)");
	Check(test, stats.available_flushed_blocks == 0 && stats.allocated_flushed_blocks == 0,
	      "released expansion remained in the pool budget");

	std::printf("[host]    %-48s ok\n", test);
}

void TestFragmentedMemoryPoolBacking() {
	const char* test = "FragmentedMemoryPoolBacking";

	int64_t    first_pool  = -1;
	int64_t    direct_gap  = -1;
	int64_t    second_pool = -1;
	const auto direct_end =
	    static_cast<int64_t>(Libs::LibKernel::Memory::KernelGetDirectMemorySize());
	CheckOk(
	    test,
	    Libs::LibKernel::Memory::KernelMemoryPoolExpand(0, direct_end, SceKernelMemoryPoolCommitLen,
	                                                    SceKernelMemoryPoolAlignment, &first_pool),
	    "KernelMemoryPoolExpand(first)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, direct_end, SceKernelMemoryPoolCommitLen, SceKernelMemoryPoolAlignment,
	            SceKernelMtypeC, &direct_gap),
	        "KernelAllocateDirectMemory(gap)");
	CheckOk(
	    test,
	    Libs::LibKernel::Memory::KernelMemoryPoolExpand(0, direct_end, SceKernelMemoryPoolCommitLen,
	                                                    SceKernelMemoryPoolAlignment, &second_pool),
	    "KernelMemoryPoolExpand(second)");
	Check(test,
	      first_pool + static_cast<int64_t>(SceKernelMemoryPoolCommitLen) == direct_gap &&
	          direct_gap + static_cast<int64_t>(SceKernelMemoryPoolCommitLen) == second_pool,
	      "test setup did not create nonadjacent pool expansions");

	void* arena = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolReserve(nullptr, SceKernelMemoryPoolReserveLen,
	                                                         0, 0, &arena),
	        "KernelMemoryPoolReserve");
	const auto base       = reinterpret_cast<uint64_t>(arena);
	const auto commit_len = SceKernelMemoryPoolCommitLen * 2;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolCommit(arena, commit_len, SceKernelMtypeC,
	                                                        SceKernelProtCpuRw, 0),
	        "KernelMemoryPoolCommit(fragmented)");

	CheckFailed(test,
	            Libs::LibKernel::Memory::KernelMemoryPoolCommit(
	                reinterpret_cast<void*>(base + commit_len), SceKernelMemoryPoolCommitLen,
	                SceKernelMtypeC, SceKernelProtCpuRw, 0),
	            "KernelMemoryPoolCommit(exhausted)");
	ExpectRange(test, Query(test, base + commit_len), base + commit_len,
	            base + SceKernelMemoryPoolReserveLen, 0, 0, 0, 1, 0);

	*reinterpret_cast<uint64_t*>(base) = 0x465241474d454e54ull; // "FRAGMENT"
	*reinterpret_cast<uint64_t*>(base + SceKernelMemoryPoolCommitLen) = 0x504f4f4c50414745ull;
	CheckOk(test, Libs::LibKernel::Memory::KernelMemoryPoolDecommit(arena, commit_len, 0),
	        "KernelMemoryPoolDecommit(fragmented)");

	Libs::LibKernel::Memory::KernelMemoryPoolBlockStats stats {};
	CheckOk(test, Libs::LibKernel::Memory::KernelMemoryPoolGetBlockStats(&stats, sizeof(stats)),
	        "KernelMemoryPoolGetBlockStats(fragmented decommit)");
	Check(test, stats.available_flushed_blocks == 2 && stats.allocated_flushed_blocks == 0,
	      "fragmented decommit did not restore both pool pages");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolCommit(arena, commit_len, SceKernelMtypeC,
	                                                        SceKernelProtCpuRw, 0),
	        "KernelMemoryPoolCommit(fragmented recommit)");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, commit_len),
	        "KernelMunmap(fragmented commit)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(base + commit_len,
	                                              SceKernelMemoryPoolReserveLen - commit_len),
	        "KernelMunmap(fragmented reserve remainder)");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReleaseDirectMemory(first_pool,
	                                                           SceKernelMemoryPoolCommitLen),
	        "KernelReleaseDirectMemory(first pool)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReleaseDirectMemory(second_pool,
	                                                           SceKernelMemoryPoolCommitLen),
	        "KernelReleaseDirectMemory(second pool)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReleaseDirectMemory(direct_gap,
	                                                           SceKernelMemoryPoolCommitLen),
	        "KernelReleaseDirectMemory(gap)");

	std::printf("[host]    %-48s ok\n", test);
}

void TestMemoryPoolMultiRangeDecommit() {
	const char* test        = "MemoryPoolMultiRangeDecommit";
	const auto  expand_len  = SceKernelMemoryPoolCommitLen * 2;
	int64_t     pool_offset = -1;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolExpand(
	            0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), expand_len,
	            SceKernelMemoryPoolAlignment, &pool_offset),
	        "KernelMemoryPoolExpand");

	void* arena = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolReserve(nullptr, SceKernelMemoryPoolReserveLen,
	                                                         0, 0, &arena),
	        "KernelMemoryPoolReserve");
	const auto base = reinterpret_cast<uint64_t>(arena);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolCommit(arena, SceKernelMemoryPoolCommitLen,
	                                                        SceKernelMtypeC, SceKernelProtCpuRw, 0),
	        "KernelMemoryPoolCommit(read-write)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolCommit(
	            reinterpret_cast<void*>(base + SceKernelMemoryPoolCommitLen),
	            SceKernelMemoryPoolCommitLen, SceKernelMtypeC, SceKernelProtCpuRead, 0),
	        "KernelMemoryPoolCommit(read-only)");
	void* fixed = arena;
	Check(test,
	      Libs::LibKernel::Memory::KernelReserveVirtualRange(&fixed, SceKernelMemoryPoolCommitLen,
	                                                         SceKernelMapFixed, 0) ==
	          Libs::LibKernel::KERNEL_ERROR_EINVAL,
	      "reserve-fixed replaced committed pool memory");
	Check(test,
	      Libs::LibKernel::Memory::KernelMemoryPoolDecommit(
	          reinterpret_cast<void*>(base + SceKernelPageSize), SceKernelMemoryPoolCommitLen, 0) ==
	          Libs::LibKernel::KERNEL_ERROR_EINVAL,
	      "decommit accepted an address not aligned to 64 KiB");
	Check(test,
	      Libs::LibKernel::Memory::KernelMemoryPoolCommit(
	          reinterpret_cast<void*>(base + 2 * SceKernelMemoryPoolCommitLen + SceKernelPageSize),
	          SceKernelMemoryPoolCommitLen, SceKernelMtypeC, SceKernelProtCpuRw, 0) ==
	          Libs::LibKernel::KERNEL_ERROR_EINVAL,
	      "commit accepted an address not aligned to 64 KiB");
	CheckOk(test, Libs::LibKernel::Memory::KernelMemoryPoolDecommit(arena, expand_len, 0),
	        "KernelMemoryPoolDecommit(different protections)");
	const auto decommitted = Query(test, base);
	Check(test,
	      decommitted.start <= base && decommitted.end >= base + expand_len &&
	          decommitted.is_pooled == 1 && decommitted.is_committed == 0,
	      "multi-range decommit did not restore the reserved pool span");

	const auto split_span = base + 2 * SceKernelMemoryPoolCommitLen;
	const auto renamed    = split_span + SceKernelMemoryPoolCommitLen;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelSetVirtualRangeName(
	            reinterpret_cast<void*>(renamed), SceKernelMemoryPoolCommitLen, "pool_renamed"),
	        "KernelSetVirtualRangeName(pool tail)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolCommit(reinterpret_cast<void*>(split_span),
	                                                        expand_len, SceKernelMtypeC,
	                                                        SceKernelProtCpuRw, 0),
	        "KernelMemoryPoolCommit(renamed span)");
	ExpectRange(test, Query(test, split_span), split_span, renamed, SceKernelProtCpuRw, 0, 0, 1, 1);
	ExpectRange(test, Query(test, renamed), renamed, split_span + expand_len, SceKernelProtCpuRw,
	            0, 0, 1, 1, "pool_renamed");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolDecommit(reinterpret_cast<void*>(split_span),
	                                                          expand_len, 0),
	        "KernelMemoryPoolDecommit(renamed span)");
	ExpectRange(test, Query(test, renamed), renamed, split_span + expand_len, 0, 0, 0, 1, 0,
	            "pool_renamed");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolCommit(
	            reinterpret_cast<void*>(base + SceKernelMemoryPoolCommitLen),
	            SceKernelMemoryPoolCommitLen, SceKernelMtypeC, SceKernelProtCpuRead, 0),
	        "KernelMemoryPoolCommit(mixed span)");
	Check(test,
	      Libs::LibKernel::Memory::KernelMemoryPoolCommit(arena, expand_len, SceKernelMtypeC,
	                                                      SceKernelProtCpuRw, 0) ==
	          Libs::LibKernel::KERNEL_ERROR_EBUSY,
	      "commit accepted a span with committed pool memory");
	ExpectRange(test, Query(test, base), base, base + SceKernelMemoryPoolCommitLen, 0, 0, 0, 1, 0);
	const auto pool_end = base + SceKernelMemoryPoolReserveLen;
	Check(test,
	      Libs::LibKernel::Memory::KernelMemoryPoolCommit(
	          reinterpret_cast<void*>(pool_end - SceKernelMemoryPoolCommitLen), expand_len,
	          SceKernelMtypeC, SceKernelProtCpuRw, 0) == Libs::LibKernel::KERNEL_ERROR_EINVAL,
	      "commit accepted a span past the pool reserve");
	g_gpu_range_events.clear();
	Libs::LibKernel::Memory::TestSetGpuRangeCallback(ObserveGpuRange);
	CheckOk(test, Libs::LibKernel::Memory::KernelMemoryPoolDecommit(arena, expand_len, 0),
	        "KernelMemoryPoolDecommit(reserved and committed span)");
	Libs::LibKernel::Memory::TestSetGpuRangeCallback(nullptr);
	Check(test,
	      g_gpu_range_events ==
	          std::vector<GpuRangeEvent> {
	              {false, base + SceKernelMemoryPoolCommitLen, SceKernelMemoryPoolCommitLen}},
	      "decommit did not unmap exactly its committed pool block from the GPU");
	const auto mixed_decommitted = Query(test, base);
	Check(test,
	      mixed_decommitted.start <= base && mixed_decommitted.end >= base + expand_len &&
	          mixed_decommitted.is_pooled == 1 && mixed_decommitted.is_committed == 0,
	      "mixed reserved/committed decommit left committed pages behind");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolCommit(arena, SceKernelMemoryPoolCommitLen,
	                                                        SceKernelMtypeC, SceKernelProtCpuRw, 0),
	        "KernelMemoryPoolCommit(preflight prefix)");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMunmap(base + SceKernelMemoryPoolCommitLen,
	                                              SceKernelMemoryPoolCommitLen),
	        "KernelMunmap(preflight tail reserve)");
	void* flexible_tail = reinterpret_cast<void*>(base + SceKernelMemoryPoolCommitLen);
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedFlexibleMemory(
	            &flexible_tail, SceKernelMemoryPoolCommitLen, SceKernelProtCpuRead,
	            SceKernelMapFixed, "pool_invalid_tail"),
	        "KernelMapNamedFlexibleMemory(preflight tail)");
	CheckFailed(test, Libs::LibKernel::Memory::KernelMemoryPoolDecommit(arena, expand_len, 0),
	            "KernelMemoryPoolDecommit(invalid tail)");
	ExpectRange(test, Query(test, base), base, base + SceKernelMemoryPoolCommitLen,
	            SceKernelProtCpuRw, 0, 0, 1, 1);
	ExpectRange(test, Query(test, base + SceKernelMemoryPoolCommitLen),
	            base + SceKernelMemoryPoolCommitLen, base + expand_len, SceKernelProtCpuRead, 1, 0,
	            0, 1, "pool_invalid_tail");

	CheckOk(
	    test,
	    Libs::LibKernel::Memory::KernelMemoryPoolDecommit(arena, SceKernelMemoryPoolCommitLen, 0),
	    "KernelMemoryPoolDecommit(preflight prefix cleanup)");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelMemoryPoolReserveLen),
	        "KernelMunmap(pool reserve cleanup)");
	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(pool_offset, expand_len),
	        "KernelReleaseDirectMemory(pool expansion)");

	std::printf("[host]    %-48s ok\n", test);
}

void TestMemoryPoolCommitDecommitQueryFlags() {
	const char* test        = "MemoryPoolCommitDecommitQueryFlags";
	void*       addr        = nullptr;
	int64_t     pool_offset = -1;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolExpand(
	            0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(),
	            SceKernelMemoryPoolCommitLen, SceKernelMemoryPoolAlignment, &pool_offset),
	        "KernelMemoryPoolExpand");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolReserve(nullptr, SceKernelMemoryPoolReserveLen,
	                                                         0, 0, &addr),
	        "KernelMemoryPoolReserve");
	const auto base = reinterpret_cast<uint64_t>(addr);

	const auto reserved    = Query(test, base);
	const bool reserved_ok = reserved.start <= base && base < reserved.end &&
	                         reserved.is_pooled == 1 && reserved.is_committed == 0;

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolCommit(reinterpret_cast<void*>(base),
	                                                        SceKernelMemoryPoolCommitLen,
	                                                        SceKernelMtypeC, SceKernelProtCpuRw, 0),
	        "KernelMemoryPoolCommit");
	const auto committed    = Query(test, base);
	const bool committed_ok = committed.start == base &&
	                          committed.end == base + SceKernelMemoryPoolCommitLen &&
	                          committed.protection == SceKernelProtCpuRw &&
	                          committed.is_pooled == 1 && committed.is_committed == 1;

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMemoryPoolDecommit(reinterpret_cast<void*>(base),
	                                                          SceKernelMemoryPoolCommitLen, 0),
	        "KernelMemoryPoolDecommit");
	const auto decommitted    = Query(test, base);
	const bool decommitted_ok = decommitted.start <= base && base < decommitted.end &&
	                            decommitted.is_pooled == 1 && decommitted.is_committed == 0;

	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(base, SceKernelMemoryPoolReserveLen),
	        "KernelMunmap(pool reserve cleanup)");
	Check(test, reserved_ok, "pool reserve should query as pooled/uncommitted");
	Check(test, committed_ok, "pool commit should query as pooled/committed");
	Check(test, decommitted_ok, "pool decommit should return to pooled/uncommitted");
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelReleaseDirectMemory(pool_offset,
	                                                           SceKernelMemoryPoolCommitLen),
	        "KernelReleaseDirectMemory(pool expansion)");

	std::printf("[host]    %-48s ok\n", test);
}

void TestProgramMemoryAllocationAndProtection() {
	const char* test = "ProgramMemoryAllocationAndProtection";
	const auto  size = SceKernelPageSize * 3;
	const auto  base = Libs::LibKernel::Memory::AllocateProgramMemory(
	    0x900000000, size, Common::VirtualMemory::Mode::ReadWrite, "program_test");
	Check(test, base != 0, "program guest allocation failed");
	Check(test, Libs::LibKernel::Memory::TestGuestAddressRangeIsOwned(base, size),
	      "program allocation escaped the guest owner");
	ExpectRange(test, Query(test, base), base, base + size,
	            SceKernelProtCpuRead | SceKernelProtCpuRw, 0, 0, 0, 1, "program_test");

	Check(test,
	      Libs::LibKernel::Memory::ProtectGuestMemory(base, SceKernelPageSize,
	                                                  Common::VirtualMemory::Mode::Read),
	      "ProtectGuestMemory(first page) failed");
	ExpectRange(test, Query(test, base), base, base + SceKernelPageSize, SceKernelProtCpuRead, 0, 0,
	            0, 1, "program_test");

	Common::VirtualMemory::Mode previous_mode = Common::VirtualMemory::Mode::NoAccess;
	Check(test,
	      Libs::LibKernel::Memory::ProtectGuestMemory(
	          base, SceKernelPageSize, Common::VirtualMemory::Mode::ReadWrite, &previous_mode),
	      "ProtectGuestMemory(tracked restore) failed");
	Check(test, previous_mode == Common::VirtualMemory::Mode::Read,
	      "semantic guest protection did not preserve its tracked old mode");

	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMprotect(
	            reinterpret_cast<void*>(base + SceKernelPageSize - 0x10), 0x20,
	            SceKernelProtCpuRead | SceKernelProtCpuRw),
	        "KernelMprotect(program split span)");
	ExpectRange(test, Query(test, base), base, base + size,
	            SceKernelProtCpuRead | SceKernelProtCpuRw, 0, 0, 0, 1, "program_test");

	Check(test,
	      Libs::LibKernel::Memory::ProtectGuestMemory(
	          base + SceKernelPageSize * 2, SceKernelPageSize, Common::VirtualMemory::Mode::Read),
	      "ProtectGuestMemory(last page) failed");
	ExpectRange(test, Query(test, base + SceKernelPageSize * 2), base + SceKernelPageSize * 2,
	            base + size, SceKernelProtCpuRead, 0, 0, 0, 1, "program_test");

	Check(test, Libs::LibKernel::Memory::FreeGuestMemory(base, size), "program guest free failed");
	ExpectUnmapped(test, base);

	std::printf("[host]    %-48s ok\n", test);
}

void TestModuleRelocationUsesWritableHostMapping() {
	const char* test = "ModuleRelocationUsesWritableHostMapping";
	Check(test, Loader::TestModuleRelocationUsesWritableHostMapping(),
	      "module relocation did not retain writable host memory and semantic guest protection");
	std::printf("[host]    %-48s ok\n", test);
}

#if defined(__linux__) || KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
volatile sig_atomic_t g_instruction_traps = 0;

bool EmulateInstructionContext(void* context) {
	const auto host_mxcsr = _mm_getcsr();
	_mm_setcsr(0x7fe1); // Exercise the handler under a distinct rounding mode and raised flags.
	const bool emulated        = Loader::X64InstructionEmulator::TryEmulate(context);
	const bool preserved_mxcsr = _mm_getcsr() == 0x7fe1;
	_mm_setcsr(host_mxcsr);
	if (!emulated || !preserved_mxcsr) {
		return false;
	}
	g_instruction_traps = g_instruction_traps + 1;
	return true;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
LONG CALLBACK InstructionHandler(EXCEPTION_POINTERS* exception) {
	if (exception->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION ||
	    !EmulateInstructionContext(exception->ContextRecord)) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	return EXCEPTION_CONTINUE_EXECUTION;
}
#else
void InstructionHandler(int, siginfo_t*, void* context) {
	if (!EmulateInstructionContext(context)) {
		_exit(190);
	}
}
#endif

struct InstructionTestScope {
	uint64_t mapping;
	uint64_t size;
	uint32_t mxcsr = _mm_getcsr();
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	void* handler = nullptr;
#else
	struct sigaction previous {};
	bool             installed = false;
#endif
	~InstructionTestScope() {
		_mm_setcsr(mxcsr);
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		if (handler != nullptr) {
			RemoveVectoredExceptionHandler(handler);
		}
#else
		if (installed) {
			sigaction(SIGILL, &previous, nullptr);
		}
#endif
		Loader::UnregisterGuestInstructionPatchModule(reinterpret_cast<void*>(mapping));
		Libs::LibKernel::Memory::FreeGuestMemory(mapping, size);
	}

	void InstallHandler(const char* test) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		handler = AddVectoredExceptionHandler(1, InstructionHandler);
		Check(test, handler != nullptr, "failed to install instruction handler");
#else
		struct sigaction action {};
		action.sa_sigaction = InstructionHandler;
		action.sa_flags     = SA_SIGINFO;
		sigemptyset(&action.sa_mask);
		installed = sigaction(SIGILL, &action, &previous) == 0;
		Check(test, installed, "failed to install instruction handler");
#endif
	}
};

struct SavedInstructionContext {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	CONTEXT native {};
	auto&   Gpr(size_t index) {
		const std::array registers {&native.Rax, &native.Rcx, &native.Rdx, &native.Rbx,
		                            &native.Rsp, &native.Rbp, &native.Rsi, &native.Rdi,
		                            &native.R8,  &native.R9,  &native.R10, &native.R11,
		                            &native.R12, &native.R13, &native.R14, &native.R15};
		return *registers[index];
	}
	auto& Rip() { return native.Rip; }
	auto& Flags() { return native.EFlags; }
	void* Xmm() { return &native.Xmm0; }
#else
	ucontext_t    native {};
	_libc_fpstate fpstate {};
	SavedInstructionContext() { native.uc_mcontext.fpregs = &fpstate; }
	auto& Gpr(size_t index) {
		constexpr std::array registers {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP,
		                                REG_RSI, REG_RDI, REG_R8,  REG_R9,  REG_R10, REG_R11,
		                                REG_R12, REG_R13, REG_R14, REG_R15};
		return native.uc_mcontext.gregs[registers[index]];
	}
	auto& Rip() { return native.uc_mcontext.gregs[REG_RIP]; }
	auto& Flags() { return native.uc_mcontext.gregs[REG_EFL]; }
	void* Xmm() { return fpstate._xmm; }
#endif
};

void TestCpuExtensionContexts() {
	const char*              test = "CpuExtensionContexts";
	SavedInstructionContext  context;
	constexpr uint64_t       sentinel = 0x8192a3b4c5d6e700ull;
	std::array<uint8_t, 256> xmm;
	for (size_t i = 0; i < xmm.size(); ++i) {
		xmm[i] = static_cast<uint8_t>(i);
	}
	std::memcpy(context.Xmm(), xmm.data(), xmm.size());
	const auto check_state = [&](const std::array<uint64_t, 16>& expected) {
		for (size_t reg = 0; reg < expected.size(); ++reg) {
			Check(test, static_cast<uint64_t>(context.Gpr(reg)) == expected[reg],
			      "CPU extension changed an unexpected GPR");
		}
		Check(test,
		      context.Flags() == 0x897 && std::memcmp(context.Xmm(), xmm.data(), xmm.size()) == 0,
		      "CPU extension changed RFLAGS or XMM state");
	};
	for (uint8_t encoding = 0; encoding < 32; ++encoding) {
		const uint8_t destination = encoding & 15;
		bool          checked     = false;
		for (size_t attempt = 0; attempt < 100 && !checked; ++attempt) {
			std::array<uint64_t, 16> expected;
			for (size_t reg = 0; reg < expected.size(); ++reg) {
				context.Gpr(reg) = expected[reg] = sentinel | reg;
			}
			context.Flags() = 0x897;
			std::array<uint8_t, 16> instruction {
			    0xf3, static_cast<uint8_t>(0x40 | ((encoding >> 4) << 3) | (destination >> 3)),
			    0x0f, 0xc7, static_cast<uint8_t>(0xf8 | (destination & 7))};
			context.Rip()   = reinterpret_cast<uintptr_t>(instruction.data());
			uint32_t before = 0;
			uint32_t after  = 0;
			__rdtscp(&before);
			Check(test, EmulateInstructionContext(&context.native), "RDPID fallback was rejected");
			__rdtscp(&after);
			Check(test, context.Rip() == reinterpret_cast<uintptr_t>(instruction.data() + 5),
			      "RDPID advanced RIP incorrectly");
			if (before == after) {
				expected[destination] = before;
				check_state(expected);
				checked = true;
			}
		}
		Check(test, checked, "thread migrated repeatedly during RDPID comparison");
	}

	constexpr uint64_t size    = 0x4000;
	const auto         mapping = Libs::LibKernel::Memory::AllocateProgramMemory(
	    0x30000000, size, Common::VirtualMemory::Mode::ReadWrite, "clwb_context_test");
	Check(test, mapping != 0 && mapping + size <= UINT32_MAX,
	      "failed to allocate low CLWB fixture");
	InstructionTestScope restore {mapping, size};
	auto*                instruction = reinterpret_cast<uint8_t*>(mapping);
	auto*                data        = instruction + 0x200;
	std::memset(data, 0xa5, 64);
	const auto flush = [&](std::initializer_list<uint8_t> bytes, int base, uint64_t value,
	                       int index = -1, uint64_t index_value = 0) {
		std::array<uint64_t, 16> expected;
		for (size_t reg = 0; reg < expected.size(); ++reg) {
			context.Gpr(reg) = expected[reg] = sentinel | reg;
		}
		if (base >= 0) {
			context.Gpr(base) = expected[base] = value;
		}
		if (index >= 0) {
			context.Gpr(index) = expected[index] = index_value;
		}
		context.Flags() = 0x897;
		std::fill_n(instruction, 16, 0);
		std::copy(bytes.begin(), bytes.end(), instruction);
		context.Rip() = mapping;
		Check(test, EmulateInstructionContext(&context.native), "CLWB fallback was rejected");
		Check(test, static_cast<uint64_t>(context.Rip()) == mapping + bytes.size(),
		      "CLWB advanced RIP incorrectly");
		check_state(expected);
		Check(test, std::all_of(data, data + 64, [](uint8_t byte) { return byte == 0xa5; }),
		      "CLWB changed guest memory");
	};
	const auto address = reinterpret_cast<uintptr_t>(data);
	{
		std::fill_n(data - 64, 192, 0xa5);
		std::array<uint64_t, 16> expected;
		for (size_t reg = 0; reg < expected.size(); ++reg) context.Gpr(reg) = expected[reg] = sentinel | reg;
		context.Gpr(0) = expected[0] = address + 31;
		context.Flags() = 0x897;
		instruction[0] = 0x0f; instruction[1] = 0x01; instruction[2] = 0xfc;
		context.Rip() = mapping;
		Check(test, EmulateInstructionContext(&context.native), "CLZERO fallback was rejected");
		Check(test, static_cast<uint64_t>(context.Rip()) == mapping + 3, "CLZERO advanced RIP incorrectly");
		check_state(expected);
		Check(test, std::all_of(data, data + 64, [](uint8_t b) { return b == 0; }), "CLZERO did not clear aligned line");
		Check(test, std::all_of(data - 64, data, [](uint8_t b) { return b == 0xa5; }) &&
		            std::all_of(data + 64, data + 128, [](uint8_t b) { return b == 0xa5; }), "CLZERO changed adjacent lines");
		std::memset(data, 0xa5, 64);
	}
	flush({0x66, 0x0f, 0xae, 0x37}, 7, address);                 // [rdi]
	flush({0x66, 0x0f, 0xae, 0x74, 0x24, 0xf8}, 4, address + 8); // [rsp-8]
	flush({0x66, 0x41, 0x0f, 0xae, 0x34, 0x24}, 12, address);    // [r12]
	flush({0x66, 0x43, 0x0f, 0xae, 0x74, 0xac, 0x20}, 12, address - 0x20 - 12, 13,
	      3);                                                    // [r12+r13*4+32]
	flush({0x66, 0x41, 0x0f, 0xae, 0x35, 0xf7, 1, 0, 0}, -1, 0); // RIP+503; REX.B ignored
	flush({0x67, 0x66, 0x0f, 0xae, 0x37}, 7, address | (uint64_t {1} << 32)); // [edi]
	const auto byte = [&](int shift) { return static_cast<uint8_t>(address >> shift); };
	flush({0x67, 0x66, 0x0f, 0xae, 0x35, 0xf7, 1, 0, 0}, -1, 0); // EIP+503
	flush({0x66, 0x41, 0x0f, 0xae, 0x34, 0x25, byte(0), byte(8), byte(16), byte(24)}, -1,
	      0); // SIB absolute; REX.B ignored
#if defined(__linux__)
	for (const auto segment:
	     {std::pair {ARCH_GET_FS, uint8_t {0x64}}, std::pair {ARCH_GET_GS, uint8_t {0x65}}}) {
		unsigned long base = 0;
		Check(test, syscall(SYS_arch_prctl, segment.first, &base) == 0,
		      "failed to read segment base");
		flush({segment.second, 0x66, 0x0f, 0xae, 0x37}, 7, address - base);
	}
#else
	flush({0x65, 0x66, 0x0f, 0xae, 0x37}, 7, address - reinterpret_cast<uintptr_t>(NtCurrentTeb()));
#endif
	std::printf("[host]    %-48s ok\n", test);
}

void TestPackedReciprocalSquareRoot() {
	const char* test = "PackedReciprocalSquareRoot";
	constexpr uint64_t code_size = 0x4000;
	constexpr uint64_t allocation_size = code_size * 2;
	const auto mapping = Libs::LibKernel::Memory::AllocateProgramMemory(
	    0x902000000, allocation_size, Common::VirtualMemory::Mode::ExecuteReadWrite, "rsqrt_test");
	Check(test, mapping != 0, "failed to allocate instruction test code");
	InstructionTestScope restore {mapping, allocation_size};
	restore.InstallHandler(test);
	using GuestFunction = void(KYTY_SYSV_ABI*)(const uint32_t*, uint32_t*);
	const auto function = reinterpret_cast<GuestFunction>(mapping);
	const std::array<uintptr_t, 1> function_starts {mapping};
	const auto register_module = [&](uint64_t trampoline_size) {
		Loader::RegisterGuestInstructionPatchModule(
		    reinterpret_cast<void*>(mapping), code_size,
		    reinterpret_cast<void*>(mapping + code_size), trampoline_size);
	};
	const auto refine = [](float estimate) {
		return (estimate * 0.5f) * std::fma(-estimate, estimate, 3.0f);
	};
	constexpr uint64_t red_zone_sentinel = 0x1122334455667788ull;
	std::array<uint32_t, 16> input {};
	std::array<uint32_t, 74> output {};
	input.fill(0x3f800000);
	for (const auto registers: {std::array {2, 1}, std::array {10, 9}, std::array {1, 1},
	                            std::array {0, 1}, std::array {2, 0}, std::array {0, 0}}) {
		const auto destination = registers[0];
		const auto source = registers[1];
		input[0] = 0x3f800000;
		uint32_t expected = 0x3f800000;
		if (source == 9) {
			input[0] = 0x40800000;
			expected = 0x3f000000;
		}
		Xbyak::CodeGenerator code(code_size, reinterpret_cast<void*>(mapping));
		for (int reg = 0; reg < 3; ++reg) {
			code.vmovups(Xbyak::Ymm(reg), code.ptr[code.rdi + 32]);
		}
		code.vmovups(Xbyak::Ymm(source), code.ptr[code.rdi]);
		if (destination != source) {
			code.vmovups(Xbyak::Ymm(destination), code.ptr[code.rdi + 32]);
		}
		for (uint32_t offset = 8; offset <= 128; offset += 8) {
			code.mov(code.rax, red_zone_sentinel ^ offset);
			code.mov(code.qword[code.rsp - offset], code.rax);
		}
		code.cmp(code.rdi, code.rdi);
		code.stc();
		code.vrsqrtps(Xbyak::Xmm(destination), Xbyak::Xmm(source));
		const uint64_t instruction_count = destination == 2 && source == 1 ? 2 : 1;
		if (instruction_count == 2) {
			// Adjacent four-byte instructions share one relocation span.
			code.vrsqrtps(Xbyak::Xmm(destination), Xbyak::Xmm(source));
		}
		code.lea(code.rsp, code.ptr[code.rsp - 128]);
		code.pushfq();
		code.pop(code.rax);
		code.lea(code.rsp, code.ptr[code.rsp + 128]);
		code.mov(code.qword[code.rsi + 288], code.rax);
		for (uint32_t offset = 8; offset <= 128; offset += 8) {
			code.mov(code.rax, code.qword[code.rsp - offset]);
			code.mov(code.qword[code.rsi + 64 + offset - 8], code.rax);
		}
		code.vmovups(code.ptr[code.rsi], Xbyak::Ymm(destination));
		code.vmovups(code.ptr[code.rsi + 32], Xbyak::Ymm(source));
		for (int reg = 0; reg < 3; ++reg) {
			code.vmovups(code.ptr[code.rsi + 192 + reg * 32], Xbyak::Ymm(reg));
		}
		code.vzeroupper();
		code.ret();
		Check(test, Xbyak::GetError() == 0, "failed to generate reciprocal-root fixture");
		const std::vector<uint8_t> original(code.getCode(), code.getCurr());
		Check(test, Common::VirtualMemory::FlushInstructionCache(mapping, code.getSize()),
		      "failed to flush generated instruction test code");
		function(input.data(), output.data());
		const float native = std::bit_cast<float>(output[0]);
		const auto red_zone_intact = [&] {
			for (uint32_t offset = 8; offset <= 128; offset += 8) {
				const auto index = 16 + (offset - 8) / sizeof(uint32_t);
				const auto value = static_cast<uint64_t>(output[index]) |
				                   (static_cast<uint64_t>(output[index + 1]) << 32);
				if (value != (red_zone_sentinel ^ offset)) {
					return false;
				}
			}
			return true;
		};
		Check(test, red_zone_intact(), "native instruction corrupted the guest red zone");
		Check(test, std::isfinite(native) && std::abs(native - std::bit_cast<float>(expected)) < 0.001f,
		      "native reciprocal root is outside its error bound");
		register_module(code_size);
		const std::vector<uint8_t> original_trampoline(code.getCode() + code_size,
		                                              code.getCode() + allocation_size);
		const auto disabled = Loader::PatchGuestInstructions(
		    mapping, code.getSize(), function_starts, false, false);
		Check(test, Xbyak::GetError() == 0 && disabled.reciprocal_sqrt.found == 0 &&
		                disabled.reciprocal_sqrt.native == 0 &&
		                disabled.reciprocal_sqrt.trapped == 0 &&
		                std::equal(original.begin(), original.end(), code.getCode()) &&
		                std::equal(original_trampoline.begin(), original_trampoline.end(),
		                           code.getCode() + code_size),
		      "disabled instruction patching modified executable code or trampolines");
		if (destination == 2 && source == 1) {
			// Fail initially, after the RIP-relative constant reference, and inside its literal.
			for (const uint64_t capacity: {1, 48, 80}) {
				register_module(capacity);
				const auto exhausted = Loader::PatchGuestInstructions(
				    mapping, code.getSize(), function_starts, false, true);
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
				const uint64_t expected_traps = capacity == 1 ? 0 : instruction_count;
#else
				const uint64_t expected_traps = instruction_count;
#endif
				Check(test, exhausted.reciprocal_sqrt.found == instruction_count &&
				                exhausted.reciprocal_sqrt.native == 0 &&
				                exhausted.reciprocal_sqrt.trapped == expected_traps,
				      "exhausted reciprocal-root generation lost fallback coverage");
				Check(test, Xbyak::GetError() == 0,
				      "failed trampoline generation leaked Xbyak's thread-local error");
				Check(test, exhausted.reciprocal_sqrt.rejected[static_cast<size_t>(
				                Loader::PatchRejection::TrampolineExhausted)] == instruction_count,
				      "exhausted reciprocal-root generation did not report trampoline exhaustion");
				if (expected_traps == 0) {
					Check(test, std::equal(original.begin(), original.end(), code.getCode()),
					      "unsafe fallback modified a live guest red zone site");
				}
				const auto traps_before = g_instruction_traps;
				function(input.data(), output.data());
				Check(test, static_cast<uint64_t>(g_instruction_traps - traps_before) == expected_traps &&
				                red_zone_intact() &&
				                output[0] == (expected_traps ? expected : std::bit_cast<uint32_t>(native)),
				      "exhaustion fallback changed guest state or failed to execute");
				std::memcpy(reinterpret_cast<void*>(mapping), original.data(), original.size());
			}
			register_module(code_size);
		}
		// Memory protection alone must retain the host's original reciprocal-root result.
		const bool protect_memory = source == 9;
		if (protect_memory) {
			const auto memory_only = Loader::PatchGuestInstructions(
			    mapping, code.getSize(), function_starts, true, false);
			Check(test, Xbyak::GetError() == 0 &&
			                memory_only.reciprocal_sqrt.found == 0 &&
			                memory_only.reciprocal_sqrt.native == 0 &&
			                memory_only.reciprocal_sqrt.trapped == 0 &&
			                memory_only.patched_memory_instruction_count > 0,
			      "memory protection enabled reciprocal-root replacement");
			function(input.data(), output.data());
			Check(test, output[0] == std::bit_cast<uint32_t>(native) && red_zone_intact(),
			      "memory protection changed native reciprocal-root behavior");
			std::memcpy(reinterpret_cast<void*>(mapping), original.data(), original.size());
			register_module(code_size);
		}
		for (const bool trap_fallback: {false, true}) {
			if (trap_fallback) {
				std::memcpy(reinterpret_cast<void*>(mapping), original.data(), original.size());
				register_module(48);
			}
			const bool protect_memory_sites = protect_memory && !trap_fallback;
			const auto patched = Loader::PatchGuestInstructions(
			    mapping, code.getSize(), function_starts, protect_memory_sites, true);
			Check(test, Xbyak::GetError() == 0 &&
			                patched.reciprocal_sqrt.found == instruction_count &&
			                patched.reciprocal_sqrt.native ==
			                    (trap_fallback ? 0 : instruction_count) &&
			                patched.reciprocal_sqrt.trapped ==
			                    (trap_fallback ? instruction_count : 0) &&
			                patched.unrelocatable_memory_instruction_count == 0 &&
			                (protect_memory_sites ? patched.patched_memory_instruction_count > 0
			                                      : patched.patched_memory_instruction_count == 0),
			      "instruction pass lost reciprocal root or memory patch coverage");
			const auto traps_before = g_instruction_traps;
			function(input.data(), output.data());
			Check(test, static_cast<uint64_t>(g_instruction_traps - traps_before) ==
			                (trap_fallback ? instruction_count : 0),
			      "reciprocal-root execution did not match its native/fallback patch count");
			Check(test, (output[72] & 0x8d5u) == 0x45u, "patched instruction corrupted RFLAGS");
			for (int reg = 0; reg < 3; ++reg) {
				if (reg != destination && reg != source) {
					Check(test, std::equal(input.begin() + 8, input.end(), output.begin() + 48 + reg * 8),
					      "patched instruction corrupted an unrelated YMM register");
				}
			}
			Check(test, red_zone_intact(), "patched instruction corrupted the guest red zone");
			Check(test, output[0] == expected, "patched instruction read or wrote the wrong register");
			if (destination != source) {
				Check(test, std::equal(input.begin(), input.begin() + 4, output.begin() + 8),
				      "source lower XMM lanes were corrupted");
			}
			if (source != 9) {
				Check(test, refine(refine(std::bit_cast<float>(output[0]))) == 1.0f,
				      "identity quaternion normalization drifted below one");
			}
			for (size_t i = 0; i < 4; ++i) {
				Check(test, output[4 + i] == 0, "128-bit VEX destination retained upper YMM lanes");
				const auto expected_upper = destination == source ? 0u : input[4 + i];
				Check(test, output[12 + i] == expected_upper, "source upper YMM lanes were corrupted");
			}
			std::printf("[host]    rsqrt xmm%d,xmm%d %s native=%08x patched=%08x\n",
			            destination, source, trap_fallback ? "fallback" : "replacement",
			            std::bit_cast<uint32_t>(native), output[0]);
			if (destination != 2) {
				continue;
			}
			constexpr std::array<std::array<uint32_t, 8>, 4> cases {{
			    {0x00000000, 0x80000000, 0x00000001, 0x80000001,
			     0x7f800000, 0xff800000, 0x7f800000, 0xff800000},
			    {0x7f800000, 0xff800000, 0xbf800000, 0x7fc12345,
			     0x00000000, 0xffc00000, 0xffc00000, 0x7fc12345},
			    {0x7f812345, 0xff812345, 0x40800000, 0x40000000,
			     0x7fc12345, 0xffc12345, 0x3f000000, 0x3f3504f3},
			    {0x00800000, 0x7f7fffff, 0x3f800000, 0x41800000,
			     0x5f000000, 0x1f800000, 0x3f800000, 0x3e800000},
			}};
			for (const auto& values: cases) {
				std::copy_n(values.begin(), 4, input.begin());
				for (uint32_t controls = 0; controls < 8; ++controls) {
					const uint32_t mxcsr = 0x1fa1u | ((controls & 3u) << 13u) | ((controls & 4u) << 4u);
					_mm_setcsr(mxcsr);
					function(input.data(), output.data());
					const auto result_mxcsr = _mm_getcsr();
					_mm_setcsr(restore.mxcsr);
					Check(test, red_zone_intact(), "special-value replacement corrupted the guest red zone");
					Check(test, result_mxcsr == mxcsr, "instruction changed MXCSR controls or exception flags");
					Check(test, std::equal(output.begin(), output.begin() + 4, values.begin() + 4),
					      "special values or round-independent reciprocal roots differ from ISA semantics");
				}
			}
			input.fill(0x3f800000);
		}
	}
	// An indirect branch prevents borrowing neighboring bytes for this four-byte site.
	Xbyak::CodeGenerator unsupported_code(code_size, reinterpret_cast<void*>(mapping));
	Xbyak::Label continuation;
	unsupported_code.vmovups(unsupported_code.ymm1, unsupported_code.ptr[unsupported_code.rdi]);
	unsupported_code.lea(unsupported_code.rax,
	                     unsupported_code.ptr[unsupported_code.rip + continuation]);
	const auto trap_offset = unsupported_code.getSize();
	unsupported_code.vrsqrtps(unsupported_code.xmm1, unsupported_code.xmm1);
	unsupported_code.jmp(unsupported_code.rax);
	unsupported_code.L(continuation);
	unsupported_code.vmovups(unsupported_code.ptr[unsupported_code.rsi], unsupported_code.ymm1);
	unsupported_code.vzeroupper();
	unsupported_code.ret();
	Check(test, Xbyak::GetError() == 0, "failed to generate unsupported-relocation fixture");
	std::vector<uint8_t> expected_fallback(unsupported_code.getCode(), unsupported_code.getCurr());
	expected_fallback[trap_offset + 1] &= ~0x08u;
	register_module(code_size);
	const auto unsupported = Loader::PatchGuestInstructions(
	    mapping, unsupported_code.getSize(), function_starts, false, true);
	Check(test, Xbyak::GetError() == 0 && unsupported.reciprocal_sqrt.found == 1 &&
	                unsupported.reciprocal_sqrt.native == 0 &&
	                unsupported.reciprocal_sqrt.trapped == 1 &&
	                std::equal(expected_fallback.begin(), expected_fallback.end(),
	                           unsupported_code.getCode()),
	      "unsafe native relocation did not select the in-place trap fallback");
	Check(test, unsupported.reciprocal_sqrt.rejected[static_cast<size_t>(
	                Loader::PatchRejection::IndirectBranchFunction)] == 1,
	      "indirect jump fixture did not report its rejection reason");
	const auto traps_before = g_instruction_traps;
	function(input.data(), output.data());
	Check(test, g_instruction_traps == traps_before + 1 && output[0] == 0x3f800000 &&
	                std::all_of(output.begin() + 4, output.begin() + 8,
	                            [](uint32_t lane) { return lane == 0; }),
	      "unsafe native relocation fallback did not execute correctly");
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	CONTEXT context {};
	auto& instruction_pointer = context.Rip;
#else
	ucontext_t context {};
	_libc_fpstate fpstate {};
	context.uc_mcontext.fpregs = &fpstate;
	auto& instruction_pointer = context.uc_mcontext.gregs[REG_RIP];
#endif
	std::array<uint8_t, 16> unknown {0x0f, 0x0b};
	instruction_pointer = reinterpret_cast<uintptr_t>(unknown.data());
	Check(test, !Loader::X64InstructionEmulator::TryEmulate(&context), "unrecognized UD2 was swallowed");
	std::array<uint8_t, 16> unmarked_rsqrt {0xc5, 0xf8, 0x52, 0xd1};
	instruction_pointer = reinterpret_cast<uintptr_t>(unmarked_rsqrt.data());
	Check(test, !Loader::X64InstructionEmulator::TryEmulate(&context) &&
	                instruction_pointer == reinterpret_cast<uintptr_t>(unmarked_rsqrt.data()),
	      "unmarked native reciprocal root was incorrectly emulated");
#if defined(__linux__)
	const auto emulate = [&](std::array<uint8_t, 16> instruction, size_t length) {
		context.uc_mcontext.gregs[REG_RIP] = reinterpret_cast<greg_t>(instruction.data());
		Check(test, Loader::X64InstructionEmulator::TryEmulate(&context), "existing instruction emulation was rejected");
		Check(test, context.uc_mcontext.gregs[REG_RIP] == reinterpret_cast<greg_t>(instruction.data() + length),
		      "existing instruction emulation advanced RIP incorrectly");
	};
	fpstate._xmm[8].element[0] = 0x1234;
	fpstate._xmm[8].element[2] = 0xdeadbeef;
	emulate({0x66, 0x41, 0x0f, 0x78, 0xc0, 8, 4}, 7); // extrq xmm8, 8, 4
	Check(test, fpstate._xmm[8].element[0] == 0x23 && fpstate._xmm[8].element[2] == 0,
	      "SSE4a extraction lost its extended register or upper-half semantics");
	fpstate._xmm[1].element[0] = 0x1234;
	fpstate._xmm[8].element[0] = 0xffffc4c8;
	emulate({0x66, 0x41, 0x0f, 0x79, 0xc8}, 5); // observed fault: extrq xmm1, xmm8
	Check(test, fpstate._xmm[1].element[0] == 0x23 && fpstate._xmm[8].element[0] == 0xffffc4c8,
	      "register EXTRQ lost its source controls, ignored bits, or separate destination");
	fpstate._xmm[11].element[0] = 0x89abcdef;
	fpstate._xmm[11].element[1] = 0x01234567;
	fpstate._xmm[0].element[0] = 0x2010;
	emulate({0x66, 0x44, 0x0f, 0x79, 0xd8}, 5); // extrq xmm11, xmm0
	Check(test, fpstate._xmm[11].element[0] == 0x4567 && fpstate._xmm[11].element[1] == 0,
	      "register EXTRQ lost its extended destination or 64-bit extraction");
	fpstate._xmm[8].element[0] = 0x89abcdef;
	fpstate._xmm[8].element[1] = 0x01234567;
	fpstate._xmm[9].element[0] = 0;
	emulate({0x66, 0x45, 0x0f, 0x79, 0xc1}, 5); // extrq xmm8, xmm9
	Check(test, fpstate._xmm[8].element[0] == 0x89abcdef && fpstate._xmm[8].element[1] == 0x01234567,
	      "register EXTRQ did not interpret zero length as 64 bits");
	fpstate._xmm[3].element[0] = 0xab0408;
	emulate({0x66, 0x0f, 0x79, 0xdb}, 4); // extrq xmm3, xmm3
	Check(test, fpstate._xmm[3].element[0] == 0x40,
	      "register EXTRQ overwrote aliased controls before reading them");
	fpstate._xmm[8].element[0] = 0x1111;
	fpstate._xmm[8].element[2] = 0xdeadbeef;
	fpstate._xmm[9].element[0] = 0xab;
	emulate({0xf2, 0x45, 0x0f, 0x78, 0xc1, 8, 4}, 7); // insertq xmm8, xmm9, 8, 4
	Check(test, fpstate._xmm[8].element[0] == 0x1ab1 && fpstate._xmm[8].element[2] == 0,
	      "SSE4a insertion corrupted its destination lanes or kept bits 127:64 (AMD CPUs zero them)");
	std::array<uint32_t, 8> sha_source {0, 0, 0, 0, 5, 6, 7, 8};
	context.uc_mcontext.gregs[REG_RDI] = reinterpret_cast<greg_t>(sha_source.data());
	for (uint32_t lane = 0; lane < 4; ++lane) {
		fpstate._xmm[8].element[lane] = lane + 1;
	}
	emulate({0x44, 0x0f, 0x38, 0xc9, 0x47, 0x10}, 6); // sha1msg1 xmm8, [rdi+16]
	constexpr std::array<uint32_t, 4> sha_expected {6, 10, 2, 6};
	Check(test, std::equal(sha_expected.begin(), sha_expected.end(), fpstate._xmm[8].element),
	      "SHA emulation lost its memory operand or extended destination register");
	emulate({0x0f, 0x01, 0xfa}, 3); // monitorx
#endif
	std::printf("[host]    %-48s ok\n", test);
}

void TestPackedBitField(bool insert) {
	const char*        test      = insert ? "PackedBitFieldInsert" : "PackedBitFieldExtract";
	constexpr uint64_t code_size = 0x80000;
	const auto         mapping   = Libs::LibKernel::Memory::AllocateProgramMemory(
	    0x904000000, code_size * 2, Common::VirtualMemory::Mode::ExecuteReadWrite, "bitfield_test");
	Check(test, mapping != 0, "failed to allocate SSE4a bitfield test code");
	InstructionTestScope restore {mapping, code_size * 2};
	restore.InstallHandler(test);
	const bool host_sse4a      = Xbyak::util::Cpu().has(Xbyak::util::Cpu::tSSE4a);
	const auto register_module = [&](uint64_t capacity) {
		Loader::RegisterGuestInstructionPatchModule(reinterpret_cast<void*>(mapping), code_size,
		                                            reinterpret_cast<void*>(mapping + code_size),
		                                            capacity);
	};
	// Xbyak has no SSE4a bitfield mnemonics. A negative source selects the immediate form.
	const auto emit_bit_field = [insert](Xbyak::CodeGenerator& code, int destination, int source,
	                                     uint8_t length = 0, uint8_t index = 0) {
		const bool immediate = source < 0;
		if (insert && immediate) {
			source = 9;
		}
		code.db(insert ? 0xf2 : 0x66);
		const int rex = source < 0 ? (destination >> 3) : ((destination >> 3) << 2) | (source >> 3);
		if (rex != 0) {
			code.db(0x40 | rex);
		}
		code.db(0x0f);
		code.db(immediate ? 0x78 : 0x79);
		code.db(source < 0 ? 0xc0 | (destination & 7)
		                   : 0xc0 | ((destination & 7) << 3) | (source & 7));
		if (immediate) {
			code.db(length);
			code.db(index);
		}
	};
	// Copy individual source bits so the oracle is independent of the emitter's shift/mask.
	const auto extract = [](uint64_t value, uint32_t length, uint32_t index) {
		const uint32_t count  = (length & 63u) == 0 ? 64 : length & 63u;
		const uint32_t first  = index & 63u;
		uint64_t       result = 0;
		for (uint32_t bit = 0; bit < count && first + bit < 64; ++bit) {
			result |= ((value >> (first + bit)) & 1u) << bit;
		}
		return result;
	};
	const auto insert_bits = [](uint64_t destination, uint64_t source, uint32_t length,
	                            uint32_t index) {
		const uint32_t count = (length & 63u) == 0 ? 64 : length & 63u;
		const uint32_t first = index & 63u;
		for (uint32_t bit = 0; bit < count && first + bit < 64; ++bit) {
			const uint64_t mask = uint64_t {1} << (first + bit);
			destination         = (destination & ~mask) | (((source >> bit) & 1u) << (first + bit));
		}
		return destination;
	};
	struct Result {
		std::array<uint64_t, 4>  destination;
		std::array<uint64_t, 4>  source;
		std::array<uint64_t, 13> gprs;
		uint64_t                 flags;
		uint64_t                 stack_before;
		uint64_t                 stack_after;
		std::array<uint64_t, 16> red_zone;
	};
	constexpr uint64_t             gpr_sentinel      = 0x8192a3b4c5d6e700ull;
	constexpr uint64_t             red_zone_sentinel = 0xa1b2c3d4e5f60000ull;
	std::array<uint64_t, 12>       input {0,
	                                      0xdeadbeef12345678,
	                                      0x8877665544332211,
	                                      0x1122334455667788,
	                                      0,
	                                      0x123456789abcdef0,
	                                      0x13579bdf2468ace0,
	                                      0xfdb97531eca86420,
	                                      0x3f8000003f800000,
	                                      0x3f8000003f800000,
	                                      0x3f8000003f800000,
	                                      0x3f8000003f800000};
	const std::array<uintptr_t, 1> function_starts {mapping};
	using GuestFunction = void(KYTY_SYSV_ABI*)(const uint64_t*, void*);
	const auto function = reinterpret_cast<GuestFunction>(mapping);
	for (const auto registers: {std::array {1, 8}, std::array {8, 9}, std::array {3, 3},
	                            std::array {15, 0}, std::array {8, -1}}) {
		const auto           destination = registers[0];
		const auto           source      = insert && registers[1] < 0 ? 9 : registers[1];
		const bool           immediate   = registers[1] < 0;
		Xbyak::CodeGenerator code(code_size, reinterpret_cast<void*>(mapping));
		const std::array     saved {code.rbx, code.rbp, code.r12, code.r13, code.r14, code.r15};
		const std::array gprs {code.rax, code.rcx, code.rdx, code.rbx, code.rbp, code.r8, code.r9,
		                       code.r10, code.r11, code.r12, code.r13, code.r14, code.r15};
		for (const auto& reg: saved) {
			code.push(reg);
		}
		code.vmovups(Xbyak::Ymm(destination), code.ptr[code.rdi]);
		if (source >= 0 && source != destination) {
			code.vmovups(Xbyak::Ymm(source), code.ptr[code.rdi + 32]);
		}
		for (uint32_t offset = 8; offset <= 128; offset += 8) {
			code.mov(code.rax, red_zone_sentinel | offset);
			code.mov(code.qword[code.rsp - offset], code.rax);
		}
		code.mov(code.eax, 0x7fffffff);
		code.add(code.eax, 1);
		code.stc(); // CF, PF, AF, SF and OF set; ZF clear.
		for (size_t index = 0; index < gprs.size(); ++index) {
			code.mov(gprs[index], gpr_sentinel | index);
		}
		code.mov(code.qword[code.rsi + offsetof(Result, stack_before)], code.rsp);
		emit_bit_field(code, destination, registers[1], 0xc8, 0xc4);
		code.mov(code.qword[code.rsi + offsetof(Result, stack_after)], code.rsp);
		for (size_t index = 0; index < gprs.size(); ++index) {
			code.mov(code.qword[code.rsi + offsetof(Result, gprs) + index * 8], gprs[index]);
		}
		code.lea(code.rsp, code.ptr[code.rsp - 128]);
		code.pushfq();
		code.pop(code.rax);
		code.lea(code.rsp, code.ptr[code.rsp + 128]);
		code.mov(code.qword[code.rsi + offsetof(Result, flags)], code.rax);
		for (uint32_t offset = 8; offset <= 128; offset += 8) {
			code.mov(code.rax, code.qword[code.rsp - offset]);
			code.mov(code.qword[code.rsi + offsetof(Result, red_zone) + offset - 8], code.rax);
		}
		code.vmovups(code.ptr[code.rsi + offsetof(Result, destination)], Xbyak::Ymm(destination));
		code.vmovups(code.ptr[code.rsi + offsetof(Result, source)],
		             Xbyak::Ymm(source < 0 ? destination : source));
		code.vzeroupper();
		for (auto reg = saved.rbegin(); reg != saved.rend(); ++reg) {
			code.pop(*reg);
		}
		code.ret();
		Check(test, Xbyak::GetError() == 0, "failed to generate SSE4a bitfield state fixture");
		const std::vector<uint8_t> original(code.getCode(), code.getCurr());
		register_module(code_size);
		const std::vector<uint8_t> trampoline(code.getCode() + code_size,
		                                      code.getCode() + code_size * 2);
		const auto                 disabled =
		    Loader::PatchGuestInstructions(mapping, code.getSize(), function_starts, false, false);
		Check(test,
		      disabled.extrq.found == 0 && disabled.insertq.found == 0 &&
		          std::equal(original.begin(), original.end(), code.getCode()) &&
		          std::equal(trampoline.begin(), trampoline.end(), code.getCode() + code_size),
		      "disabled AMD patching changed SSE4a bitfield code or trampolines");
		for (const bool fallback: {false, true}) {
			if (insert && fallback) {
				continue; // INSERTQ always uses the trap path.
			}
			std::memcpy(reinterpret_cast<void*>(mapping), original.data(), original.size());
			register_module(fallback ? 32 : code_size);
			const auto patched = Loader::PatchGuestInstructions(mapping, code.getSize(),
			                                                    function_starts, false, true);
			const auto counts  = insert ? patched.insertq : patched.extrq;
			if (host_sse4a) {
				Check(test,
				      counts.found == 0 &&
				          std::equal(original.begin(), original.end(), code.getCode()),
				      "SSE4a host received unnecessary SSE4a bitfield patches");
				std::printf("[host]    %-48s skipped (native SSE4a host)\n", test);
				return;
			}
			std::printf("[host]    bitfield xmm%d,%d %s found=%" PRIu64 " native=%" PRIu64
			            " trapped=%" PRIu64 "\n",
			            destination, source, fallback ? "fallback" : "replacement", counts.found,
			            counts.native, counts.trapped);
			Check(test,
			      Xbyak::GetError() == 0 && counts.found == 1 && counts.Skipped() == 0 &&
			          counts.native == (fallback || insert ? 0u : 1u) &&
			          counts.trapped == (fallback || insert ? 1u : 0u),
			      "SSE4a bitfield native/fallback patch counts differ");
			const auto traps_before = g_instruction_traps;
			uint64_t   calls        = 0;
			for (uint32_t length = 0; length < 64; ++length) {
				for (uint32_t index = 0; index < 64; ++index) {
					if (immediate && (length != 8 || index != 4)) {
						continue;
					}
					for (const uint64_t pattern: {UINT64_MAX, uint64_t {0x0123456789abcdef}}) {
						const uint64_t controls = (pattern & ~uint64_t {0xffff}) |
						                          ((index | 0xc0u) << 8) | (length | 0xc0u);
						input[0] = !insert && source == destination ? controls : pattern;
						input[4] = insert ? ~pattern : controls;
						if (insert) {
							input[source == destination ? 1 : 5] = controls;
						}
						Result output {};
						_mm_setcsr(0x5fa5);
						function(input.data(), &output);
						const auto mxcsr = _mm_getcsr();
						_mm_setcsr(restore.mxcsr);
						++calls;
						// Match AMD's zeroed XMM upper quadword, while preserving YMM bits 255:128.
						Check(test,
						      output.destination[0] ==
						              (insert ? insert_bits(input[0],
						                                    input[source == destination ? 0 : 4],
						                                    length, index)
						                      : extract(input[0], length, index)) &&
						          output.destination[1] == 0 &&
						          output.destination[2] == input[2] &&
						          output.destination[3] == input[3],
						      "SSE4a bitfield result or destination lanes differ");
						Check(test,
						      source < 0 || source == destination
						          ? output.source == output.destination
						          : std::equal(output.source.begin(), output.source.end(),
						                       input.begin() + 4),
						      "SSE4a bitfield changed its separate source register");
						Check(test,
						      mxcsr == 0x5fa5 && (output.flags & 0x8d5u) == 0x895u &&
						          output.stack_before == output.stack_after,
						      "SSE4a bitfield changed MXCSR, RFLAGS or RSP");
						for (size_t reg = 0; reg < output.gprs.size(); ++reg) {
							Check(test, output.gprs[reg] == (gpr_sentinel | reg),
							      "SSE4a bitfield corrupted a guest GPR");
						}
						for (size_t slot = 0; slot < output.red_zone.size(); ++slot) {
							Check(test,
							      output.red_zone[slot] == (red_zone_sentinel | ((slot + 1) * 8)),
							      "SSE4a bitfield corrupted the guest red zone");
						}
					}
				}
			}
			Check(test,
			      static_cast<uint64_t>(g_instruction_traps - traps_before) ==
			          (fallback || insert ? calls : 0),
			      "SSE4a bitfield execution did not match native/fallback selection");
		}
	}
	if (insert) {
		std::printf("[host]    %-48s ok (all 4096 length/index pairs)\n", test);
		return;
	}

	// Cover every immediate length/index pair without re-decoding thousands of large fixtures.
	Xbyak::CodeGenerator   code(code_size, reinterpret_cast<void*>(mapping));
	std::vector<uintptr_t> starts;
	for (uint32_t length = 0; length < 64; ++length) {
		for (uint32_t index = 0; index < 64; ++index) {
			starts.push_back(mapping + code.getSize());
			code.vmovups(code.ymm8, code.ptr[code.rdi]);
			emit_bit_field(code, 8, -1, length | 0xc0, index | 0xc0);
			code.vmovups(code.ptr[code.rsi], code.ymm8);
			code.vzeroupper();
			code.ret();
		}
	}
	Check(test, Xbyak::GetError() == 0, "failed to generate exhaustive immediate EXTRQ fixture");
	const std::vector<uint8_t> original(code.getCode(), code.getCurr());
	for (const bool fallback: {false, true}) {
		std::memcpy(reinterpret_cast<void*>(mapping), original.data(), original.size());
		register_module(fallback ? 1 : code_size);
		const auto counts =
		    Loader::PatchGuestInstructions(mapping, code.getSize(), starts, false, true).extrq;
		Check(test,
		      Xbyak::GetError() == 0 && counts.found == starts.size() && counts.Skipped() == 0 &&
		          counts.native == (fallback ? 0 : starts.size()) &&
		          counts.trapped == (fallback ? starts.size() : 0),
		      "immediate EXTRQ coverage was lost");
		const auto traps_before = g_instruction_traps;
		for (size_t entry = 0; entry < starts.size(); ++entry) {
			for (const uint64_t pattern: {UINT64_MAX, uint64_t {0x0123456789abcdef}}) {
				input[0] = pattern;
				std::array<uint64_t, 4> output {};
				reinterpret_cast<GuestFunction>(starts[entry])(input.data(), output.data());
				Check(test,
				      output[0] == extract(pattern, entry / 64, entry % 64) && output[1] == 0 &&
				          output[2] == input[2] && output[3] == input[3],
				      "immediate EXTRQ bit slice differs");
			}
		}
		Check(test,
		      static_cast<uint64_t>(g_instruction_traps - traps_before) ==
		          (fallback ? starts.size() * 2 : 0),
		      "immediate EXTRQ did not execute its selected path");
	}

	// An indirect branch prevents relocating this four-byte register form; retain its natural trap.
	code.reset();
	Xbyak::Label continuation;
	code.vmovups(code.ymm1, code.ptr[code.rdi]);
	code.vmovups(code.ymm2, code.ptr[code.rdi + 32]);
	code.lea(code.rax, code.ptr[code.rip + continuation]);
	emit_bit_field(code, 1, 2);
	code.jmp(code.rax);
	code.L(continuation);
	code.vmovups(code.ptr[code.rsi], code.ymm1);
	code.vzeroupper();
	code.ret();
	Check(test, Xbyak::GetError() == 0, "failed to generate unrelocatable EXTRQ fixture");
	const std::vector<uint8_t> unsafe_original(code.getCode(), code.getCurr());
	register_module(code_size);
	const auto unsafe =
	    Loader::PatchGuestInstructions(mapping, code.getSize(), function_starts, false, true).extrq;
	Check(test,
	      unsafe.found == 1 && unsafe.native == 0 && unsafe.trapped == 1 &&
	          std::equal(unsafe_original.begin(), unsafe_original.end(), code.getCode()),
	      "unrelocatable EXTRQ did not retain its natural trap");
	input[0] = 0x0123456789abcdef;
	input[4] = 0xffffc4c8;
	std::array<uint64_t, 8> output {};
	const auto              traps_before = g_instruction_traps;
	function(input.data(), output.data());
	Check(test, g_instruction_traps == traps_before + 1 && output[0] == extract(input[0], 8, 4),
	      "unrelocatable EXTRQ fallback did not execute");

	// Neighboring replacement kinds must share the same relocation/fallback span safely.
	code.reset();
	code.vmovups(code.ymm1, code.ptr[code.rdi]);
	code.vmovups(code.ymm2, code.ptr[code.rdi + 32]);
	code.vmovups(code.ymm3, code.ptr[code.rdi + 64]);
	emit_bit_field(code, 1, 2);
	code.vrsqrtps(code.xmm4, code.xmm3);
	code.vmovups(code.ptr[code.rsi], code.ymm1);
	code.vmovups(code.ptr[code.rsi + 32], code.ymm4);
	code.vzeroupper();
	code.ret();
	Check(test, Xbyak::GetError() == 0, "failed to generate mixed AMD instruction fixture");
	const std::vector<uint8_t> mixed_original(code.getCode(), code.getCurr());
	for (const bool fallback: {false, true}) {
		std::memcpy(reinterpret_cast<void*>(mapping), mixed_original.data(), mixed_original.size());
		register_module(fallback ? 48 : code_size);
		const auto mixed =
		    Loader::PatchGuestInstructions(mapping, code.getSize(), function_starts, false, true);
		for (const auto counts: {mixed.extrq, mixed.reciprocal_sqrt}) {
			Check(test,
			      counts.found == 1 && counts.native == (fallback ? 0u : 1u) &&
			          counts.trapped == (fallback ? 1u : 0u),
			      "mixed AMD instruction counts differ");
		}
		const auto before = g_instruction_traps;
		function(input.data(), output.data());
		Check(test,
		      g_instruction_traps == before + (fallback ? 2 : 0) &&
		          output[0] == extract(input[0], 8, 4) && output[4] == 0x3f8000003f800000 &&
		          output[5] == 0x3f8000003f800000 && output[6] == 0 && output[7] == 0,
		      "mixed native/fallback AMD instructions lost their results");
	}
	std::printf("[host]    %-48s ok (all 4096 length/index pairs)\n", test);
}

// VRSQRTPS in functions with indirect jumps: tail calls and resolvable jump tables keep the site
// native; an indirect jump that may land inside the function still forces the in-place trap.
void TestPackedReciprocalSquareRootIndirectBranches() {
	const char*        test            = "PackedReciprocalSquareRootIndirectBranches";
	constexpr uint64_t code_size       = 0x4000;
	constexpr uint64_t allocation_size = code_size * 2;
	constexpr uint32_t second_function = 0x400;
	constexpr uint32_t table_offset    = 0x1000;
	const auto         mapping         = Libs::LibKernel::Memory::AllocateProgramMemory(
        0x908000000, allocation_size, Common::VirtualMemory::Mode::ExecuteReadWrite,
        "rsqrt_indirect_test");
	Check(test, mapping != 0, "failed to allocate instruction test code");
	InstructionTestScope restore {mapping, allocation_size};
	restore.InstallHandler(test);
	using GuestFunction = void(KYTY_SYSV_ABI*)(const uint32_t*, uint32_t*, uint64_t);
	const auto function = reinterpret_cast<GuestFunction>(mapping);

	using Loader::PatchRejection;
	struct Expectation {
		bool           native;
		PatchRejection reason; // Only meaningful when !native.
	};
	// Patches the generated code and runs it for each (index, marker): VRSQRTPS must produce
	// 1/sqrt(4) with zeroed upper lanes, and a non-zero marker must appear in output[16].
	const auto run_case = [&](const char* name, Xbyak::CodeGenerator& code, uint32_t segment_size,
	                          Expectation                                expect,
	                          std::vector<std::pair<uint32_t, uint32_t>> index_markers) {
		const std::vector<uintptr_t> starts {mapping, mapping + second_function};
		if (Xbyak::GetError() != 0) {
			std::printf("[host]    rsqrt indirect %s: %s\n", name,
			            Xbyak::ConvertErrorToString(Xbyak::GetError()));
		}
		Check(test, Xbyak::GetError() == 0, "failed to generate indirect-branch fixture");
		Check(test, Common::VirtualMemory::FlushInstructionCache(mapping, code.getSize()),
		      "failed to flush generated instruction test code");
		Loader::RegisterGuestInstructionPatchModule(
		    reinterpret_cast<void*>(mapping), code_size,
		    reinterpret_cast<void*>(mapping + code_size), code_size);
		const auto  patched = Loader::PatchGuestInstructions(mapping, segment_size, starts, false, true);
		const auto& counts  = patched.reciprocal_sqrt;
		uint64_t    rejected_total = 0;
		for (const auto reason_count: counts.rejected) {
			rejected_total += reason_count;
		}
		std::printf("[host]    rsqrt indirect %-26s native=%" PRIu64 " trapped=%" PRIu64 "\n", name,
		            counts.native, counts.trapped);
		Check(test, counts.found == 1 && counts.Skipped() == 0 &&
		                counts.native == (expect.native ? 1u : 0u) &&
		                counts.trapped == (expect.native ? 0u : 1u),
		      "indirect-branch fixture has the wrong native/trapped counts");
		Check(test, rejected_total == (expect.native ? 0u : 1u) &&
		                (expect.native ||
		                 counts.rejected[static_cast<size_t>(expect.reason)] == 1),
		      "indirect-branch fixture has the wrong rejection reason");
		std::array<uint32_t, 16> input {};
		std::array<uint32_t, 32> output {};
		input.fill(0x3f800000);
		input[0]                = 0x40800000; // 1/sqrt(4) = 0.5 exactly
		const auto traps_before = g_instruction_traps;
		for (const auto& [index, marker]: index_markers) {
			output.fill(0xdeadbeef);
			function(input.data(), output.data(), index);
			Check(test, output[0] == 0x3f000000 && output[1] == 0x3f800000 &&
			                output[2] == 0x3f800000 && output[3] == 0x3f800000,
			      "indirect-branch fixture computed the wrong reciprocal root");
			Check(test, output[4] == 0 && output[5] == 0 && output[6] == 0 && output[7] == 0,
			      "indirect-branch fixture kept upper YMM lanes");
			if (marker != 0) {
				Check(test, output[16] == marker, "jump table selected the wrong path");
			}
		}
		Check(test, static_cast<uint64_t>(g_instruction_traps - traps_before) ==
		                (expect.native ? 0u : index_markers.size()),
		      "indirect-branch fixture trapped (or failed to trap) unexpectedly");
	};
	const auto start_fresh = [&] {
		std::memset(reinterpret_cast<void*>(mapping), 0xcc, allocation_size);
	};
	const auto pad_to = [](Xbyak::CodeGenerator& code, uint32_t offset) {
		while (code.getSize() < offset) {
			code.db(0xcc);
		}
	};
	// The tail-call target is a separate function: store YMM1 and return to the caller.
	const auto emit_second_function = [&](Xbyak::CodeGenerator& code, Xbyak::Label* label) {
		pad_to(code, second_function);
		if (label != nullptr) {
			code.L(*label);
		}
		code.vmovups(code.ptr[code.rsi], Xbyak::Ymm(1));
		code.vzeroupper();
		code.ret();
	};
	const auto entry = [](uint32_t target) {
		return static_cast<uint32_t>(static_cast<int32_t>(target) -
		                             static_cast<int32_t>(table_offset));
	};

	{ // JMP [rip+cell]: loads one code pointer, no index register.
		start_fresh();
		Xbyak::CodeGenerator code(code_size, reinterpret_cast<void*>(mapping));
		Xbyak::Label         cell;
		code.vmovups(Xbyak::Ymm(1), code.ptr[code.rdi]);
		code.vrsqrtps(Xbyak::Xmm(1), Xbyak::Xmm(1));
		code.jmp(code.ptr[code.rip + cell]);
		emit_second_function(code, nullptr);
		pad_to(code, 0x800);
		code.L(cell);
		code.dq(mapping + second_function);
		run_case("tail jmp [rip+cell]", code, 0x800, {true, {}}, {{0, 0}});
	}
	{ // JMP [rax+8]: a vtable tail call.
		start_fresh();
		Xbyak::CodeGenerator code(code_size, reinterpret_cast<void*>(mapping));
		Xbyak::Label         cell;
		code.vmovups(Xbyak::Ymm(1), code.ptr[code.rdi]);
		code.vrsqrtps(Xbyak::Xmm(1), Xbyak::Xmm(1));
		code.lea(code.rax, code.ptr[code.rip + cell]);
		code.jmp(code.ptr[code.rax + 8]);
		emit_second_function(code, nullptr);
		pad_to(code, 0x800);
		code.L(cell);
		code.dq(0);
		code.dq(mapping + second_function);
		run_case("tail jmp [rax+8]", code, 0x800, {true, {}}, {{0, 0}});
	}
	{ // JMP reg after POP RBP: the frame is gone, so the target is another function.
		start_fresh();
		Xbyak::CodeGenerator code(code_size, reinterpret_cast<void*>(mapping));
		Xbyak::Label         target;
		code.push(code.rbp);
		code.mov(code.rbp, code.rsp);
		code.vmovups(Xbyak::Ymm(1), code.ptr[code.rdi]);
		code.vrsqrtps(Xbyak::Xmm(1), Xbyak::Xmm(1));
		code.lea(code.rax, code.ptr[code.rip + target]);
		code.pop(code.rbp);
		code.jmp(code.rax);
		emit_second_function(code, &target);
		run_case("tail pop rbp; jmp rax", code, 0x800, {true, {}}, {{0, 0}});
	}
	{ // A branch into the jump after POP RBP: not provably a tail call.
		start_fresh();
		Xbyak::CodeGenerator code(code_size, reinterpret_cast<void*>(mapping));
		Xbyak::Label         target;
		Xbyak::Label         join;
		code.push(code.rbp);
		code.mov(code.rbp, code.rsp);
		code.vmovups(Xbyak::Ymm(1), code.ptr[code.rdi]);
		code.vrsqrtps(Xbyak::Xmm(1), Xbyak::Xmm(1));
		code.lea(code.rax, code.ptr[code.rip + target]);
		code.test(code.edx, code.edx);
		code.jnz(join);
		code.pop(code.rbp);
		code.L(join);
		code.jmp(code.rax);
		emit_second_function(code, &target);
		run_case("jmp rax, branch target", code, 0x800,
		         {false, PatchRejection::IndirectBranchFunction}, {{0, 0}});
	}
	{ // Indexed JMP [rcx+rdx*8]: an absolute jump table can land inside the function.
		start_fresh();
		Xbyak::CodeGenerator code(code_size, reinterpret_cast<void*>(mapping));
		Xbyak::Label         table;
		code.vmovups(Xbyak::Ymm(1), code.ptr[code.rdi]);
		code.vrsqrtps(Xbyak::Xmm(1), Xbyak::Xmm(1));
		code.lea(code.rcx, code.ptr[code.rip + table]);
		code.jmp(code.ptr[code.rcx + code.rdx * 8]);
		const uint32_t path = code.getSize();
		code.mov(code.dword[code.rsi + 64], 11);
		code.vmovups(code.ptr[code.rsi], Xbyak::Ymm(1));
		code.vzeroupper();
		code.ret();
		emit_second_function(code, nullptr);
		pad_to(code, 0x800);
		code.L(table);
		code.dq(mapping + path);
		run_case("indexed jmp [rcx+rdx*8]", code, 0x800,
		         {false, PatchRejection::IndirectBranchFunction}, {{0, 11}});
	}

	// Bounded relative jump tables (movsxd/add/jmp) sit in read-only data after the code, outside
	// the executable segment but inside the module.
	enum class TableForm { IndexCopy, SelfCopyWithGap, ForeignTarget };
	const auto jump_table_case = [&](const char* name, TableForm form) {
		start_fresh();
		Xbyak::CodeGenerator code(code_size, reinterpret_cast<void*>(mapping));
		Xbyak::Label         table;
		Xbyak::Label         fallback;
		Xbyak::Label         done;
		code.vmovups(Xbyak::Ymm(1), code.ptr[code.rdi]);
		code.vrsqrtps(Xbyak::Xmm(1), Xbyak::Xmm(1));
		code.cmp(code.edx, 1);
		code.ja(fallback);
		if (form == TableForm::SelfCopyWithGap) {
			code.mov(code.edx, code.edx); // Zero-extends the tested index.
			code.lea(code.rcx, code.ptr[code.rip + table]);
			code.movsxd(code.rax, code.dword[code.rcx + code.rdx * 4]);
			code.mov(code.r8d, 7); // Unrelated work scheduled between the load and the add.
		} else {
			code.mov(code.eax, code.edx); // The load indexes a copy of the tested register.
			code.lea(code.rcx, code.ptr[code.rip + table]);
			code.movsxd(code.rax, code.dword[code.rcx + code.rax * 4]);
		}
		code.add(code.rax, code.rcx);
		code.jmp(code.rax);
		const uint32_t path0 = code.getSize();
		code.mov(code.dword[code.rsi + 64], 11);
		code.jmp(done);
		const uint32_t path1 = code.getSize();
		code.mov(code.dword[code.rsi + 64], 22);
		code.jmp(done);
		code.L(fallback);
		code.mov(code.dword[code.rsi + 64], 99);
		code.L(done);
		code.vmovups(code.ptr[code.rsi], Xbyak::Ymm(1));
		code.vzeroupper();
		code.ret();
		emit_second_function(code, nullptr);
		pad_to(code, table_offset);
		code.L(table);
		code.dd(entry(path0));
		code.dd(entry(form == TableForm::ForeignTarget ? second_function : path1));
		if (form == TableForm::ForeignTarget) {
			// The second entry leaves the function, so the table is not trusted.
			run_case(name, code, second_function, {false, PatchRejection::IndirectBranchFunction},
			         {{0, 11}});
		} else {
			run_case(name, code, second_function, {true, {}}, {{0, 11}, {1, 22}, {5, 99}});
		}
	};
	jump_table_case("jump table, index copy", TableForm::IndexCopy);
	jump_table_case("jump table, self copy+gap", TableForm::SelfCopyWithGap);
	jump_table_case("jump table, foreign target", TableForm::ForeignTarget);
	std::printf("[host]    %-48s ok\n", test);
}

void TestPackedBitFieldExtract() {
	TestPackedBitField(false);
}

void TestPackedBitFieldInsert() {
	TestPackedBitField(true);
}

void TestCpuExtensionPatches() {
	const char*        test      = "CpuExtensionPatches";
	constexpr uint64_t code_size = 0x4000;
	const auto         mapping   = Libs::LibKernel::Memory::AllocateProgramMemory(
	    0x906000000, code_size * 2, Common::VirtualMemory::Mode::ExecuteReadWrite,
	    "cpu_extension_test");
	Check(test, mapping != 0, "failed to allocate CPU extension fixture");
	InstructionTestScope restore {mapping, code_size * 2};
	restore.InstallHandler(test);
	const auto                     host = Loader::GetGuestInstructionHostFeatures();
	const std::array<uintptr_t, 1> starts {mapping};
	const auto                     register_module = [&](uint64_t capacity) {
		std::memset(reinterpret_cast<void*>(mapping + code_size), 0, code_size);
		Loader::RegisterGuestInstructionPatchModule(reinterpret_cast<void*>(mapping), code_size,
		                                            reinterpret_cast<void*>(mapping + code_size),
		                                            capacity);
	};
	Xbyak::CodeGenerator code(code_size, reinterpret_cast<void*>(mapping));
	using GuestFunction = void(KYTY_SYSV_ABI*)(const uint64_t*, uint64_t*);
	const auto function = reinterpret_cast<GuestFunction>(mapping);
	for (const bool writes_rsp: {false, true}) {
		code.reset();
		code.push(code.r12);
		code.mov(code.r12, code.rsp);
		code.vmovups(code.ymm8, code.ptr[code.rdi]);
		code.vmovups(code.ymm9, code.ptr[code.rdi + 32]);
		code.mov(code.r10, 0x123456789abcdef0ull);
		code.mov(code.qword[code.rsp - 8], code.r10);
		code.clwb(code.ptr[code.rsp - 8]);
		for (const uint8_t byte: {0xf2, 0x45, 0x0f, 0x79, 0xc1}) {
			code.db(byte); // INSERTQ xmm8,xmm9
		}
		code.db(0xf3); // RDPID rax/rsp
		code.db(0x48);
		code.db(0x0f);
		code.db(0xc7);
		code.db(writes_rsp ? 0xfc : 0xf8);
		if (writes_rsp) {
			code.mov(code.rax, code.rsp);
			code.mov(code.rsp, code.r12);
		}
		code.mov(code.qword[code.rsi], code.rax);
		code.mov(code.rax, code.qword[code.rsp - 8]);
		code.mov(code.qword[code.rsi + 8], code.rax);
		code.vmovups(code.ptr[code.rsi + 16], code.ymm8);
		code.vzeroupper();
		code.pop(code.r12);
		code.ret();
		Check(test, Xbyak::GetError() == 0, "failed to generate mixed CPU extension fixture");
		const std::vector<uint8_t> original(code.getCode(), code.getCurr());
		register_module(code_size);
		const auto disabled =
		    Loader::PatchGuestInstructions(mapping, code.getSize(), starts, false, false, {});
		Check(test,
		      disabled.insertq.found == 0 && disabled.rdpid.found == 0 &&
		          disabled.clwb.found == 0 &&
		          std::equal(original.begin(), original.end(), code.getCode()) &&
		          std::all_of(code.getCode() + code_size, code.getCode() + code_size * 2,
		                      [](uint8_t byte) { return byte == 0; }),
		      "disabled AMD option changed CPU extension code or trampolines");
		const auto supported = Loader::PatchGuestInstructions(mapping, code.getSize(), starts,
		                                                      false, true, {true, true, true});
		Check(test,
		      supported.insertq.found == 0 && supported.rdpid.found == 0 &&
		          supported.clwb.found == 0 &&
		          std::equal(original.begin(), original.end(), code.getCode()),
		      "available host CPU extensions were unnecessarily patched");
		const auto enabled =
		    Loader::PatchGuestInstructions(mapping, code.getSize(), starts, false, true, {});
		Check(test,
		      enabled.clwb.found == 1 && enabled.clwb.native == 1 && enabled.clwb.trapped == 0 &&
		          enabled.insertq.found == 1 && enabled.insertq.native == 0 &&
		          enabled.insertq.trapped == 1 && enabled.rdpid.found == 1 &&
		          enabled.rdpid.native == 0 && enabled.rdpid.trapped == 1,
		      "mixed native CLWB and trapped INSERTQ/RDPID counts differ");
		// Verify the actual stack-relative CLFLUSH operand, since flushing the wrong mapped
		// cache line would otherwise leave the sentinel unchanged too.
		ZydisDecoder decoder {};
		Check(test,
		      ZYAN_SUCCESS(
		          ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64)),
		      "failed to initialize decoder");
		bool found_flush = false;
		for (size_t offset = 0; offset < 512 && !found_flush;) {
			ZydisDecodedInstruction instruction {};
			ZydisDecodedOperand     operands[ZYDIS_MAX_OPERAND_COUNT] {};
			Check(test,
			      ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, code.getCode() + code_size + offset,
			                                          code_size - offset, &instruction, operands)),
			      "failed to decode CPU extension trampoline");
			if (instruction.mnemonic == ZYDIS_MNEMONIC_CLFLUSH) {
				found_flush = true;
				Check(test,
				      operands[0].mem.base == ZYDIS_REGISTER_RSP &&
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
				          operands[0].mem.disp.value == 120,
#else
				          operands[0].mem.disp.value == -8,
#endif
				      "CLWB replacement did not preserve its guest stack address");
			}
			offset += instruction.length;
		}
		Check(test, found_flush, "CLWB native replacement did not emit CLFLUSH");
		const std::array<uint64_t, 8> input {0x1111, 0xdeadbeef, 0x12345678, 0x87654321,
		                                     0xab,   0xffffc4c8, 0,          0};
		std::array<uint64_t, 6>       output {};
		bool                          checked_aux = false;
		for (size_t attempt = 0; attempt < 100 && !checked_aux; ++attempt) {
			uint32_t   before = 0;
			uint32_t   after  = 0;
			const auto traps  = g_instruction_traps;
			__rdtscp(&before);
			function(input.data(), output.data());
			__rdtscp(&after);
			Check(test, g_instruction_traps == traps + !host.sse4a + !host.rdpid,
			      "mixed CPU extension fixture used an unexpected trap path");
			// The trap emulator matches AMD's zeroed bits 127:64, not the old sentinel.
			Check(test,
			      output[1] == 0x123456789abcdef0ull && output[2] == 0x1ab1 &&
			          (host.sse4a || output[3] == 0) &&
			          std::equal(output.begin() + 4, output.end(), input.begin() + 2),
			      "mixed CPU extensions corrupted INSERTQ state or the guest red zone");
			if (before == after) {
				Check(test, output[0] == before,
				      "RDPID patch lost TSC_AUX or adjusted its RSP destination");
				checked_aux = true;
			}
		}
		Check(test, checked_aux, "thread migrated repeatedly during patched RDPID comparison");
	}

	code.reset();
	code.clwb(code.ptr[code.rdi]);
	code.ret();
	Check(test, Xbyak::GetError() == 0, "failed to generate exhausted CLWB fixture");
	const std::vector<uint8_t> original(code.getCode(), code.getCurr());
	register_module(1);
	const auto exhausted =
	    Loader::PatchGuestInstructions(mapping, code.getSize(), starts, false, true, {}).clwb;
	Check(test,
	      exhausted.found == 1 && exhausted.native == 0 && exhausted.trapped == 1 &&
	          std::equal(original.begin(), original.end(), code.getCode()) &&
	          Xbyak::GetError() == 0,
	      "exhausted CLWB replacement did not retain its natural trap fallback");
	std::array<uint64_t, 8> data;
	data.fill(0x123456789abcdef0ull);
	const auto traps = g_instruction_traps;
	function(data.data(), nullptr);
	Check(test,
	      g_instruction_traps == traps + !host.clwb &&
	          std::all_of(data.begin(), data.end(),
	                      [](uint64_t value) { return value == 0x123456789abcdef0ull; }),
	      "CLWB direct fallback changed memory or used an unexpected trap path");

	// Force the non-AMD host path even when running on an AMD development machine.
	code.reset();
	code.mov(code.rax, code.rdi);
	code.add(code.rax, 31);
	code.stc();
	code.pushfq();
	code.pop(code.r10);
	code.mov(code.qword[code.rsi], code.r10);
	code.db(0x0f);
	code.db(0x01);
	code.db(0xfc); // CLZERO [RAX], aligned down to 64 bytes
	code.mov(code.qword[code.rsi + 8], code.rax);
	code.pushfq();
	code.pop(code.r10);
	code.mov(code.qword[code.rsi + 16], code.r10);
	code.ret();
	Check(test, Xbyak::GetError() == 0, "failed to generate CLZERO fixture");
	register_module(code_size);
	const auto zero_patch =
	    Loader::PatchGuestInstructions(mapping, code.getSize(), starts, false, true, {}).clzero;
	Check(test, zero_patch.found == 1 && zero_patch.native == 1 && zero_patch.trapped == 0,
	      "CLZERO did not select its native replacement");
	alignas(64) std::array<uint64_t, 24> cache_lines {};
	cache_lines.fill(0x123456789abcdef0ull);
	std::array<uint64_t, 3> zero_result {};
	const auto before_zero_traps = g_instruction_traps;
	function(cache_lines.data() + 8, zero_result.data());
	Check(test, g_instruction_traps == before_zero_traps &&
	                zero_result[0] == zero_result[2] &&
	                zero_result[1] == reinterpret_cast<uintptr_t>(cache_lines.data() + 8) + 31,
	      "CLZERO replacement changed flags or RAX, or took an unexpected exception");
	for (size_t i = 0; i < cache_lines.size(); ++i) {
		Check(test, cache_lines[i] == (i >= 8 && i < 16 ? 0 : 0x123456789abcdef0ull),
		      "CLZERO did not zero exactly the addressed aligned 64-byte cache line");
	}
	std::printf("[host]    %-48s ok\n", test);
}

void TestTimeStampCounterPatches() {
	const char*           test = "TimeStampCounterPatches";
	Config::ConfigOptions options;
	options.printf_direction  = Config::LogDirection::Silent;
	options.guest_tsc_enabled = true;
	Config::Load(options);
	constexpr uint64_t code_size = 0x1000;
	const auto         mapping   = Libs::LibKernel::Memory::AllocateProgramMemory(
	    0x908000000, code_size * 2, Common::VirtualMemory::Mode::ExecuteReadWrite, "tsc_test");
	Check(test, mapping != 0, "failed to allocate TSC fixture");
	InstructionTestScope           restore {mapping, code_size * 2};
	const std::array<uintptr_t, 1> starts {mapping};
	const auto                     multiplier = Libs::LibKernel::KernelGuestTscMultiplier();
	const auto                     patch      = [&](uint64_t capacity, uint64_t tsc_multiplier) {
		Loader::RegisterGuestInstructionPatchModule(reinterpret_cast<void*>(mapping), code_size,
		                                            reinterpret_cast<void*>(mapping + code_size),
		                                            capacity);
		return Loader::PatchGuestInstructions(mapping, code_size, starts, false, false, {},
		                                      tsc_multiplier)
		    .rdtsc;
	};
	Xbyak::CodeGenerator code(code_size, reinterpret_cast<void*>(mapping));
	code.mov(code.r11, 0x0123456789abcdefull);
	code.mov(code.qword[code.rsp - 8], code.r11);
	code.mov(code.rax, UINT64_MAX);
	code.mov(code.rdx, UINT64_MAX);
	code.add(code.rax, 1); // Sets CF, PF, AF and ZF; clears SF and OF.
	code.rdtsc();
	code.mov(code.qword[code.rdi], code.rax);
	code.mov(code.qword[code.rdi + 8], code.rdx);
	code.rdtscp();
	code.mov(code.qword[code.rdi + 16], code.rax);
	code.mov(code.qword[code.rdi + 24], code.rdx);
	code.mov(code.qword[code.rdi + 32], code.rcx);
	code.mov(code.rax, code.qword[code.rsp - 8]);
	code.mov(code.qword[code.rdi + 40], code.rax);
	code.mov(code.qword[code.rdi + 48], code.r11);
	code.pushfq();
	code.pop(code.qword[code.rdi + 56]);
	code.ret();
	Check(test, Xbyak::GetError() == 0, "failed to generate TSC fixture");
	const std::vector<uint8_t> original(code.getCode(), code.getCurr());
	const auto                 unchanged = [&] {
		return std::equal(original.begin(), original.end(), code.getCode());
	};

	const auto disabled = patch(code_size, 0);
	Check(test, disabled.found == 0 && unchanged(), "TSC scaling without a multiplier changed code");
	const auto patched = patch(code_size, multiplier);
	Check(test, patched.found == 2 && patched.native == 2, "RDTSC/RDTSCP were not rewritten");

	using GuestFunction = void(KYTY_SYSV_ABI*)(uint64_t*);
	std::array<uint64_t, 8> output {};
	uint32_t                aux_before = 0;
	uint32_t                aux_after  = 0;
	const auto              before     = Libs::LibKernel::KernelReadTsc();
	__rdtscp(&aux_before);
	reinterpret_cast<GuestFunction>(mapping)(output.data());
	__rdtscp(&aux_after);
	const auto after = Libs::LibKernel::KernelReadTsc();
	Check(test, ((output[0] | output[1] | output[2] | output[3] | output[4]) >> 32u) == 0,
	      "RDTSC/RDTSCP left the upper register halves set");
	const auto rdtsc  = output[0] | (output[1] << 32u);
	const auto rdtscp = output[2] | (output[3] << 32u);
	Check(test, before <= rdtsc && rdtsc <= rdtscp && rdtscp <= after,
	      "guest RDTSC/RDTSCP differ from sceKernelReadTsc()");
	Check(test, aux_before != aux_after || output[4] == aux_before, "RDTSCP lost TSC_AUX");
	Check(test, output[5] == 0x0123456789abcdefull && output[6] == 0x0123456789abcdefull,
	      "TSC rewrite changed the red zone or another register");
	Check(test, (output[7] & 0x8d5u) == 0x55u, "TSC rewrite changed RFLAGS");

	const auto start_tsc  = Libs::LibKernel::KernelReadTsc();
	const auto start_time = std::chrono::steady_clock::now();
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	const auto ticks   = static_cast<double>(Libs::LibKernel::KernelReadTsc() - start_tsc);
	const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time);
	const auto frequency = static_cast<double>(Libs::LibKernel::KernelGetTscFrequency());
	Check(test, frequency == 1600000000 && std::abs(ticks / seconds.count() / frequency - 1) < 0.1,
	      "guest counter does not run at the reported rate");

	// The trap fallback would fit here, but it would read the counter at the host rate.
	std::memcpy(reinterpret_cast<void*>(mapping), original.data(), original.size());
	const auto exhausted = patch(16, multiplier);
	Check(test, exhausted.found == 2 && exhausted.Skipped() == 2 && unchanged(),
	      "RDTSC without trampoline space was not left unpatched");
	options.guest_tsc_enabled = false;
	Config::Load(options);
	std::printf("[host]    %-48s ok\n", test);
}

#endif

#if defined(__x86_64__) || defined(_M_X64)
constexpr int32_t FiberErrorState = -2141650938; // SCE_FIBER_ERROR_STATE
constexpr int32_t FiberErrorPermission = -2141650939;

struct FiberRoundTrip {
	Libs::Fiber::FiberObject* first;
	Libs::Fiber::FiberObject* second;
	std::atomic<bool> running {false};
	std::atomic<bool> release {false};
	int first_errors = 0;
	int second_errors = 0;
	uint32_t first_visits = 0;
	uint32_t second_visits = 0;
	uint64_t first_arg = 0;
	uint64_t second_arg = 0;
};

[[noreturn]] void KYTY_SYSV_ABI FirstFiberEntry(uint64_t initial, uint64_t arg) {
	auto& data = *reinterpret_cast<FiberRoundTrip*>(initial);
	for (;;) {
		Libs::Fiber::FiberObject* self = nullptr;
		data.first_errors |= Libs::Fiber::FiberGetSelf(&self);
		data.first_errors |= self != data.first;
		data.first_errors |= Libs::Fiber::FiberSwitch(self, 0, nullptr) != FiberErrorState;
		if (data.first_errors != 0) {
			__builtin_trap();
		}
		++data.first_visits;
		data.first_arg = arg;
		if (arg == 20) {
			data.running.store(true, std::memory_order_release);
			while (!data.release.load(std::memory_order_acquire)) {
				asm volatile("pause");
			}
		}
		data.first_errors |= Libs::Fiber::FiberSwitch(data.second, arg + 1, &arg);
		if (data.first_errors != 0) {
			__builtin_trap();
		}
		data.first_errors |= Libs::Fiber::FiberReturnToThread(arg + 1, &arg);
	}
}

[[noreturn]] void KYTY_SYSV_ABI SecondFiberEntry(uint64_t initial, uint64_t arg) {
	auto& data = *reinterpret_cast<FiberRoundTrip*>(initial);
	for (;;) {
		Libs::Fiber::FiberObject* self = nullptr;
		data.second_errors |= Libs::Fiber::FiberGetSelf(&self);
		data.second_errors |= self != data.second;
		if (data.second_errors != 0) {
			__builtin_trap();
		}
		++data.second_visits;
		data.second_arg = arg;
		data.second_errors |= Libs::Fiber::FiberSwitch(data.first, arg + 1, &arg);
		if (data.second_errors != 0) {
			__builtin_trap();
		}
	}
}

// Guest FP environment (upstream f399d4818, always on): a new fiber (FIBER_FLAG_SET_FPU_REGS)
// starts with the console's MXCSR, a fiber switch carries each fiber's MXCSR, and the thread gets
// its own back when the fiber returns.
struct FiberFpEnvData {
	Libs::Fiber::FiberObject* first;
	Libs::Fiber::FiberObject* second;
	uint32_t first_start = 0;
	uint32_t second_start = 0;
	uint32_t first_resumed = 0;
};

constexpr uint32_t MxcsrControl(uint32_t value) {
	return value & ~0x3fu;
}

[[noreturn]] void KYTY_SYSV_ABI FpFirstFiberEntry(uint64_t initial, uint64_t /*arg*/) {
	auto& data = *reinterpret_cast<FiberFpEnvData*>(initial);
	data.first_start = MxcsrControl(_mm_getcsr());
	_mm_setcsr(0x7f80); // round toward zero, no FTZ/DAZ
	uint64_t arg = 0;
	(void)Libs::Fiber::FiberSwitch(data.second, 1, &arg);
	data.first_resumed = MxcsrControl(_mm_getcsr());
	for (;;) {
		(void)Libs::Fiber::FiberReturnToThread(2, &arg);
	}
}

[[noreturn]] void KYTY_SYSV_ABI FpSecondFiberEntry(uint64_t initial, uint64_t /*arg*/) {
	auto& data = *reinterpret_cast<FiberFpEnvData*>(initial);
	data.second_start = MxcsrControl(_mm_getcsr());
	_mm_setcsr(0x3f80); // round down
	uint64_t arg = 0;
	for (;;) {
		(void)Libs::Fiber::FiberSwitch(data.first, 3, &arg);
	}
}

void TestFiberFpEnv() {
	const char* test = "FiberFpEnv";
	alignas(8) std::array<uint8_t, 256> first_object {};
	alignas(8) std::array<uint8_t, 256> second_object {};
	alignas(16) static std::array<uint8_t, 64 * 1024> first_stack {};
	alignas(16) static std::array<uint8_t, 64 * 1024> second_stack {};
	FiberFpEnvData data {reinterpret_cast<Libs::Fiber::FiberObject*>(first_object.data()),
	                     reinterpret_cast<Libs::Fiber::FiberObject*>(second_object.data())};
	CheckOk(test, Libs::Fiber::FiberInitialize(data.first, "fp-first", FpFirstFiberEntry,
	    reinterpret_cast<uint64_t>(&data), first_stack.data(), first_stack.size(), nullptr,
	    0x0a000000), "initialize first fiber");
	CheckOk(test, Libs::Fiber::FiberInitialize(data.second, "fp-second", FpSecondFiberEntry,
	    reinterpret_cast<uint64_t>(&data), second_stack.data(), second_stack.size(), nullptr,
	    0x0a000000), "initialize second fiber");
	const uint32_t saved = _mm_getcsr();
	_mm_setcsr(0x1f80);
	uint64_t returned = 0;
	const int run = Libs::Fiber::FiberRun(data.first, 0, &returned);
	const uint32_t thread_after = MxcsrControl(_mm_getcsr());
	_mm_setcsr(saved);
	CheckOk(test, run, "run first fiber");
	Check(test, returned == 2, "first fiber returned to the thread");
	char text[160];
	std::snprintf(text, sizeof(text), "first_start=%#x second_start=%#x first_resumed=%#x thread=%#x",
	              data.first_start, data.second_start, data.first_resumed, thread_after);
	Check(test, data.first_start == 0x9fc0 && data.second_start == 0x9fc0,
	      std::string("new fibers start with MXCSR 0x9fc0: ") + text);
	Check(test, data.first_resumed == 0x7f80,
	      std::string("a resumed fiber gets its own MXCSR back: ") + text);
	Check(test, thread_after == 0x1f80, std::string("the thread gets its MXCSR back: ") + text);
	(void)Libs::Fiber::FiberFinalize(data.first);
	(void)Libs::Fiber::FiberFinalize(data.second);
}

void TestSmallFiberStacksAndMigration() {
	const char* test = "SmallFiberStacksAndMigration";
	// 256-byte objects, 8-byte object alignment, 16-byte context
	// alignment, and a 512-byte minimum context. The game supplies 2048 bytes.
	for (const size_t stack_size: {512u, 2048u}) {
		alignas(8) std::array<uint8_t, 256> first_object {};
		alignas(8) std::array<uint8_t, 256> second_object {};
		constexpr size_t GuardSize = 4096;
		alignas(16) std::array<uint8_t, GuardSize + 2048 + 64> first_stack;
		alignas(16) std::array<uint8_t, GuardSize + 2048 + 64> second_stack;
		first_stack.fill(0xa5);
		second_stack.fill(0xa5);
		FiberRoundTrip data {reinterpret_cast<Libs::Fiber::FiberObject*>(first_object.data()),
		                     reinterpret_cast<Libs::Fiber::FiberObject*>(second_object.data())};
		CheckOk(test, Libs::Fiber::FiberInitialize(data.first, "first", FirstFiberEntry,
		    reinterpret_cast<uint64_t>(&data), first_stack.data() + GuardSize, stack_size,
		    nullptr, 0x0a000000), "initialize first fiber");
		CheckOk(test, Libs::Fiber::FiberInitialize(data.second, "second", SecondFiberEntry,
		    reinterpret_cast<uint64_t>(&data), second_stack.data() + GuardSize, stack_size,
		    nullptr, 0x0a000000), "initialize second fiber");
		const auto thread_context_is_clear = [&] {
			Libs::Fiber::FiberObject* self = data.first;
			return Libs::Fiber::FiberGetSelf(&self) == OK && self == nullptr &&
			       Libs::Fiber::FiberSwitch(data.first, 0, nullptr) == FiberErrorPermission &&
			       Libs::Fiber::FiberReturnToThread(0, nullptr) == FiberErrorPermission;
		};
		Check(test, thread_context_is_clear(), "thread retained a fiber context before its first run");
		uint64_t first_base = 0;
		uint64_t second_base = 0;
		std::memcpy(&first_base, first_stack.data() + GuardSize, sizeof(first_base));
		std::memcpy(&second_base, second_stack.data() + GuardSize, sizeof(second_base));
		const auto check_stacks = [&] {
			for (const auto* stack: {&first_stack, &second_stack}) {
				const auto is_guard = [](uint8_t byte) { return byte == 0xa5; };
				Check(test, std::all_of(stack->begin(), stack->begin() + GuardSize, is_guard) &&
				                std::all_of(stack->begin() + GuardSize + stack_size, stack->end(), is_guard),
				      "fiber wrote outside its supplied stack");
			}
			Check(test, std::memcmp(&first_base, first_stack.data() + GuardSize, sizeof(first_base)) == 0 &&
			                std::memcmp(&second_base, second_stack.data() + GuardSize, sizeof(second_base)) == 0,
			      "fiber overwrote the bottom of its stack");
		};
		uint64_t returned = 0;
		CheckOk(test, Libs::Fiber::FiberRun(data.first, 10, &returned), "run first fiber");
		Check(test, returned == 13 && data.first_visits == 1 && data.second_visits == 1 &&
		                data.first_arg == 10 && data.second_arg == 11,
		      "switch/return arguments were not preserved");
		Check(test, thread_context_is_clear(), "run retained its thread context after returning");
		check_stacks();

		std::atomic<bool> done {false};
		int worker_result = -1;
		int worker_repeat_result = -1;
		bool worker_context_clear = false;
		uint64_t worker_returned = 0;
		uint64_t worker_repeat_returned = 0;
		std::thread worker([&] {
			worker_context_clear = thread_context_is_clear();
			worker_result = Libs::Fiber::FiberRun(data.first, 20, &worker_returned);
			worker_context_clear = thread_context_is_clear() && worker_context_clear;
			worker_repeat_result = Libs::Fiber::FiberRun(data.first, 30, &worker_repeat_returned);
			worker_context_clear = thread_context_is_clear() && worker_context_clear;
			done.store(true, std::memory_order_release);
		});
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!data.running.load(std::memory_order_acquire) &&
		       !done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::yield();
		}
		const bool running = data.running.load(std::memory_order_acquire);
		Libs::Fiber::FiberObject* main_self = data.first;
		const int main_self_result = Libs::Fiber::FiberGetSelf(&main_self);
		const int busy_run = running ? Libs::Fiber::FiberRun(data.first, 30, nullptr) : 0;
		const int busy_finalize = running ? Libs::Fiber::FiberFinalize(data.first) : 0;
		data.release.store(true, std::memory_order_release);
		worker.join();
		Check(test, thread_context_is_clear() && main_self_result == OK && main_self == nullptr,
		      "migrated fiber changed the original thread's current fiber");
		Check(test, running && busy_run == FiberErrorState && busy_finalize == FiberErrorState,
		      "running fiber was not exclusively owned");
		CheckOk(test, worker_result, "resume fiber on another thread");
		CheckOk(test, worker_repeat_result, "repeat run on another thread");
		Check(test, worker_context_clear, "worker retained a context outside a fiber run");
		Check(test, worker_returned == 23 && worker_repeat_returned == 33 &&
		                data.first_visits == 3 && data.second_visits == 3 &&
		                data.first_arg == 30 && data.second_arg == 31 &&
		                data.first_errors == 0 && data.second_errors == 0,
		      "migration lost fiber identity, arguments, or resumable contexts");
		CheckOk(test, Libs::Fiber::FiberRun(data.first, 40, &returned), "migrate fiber back to original thread");
		Check(test, returned == 43 && data.first_visits == 4 && data.second_visits == 4 &&
		                data.first_arg == 40 && data.second_arg == 41 &&
		                data.first_errors == 0 && data.second_errors == 0,
		      "return migration reused an expired thread context");
		Check(test, thread_context_is_clear(), "repeated run retained its thread context after returning");
		check_stacks();
		CheckOk(test, Libs::Fiber::FiberFinalize(data.first), "finalize first suspended fiber");
		CheckOk(test, Libs::Fiber::FiberFinalize(data.second), "finalize second suspended fiber");
		std::printf("[host]    %s stack=%zu ok\n", test, stack_size);
	}
}
#endif

} // namespace

#if defined(__linux__) || KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
KYTY_MS_ABI uint8_t* TlsStubTestAddress() {
	return reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(0x123456789abcull));
}

void TestTlsStubsPreserveFlags() {
	const char*    test      = "TlsStubsPreserveFlags";
	const uint64_t stub_size = Loader::Jit::SafeCall::GetSize();
	constexpr uint64_t CODE_SIZE = 0x1000;
	const auto         mapping   = Libs::LibKernel::Memory::AllocateProgramMemory(
	    0x0000000906000000ull, stub_size + CODE_SIZE, Common::VirtualMemory::Mode::ExecuteReadWrite,
	    "tls_stub_test");
	Check(test, mapping != 0, "failed to allocate TLS stub test code");
	auto* safe_call = new (reinterpret_cast<void*>(mapping)) Loader::Jit::SafeCall;
	safe_call->SetFunc(TlsStubTestAddress);
	using Fixture  = uint64_t(KYTY_SYSV_ABI*)(uint64_t*);
	bool preserved = true;
	for (const uint8_t reg : {uint8_t{1}, uint8_t{12}, uint8_t{13}, uint8_t{15}}) {
		const auto stub_address = mapping + Loader::Jit::TlsRegStub::GetOffset(reg);
		auto* stub = new (reinterpret_cast<void*>(stub_address)) Loader::Jit::TlsRegStub;
		stub->SetFunc(mapping);
		stub->SetOutputReg(reg);
	for (const auto [input, status]: {std::pair {uint8_t {0x7f}, uint64_t {0x890}},
	                                  std::pair {uint8_t {0xff}, uint64_t {0x055}}}) {
		Xbyak::CodeGenerator code(CODE_SIZE, reinterpret_cast<void*>(mapping + stub_size));
		code.push(code.rbx);
		code.push(code.r12);
		code.push(code.r13);
		code.push(code.r15);
		code.mov(code.rbx, code.rdi);
		code.mov(code.rax, 0x5555555555555555ull);
		code.mov(code.al, input);
		code.add(code.al, 1);
		code.mov(code.r11, stub_address);
		code.call(code.r11);
		code.mov(code.qword[code.rbx], Xbyak::Reg64(reg));
		code.mov(code.qword[code.rbx + 8], code.rax);
		code.pushf();
		code.pop(code.rax);
		code.pop(code.r15);
		code.pop(code.r13);
		code.pop(code.r12);
		code.pop(code.rbx);
		code.ret();
		Check(test, Xbyak::GetError() == 0, "failed to generate TLS stub fixture");
		Check(test, Common::VirtualMemory::FlushInstructionCache(mapping, stub_size + CODE_SIZE),
		      "failed to flush TLS stub test code");
		std::array<uint64_t, 2> registers {};
		const auto flags = reinterpret_cast<Fixture>(mapping + stub_size)(registers.data());
		const auto rax   = (0x5555555555555555ull & ~0xffull) | static_cast<uint8_t>(input + 1u);
		preserved &= (flags & 0x8d5u) == status && registers[0] == 0x123456789abcull &&
		             registers[1] == rax;
	}
	}
	Libs::LibKernel::Memory::FreeGuestMemory(mapping, stub_size + CODE_SIZE);
	Check(test, preserved, "TLS stubs changed the caller's flags or registers");
}
#endif

// tests/TrinityTests.cpp (upstream 651ef73a0), linked into this test.
int RunTrinityTests();

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
std::atomic<uint64_t> g_transient_unmap_retries {0};

// The part of the runtime linker's fault handler that retries accesses to a replaced mapping.
LONG CALLBACK TransientUnmapFaultHandler(EXCEPTION_POINTERS* info) {
	const auto* record = info->ExceptionRecord;
	if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	const auto address = static_cast<uint64_t>(record->ExceptionInformation[1]);
	const auto window  = Libs::LibKernel::Memory::WaitForTransientUnmap(address);
	if (window != 0 && Libs::LibKernel::Memory::RetryTransientUnmapFault(address, window)) {
		g_transient_unmap_retries.fetch_add(1, std::memory_order_relaxed);
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

// KYTY_TRANSIENT_UNMAP_RETRY (TheCruZ/KytyPS5-GTA 355f5de3): on the console, unmapping part of a
// mapping and MAP_FIXED over a mapping leave the rest of the memory usable by other threads. The
// emulator briefly unmaps it (Windows view splits, unmap then map for MAP_FIXED); a thread using it
// meanwhile must not fault for good.
void TestAccessDuringMappingReplacement() {
	const char*   test  = "AccessDuringMappingReplacement";
	constexpr int Pages = 64;
	Libs::LibKernel::Memory::SetTransientUnmapRetryForTest(true);
	auto* handler = AddVectoredExceptionHandler(1, TransientUnmapFaultHandler);
	Check(test, handler != nullptr, "failed to install test exception handler");
	g_transient_unmap_retries = 0;

	const auto flexible =
	    MapNamedFlexible(test, SceKernelPageSize * Pages, SceKernelProtCpuRw, "transient_split");

	int64_t phys_addr = 0;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelAllocateDirectMemory(
	            0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), SceKernelPageSize,
	            SceKernelPageSize, SceKernelMtypeC, &phys_addr),
	        "KernelAllocateDirectMemory");
	void* direct_addr = nullptr;
	CheckOk(test,
	        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(&direct_addr, SceKernelPageSize,
	                                                            SceKernelProtCpuRw, 0, phys_addr,
	                                                            SceKernelPageSize, "transient_fixed"),
	        "KernelMapNamedDirectMemory");
	const auto direct = reinterpret_cast<uint64_t>(direct_addr);

	std::atomic<bool>     stop {false};
	std::atomic<uint64_t> mismatches {0};
	std::atomic<uint64_t> accesses {0};
	std::thread           worker([&] {
		auto*    kept     = reinterpret_cast<volatile uint64_t*>(flexible);
		auto*    replaced = reinterpret_cast<volatile uint64_t*>(direct);
		uint64_t i        = 0;
		for (; !stop.load(std::memory_order_relaxed); i++) {
			kept[i % 512]     = i;
			replaced[i % 512] = i;
			if (kept[i % 512] != i || replaced[i % 512] != i) {
				mismatches.fetch_add(1, std::memory_order_relaxed);
			}
		}
		accesses = i;
	});

	// Each unmap is a partial unmap of the view that holds the worker's page.
	for (int page = Pages - 1; page >= 1; page--) {
		CheckOk(test,
		        Libs::LibKernel::Memory::KernelMunmap(flexible + SceKernelPageSize * page, SceKernelPageSize),
		        "KernelMunmap(split)");
	}
	for (int i = 0; i < 256; i++) {
		void* fixed = direct_addr;
		CheckOk(test,
		        Libs::LibKernel::Memory::KernelMapNamedDirectMemory(&fixed, SceKernelPageSize,
		                                                            SceKernelProtCpuRw, SceKernelMapFixed,
		                                                            phys_addr, SceKernelPageSize,
		                                                            "transient_fixed"),
		        "KernelMapNamedDirectMemory(fixed)");
		Check(test, fixed == direct_addr, "MAP_FIXED moved the mapping");
	}
	stop = true;
	worker.join();
	RemoveVectoredExceptionHandler(handler);
	Libs::LibKernel::Memory::SetTransientUnmapRetryForTest(false);

	Check(test, mismatches == 0, "memory changed while its mapping was replaced");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(flexible, SceKernelPageSize),
	        "KernelMunmap(flexible cleanup)");
	CheckOk(test, Libs::LibKernel::Memory::KernelMunmap(direct, SceKernelPageSize),
	        "KernelMunmap(direct cleanup)");
	CheckOk(test, Libs::LibKernel::Memory::KernelReleaseDirectMemory(phys_addr, SceKernelPageSize),
	        "KernelReleaseDirectMemory");
	std::printf("[host]    %-48s ok (%" PRIu64 " accesses, %" PRIu64 " retried)\n", test,
	            accesses.load(), g_transient_unmap_retries.load());
}
#endif

int main(int argc, char** argv) {
	if (argc == 2 && std::strcmp(argv[1], "--trinity-only") == 0) {
		return RunTrinityTests();
	}
	InitSubsystems();

	if (argc == 2 && std::strcmp(argv[1], "--backing-transfers-only") == 0) {
		RunTest(TestConcurrentBackingReads);
		RunTest(TestBackingReadExcludesWritesAndUnmap);
		RunTest(TestSparseBackingReadPreservesResidency);
		RunTest(TestCopySparseMemoryMappings);
		RunTest(TestSparseReadDuringDirectCommit);
		RunTest(TestDirectMapQueryOffsetAndPartialMunmap);
		RunTest(TestFlexibleMemoryUsesSharedBacking);
		RunTest(TestFlexibleMemoryReuseIsZeroFilled);
		return g_failed_tests == 0 ? 0 : 1;
	}
#if defined(__linux__)
	if (argc == 2 && std::strcmp(argv[1], "--fixed-direct-replacement-only") == 0) {
		RunTest(TestFixedDirectReplacementPreservesAccess);
		return g_failed_tests == 0 ? 0 : 1;
	}
#endif
	RunTest(TestGuestBackingCommitPolicy);
	RunTest(TestFlexibleBackingDemandZero);
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	RunTest(TestAccessDuringMappingReplacement);
#endif
#if defined(__x86_64__) || defined(_M_X64)
	if (argc == 2 && std::strcmp(argv[1], "--fiber-only") == 0) {
		RunTest(TestSmallFiberStacksAndMigration);
		return g_failed_tests == 0 ? 0 : 1;
	}
	if (argc == 2 && std::strcmp(argv[1], "--fiber-fp-env-only") == 0) {
		RunTest(TestFiberFpEnv);
		return g_failed_tests == 0 ? 0 : 1;
	}
#endif
#if defined(__linux__) || KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	if (argc == 2 && std::strcmp(argv[1], "--cpu-extensions-only") == 0) {
		RunTest(TestCpuExtensionContexts);
		RunTest(TestPackedBitFieldInsert);
		RunTest(TestCpuExtensionPatches);
		RunTest(TestTimeStampCounterPatches);
		return g_failed_tests == 0 ? 0 : 1;
	}
	if (argc == 2 && std::strcmp(argv[1], "--extrq-only") == 0) {
		RunTest(TestPackedBitFieldExtract);
		return g_failed_tests == 0 ? 0 : 1;
	}
	if (argc == 2 && std::strcmp(argv[1], "--rsqrt-only") == 0) {
		RunTest(TestPackedReciprocalSquareRoot);
		RunTest(TestPackedReciprocalSquareRootIndirectBranches);
		return g_failed_tests == 0 ? 0 : 1;
	}
#endif
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	if (argc == 2 && std::strcmp(argv[1], "--sysv-align-only") == 0) {
		RunTest(TestWindowsMisalignedSysvHostEntry);
		return g_failed_tests == 0 ? 0 : 1;
	}
#endif
	if (argc == 2 && std::strcmp(argv[1], "--red-zone-patcher-only") == 0) {
		RunTest(TestWindowsGuestRedZoneStaticPatcher);
		return g_failed_tests == 0 ? 0 : 1;
	}
	if (argc == 2 && std::strcmp(argv[1], "--guest-stack-exit-only") == 0) {
		RunTest(TestGuestStackExitLifecycle);
		return g_failed_tests == 0 ? 0 : 1;
	}

#if defined(__x86_64__) || defined(_M_X64)
	RunTest(TestSmallFiberStacksAndMigration);
	RunTest(TestFiberFpEnv);
#endif
#if defined(__linux__) || KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	RunTest(TestPackedReciprocalSquareRoot);
	RunTest(TestPackedReciprocalSquareRootIndirectBranches);
	RunTest(TestPackedBitFieldExtract);
	RunTest(TestCpuExtensionContexts);
	RunTest(TestPackedBitFieldInsert);
	RunTest(TestCpuExtensionPatches);
	RunTest(TestTimeStampCounterPatches);
#endif
	RunTest(TestWindowsMisalignedSysvHostEntry);
	RunTest(TestWindowsGuestRedZoneStaticPatcher);
	RunTest(TestProsperoArgumentAndInfoSizeContracts);
	RunTest(TestGuestAddressSpaceOwnsReservationsBeforeBacking);
	RunTest(TestSparseBackingReadPreservesResidency);
	RunTest(TestBackingInPlaceInspection);
	RunTest(TestCopySparseMemoryMappings);
	RunTest(TestSparseReadDuringDirectCommit);
	RunTest(TestConcurrentBackingReads);
	RunTest(TestBackingReadExcludesWritesAndUnmap);
	RunTest(TestGuestAddressSpaceHasNoFixedFallback);
	RunTest(TestGuestFreeRangeSearchDoesNotUnderflow);
	RunTest(TestFlexibleMemoryCapacityIsBootFixed);
	RunTest(TestFlexibleMemoryUsesSharedBacking);
	RunTest(TestFlexibleDmemCompatAndAlignmentFlags);
	RunTest(TestFlexibleNoCoalescePreservesBoundaries);
	RunTest(TestCommittedSpansAcrossHoles);
	RunTest(TestFlexibleMemoryReuseIsZeroFilled);
	RunTest(TestSmallerFlexibleMapReusesReleasedHole);
	RunTest(TestGuestStackExitLifecycle);
	RunTest(TestGuestStackUsesPrivateOwnerMemoryAndCache);
	RunTest(TestMainEntryUsesGuestStackAndDisablesHostChecks);
	RunTest(TestFragmentedBackingPublication);
	RunTest(TestRuntimeMemoryOwnerLifecycle);
	RunTest(TestFlexibleMapQueryAndWholeMunmap);
	RunTest(TestPartialFlexibleMunmapAndFindNext);
	RunTest(TestReserveMapFixedAndNoOverwrite);
	RunTest(TestFixedNoOverwriteRejectsReservedRange);
	RunTest(TestReleasedReserveCanBeReused);
	RunTest(TestMunmapAcrossAdjacentFlexibleMappings);
	RunTest(TestMunmapGpuRuns);
	RunTest(TestMunmapRoundsToPages);
	RunTest(TestRangeNamesCoverWholePages);
	RunTest(TestMprotectSkipsUncommittedRanges);
	RunTest(TestFixedReplacementGpuUnmaps);
	RunTest(TestFixedReserveValidatesBeforeUnmapping);
	RunTest(TestClampRangeMemoFollowsMappings);
	RunTest(TestClampRangeBitmapFollowsMappings);
	RunTest(TestDirectMapQueryOffsetAndPartialMunmap);
	RunTest(TestAmmUnmapAcceptsHolesAndRestoresGpuRange);
	RunTest(TestOrdinaryMappingsAvoidAmmWindow);
	RunTest(TestDirectPartialProtectUnmapPreservesNeighbors);
	RunTest(TestPartialUnmapPreservesHostPermissions);
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	RunTest(TestWindowsBackingViewPermissions);
#endif
	RunTest(TestDirectMappingNamesTypesAndValidation);
	RunTest(TestBatchMappingOperationsAndPartialFailure);
	RunTest(TestDirectMapValidationBeforeOwnerMutation);
	RunTest(TestDirectReleaseUnmapsGpuRuns);
	RunTest(TestDirectReleaseContracts);
	RunTest(TestNonzeroDirectOffsetAliasesSharedBacking);
	RunTest(TestDirectMapAcrossContiguousAllocations);
	RunTest(TestDirectPhysicalFreeRangeReuseAndCoalescing);
	RunTest(TestDirectAlignmentStaysWithinSearchRange);
	RunTest(TestDefaultDirectMapUsesSystemAddressRange);
	RunTest(TestLargeDirectMapAliasesAcrossChunks);
	RunTest(TestHintlessDirectMapUsesCanonicalGuestBase);
	RunTest(TestDirectMemoryContentPersistsAcrossRemap);
	RunTest(TestDirectMapUnmapReusesHostAddress);
	RunTest(TestBackingReadCacheFollowsRemap);
#if defined(__linux__)
	RunTest(TestFixedDirectReplacementPreservesAccess);
#endif
	RunTest(TestFixedReserveReplacesPartialDirectMapping);
	RunTest(TestLargeHintedReserveHostsSmallDirectMap);
	RunTest(TestMemoryPoolAlignmentContracts);
	RunTest(TestProsperoSampleMemoryPoolExpandCommit);
	RunTest(TestFragmentedMemoryPoolBacking);
	RunTest(TestMemoryPoolMultiRangeDecommit);
	RunTest(TestMemoryPoolReserveInsideReservation);
	RunTest(TestMemoryPoolCommitDecommitQueryFlags);
	RunTest(TestProgramMemoryAllocationAndProtection);
	RunTest(TestModuleRelocationUsesWritableHostMapping);
#if defined(__linux__) || KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	RunTest(TestTlsStubsPreserveFlags);
#endif

	if (g_failed_tests != 0) {
		std::printf("VirtualMemoryAllocationTests: %d case(s) failed\n", g_failed_tests);
		return 1;
	}

	std::printf("VirtualMemoryAllocationTests: all cases passed\n");
	return 0;
}
