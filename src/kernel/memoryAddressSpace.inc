// Internal memory address-space helpers included by memory.cpp.
// Kept in the same translation unit because they depend on memory.cpp-local helpers.

static constexpr uint64_t HOST_SYSTEM_MANAGED_MIN  = 0x0000040000ull;
static constexpr uint64_t HOST_SYSTEM_MANAGED_MAX  = 0x07ffffbfffull;
static constexpr uint64_t HOST_SYSTEM_RESERVED_MIN = HOST_SYSTEM_MANAGED_MAX + 1u;
#if defined(__APPLE__) && (defined(__x86_64__) || defined(_M_X64))
static constexpr uint64_t HOST_SYSTEM_RESERVED_MAX = 0x0fbfffffffull;
static constexpr uint64_t HOST_USER_MIN            = 0x7000000000ull;
#else
static constexpr uint64_t HOST_SYSTEM_RESERVED_MAX = 0x0fffffffffull;
static constexpr uint64_t HOST_USER_MIN            = 0x1000000000ull;
#endif
static constexpr uint64_t HOST_USER_MAX = GUEST_ADDRESS_SPACE_END - 1u;
// Ordinary mappings search below GetAmmWindowBase(); the window above that
// limit is left to fixed mappings, including AMM map commands.
static_assert(kAmmWindowBase - kAmmWindowSize > HOST_USER_MIN &&
              kAmmWindowBase + kAmmWindowSize == HOST_USER_MAX + 1u);

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
// KYTY_READ_GUARD (default off; chenxiao07/KytyPS5 f53b4497a, 8de5e4024, 90c42c900, ee79829f0,
// adapted): the GPU trackers' read protection of a guest view page (no access) is a guard page over
// read-only instead. Windows' MEMORY_MANAGEMENT bug check 0x1A/0x41202 needs a no-access page of a
// paged section view whose memory left RAM (a PC whose RAM runs full); guard pages ran clean under
// the same paging in chenxiao's reproducer. A guard fault is served as the read fault no access
// raised (hostException.cpp). A guard is one-shot: another thread may read the page between the
// fault and its service without faulting (chenxiao saw ~1 in 90 at the Tower of Latria), so this
// is a low-RAM safety mode, not a default.
//   =1: always guards. =auto: guards while less than KYTY_READ_GUARD_MIN_AVAIL_MB (default 1536)
//   of RAM is free, no access again from 512 MiB more (checked at most twice a second; pages
//   protected earlier keep what they got).
static bool ReadGuardNow() {
	static const int mode = [] {
		const char* value = std::getenv("KYTY_READ_GUARD");
		if (value == nullptr || *value == '\0' || value[0] == '0') {
			return 0;
		}
		const int chosen = std::strcmp(value, "auto") == 0 ? 2 : 1;
		std::printf("Memory: guest read protection by guard pages %s (KYTY_READ_GUARD=%s)\n",
		            chosen == 1 ? "always" : "while RAM is short", value);
		return chosen;
	}();
	if (mode != 2) {
		return mode == 1;
	}
	static const uint64_t minimum = [] {
		const char* value = std::getenv("KYTY_READ_GUARD_MIN_AVAIL_MB");
		return (value != nullptr && *value != '\0' ? std::strtoull(value, nullptr, 10) : uint64_t {1536})
		       << 20u;
	}();
	static std::atomic<uint64_t> checked_ms {0};
	static std::atomic<bool>     pressure {false};
	const uint64_t               now = GetTickCount64();
	if (now - checked_ms.load(std::memory_order_relaxed) >= 500) {
		checked_ms.store(now, std::memory_order_relaxed);
		MEMORYSTATUSEX status {};
		status.dwLength = sizeof(status);
		if (GlobalMemoryStatusEx(&status) != 0) {
			const bool was  = pressure.load(std::memory_order_relaxed);
			const bool next = was ? status.ullAvailPhys < minimum + (uint64_t {512} << 20u)
			                      : status.ullAvailPhys < minimum;
			if (next != was) {
				pressure.store(next, std::memory_order_relaxed);
				static std::atomic<uint32_t> reports {0};
				if (reports.fetch_add(1, std::memory_order_relaxed) < 8) {
					std::printf("Memory: %llu MiB of RAM free: guest read protection by %s (KYTY_READ_GUARD=auto)\n",
					            static_cast<unsigned long long>(status.ullAvailPhys >> 20u),
					            next ? "guard pages" : "no access again");
				}
			}
		}
	}
	return pressure.load(std::memory_order_relaxed);
}
#endif

static bool GuestFreeRangeContains(uint64_t base, uint64_t range_size, uint64_t candidate,
                                   uint64_t size) {
	if (UINT64_MAX - base < range_size || candidate < base) {
		return false;
	}
	const auto range_end = base + range_size;
	return candidate <= range_end && size <= range_end - candidate;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
static bool CoalescePlaceholders(uint64_t vaddr, uint64_t size) {
	return size != 0 && VirtualFree(reinterpret_cast<void*>(vaddr), size,
	                                MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS) != 0;
}
#endif

// Guest ranges whose view was mapped again with the view's own access while their data stayed:
// the neighbours of a partly unmapped view (a Windows view cannot be split, so the whole view is
// unmapped and its remaining parts mapped again) and views an unmap rolled back. The page
// tracker's protection of their pages went with the old view; it is applied again once the
// address-space lock is released (GuestAddressSpace::UnmapBacking), since the tracker protects
// through that lock (chenxiao07 3f3825158 / e6dfd8e6b).
thread_local std::vector<std::pair<uint64_t, uint64_t>> g_remapped_views;

// KYTY_TRANSIENT_UNMAP_RETRY=1 (default off; TheCruZ/KytyPS5-GTA 355f5de3): ranges whose guest
// mapping is briefly absent while the emulator replaces it: a guest mmap with MAP_FIXED over an
// existing mapping (unmapped, then mapped again), and, on Windows, the parts of a file view that
// stay mapped when part of it is unmapped (a view is split only by unmapping all of it). On the
// console these replacements are atomic and guest threads keep using the memory (GTA V's streamer
// decompresses into 64 KiB pages that are mapped again, ~1 crash in 100 sessions). A fault inside
// such a range waits until the mapping is back and is retried instead of being reported.
static std::atomic<int> g_transient_unmap_retry {-1};

static bool TransientUnmapRetryEnabled() {
	auto value = g_transient_unmap_retry.load(std::memory_order_relaxed);
	if (value < 0) {
		const auto* env = std::getenv("KYTY_TRANSIENT_UNMAP_RETRY");
		value           = env != nullptr && std::strcmp(env, "1") == 0 ? 1 : 0;
		g_transient_unmap_retry.store(value, std::memory_order_relaxed);
	}
	return value != 0;
}

struct TransientUnmapWindow {
	std::atomic<uint64_t> id {0};
	std::atomic<uint64_t> start {0};
	std::atomic<uint64_t> end {0};
	std::atomic<int64_t>  closed_ns {0}; // 0 while the range is being remapped
};

class TransientUnmapWindows {
public:
	using Window = TransientUnmapWindow;

	class Scope {
	public:
		Scope(uint64_t start, uint64_t end) noexcept: m_window(Open(start, end)) {}
		~Scope() { m_window->closed_ns.store(Now(), std::memory_order_release); }
		KYTY_CLASS_NO_COPY(Scope);

	private:
		Window* m_window;
	};

	// The newest range being remapped recently that holds vaddr (0: none). Waits while it still
	// is being remapped.
	static uint64_t Wait(uint64_t vaddr) noexcept {
		constexpr int64_t Second  = 1000000000;
		uint64_t          matched = 0;
		for (auto& window: s_windows) {
			if (vaddr < window.start.load(std::memory_order_acquire) ||
			    vaddr >= window.end.load(std::memory_order_acquire)) {
				continue;
			}
			const auto begin = Now();
			for (uint32_t spins = 0; window.closed_ns.load(std::memory_order_acquire) == 0; spins++) {
				if (Now() - begin > Second * 10) {
					return 0; // never closed: report the fault
				}
				if (spins < 4096) {
					std::this_thread::yield();
				} else {
					std::this_thread::sleep_for(std::chrono::microseconds(50));
				}
			}
			// The fault may be handled after the mapping is already back.
			if (Now() - window.closed_ns.load(std::memory_order_acquire) < Second) {
				matched = std::max(matched, window.id.load(std::memory_order_acquire));
			}
		}
		return matched;
	}

private:
	static Window* Open(uint64_t start, uint64_t end) noexcept {
		auto& window = s_windows[s_next.fetch_add(1, std::memory_order_relaxed) % s_windows.size()];
		window.closed_ns.store(0, std::memory_order_relaxed);
		window.id.store(s_opened.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
		window.start.store(start, std::memory_order_relaxed);
		window.end.store(end, std::memory_order_seq_cst);
		return &window;
	}

	static int64_t Now() noexcept {
		return std::chrono::duration_cast<std::chrono::nanoseconds>(
		           std::chrono::steady_clock::now().time_since_epoch())
		    .count();
	}

	inline static std::array<Window, 16> s_windows {};
	inline static std::atomic<uint32_t>  s_next {0};
	inline static std::atomic<uint64_t>  s_opened {0};
};

static void ResyncRemappedViews() {
	for (const auto& [vaddr, size]: std::exchange(g_remapped_views, {})) {
		ResyncGpuRangeProtection(vaddr, size);
	}
}

// Per-thread copies of recent GuestBackingStore mapping records, never guest bytes. An entry
// is usable only while the store's map generation still equals its tag: every m_maps mutation
// bumps that generation under m_mutex first (InvalidateMapHints). The backing view stays
// mapped for the store's lifetime and the destructor bumps too, so even a stale entry never
// dereferences unmapped host memory; the tag check keeps it from using a changed mapping.
struct GuestBackingMappingCache {
	struct Entry {
		const void* owner          = nullptr;
		uint64_t    generation     = 0;
		uint64_t    vaddr          = 0;
		uint64_t    size           = 0;
		uint64_t    backing_offset = 0;
	};
	std::array<Entry, 4> entries {};
	uint32_t             next = 0;
	// KYTY_MAP_REGION_EPOCH: direct-mapped by the 256 KiB granule of the address read (the
	// record's tag is the epoch of that address's 64 MiB region).
	std::array<Entry, 512> direct {};
};
static thread_local GuestBackingMappingCache t_backing_mapping_cache;

// KYTY_MAP_REGION_EPOCH=1 (default off; chenxiao07/KytyPS5 505cbb83f): a per-thread mapping record
// holds while its own 64 MiB region of guest addresses saw no mapping change, instead of while no
// mapping changed anywhere (the global map generation, which every guest map and unmap moves:
// streaming invalidated every thread's records, the draw-preparation workers' direct pages
// included, several times a frame), and the records are 512 per thread by 256 KiB granule
// instead of 4. Read once at start-up.
static bool MapRegionEpochEnabled() {
	static const bool enabled = [] {
		const auto* value = std::getenv("KYTY_MAP_REGION_EPOCH");
		return value != nullptr && std::strcmp(value, "1") == 0;
	}();
	return enabled;
}

template <typename Regions, typename Region, typename Gap>
static void ForEachSparseRange(const Regions& regions, uint64_t vaddr, uint64_t size,
                               Region&& region, Gap&& gap) {
	const auto end     = vaddr + size;
	auto       mapping = regions.lower_bound(vaddr);
	if (mapping != regions.begin()) {
		auto previous = std::prev(mapping);
		if (previous->second.vaddr + previous->second.size > vaddr) {
			mapping = previous;
		}
	}

	auto cursor = vaddr;
	for (; mapping != regions.end() && mapping->second.vaddr < end; ++mapping) {
		const auto& entry = mapping->second;
		const auto  start = std::max(vaddr, entry.vaddr);
		const auto  bytes = std::min(end, entry.vaddr + entry.size) - start;
		if (cursor < start) {
			gap(cursor, start - cursor);
		}
		region(entry, start, bytes);
		cursor = start + bytes;
	}
	if (cursor < end) {
		gap(cursor, end - cursor);
	}
}

template <typename Regions, typename Source, typename Gap>
static void CopySparseRange(const Regions& regions, uint64_t vaddr, void* data, uint64_t size,
                            Source&& source, Gap&& gap) {
	auto* destination = static_cast<uint8_t*>(data);
	ForEachSparseRange(
	    regions, vaddr, size,
	    [&](const auto& entry, uint64_t start, uint64_t bytes) {
		    std::memcpy(destination + (start - vaddr), source(entry, start), bytes);
	    },
	    [&](uint64_t start, uint64_t bytes) { gap(start, destination + (start - vaddr), bytes); });
}

class GuestBackingStore {
public:
	enum class FailureReason {
		None,
		BackingUnavailable,
		PhysicalRangeOutOfBounds,
		BackingCommitFailed,
		FixedMapViewFailed,
		PlaceholderMapFailed,
		ProtectFailed,
		WrongHostAddress,
		AddressRangeUnavailable,
	};

	explicit GuestBackingStore(uint64_t size): m_size(size) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		const auto* lazy = std::getenv("KYTY_GUEST_BACKING_LAZY_COMMIT");
		m_lazy_commit = lazy != nullptr && std::strcmp(lazy, "1") == 0;
		const auto* lazy_zero = std::getenv("KYTY_GUEST_BACKING_LAZY_ZERO");
		m_lazy_zero = m_lazy_commit && lazy_zero != nullptr && std::strcmp(lazy_zero, "1") == 0;
		m_handle = CreateFileMappingA(
		    INVALID_HANDLE_VALUE, nullptr,
		    PAGE_EXECUTE_READWRITE | (m_lazy_commit ? SEC_RESERVE : SEC_COMMIT),
		    static_cast<DWORD>(m_size >> 32u), static_cast<DWORD>(m_size & 0xffffffffu), nullptr);
		if (m_handle == nullptr) {
			LOGF_COLOR(Log::Color::Red,
			           "\t direct-memory backing: CreateFileMapping failed: 0x%08" PRIx32 "\n",
			           static_cast<uint32_t>(GetLastError()));
			return;
		}
		m_backing_base = static_cast<uint8_t*>(
		    MapViewOfFile(m_handle, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, m_size));
		if (m_backing_base == nullptr) {
			LOGF_COLOR(Log::Color::Red,
			           "\t direct-memory backing: writable alias failed: 0x%08" PRIx32 "\n",
			           static_cast<uint32_t>(GetLastError()));
			CloseHandle(m_handle);
			m_handle = nullptr;
		}
		Common::RamStats::Range("guest shared backing capacity", m_backing_base, m_size);
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
#if defined(__APPLE__)
		{
			char shm_name[64];
			snprintf(shm_name, sizeof(shm_name), "/kyty-dm-%d-%llx", static_cast<int>(getpid()),
			         static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(this)));
			m_fd = shm_open(shm_name, O_RDWR | O_CREAT | O_EXCL, 0600);
			if (m_fd >= 0) {
				shm_unlink(shm_name);
			}
		}
#else
		m_fd = static_cast<int>(syscall(SYS_memfd_create, "KytyDirectMemory", 0));
#endif
		if (m_fd < 0) {
			LOGF_COLOR(Log::Color::Red, "\t direct-memory backing: shared fd creation failed: %d\n",
			           errno);
			return;
		}
		if (ftruncate(m_fd, static_cast<off_t>(m_size)) != 0) {
			LOGF_COLOR(Log::Color::Red, "\t direct-memory backing: ftruncate failed: %d\n", errno);
			close(m_fd);
			m_fd = -1;
			return;
		}
		auto* backing = mmap(nullptr, m_size, PROT_READ | PROT_WRITE, MAP_SHARED, m_fd, 0);
		if (backing == MAP_FAILED) {
			LOGF_COLOR(Log::Color::Red, "\t direct-memory backing: writable alias failed: %d\n",
			           errno);
			close(m_fd);
			m_fd = -1;
			return;
		}
		m_backing_base = static_cast<uint8_t*>(backing);
#endif
	}

	~GuestBackingStore() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		for (const auto& [_, entry]: m_maps) {
			UnmapViewPreservePlaceholder(reinterpret_cast<void*>(entry.vaddr), entry.size);
		}
		InvalidateMapHints();
		m_maps.clear();
		if (m_backing_base != nullptr) {
			UnmapViewOfFile(m_backing_base);
		}
		if (m_handle != nullptr) {
			CloseHandle(m_handle);
		}
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
		for (const auto& [_, entry]: m_maps) {
			EXIT_IF(
			    !UnmapViewPreservePlaceholder(reinterpret_cast<void*>(entry.vaddr), entry.size));
		}
		InvalidateMapHints();
		m_maps.clear();
		if (m_backing_base != nullptr) {
			munmap(m_backing_base, m_size);
		}
		if (m_fd >= 0) {
			close(m_fd);
		}
#endif
	}

	KYTY_CLASS_NO_COPY(GuestBackingStore);

	static const char* GetFailureReasonName(FailureReason reason) {
		switch (reason) {
			case FailureReason::None: return "n/a";
			case FailureReason::BackingUnavailable: return "backing-unavailable";
			case FailureReason::PhysicalRangeOutOfBounds: return "physical-range-out-of-bounds";
			case FailureReason::BackingCommitFailed: return "backing-commit-failed";
			case FailureReason::FixedMapViewFailed: return "fixed-map-view-failed";
			case FailureReason::PlaceholderMapFailed: return "placeholder-map-failed";
			case FailureReason::ProtectFailed: return "protect-failed";
			case FailureReason::WrongHostAddress: return "wrong-host-address";
			case FailureReason::AddressRangeUnavailable: return "address-range-unavailable";
			default: return "unknown";
		}
	}

	[[nodiscard]] bool IsAvailable() const {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		return m_handle != nullptr && m_backing_base != nullptr;
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
		return m_fd >= 0 && m_backing_base != nullptr;
#else
		return false;
#endif
	}

	[[nodiscard]] uint64_t GetBackingBase() const {
		return reinterpret_cast<uint64_t>(m_backing_base);
	}

	[[nodiscard]] uint64_t GetBackingSize() const { return m_size; }

	// KYTY_DROP_RELEASED (memory.cpp; GT7 fork 7717116d8): gives the host memory behind
	// [backing_offset, +size) back to the system. The guest released it, so its contents are no
	// longer needed (a later direct allocation reads undefined bytes, as on the console; flexible
	// allocations zero theirs, ZeroRange). Committed pages stay committed;
	// Windows only drops them from RAM (DiscardVirtualMemory, or a working-set trim where that is
	// refused). Returns the bytes handed back.
	uint64_t DropRange(uint64_t backing_offset, uint64_t size) {
		if (!IsAvailable() || !RangeOk(backing_offset, size)) {
			return 0;
		}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		using discard_func_t      = DWORD(WINAPI*)(PVOID, SIZE_T);
		static const auto discard = reinterpret_cast<discard_func_t>(
		    GetProcAddress(GetModuleHandleA("kernel32.dll"), "DiscardVirtualMemory"));
		std::lock_guard lock(m_mutex);
		uint64_t        dropped = 0;
		const auto      end     = backing_offset + size;
		while (backing_offset < end) {
			MEMORY_BASIC_INFORMATION info {};
			auto* current = m_backing_base + backing_offset;
			if (VirtualQuery(current, &info, sizeof(info)) != sizeof(info)) {
				break;
			}
			const auto region_end = reinterpret_cast<uint64_t>(info.BaseAddress) + info.RegionSize;
			const auto bytes =
			    std::min(end - backing_offset, region_end - reinterpret_cast<uint64_t>(current));
			if (bytes == 0) {
				break;
			}
			// Reserved (never committed, KYTY_GUEST_BACKING_LAZY_COMMIT) pages hold nothing.
			if (info.State == MEM_COMMIT) {
				if (discard == nullptr || discard(current, bytes) != ERROR_SUCCESS) {
					(void)VirtualUnlock(current, bytes);
				}
				dropped += bytes;
			}
			backing_offset += bytes;
		}
		return dropped;
#else
		return 0;
#endif
	}

	bool ZeroRange(uint64_t backing_offset, uint64_t size) {
		if (!IsAvailable() || !RangeOk(backing_offset, size)) {
			return false;
		}
		std::lock_guard lock(m_mutex);
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		if (m_lazy_zero) {
			// Uncommitted section pages have never held guest data and Windows supplies zeros
			// on first access. Commit them without materializing every page with memset. Pages
			// committed by an earlier allocation are always cleared, including freed flexible
			// memory reused by a different guest mapping. Never discard direct-memory contents.
			const auto end = backing_offset + size;
			while (backing_offset < end) {
				MEMORY_BASIC_INFORMATION info {};
				auto* current = m_backing_base + backing_offset;
				if (VirtualQuery(current, &info, sizeof(info)) != sizeof(info)) {
					return false;
				}
				const auto region_end = reinterpret_cast<uint64_t>(info.BaseAddress) + info.RegionSize;
				const auto bytes = std::min(end - backing_offset,
				                            region_end - reinterpret_cast<uint64_t>(current));
				if (bytes == 0) return false;
				if (info.State == MEM_RESERVE) {
					if (!EnsureCommitted(backing_offset, bytes)) return false;
				} else if (info.State == MEM_COMMIT) {
					std::memset(current, 0, bytes);
				} else {
					return false;
				}
				backing_offset += bytes;
			}
			return true;
		}
#endif
		if (!EnsureCommitted(backing_offset, size)) return false;
		std::memset(m_backing_base + backing_offset, 0, size);
		return true;
	}

	bool TryWriteBacking(uint64_t vaddr, const void* data, uint64_t size) {
		if (data == nullptr) {
			return false;
		}
		// Upstream 6ad393775: GPU publishes write the backed parts and skip unbacked (reserved)
		// gaps, mirroring sparse reads that zero-fill them. The caller has ruled out private
		// mappings (AddressSpace::TryWriteBacking).
		std::lock_guard lock(m_mutex);
		bool            ranges_ok = true;
		ForEachSparseRange(
		    m_maps, vaddr, size,
		    [&](const auto& entry, uint64_t start, uint64_t bytes) {
			    ranges_ok = ranges_ok && RangeOk(entry.backing_offset + start - entry.vaddr, bytes);
		    },
		    [](uint64_t, uint64_t) {});
		if (!ranges_ok) {
			return false;
		}
		const auto* source = static_cast<const uint8_t*>(data);
		ForEachSparseRange(
		    m_maps, vaddr, size,
		    [&](const auto& entry, uint64_t start, uint64_t bytes) {
			    std::memcpy(m_backing_base + (entry.backing_offset + start - entry.vaddr),
			                source + (start - vaddr), static_cast<size_t>(bytes));
		    },
		    [](uint64_t, uint64_t) {});
		return true;
	}

	bool TryReadBacking(uint64_t vaddr, void* data, uint64_t size) {
		if (!IsAvailable() || data == nullptr || size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}
		const bool cache_mappings =
		    size <= MAX_CACHED_MAPPING_READ && Libs::Graphics::CleanVerdict::Enabled();
		if (cache_mappings) {
			if (TryReadCachedMapping(vaddr, data, size)) {
				Profiler::CountFrameEvent(Profiler::FrameEvent::BackingMapCacheHits);
				return true;
			}
			Profiler::CountFrameEvent(Profiler::FrameEvent::BackingMapCacheMisses);
		}
		auto* destination = static_cast<uint8_t*>(data);
		return TryTransferBacking(
		    vaddr, size,
		    [destination](uint8_t* backing, uint64_t data_offset, size_t bytes) {
			    std::memcpy(destination + data_offset, backing, bytes);
		    },
		    TransferKind::Read, cache_mappings);
	}

	// TryReadBacking for callers whose destination may be overwritten even when the read fails
	// (KYTY_CP_COMMIT=streamread: a stream-ring reservation committed only on success): through a
	// per-thread mapping record straight into `data`, without m_mutex or a bounce copy, of any
	// size; the map generation is checked afterwards exactly as TryReadCachedMapping does, and a
	// map mutation racing the copy redoes the read under m_mutex (which also records the mapping
	// for the next reads). The bytes returned are those a TryReadBacking at that moment returns.
	bool TryReadBackingDirect(uint64_t vaddr, void* data, uint64_t size) {
		if (data == nullptr || !IsAvailable() || size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}
		if (!Libs::Graphics::CleanVerdict::Enabled()) {
			return TryReadBacking(vaddr, data, size); // the mapping cache is off
		}
		uint64_t generation = 0;
		if (const auto* entry = FindCachedMapping(vaddr, size, generation); entry != nullptr) {
			// RangeOk held for the whole record when it was cached under m_mutex.
			std::memcpy(data, m_backing_base + entry->backing_offset + (vaddr - entry->vaddr),
			            static_cast<size_t>(size));
			std::atomic_thread_fence(std::memory_order_acquire);
			if (MappingTag(vaddr) == generation) {
				Profiler::CountFrameEvent(Profiler::FrameEvent::BackingMapCacheHits);
				return true;
			}
		}
		Profiler::CountFrameEvent(Profiler::FrameEvent::BackingMapCacheMisses);
		auto* destination = static_cast<uint8_t*>(data);
		return TryTransferBacking(
		    vaddr, size,
		    [destination](uint8_t* backing, uint64_t data_offset, size_t bytes) {
			    std::memcpy(destination + data_offset, backing, bytes);
		    },
		    TransferKind::Read, true);
	}

	// In-place inspection (KYTY_BACKING_INPLACE): inspect(bytes) gets a pointer to the `size`
	// backing bytes of [vaddr, vaddr + size) and only reads them (a compare, a hash). When a
	// per-thread mapping record covers the range the bytes are read where they are, without
	// m_mutex, and the map generation is checked afterwards exactly as TryReadCachedMapping does;
	// if a map mutation raced the inspection it is redone under m_mutex, so inspect may run twice
	// and only its last run counts. A range spanning mappings is gathered into a copy under
	// m_mutex. *locked tells whether m_mutex was taken.
	template <typename Inspect>
	bool TryInspectBacking(uint64_t vaddr, uint64_t size, Inspect& inspect, bool* locked) {
		if (!IsAvailable() || size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}
		uint64_t generation = 0;
		if (const auto* entry = FindCachedMapping(vaddr, size, generation); entry != nullptr) {
			// RangeOk held for the whole record when it was cached under m_mutex, and the backing
			// view stays mapped for the store's lifetime.
			inspect(static_cast<const uint8_t*>(m_backing_base + entry->backing_offset +
			                                    (vaddr - entry->vaddr)));
			std::atomic_thread_fence(std::memory_order_acquire);
			if (MappingTag(vaddr) == generation) {
				*locked = false;
				return true;
			}
		}
		*locked = true;
		MapReadLock lock(m_mutex);
		MapEntry entry {};
		if (!FindContainingUnlocked(vaddr, 1, &entry)) {
			return false;
		}
		if (size <= entry.size - (vaddr - entry.vaddr)) {
			const auto offset = entry.backing_offset + vaddr - entry.vaddr;
			if (!RangeOk(offset, size)) {
				return false;
			}
			RememberMappingUnlocked(entry.vaddr, entry.size, entry.backing_offset, vaddr);
			inspect(static_cast<const uint8_t*>(m_backing_base + offset));
			return true;
		}
		const auto end     = vaddr + size;
		auto       current = vaddr;
		while (current < end) {
			if (!FindContainingUnlocked(current, 1, &entry)) {
				return false;
			}
			const auto bytes = std::min(end, entry.vaddr + entry.size) - current;
			if (!RangeOk(entry.backing_offset + current - entry.vaddr, bytes)) {
				return false;
			}
			current += bytes;
		}
		static thread_local std::vector<uint8_t> gathered;
		gathered.resize(size);
		current = vaddr;
		while (current < end) {
			EXIT_IF(!FindContainingUnlocked(current, 1, &entry));
			const auto bytes = std::min(end, entry.vaddr + entry.size) - current;
			std::memcpy(gathered.data() + (current - vaddr),
			            m_backing_base + entry.backing_offset + current - entry.vaddr, bytes);
			current += bytes;
		}
		inspect(static_cast<const uint8_t*>(gathered.data()));
		return true;
	}

	// BackingAlias through this thread's mapping records only (no lock): nullptr when no record
	// covers the range. `generation` receives the map generation the record is valid for; a reader
	// of the alias checks MapGeneration() after copying, as TryReadCachedMapping does, and
	// discards the bytes if a map mutation intervened.
	const uint8_t* BackingAliasCached(uint64_t vaddr, uint64_t size, uint64_t& generation) const {
		if (!IsAvailable() || size == 0 || UINT64_MAX - vaddr < size) {
			return nullptr;
		}
		if (const auto* entry = FindCachedMapping(vaddr, size, generation); entry != nullptr) {
			// RangeOk held for the whole record when it was cached under m_mutex.
			return m_backing_base + entry->backing_offset + (vaddr - entry->vaddr);
		}
		return nullptr;
	}
	[[nodiscard]] static uint64_t MapGeneration() {
		return s_map_generation.load(std::memory_order_relaxed);
	}
	// The tag a record for an access at `vaddr` is valid for (BackingAliasCached's `generation`):
	// a reader of the alias checks it again after copying.
	[[nodiscard]] static uint64_t MappingTag(uint64_t vaddr) {
		if (MapRegionEpochEnabled()) {
			const auto region = vaddr >> RegionEpochBits;
			if (region < RegionEpochCount) {
				return s_region_epochs[region].load(std::memory_order_acquire);
			}
		}
		return s_map_generation.load(std::memory_order_acquire);
	}

	// The backing alias of [vaddr, vaddr + size) when one mapping holds the whole range, or
	// nullptr. The alias view stays mapped and writable for the store's lifetime, so reading it
	// never faults, whatever the guest view's protection; if the guest unmaps the range later, the
	// alias keeps showing whatever that backing then holds.
	const uint8_t* BackingAlias(uint64_t vaddr, uint64_t size) {
		if (!IsAvailable() || size == 0 || UINT64_MAX - vaddr < size) {
			return nullptr;
		}
		MapReadLock lock(m_mutex);
		MapEntry entry {};
		if (!FindContainingUnlocked(vaddr, 1, &entry) || size > entry.size - (vaddr - entry.vaddr)) {
			return nullptr;
		}
		const auto offset = entry.backing_offset + (vaddr - entry.vaddr);
		return RangeOk(offset, size) ? m_backing_base + offset : nullptr;
	}

	// The zero-filling sparse read (gaps between backing mappings read as zeros).
	bool TryReadSparseBacking(uint64_t vaddr, void* data, uint64_t size) {
		return TryReadSparseBacking(vaddr, data, size, [](uint64_t, uint8_t* output, uint64_t length) {
			std::memset(output, 0, length);
		});
	}

	// Upstream 40692dfb6: `gap(start, destination, bytes)` fills the bytes no backing mapping holds.
	template <typename Gap>
	bool TryReadSparseBacking(uint64_t vaddr, void* data, uint64_t size, Gap&& gap) {
		if (!IsAvailable() || data == nullptr || size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}

		std::shared_lock lock(m_mutex);
#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
		if (g_test_backing_read != nullptr) {
			g_test_backing_read(vaddr, size);
		}
#endif
		CopySparseRange(m_maps, vaddr, data, size,
		                [this](const auto& entry, uint64_t start) {
			                return m_backing_base + (entry.backing_offset + start - entry.vaddr);
		                },
		                gap);
		return true;
	}

	bool MapFixed(uint64_t vaddr, uint64_t size, uint64_t backing_offset,
	              VirtualMemory::Mode mode, FailureReason* failure_reason = nullptr) {
		if (!IsAvailable() || !RangeOk(backing_offset, size)) {
			SetFailure(failure_reason, !IsAvailable() ? FailureReason::BackingUnavailable
			                                          : FailureReason::PhysicalRangeOutOfBounds);
			return false;
		}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		// Commit through the writable host alias before publishing a guest view. Recommitting
		// pages preserves their bytes, including direct-memory contents after an unmap/remap.
		// SEC_RESERVE section pages cannot be decommitted: this saves unused physical offsets,
		// while retaining the same process-lifetime backing and alias semantics as SEC_COMMIT.
		if (!EnsureCommitted(backing_offset, size)) {
			SetFailure(failure_reason, FailureReason::BackingCommitFailed);
			return false;
		}
		void* mapped = ReplacePlaceholderView(vaddr, size, backing_offset, mode, failure_reason);
		if (mapped == nullptr || reinterpret_cast<uint64_t>(mapped) != vaddr) {
			if (mapped != nullptr) {
				UnmapViewPreservePlaceholder(mapped, size);
				SetFailure(failure_reason, FailureReason::WrongHostAddress);
			}
			return false;
		}

		{
			std::lock_guard lock(m_mutex);
			InvalidateMapHints(vaddr, size);
			EXIT_IF(!m_maps.emplace(vaddr, MapEntry {vaddr, size, backing_offset, mode}).second);
		}
		SetFailure(failure_reason, FailureReason::None);
		return true;
#else
		std::lock_guard lock(m_mutex);
		// Before the view changes: a fixed mapping may replace a live one (46900d804), and a
		// lock-free reader must not validate a cached record of the old view after it.
		InvalidateMapHints();
		void* mapped = MapView(vaddr, size, backing_offset, mode, failure_reason);
		if (mapped == nullptr || reinterpret_cast<uint64_t>(mapped) != vaddr) {
			return false;
		}
		RemoveMappingsUnlocked(vaddr, size);
		EXIT_IF(!m_maps.emplace(vaddr, MapEntry {vaddr, size, backing_offset, mode}).second);
		SetFailure(failure_reason, FailureReason::None);
		return true;
#endif
	}

	// Collecting the views validates the span; failing after it is an emulator fault (upstream
	// 563d80156/e2777436f: exit instead of mapping the removed views again).
	bool Unmap(uint64_t vaddr, uint64_t size, bool* placeholder_preserved = nullptr) {
		if (placeholder_preserved != nullptr) {
			*placeholder_preserved = false;
		}
		if (size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}

		const auto            end = vaddr + size;
		std::vector<MapEntry> targets;
		{
			std::lock_guard lock(m_mutex);
			auto            current = vaddr;
			while (current < end) {
				MapEntry entry {};
				if (!FindContainingUnlocked(current, 1, &entry)) {
					return false;
				}
				const auto part_size = std::min(end, entry.vaddr + entry.size) - current;
				targets.push_back(
				    {current, part_size, entry.backing_offset + current - entry.vaddr, entry.mode});
				current += part_size;
			}
		}

		for (const auto& entry: targets) {
			UnmapOne(entry.vaddr, entry.size);
		}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		// Each unmapped file view becomes a separate Windows placeholder. The address-space owner
		// records this contiguous guest span as one free range, so normalize fragmented backing
		// views into one placeholder before publishing it there.
		EXIT_IF(targets.size() > 1 && !CoalescePlaceholders(vaddr, size));
#endif

		if (placeholder_preserved != nullptr) {
			*placeholder_preserved = true;
		}
		return true;
	}

	// One view's part [vaddr, vaddr + size) (Unmap collected it); failing is an emulator fault.
	void UnmapOne(uint64_t vaddr, uint64_t size) {
		MapEntry old {};
		{
			std::lock_guard lock(m_mutex);
			auto            next = m_maps.upper_bound(vaddr);
			EXIT_IF(next == m_maps.begin());
			auto entry = std::prev(next);
			EXIT_IF(vaddr + size > entry->second.vaddr + entry->second.size);
			old = entry->second;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
			InvalidateMapHints(entry->second.vaddr, entry->second.size);
			m_maps.erase(entry);
#endif
		}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		const uint64_t left_size  = vaddr - old.vaddr;
		const uint64_t right_addr = vaddr + size;
		const uint64_t right_size = old.vaddr + old.size - right_addr;
		if (left_size == 0 && right_size == 0) {
			EXIT_IF(!UnmapViewPreservePlaceholder(reinterpret_cast<void*>(old.vaddr), old.size));
			return;
		}

		// KYTY_TRANSIENT_UNMAP_RETRY: the parts that stay mapped vanish until they are mapped again.
		std::optional<TransientUnmapWindows::Scope> transient;
		if (TransientUnmapRetryEnabled()) {
			transient.emplace(old.vaddr, old.vaddr + old.size);
		}
		// Upstream 59723ae19: mapping the survivors again resets them to the view's mode, so the
		// protections guest mprotect and write tracking set on them are applied again afterwards.
		std::vector<MEMORY_BASIC_INFORMATION> protections;
		QueryProtections(old.vaddr, left_size, old.mode, &protections);
		QueryProtections(right_addr, right_size, old.mode, &protections);

		EXIT_IF(!UnmapViewPreservePlaceholder(reinterpret_cast<void*>(old.vaddr), old.size));
		EXIT_IF(left_size != 0 && !SplitPlaceholder(old.vaddr, left_size));
		EXIT_IF(right_size != 0 && !SplitPlaceholder(vaddr, size));
		if (left_size != 0) {
			EXIT_IF(!MapFixed(old.vaddr, left_size, old.backing_offset, old.mode));
			g_remapped_views.emplace_back(old.vaddr, left_size);
		}
		if (right_size != 0) {
			EXIT_IF(!MapFixed(right_addr, right_size, old.backing_offset + (right_addr - old.vaddr),
			                  old.mode));
			g_remapped_views.emplace_back(right_addr, right_size);
		}
		for (const auto& info: protections) {
			EXIT_IF(!ApplyProtection(info.BaseAddress, info.RegionSize, info.Protect));
		}
#else
		(void)old;
		// Replace only the requested range so concurrent accesses and GPU watch
		// protections on the surviving mappings remain intact.
		EXIT_IF(!UnmapViewPreservePlaceholder(reinterpret_cast<void*>(vaddr), size));

		std::lock_guard lock(m_mutex);
		InvalidateMapHints();
		RemoveMappingsUnlocked(vaddr, size);
#endif
	}

	bool Contains(uint64_t vaddr, uint64_t size) {
		if (size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}

		MapReadLock     lock(m_mutex);
		const auto      end     = vaddr + size;
		auto            current = vaddr;

		while (current < end) {
			MapEntry entry {};
			if (!FindContainingUnlocked(current, 1, &entry)) {
				return false;
			}
			const auto entry_end = entry.vaddr + entry.size;
			if (entry_end <= current) {
				return false;
			}
			current = std::min(end, entry_end);
		}

		return true;
	}

private:
	// Backing reads share m_mutex (upstream 7e011fa56) unless KYTY_RENDERER_BATCH=1, whose
	// m_map_hints FindContainingUnlocked updates in place: a reader that looks mappings up through
	// it then holds m_mutex exclusively, as before. Readers of m_maps alone always share it.
	class MapReadLock {
	public:
		explicit MapReadLock(std::shared_mutex& mutex)
		    : m_mutex(mutex), m_exclusive(Common::RendererBatchEnabled()) {
			if (m_exclusive) {
				m_mutex.lock();
			} else {
				m_mutex.lock_shared();
			}
		}
		~MapReadLock() {
			if (m_exclusive) {
				m_mutex.unlock();
			} else {
				m_mutex.unlock_shared();
			}
		}
		KYTY_CLASS_NO_COPY(MapReadLock);

	private:
		std::shared_mutex& m_mutex;
		bool               m_exclusive;
	};

	enum class TransferKind { Read, Write };

	// Starts at 1 so zero-initialized GuestBackingMappingCache entries never match.
	inline static std::atomic<uint64_t> s_map_generation {1};
	// KYTY_MAP_REGION_EPOCH: a change count per 64 MiB of guest address (1 TiB), each starting at
	// (region + 1) << 32, so no region's tag equals another's or the global generation's.
	static constexpr uint64_t RegionEpochBits  = 26;
	static constexpr uint64_t RegionEpochCount = uint64_t {1} << (40u - RegionEpochBits);
	inline static std::unique_ptr<std::atomic<uint64_t>[]> s_region_epochs = [] {
		auto epochs = std::make_unique<std::atomic<uint64_t>[]>(RegionEpochCount);
		for (uint64_t region = 0; region < RegionEpochCount; region++) {
			epochs[region].store((region + 1) << 32u, std::memory_order_relaxed);
		}
		return epochs;
	}();

	// Small reads only: the lock matters for descriptor-sized probes, and they go through a
	// bounce buffer so a failed read never modifies the destination (as on the locked path).
	// Reads only: a write through a mapping being removed concurrently could not be undone.
	static constexpr uint64_t MAX_CACHED_MAPPING_READ = 256;

	bool TryReadCachedMapping(uint64_t vaddr, void* data, uint64_t size) {
		if (!IsAvailable() || size == 0 || size > MAX_CACHED_MAPPING_READ ||
		    UINT64_MAX - vaddr < size) {
			return false;
		}
		uint64_t generation = 0;
		if (const auto* entry = FindCachedMapping(vaddr, size, generation); entry != nullptr) {
			// RangeOk held for the whole record when it was cached under m_mutex.
			std::array<uint8_t, MAX_CACHED_MAPPING_READ> bounce;
			std::memcpy(bounce.data(),
			            m_backing_base + entry->backing_offset + (vaddr - entry->vaddr),
			            static_cast<size_t>(size));
			// Seqlock-style validation: if a map mutation started during the copy, the caller
			// redoes the read under m_mutex so it is ordered before or after that mutation.
			std::atomic_thread_fence(std::memory_order_acquire);
			if (MappingTag(vaddr) != generation) {
				return false;
			}
			std::memcpy(data, bounce.data(), static_cast<size_t>(size));
			return true;
		}
		return false;
	}

	// This thread's record covering [vaddr, vaddr + size) whose tag is the current
	// MappingTag(vaddr) (returned in `tag`), or nullptr.
	const GuestBackingMappingCache::Entry* FindCachedMapping(uint64_t vaddr, uint64_t size,
	                                                         uint64_t& tag) const {
		tag              = MappingTag(vaddr);
		const auto covers = [&](const GuestBackingMappingCache::Entry& entry) {
			return entry.owner == this && entry.generation == tag && vaddr >= entry.vaddr &&
			       vaddr - entry.vaddr < entry.size && size <= entry.size - (vaddr - entry.vaddr);
		};
		auto& cache = t_backing_mapping_cache;
		if (MapRegionEpochEnabled()) {
			const auto& entry = cache.direct[(vaddr >> 18u) % cache.direct.size()];
			return covers(entry) ? &entry : nullptr;
		}
		for (const auto& entry: cache.entries) {
			if (covers(entry)) {
				return &entry;
			}
		}
		return nullptr;
	}

	// Caller holds m_mutex, so the tags cannot change while they are sampled. `access` is the
	// address being read (inside the mapping): with region epochs the record is valid for that
	// address's region and kept in its granule's slot.
	void RememberMappingUnlocked(uint64_t vaddr, uint64_t size, uint64_t backing_offset,
	                             uint64_t access) const {
		if (!RangeOk(backing_offset, size)) {
			return;
		}
		auto&                                 cache = t_backing_mapping_cache;
		const GuestBackingMappingCache::Entry record {this, MappingTag(access), vaddr, size,
		                                              backing_offset};
		if (MapRegionEpochEnabled()) {
			cache.direct[(access >> 18u) % cache.direct.size()] = record;
			return;
		}
		cache.entries[cache.next++ % cache.entries.size()] = record;
	}

	template <typename Transfer>
	bool TryTransferBacking(uint64_t vaddr, uint64_t size, Transfer transfer, TransferKind kind,
	                        bool remember_mapping = false) {
		if (!IsAvailable() || size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}

		std::optional<std::lock_guard<std::shared_mutex>> write_lock;
		std::optional<MapReadLock>                        read_lock;
		if (kind == TransferKind::Write) {
			write_lock.emplace(m_mutex);
		} else {
			read_lock.emplace(m_mutex);
#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
			if (g_test_backing_read != nullptr) {
				g_test_backing_read(vaddr, size);
			}
#endif
		}
		const auto end = vaddr + size;
		// Shader descriptor reads normally fit in one mapping. Validate that
		// complete range before copying, under the same mapping lock, so the
		// common path needs one tree lookup instead of validation plus lookup.
		static const bool fast_transfers = [] {
			const auto* value = std::getenv("KYTY_FAST_BACKING_TRANSFERS");
			return value != nullptr && std::strcmp(value, "1") == 0;
		}();
		if (fast_transfers) {
			MapEntry entry {};
			if (!FindContainingUnlocked(vaddr, 1, &entry)) {
				return false;
			}
			if (size <= entry.size - (vaddr - entry.vaddr)) {
				const auto offset = entry.backing_offset + vaddr - entry.vaddr;
				if (!RangeOk(offset, size)) {
					return false;
				}
				if (remember_mapping) {
					RememberMappingUnlocked(entry.vaddr, entry.size, entry.backing_offset, vaddr);
				}
				transfer(m_backing_base + offset, 0, static_cast<size_t>(size));
				return true;
			}
		}
		auto            current = vaddr;
		while (current < end) {
			MapEntry entry {};
			if (!FindContainingUnlocked(current, 1, &entry)) {
				return false;
			}
			const auto bytes = std::min(end, entry.vaddr + entry.size) - current;
			if (!RangeOk(entry.backing_offset + current - entry.vaddr, bytes)) {
				return false;
			}
			if (remember_mapping && bytes == size) {
				// One mapping covers the whole read; later reads may translate it lock-free.
				RememberMappingUnlocked(entry.vaddr, entry.size, entry.backing_offset, vaddr);
			}
			current += bytes;
		}

		current = vaddr;
		while (current < end) {
			MapEntry entry {};
			EXIT_IF(!FindContainingUnlocked(current, 1, &entry));
			const auto bytes  = std::min(end, entry.vaddr + entry.size) - current;
			const auto offset = entry.backing_offset + current - entry.vaddr;
			transfer(m_backing_base + offset, current - vaddr, static_cast<size_t>(bytes));
			current += bytes;
		}
		return true;
	}

	struct MapEntry {
		uint64_t            vaddr          = 0;
		uint64_t            size           = 0;
		uint64_t            backing_offset = 0;
		VirtualMemory::Mode mode           = VirtualMemory::Mode::NoAccess;
	};

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX
	void RemoveMappingsUnlocked(uint64_t vaddr, uint64_t size) {
		const auto end = vaddr + size;
		auto       it = m_maps.upper_bound(vaddr);
		if (it != m_maps.begin()) {
			--it;
		}
		while (it != m_maps.end() && it->first < end) {
			const auto old     = it->second;
			const auto old_end = old.vaddr + old.size;
			if (old_end <= vaddr) {
				++it;
				continue;
			}
			it = m_maps.erase(it);
			if (old.vaddr < vaddr) {
				m_maps.emplace(old.vaddr,
				               MapEntry {old.vaddr, vaddr - old.vaddr, old.backing_offset, old.mode});
			}
			if (end < old_end) {
				m_maps.emplace(end, MapEntry {end, old_end - end,
				                             old.backing_offset + end - old.vaddr, old.mode});
			}
		}
	}
#endif

	bool FindContainingUnlocked(uint64_t vaddr, uint64_t size, MapEntry* out) const {
		EXIT_IF(out == nullptr);

		if (size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}
		if (Common::RendererBatchEnabled()) {
			// These are mapping records, never cached guest bytes. Both lookup and
			// transfer remain under m_mutex; every map mutation clears the hints.
			for (const auto& hint: m_map_hints) {
				if (hint.size != 0 && vaddr >= hint.vaddr &&
				    vaddr - hint.vaddr < hint.size && size <= hint.size - (vaddr - hint.vaddr)) {
					*out = hint;
					return true;
				}
			}
		}

		auto next = m_maps.upper_bound(vaddr);
		if (next == m_maps.begin()) {
			return false;
		}
		const auto& entry = std::prev(next)->second;
		if (vaddr + size <= entry.vaddr + entry.size) {
			*out = entry;
			if (Common::RendererBatchEnabled()) {
				m_map_hints[m_next_map_hint++ % m_map_hints.size()] = entry;
			}
			return true;
		}

		return false;
	}

	// Called under m_mutex before every m_maps mutation. The generation bump also retires all
	// per-thread GuestBackingMappingCache entries, which are read without m_mutex.
	void InvalidateMapHints() {
		m_map_hints = {};
		s_map_generation.fetch_add(1, std::memory_order_seq_cst);
	}
	// The same for a change of the mappings in [vaddr, vaddr + size) only (every mapping the change
	// adds, removes or replaces lies inside it): with KYTY_MAP_REGION_EPOCH the records of other
	// regions stay valid.
	void InvalidateMapHints(uint64_t vaddr, uint64_t size) {
		if (!MapRegionEpochEnabled() || size == 0 || UINT64_MAX - vaddr < size) {
			InvalidateMapHints();
			return;
		}
		m_map_hints     = {};
		const auto last = (vaddr + size - 1) >> RegionEpochBits;
		if (last >= RegionEpochCount) {
			s_map_generation.fetch_add(1, std::memory_order_seq_cst);
		}
		for (auto region = vaddr >> RegionEpochBits; region <= last && region < RegionEpochCount;
		     region++) {
			s_region_epochs[region].fetch_add(1, std::memory_order_seq_cst);
		}
	}

	[[nodiscard]] bool RangeOk(uint64_t backing_offset, uint64_t size) const {
		return size != 0 && backing_offset < m_size && size <= m_size - backing_offset;
	}

	bool EnsureCommitted(uint64_t backing_offset, uint64_t size) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		return !m_lazy_commit ||
		       VirtualAlloc(m_backing_base + backing_offset, size, MEM_COMMIT, PAGE_READWRITE) !=
		           nullptr;
#else
		return true;
#endif
	}

	static void SetFailure(FailureReason* out, FailureReason reason) {
		if (out != nullptr) {
			*out = reason;
		}
	}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	static DWORD GetProtect(VirtualMemory::Mode mode) {
		switch (mode) {
			case VirtualMemory::Mode::Read: return PAGE_READONLY;
			case VirtualMemory::Mode::Write:
			case VirtualMemory::Mode::ReadWrite: return PAGE_READWRITE;
			case VirtualMemory::Mode::Execute: return PAGE_EXECUTE;
			case VirtualMemory::Mode::ExecuteRead: return PAGE_EXECUTE_READ;
			case VirtualMemory::Mode::ExecuteWrite:
			case VirtualMemory::Mode::ExecuteReadWrite: return PAGE_EXECUTE_READWRITE;
			case VirtualMemory::Mode::NoAccess:
			default: return PAGE_NOACCESS;
		}
	}

	// Collects the page runs of the span whose protection differs from the view's mode.
	static void QueryProtections(uint64_t vaddr, uint64_t size, VirtualMemory::Mode mode,
	                             std::vector<MEMORY_BASIC_INFORMATION>* out) {
		const auto end = vaddr + size;
		for (auto addr = vaddr; addr < end;) {
			MEMORY_BASIC_INFORMATION info {};
			EXIT_IF(VirtualQuery(reinterpret_cast<void*>(addr), &info, sizeof(info)) == 0);
			info.RegionSize = std::min<SIZE_T>(info.RegionSize, end - addr);
			if (info.Protect != GetProtect(mode)) {
				out->push_back(info);
			}
			addr += info.RegionSize;
		}
	}

	static bool ApplyProtection(void* ptr, uint64_t size, DWORD protect) {
		DWORD old_protect = 0;
		return VirtualProtect(ptr, size, protect, &old_protect) != 0;
	}

	static bool SplitPlaceholder(uint64_t vaddr, uint64_t size) {
		if (size == 0) {
			return true;
		}
		return VirtualFree(reinterpret_cast<void*>(vaddr), size,
		                   MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != 0;
	}

	void* ReplacePlaceholderView(uint64_t vaddr, uint64_t size, uint64_t backing_offset,
	                             VirtualMemory::Mode mode, FailureReason* failure_reason) {
		const DWORD map_protect =
		    mode == VirtualMemory::Mode::NoAccess ? PAGE_READWRITE : GetProtect(mode);
		void* ptr =
		    MapViewOfFile3(m_handle, GetCurrentProcess(), reinterpret_cast<void*>(vaddr),
		                   backing_offset, size, MEM_REPLACE_PLACEHOLDER, map_protect, nullptr, 0);
		if (ptr == nullptr || reinterpret_cast<uint64_t>(ptr) != vaddr) {
			if (ptr != nullptr) {
				UnmapViewOfFile2(GetCurrentProcess(), ptr, MEM_PRESERVE_PLACEHOLDER);
			}
			SetFailure(failure_reason, FailureReason::PlaceholderMapFailed);
			return nullptr;
		}

		if (mode == VirtualMemory::Mode::NoAccess && !ApplyProtection(ptr, size, PAGE_NOACCESS)) {
			UnmapViewOfFile2(GetCurrentProcess(), ptr, MEM_PRESERVE_PLACEHOLDER);
			SetFailure(failure_reason, FailureReason::ProtectFailed);
			return nullptr;
		}
		return ptr;
	}

	static bool UnmapViewPreservePlaceholder(void* vaddr, uint64_t /*size*/) {
		return UnmapViewOfFile2(GetCurrentProcess(), vaddr, MEM_PRESERVE_PLACEHOLDER) != 0;
	}

	HANDLE m_handle = nullptr;
	bool m_lazy_commit = false;
	bool m_lazy_zero = false;
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
	[[nodiscard]] static uint64_t GetMappableTestSize() { return 0x4000; }

	static int GetProtect(VirtualMemory::Mode mode) {
		switch (mode) {
			case VirtualMemory::Mode::Read: return PROT_READ;
			case VirtualMemory::Mode::Write:
			case VirtualMemory::Mode::ReadWrite: return PROT_READ | PROT_WRITE;
			case VirtualMemory::Mode::Execute: return PROT_EXEC;
			case VirtualMemory::Mode::ExecuteRead: return PROT_EXEC | PROT_READ;
			case VirtualMemory::Mode::ExecuteWrite:
			case VirtualMemory::Mode::ExecuteReadWrite: return PROT_EXEC | PROT_READ | PROT_WRITE;
			case VirtualMemory::Mode::NoAccess:
			default: return PROT_NONE;
		}
	}

	void* MapView(uint64_t vaddr, uint64_t size, uint64_t backing_offset, VirtualMemory::Mode mode,
	              FailureReason* failure_reason) {
#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
		if (const auto callback = g_test_before_backing_map) {
			g_test_before_backing_map = nullptr;
			callback(vaddr, size);
		}
#endif
		void* ptr = mmap(reinterpret_cast<void*>(vaddr), size, GetProtect(mode),
		                 MAP_SHARED | MAP_FIXED, m_fd, static_cast<off_t>(backing_offset));
		if (ptr == MAP_FAILED) {
			SetFailure(failure_reason, FailureReason::FixedMapViewFailed);
			return nullptr;
		}
		return ptr;
	}

	// Replace the file view atomically instead of exposing an unmapped hole in the
	// process-lifetime guest reservation.
	static bool UnmapViewPreservePlaceholder(void* vaddr, uint64_t size) {
		void* ptr = mmap(vaddr, size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
		return ptr != MAP_FAILED && ptr == vaddr;
	}

	int m_fd = -1;
#endif

	uint8_t*                     m_backing_base = nullptr;
	uint64_t                     m_size         = 0;
	std::shared_mutex            m_mutex;
	std::map<uint64_t, MapEntry> m_maps;
	mutable std::array<MapEntry, 4> m_map_hints {};
	mutable size_t m_next_map_hint = 0;
};

class GuestAddressSpace {
public:
	explicit GuestAddressSpace(uint64_t backing_size) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		SYSTEM_INFO info {};
		GetSystemInfo(&info);
		m_granularity = info.dwAllocationGranularity;
#endif
		ReserveGuestRegions();
		m_backing = new GuestBackingStore(backing_size);
		if (!m_backing->IsAvailable()) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
			EXIT("could not reserve %" PRIu64 " MB for guest direct memory. Windows commits\n"
			     "this up front, so the paging file is usually what needs to be larger.\n",
			     backing_size / (1024U * 1024U));
#else
			EXIT("could not reserve %" PRIu64 " MB for guest direct memory\n",
			     backing_size / (1024U * 1024U));
#endif
		}
	}

	~GuestAddressSpace() {
		delete m_backing;
		m_backing = nullptr;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		for (const auto& [start, size]: m_owned) {
			const auto end     = start + size;
			auto       current = start;
			while (current < end) {
				MEMORY_BASIC_INFORMATION info {};
				EXIT_IF(VirtualQuery(reinterpret_cast<const void*>(current), &info, sizeof(info)) ==
				        0);
				const auto region_start = reinterpret_cast<uint64_t>(info.BaseAddress);
				const auto region_end   = region_start + static_cast<uint64_t>(info.RegionSize);
				if (info.State == MEM_COMMIT) {
					EXIT_IF(VirtualFree(reinterpret_cast<void*>(region_start), info.RegionSize,
					                    MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == 0);
					continue;
				}
				if (info.State == MEM_RESERVE) {
					EXIT_IF(VirtualFree(info.AllocationBase, 0, MEM_RELEASE) == 0);
				}
				current = region_end;
			}
		}
#else
		for (const auto& [start, size]: m_owned) {
			munmap(reinterpret_cast<void*>(start), size);
		}
#endif
	}

	KYTY_CLASS_NO_COPY(GuestAddressSpace);

	[[nodiscard]] uint64_t GetGranularity() const { return m_granularity; }
	[[nodiscard]] uint64_t GetBackingBase() const { return m_backing->GetBackingBase(); }
	[[nodiscard]] uint64_t GetBackingSize() const { return m_backing->GetBackingSize(); }

	bool ZeroBacking(uint64_t backing_offset, uint64_t size) {
		return m_backing->ZeroRange(backing_offset, size);
	}

	uint64_t DropBacking(uint64_t backing_offset, uint64_t size) {
		return m_backing->DropRange(backing_offset, size);
	}

	[[nodiscard]] bool Owns(uint64_t vaddr, uint64_t size) {
		if (size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}
		std::shared_lock lock(m_mutex);
		return std::any_of(m_owned.begin(), m_owned.end(), [vaddr, size](const auto& range) {
			return vaddr >= range.first && vaddr + size <= range.first + range.second;
		});
	}

	[[nodiscard]] bool OverlapsOwned(uint64_t vaddr, uint64_t size) {
		if (size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}
		std::lock_guard lock(m_mutex);
		return std::any_of(m_owned.begin(), m_owned.end(), [vaddr, size](const auto& range) {
			return VirtualRangesOverlap(vaddr, size, range.first, range.second);
		});
	}

	// Writes the backed bytes of a range that holds no private mappings.
	bool TryWriteBacking(uint64_t vaddr, const void* data, uint64_t size) {
		if (!Owns(vaddr, size)) {
			return false;
		}
		std::shared_lock lock(m_mutex);
		return !OverlapsPrivateUnlocked(vaddr, size) &&
		       m_backing->TryWriteBacking(vaddr, data, size);
	}

	bool TryReadBacking(uint64_t vaddr, void* data, uint64_t size) {
		return m_backing->TryReadBacking(vaddr, data, size);
	}

	bool TryReadBackingDirect(uint64_t vaddr, void* data, uint64_t size) {
		return m_backing->TryReadBackingDirect(vaddr, data, size);
	}

	template <typename Inspect>
	bool TryInspectBacking(uint64_t vaddr, uint64_t size, Inspect& inspect, bool* locked) {
		return m_backing->TryInspectBacking(vaddr, size, inspect, locked);
	}

	bool TryReadSparseBacking(uint64_t vaddr, void* data, uint64_t size) {
		return m_backing->TryReadSparseBacking(vaddr, data, size);
	}

	// Upstream 40692dfb6 (CopySparseMemory<copy_private>): backing bytes plus, with copy_private,
	// the private mappings in the backing gaps read in place; without it, private mappings fail.
	template <bool copy_private>
	bool CopySparseMemory(uint64_t vaddr, void* data, uint64_t size) {
		if (data == nullptr || !Owns(vaddr, size)) {
			return false;
		}
		std::shared_lock lock(m_mutex);
		if constexpr (!copy_private) {
			if (OverlapsPrivateUnlocked(vaddr, size)) {
				return false;
			}
		}
		return m_backing->TryReadSparseBacking(
		    vaddr, data, size, [&](uint64_t start, uint8_t* destination, uint64_t bytes) {
			    const auto zero = [](uint64_t, uint8_t* output, uint64_t length) {
				    std::memset(output, 0, length);
			    };
			    if constexpr (copy_private) {
				    // Backing gaps can contain private mappings or reservations only.
				    CopySparseRange(m_mapped, start, destination, bytes,
				                    [](const auto& region, uint64_t address) {
					                    EXIT_IF(region.type != MappingType::Private);
					                    return reinterpret_cast<const void*>(address);
				                    },
				                    zero);
			    } else {
				    zero(start, destination, bytes);
			    }
		    });
	}

	const uint8_t* BackingAlias(uint64_t vaddr, uint64_t size) {
		return m_backing->BackingAlias(vaddr, size);
	}

	const uint8_t* BackingAliasCached(uint64_t vaddr, uint64_t size, uint64_t& generation) const {
		return m_backing->BackingAliasCached(vaddr, size, generation);
	}
	[[nodiscard]] static uint64_t BackingMapGeneration() { return GuestBackingStore::MapGeneration(); }
	[[nodiscard]] static uint64_t BackingMappingTag(uint64_t vaddr) {
		return GuestBackingStore::MappingTag(vaddr);
	}

	bool BackingContains(uint64_t vaddr, uint64_t size) { return m_backing->Contains(vaddr, size); }

	bool Protect(uint64_t vaddr, uint64_t size, VirtualMemory::Mode mode) {
		if (size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}
		std::lock_guard lock(m_mutex);
		return ProtectMappedUnlocked(vaddr, size, mode);
	}

	bool ProtectTransient(uint64_t vaddr, uint64_t size, VirtualMemory::Mode mode) {
		if (size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
		const bool uffd = Common::UffdWriteWatch::Enabled();
#else
		constexpr bool uffd = false;
#endif
		// KYTY_PROTECT_LOCK_SHARED (memory.cpp): a reader of the mappings only.
		if (!uffd && ProtectLockShared()) {
			std::shared_lock lock(m_mutex);
			return ProtectMappedUnlocked(vaddr, size, mode, TrackerSpareEnabled());
		}
		std::lock_guard lock(m_mutex);
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
		// KYTY_UFFD_WP (common/platform/uffdWriteWatch.h): write-watching without mprotect.
		if (uffd) {
			return ProtectTrackedUnlocked(vaddr, size, mode);
		}
#endif
		return ProtectMappedUnlocked(vaddr, size, mode, TrackerSpareEnabled());
	}

	// KYTY_TRACKER_SPARE: the stacks of live threads that run on memory the game gave them
	// (scePthreadAttrSetstack), in its own mapped memory. The page tracker's protections leave them
	// writable (ProtectMappedUnlocked): a write to a protected page of the stack a thread runs on
	// cannot be reported (Windows puts the fault's record on that same stack and ends the process).
	// What the tracker protected in the range before is made writable at once.
	void AddLiveStack(uint64_t vaddr, uint64_t size) {
		if (size == 0 || UINT64_MAX - vaddr < size + HostPageSize()) {
			return;
		}
		const auto      start = AlignDown(vaddr, HostPageSize());
		const auto      end   = AlignUp(vaddr + size, HostPageSize());
		std::lock_guard lock(m_mutex);
		m_live_stacks.emplace(start, end);
		auto it = m_mapped.upper_bound(start);
		if (it != m_mapped.begin()) {
			--it;
		}
		for (; it != m_mapped.end() && it->second.vaddr < end; ++it) {
			const auto& region      = it->second;
			const auto  range_start = std::max(start, region.vaddr);
			const auto  range_end   = std::min(end, region.vaddr + region.size);
			if (region.type == MappingType::Backing && range_start < range_end) {
				(void)VirtualMemory::Protect(range_start, range_end - range_start,
				                             VirtualMemory::Mode::ReadWrite);
			}
		}
	}

	// Whether the range was a live stack (AddLiveStack); the tracker may protect it again.
	bool RemoveLiveStack(uint64_t vaddr, uint64_t size) {
		if (size == 0 || UINT64_MAX - vaddr < size + HostPageSize()) {
			return false;
		}
		const auto      start = AlignDown(vaddr, HostPageSize());
		const auto      end   = AlignUp(vaddr + size, HostPageSize());
		std::lock_guard lock(m_mutex);
		const auto [first, last] = m_live_stacks.equal_range(start);
		for (auto it = first; it != last; ++it) {
			if (it->second == end) {
				m_live_stacks.erase(it);
				return true;
			}
		}
		return false;
	}

	bool MapBacking(uint64_t vaddr, uint64_t size, uint64_t backing_offset,
	                VirtualMemory::Mode               mode,
	                GuestBackingStore::FailureReason* failure_reason = nullptr) {
		std::lock_guard lock(m_mutex);
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX
		const bool replacing = ContainsMappedUnlocked(vaddr, size, MappingType::Backing);
#else
		constexpr bool replacing = false;
#endif
		if (!replacing && !ConsumeUnlocked(vaddr, size)) {
			if (failure_reason != nullptr) {
				*failure_reason = GuestBackingStore::FailureReason::AddressRangeUnavailable;
			}
			return false;
		}
		const auto host_mode = VirtualMemory::IsExecute(mode)
		                           ? VirtualMemory::Mode::ExecuteReadWrite
		                           : VirtualMemory::Mode::ReadWrite;
		if (m_backing->MapFixed(vaddr, size, backing_offset, host_mode, failure_reason)) {
			if (!replacing) {
				EXIT_IF(!AddMappedUnlocked(vaddr, size, MappingType::Backing));
			}
			return true;
		}
		if (!replacing) {
			AddFreeUnlocked(vaddr, size);
		}
		return false;
	}

	bool UnmapBacking(uint64_t vaddr, uint64_t size) {
		bool unmapped = false;
		{
			std::lock_guard lock(m_mutex);
			if (ContainsMappedUnlocked(vaddr, size, MappingType::Backing) &&
			    m_backing->Unmap(vaddr, size)) {
				EXIT_IF(!RemoveMappedUnlocked(vaddr, size, MappingType::Backing));
				AddFreeUnlocked(vaddr, size);
				unmapped = true;
			}
		}
		// Outside the lock: the page tracker protects through it (ProtectTransient).
		ResyncRemappedViews();
		return unmapped;
	}

	uint64_t ReserveAligned(uint64_t search_addr, uint64_t size, uint64_t alignment) {
		if (size == 0) {
			return 0;
		}
		alignment = std::max<uint64_t>(alignment != 0 ? alignment : PageSize(), PageSize());
		std::lock_guard lock(m_mutex);
		const auto alloc_end = GetAmmWindowBase();
		if (search_addr != 0 && search_addr < alloc_end) {
			return FindFreeAlignedUnlocked(search_addr, alloc_end, size, alignment);
		}
		// No hint, or one at or above the AMM window: the default search, as
		// FindGuestFreeRange falls back for such a hint.
		auto addr = FindFreeAlignedUnlocked(HOST_SYSTEM_MANAGED_MIN, HOST_SYSTEM_MANAGED_MAX + 1u,
		                                    size, alignment);
		return addr != 0 ? addr
		                 : FindFreeAlignedUnlocked(HOST_USER_MIN, alloc_end, size, alignment);
	}

	uint64_t FindFreeAligned(uint64_t search_start, uint64_t search_end, uint64_t size,
	                         uint64_t alignment) {
		if (size == 0 || alignment == 0) {
			return 0;
		}
		alignment = std::max<uint64_t>(alignment, PageSize());
		std::lock_guard lock(m_mutex);
		return FindFreeAlignedUnlocked(search_start, search_end, size, alignment);
	}

#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
	bool TestContainsFree(uint64_t vaddr, uint64_t size) {
		std::lock_guard lock(m_mutex);
		return FindContaining(vaddr, size) != m_free.end();
	}
#endif

	bool ReleaseFree(uint64_t vaddr, uint64_t size) {
		std::lock_guard lock(m_mutex);
		return FindContaining(vaddr, size) != m_free.end();
	}

	bool Commit(uint64_t vaddr, uint64_t size, VirtualMemory::Mode mode) {
		std::lock_guard lock(m_mutex);
		if (!ConsumeUnlocked(vaddr, size)) {
			return false;
		}
		const auto host_mode = VirtualMemory::IsExecute(mode)
		                           ? VirtualMemory::Mode::ExecuteReadWrite
		                           : VirtualMemory::Mode::ReadWrite;

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		auto* ptr = VirtualAlloc2(GetCurrentProcess(), reinterpret_cast<void*>(vaddr), size,
		                          MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER,
		                          GetProtect(host_mode), nullptr, 0);
		if (ptr == nullptr || reinterpret_cast<uint64_t>(ptr) != vaddr) {
			if (ptr != nullptr) {
				VirtualFree(ptr, 0, MEM_RELEASE);
			}
			AddFreeUnlocked(vaddr, size);
			return false;
		}
		EXIT_IF(!AddMappedUnlocked(vaddr, size, MappingType::Private));
		return true;
#else
		if (VirtualMemory::Protect(vaddr, size, host_mode)) {
			EXIT_IF(!AddMappedUnlocked(vaddr, size, MappingType::Private));
			return true;
		}
		AddFreeUnlocked(vaddr, size);
		return false;
#endif
	}

	bool ReleaseCommitted(uint64_t vaddr, uint64_t size) {
		if (vaddr == 0 || size == 0 || !IsPageAligned(vaddr) || !IsPageAligned(size)) {
			return false;
		}
		std::lock_guard lock(m_mutex);
		if (!ContainsMappedUnlocked(vaddr, size, MappingType::Private)) {
			return false;
		}
		const auto end     = vaddr + size;
		auto       current = vaddr;
		std::vector<std::pair<uint64_t, uint64_t>> regions;
		while (current < end) {
			const auto it       = FindMappedContainingUnlocked(current);
			const auto part_end = std::min(end, it->second.vaddr + it->second.size);
			regions.emplace_back(current, part_end - current);
			current = part_end;
		}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		for (const auto& [region_vaddr, region_size]: regions) {
			EXIT_IF(VirtualFree(reinterpret_cast<void*>(region_vaddr), region_size,
			                    MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == 0);
		}
		// ReleaseCommitted also publishes the aggregate span as one logical free range.
		EXIT_IF(regions.size() > 1 && !CoalescePlaceholders(vaddr, size));
#else
		for (const auto& [region_vaddr, region_size]: regions) {
			RestorePlaceholder(region_vaddr, region_size);
		}
#endif
		EXIT_IF(!RemoveMappedUnlocked(vaddr, size, MappingType::Private));
		AddFreeUnlocked(vaddr, size);
		return true;
	}

	bool SelfTest() {
		const auto addr = ReserveAligned(0, PageSize(), PageSize());
		if (addr == 0) {
			LOGF_COLOR(Log::Color::Red,
			           "\t guest address-space self-test: 16 KiB range unavailable\n");
			return false;
		}
		if (!Commit(addr, PageSize(), VirtualMemory::Mode::ReadWrite)) {
			LOGF_COLOR(Log::Color::Red, "\t guest address-space self-test: commit failed\n");
			return false;
		}

		auto* ptr = reinterpret_cast<uint64_t*>(addr);
		*ptr      = 0x4b59545950484f4cull; // "KYTYPHOL"

		if (!ReleaseCommitted(addr, PageSize())) {
			LOGF_COLOR(Log::Color::Red,
			           "\t guest address-space self-test: release-committed failed\n");
			return false;
		}

		LOGF_COLOR(Log::Color::Green, "\t guest address-space self-test: ok\n");
		return true;
	}

private:
	enum class MappingType { Backing, Private };
	// KYTY_UFFD_WP: whether a mapping's tracking protection uses userfaultfd write-protection.
	// Unknown until its first tracking call, which registers it; Unsupported: its kind cannot be
	// tracked that way (mprotect only); Failed: registered, but an ioctl failed later, so mprotect
	// is authoritative and write-protect bits are only ever cleared (never set) from then on.
	enum class UffdState : uint8_t { Unknown, Registered, Unsupported, Failed };

	struct MappedRegion {
		uint64_t    vaddr = 0;
		uint64_t    size  = 0;
		MappingType type  = MappingType::Private;
		UffdState   uffd  = UffdState::Unknown;
	};

	static constexpr uint64_t PageSize() { return 0x4000; }
	// The host's page, the page tracker's (TRACKER_PAGE_SIZE).
	static constexpr uint64_t HostPageSize() { return 0x1000; }

	static uint64_t AlignUp(uint64_t value, uint64_t alignment) {
		if (alignment == 0) {
			return 0;
		}
		const auto remainder = value % alignment;
		const auto increment = (remainder != 0 ? alignment - remainder : 0);
		return increment <= UINT64_MAX - value ? value + increment : 0;
	}

	static uint64_t AlignDown(uint64_t value, uint64_t alignment) {
		return value & ~(alignment - 1u);
	}

	[[nodiscard]] static bool IsPageAligned(uint64_t value) {
		return (value & (PageSize() - 1u)) == 0;
	}

	[[nodiscard]] bool IsGranularityAligned(uint64_t value) const {
		return (value & (m_granularity - 1u)) == 0;
	}

	// spare (KYTY_TRACKER_SPARE, the page tracker's protections only): private mappings are left
	// alone, and a protection that takes write access away leaves live stacks out.
	bool ProtectMappedUnlocked(uint64_t vaddr, uint64_t size, VirtualMemory::Mode mode,
	                           bool spare = false) {
		const auto end = vaddr + size;
		auto       it  = m_mapped.upper_bound(vaddr);
		if (it != m_mapped.begin()) {
			--it;
		}
		for (; it != m_mapped.end() && it->second.vaddr < end; ++it) {
			const auto& region      = it->second;
			const auto  range_start = std::max(vaddr, region.vaddr);
			const auto  range_end   = std::min(end, region.vaddr + region.size);
			if (range_start >= range_end) {
				continue;
			}
			if (spare && region.type != MappingType::Backing) {
				static std::atomic<uint32_t> reported {0};
				if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
					LOGF("Page tracking: left the protection of private memory (program code, a "
					     "stack) at 0x%016" PRIx64 "+0x%" PRIx64 " alone (a GPU buffer over it)\n",
					     range_start, range_end - range_start);
				}
				continue;
			}
			if (spare && !m_live_stacks.empty() &&
			    (static_cast<uint32_t>(mode) & static_cast<uint32_t>(VirtualMemory::Mode::Write)) ==
			        0) {
				if (!ProtectAroundLiveStacksUnlocked(range_start, range_end, mode)) {
					return false;
				}
				continue;
			}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
			// KYTY_READ_GUARD: a guest view's no access as a guard page over read-only.
			if (range_start < range_end && mode == VirtualMemory::Mode::NoAccess &&
			    region.type == MappingType::Backing && ReadGuardNow()) {
				DWORD old = 0;
				if (VirtualProtect(reinterpret_cast<void*>(range_start), range_end - range_start,
				                   PAGE_GUARD | PAGE_READONLY, &old) == 0) {
					return false;
				}
				continue;
			}
#endif
			if (!VirtualMemory::Protect(range_start, range_end - range_start, mode)) {
				return false;
			}
		}
		return true;
	}

	// [start, end) less the live stacks in it (AddLiveStack), each piece given `mode`.
	bool ProtectAroundLiveStacksUnlocked(uint64_t start, uint64_t end, VirtualMemory::Mode mode) {
		auto at = start;
		for (const auto& [stack_start, stack_end]: m_live_stacks) {
			if (stack_start >= end) {
				break;
			}
			if (stack_end <= at) {
				continue;
			}
			if (stack_start > at && !VirtualMemory::Protect(at, stack_start - at, mode)) {
				return false;
			}
			static std::atomic<uint32_t> reported {0};
			if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
				LOGF("Page tracking: left a live thread's stack at 0x%016" PRIx64 "+0x%" PRIx64
				     " writable (a GPU buffer over it)\n",
				     std::max(at, stack_start),
				     std::min(end, stack_end) - std::max(at, stack_start));
			}
			at = std::max(at, stack_end);
			if (at >= end) {
				return true;
			}
		}
		return VirtualMemory::Protect(at, end - at, mode);
	}

	bool ConsumeUnlocked(uint64_t vaddr, uint64_t size) {
		auto it = FindContaining(vaddr, size);
		if (it == m_free.end() || !SplitUnlocked(it, vaddr, size)) {
			return false;
		}
		it = m_free.find(vaddr);
		if (it == m_free.end() || it->second != size) {
			return false;
		}
		m_free.erase(it);
		return true;
	}

	std::map<uint64_t, MappedRegion>::iterator FindMappedContainingUnlocked(uint64_t vaddr) {
		auto next = m_mapped.upper_bound(vaddr);
		if (next == m_mapped.begin()) {
			return m_mapped.end();
		}
		auto it = std::prev(next);
		return vaddr < it->second.vaddr + it->second.size ? it : m_mapped.end();
	}

public:
	// KYTY_DRAW_PREP_PRIVATE_READS: the bytes of a range wholly inside private (not backed) mappings
	// (the program image, runtime allocations), copied in place under the map lock, so no unmap can
	// race the copy. False when any byte lies outside such a mapping.
	bool TryReadPrivateInPlace(uint64_t vaddr, void* data, uint64_t size) {
		if (data == nullptr || size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}
		std::shared_lock lock(m_mutex);
		if (!ContainsMappedUnlocked(vaddr, size, MappingType::Private)) {
			return false;
		}
		std::memcpy(data, reinterpret_cast<const void*>(vaddr), static_cast<size_t>(size));
		return true;
	}

private:
	bool ContainsMappedUnlocked(uint64_t vaddr, uint64_t size, MappingType type) {
		if (size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}
		const auto end     = vaddr + size;
		auto       current = vaddr;
		while (current < end) {
			const auto it = FindMappedContainingUnlocked(current);
			if (it == m_mapped.end() || it->second.type != type) {
				return false;
			}
			current = std::min(end, it->second.vaddr + it->second.size);
		}
		return true;
	}

	// KYTY_LAST_SHARED_MAPPING=1 (default off; TheCruZ/KytyPS5-GTA 37e935cd): backing-store writes
	// and reads ask this for a few bytes at a time, mostly within the mapping they asked for last
	// (labels, query results, WRITE_DATA): each thread remembers the last shared mapping that held
	// the whole range until the mappings change (ASTRO BOT Wormy Passage, theirs: 2.9% of the
	// execution thread, 41% of the completions thread).
	static bool LastSharedMappingEnabled() {
		static const bool enabled = [] {
			const auto* value = std::getenv("KYTY_LAST_SHARED_MAPPING");
			return value != nullptr && std::strcmp(value, "1") == 0;
		}();
		return enabled;
	}

	[[nodiscard]] bool OverlapsPrivateUnlocked(uint64_t vaddr, uint64_t size) const {
		struct LastShared {
			const void* space      = nullptr;
			uint64_t    generation = 0;
			uint64_t    begin      = 0;
			uint64_t    end        = 0;
		};
		thread_local LastShared last;
		const bool remember   = LastSharedMappingEnabled();
		const auto generation = m_mapped_generation.load(std::memory_order_relaxed);
		if (remember && last.space == this && last.generation == generation && vaddr >= last.begin &&
		    size <= last.end - vaddr) {
			return false;
		}
		auto mapping = m_mapped.upper_bound(vaddr);
		if (mapping != m_mapped.begin()) {
			--mapping;
		}
		for (; mapping != m_mapped.end() && mapping->second.vaddr < vaddr + size; ++mapping) {
			const auto& region = mapping->second;
			if (region.vaddr + region.size <= vaddr) {
				continue;
			}
			if (region.type == MappingType::Private) {
				return true;
			}
			if (remember && region.vaddr <= vaddr && vaddr + size <= region.vaddr + region.size) {
				last = {this, generation, region.vaddr, region.vaddr + region.size};
			}
		}
		return false;
	}

	bool AddMappedUnlocked(uint64_t vaddr, uint64_t size, MappingType type,
	                       UffdState uffd = UffdState::Unknown) {
		if (size == 0 || UINT64_MAX - vaddr < size) {
			return false;
		}
		const auto end  = vaddr + size;
		auto       next = m_mapped.lower_bound(vaddr);
		if (next != m_mapped.end() && next->second.vaddr < end) {
			return false;
		}
		if (next != m_mapped.begin()) {
			const auto& previous = std::prev(next)->second;
			if (previous.vaddr + previous.size > vaddr) {
				return false;
			}
		}
		m_mapped_generation.fetch_add(1, std::memory_order_relaxed); // KYTY_LAST_SHARED_MAPPING
		return m_mapped.emplace(vaddr, MappedRegion {vaddr, size, type, uffd}).second;
	}

	bool RemoveMappedUnlocked(uint64_t vaddr, uint64_t size, MappingType type) {
		if (!ContainsMappedUnlocked(vaddr, size, type)) {
			return false;
		}
		const auto end     = vaddr + size;
		auto       current = vaddr;
		while (current < end) {
			auto       it       = FindMappedContainingUnlocked(current);
			const auto original = it->second;
			const auto part_end = std::min(end, original.vaddr + original.size);
			m_mapped.erase(it);
			m_mapped_generation.fetch_add(1, std::memory_order_relaxed); // KYTY_LAST_SHARED_MAPPING
			// The remaining parts keep their VMAs, so their userfaultfd state too.
			if (original.vaddr < current) {
				const auto left_size = current - original.vaddr;
				EXIT_IF(!AddMappedUnlocked(original.vaddr, left_size, original.type, original.uffd));
			}
			if (part_end < original.vaddr + original.size) {
				const auto right_size = original.vaddr + original.size - part_end;
				EXIT_IF(!AddMappedUnlocked(part_end, right_size, original.type, original.uffd));
			}
			current = part_end;
		}
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
		// The range is unmapped or replaced: a new mapping there starts without no-access pages.
		SetNoAccessUnlocked(vaddr, size, false);
#endif
		return true;
	}

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
	// KYTY_UFFD_WP (common/platform/uffdWriteWatch.h). Tracking protection of a registered mapping:
	//  - read-write: write-protect bits cleared, and an mprotect back to read-write where a page is
	//    no-access;
	//  - read-only: write-protect bits set FIRST, then an mprotect to read-write where a page was
	//    no-access (never a moment writable without a fault);
	//  - no-access: mprotect (userfaultfd has no read protection); the bits stay as they are.
	// So the mmap protection of a registered mapping is only ever read-write or no-access, and
	// write tracking (read-only <-> read-write, ~all the traffic) changes no VMA and takes the mmap
	// lock only for reading. m_no_access_pages: the 4 KiB pages this left no-access. A mapping
	// whose kind cannot be write-protected, or whose ioctl fails, uses mprotect as before (a failed
	// one also clears write-protect bits when it makes pages writable).
	bool ProtectTrackedUnlocked(uint64_t vaddr, uint64_t size, VirtualMemory::Mode mode) {
		const auto end = vaddr + size;
		auto       it  = m_mapped.upper_bound(vaddr);
		if (it != m_mapped.begin()) {
			--it;
		}
		for (; it != m_mapped.end() && it->second.vaddr < end; ++it) {
			auto&      region      = it->second;
			const auto range_start = std::max(vaddr, region.vaddr);
			const auto range_end   = std::min(end, region.vaddr + region.size);
			if (range_start < range_end &&
			    !ProtectTrackedPieceUnlocked(region, range_start, range_end - range_start, mode)) {
				return false;
			}
		}
		return true;
	}

	bool ProtectTrackedPieceUnlocked(MappedRegion& region, uint64_t start, uint64_t bytes,
	                                 VirtualMemory::Mode mode) {
		using Mode = VirtualMemory::Mode;
		if (region.uffd == UffdState::Unknown) {
			const auto& support = Common::UffdWriteWatch::Get();
			const bool  kind_ok = region.type == MappingType::Backing ? support.shared : support.private_anon;
			region.uffd = kind_ok && Common::UffdWriteWatch::Register(region.vaddr, region.size)
			                  ? UffdState::Registered
			                  : UffdState::Unsupported;
		}
		const bool writable = mode == Mode::ReadWrite || mode == Mode::Write ||
		                      mode == Mode::ExecuteReadWrite || mode == Mode::ExecuteWrite;
		if (region.uffd == UffdState::Registered && (mode == Mode::Read || mode == Mode::ReadWrite)) {
			if (WriteProtectUnlocked(start, bytes, mode == Mode::Read)) {
				if (AnyNoAccessUnlocked(start, bytes)) {
					if (!VirtualMemory::Protect(start, bytes, Mode::ReadWrite)) {
						return false;
					}
					SetNoAccessUnlocked(start, bytes, false);
				}
				return true;
			}
			// From now on mprotect decides for this mapping (its pages may still hold write-protect
			// bits, which only ever get cleared below).
			region.uffd = UffdState::Failed;
		}
		if (!VirtualMemory::Protect(start, bytes, mode)) {
			return false;
		}
		if (region.uffd == UffdState::Registered || region.uffd == UffdState::Failed) {
			if (writable) {
				(void)Common::UffdWriteWatch::WriteProtect(start, bytes, false);
			}
			SetNoAccessUnlocked(start, bytes,
			                    region.uffd == UffdState::Registered && mode == Mode::NoAccess);
		}
		return true;
	}

	// One UFFDIO_WRITEPROTECT over the range; Linux before 6.5 takes one VMA per call, and the
	// no-access runs are where mprotect split the mapping's VMA, so on a failure it tries again
	// once per run of pages with the same no-access state.
	bool WriteProtectUnlocked(uint64_t start, uint64_t bytes, bool protect) {
		const bool quiet = !m_no_access_pages.empty() && bytes > NoAccessPageBytes;
		if (Common::UffdWriteWatch::WriteProtect(start, bytes, protect, quiet)) {
			return true;
		}
		if (!quiet) {
			return false;
		}
		const auto end       = start + bytes;
		auto       run_start = start;
		bool       run_state = AnyNoAccessUnlocked(start, NoAccessPageBytes);
		for (auto page = start + NoAccessPageBytes; page <= end; page += NoAccessPageBytes) {
			const bool at_end = page >= end;
			const bool state  = !at_end && AnyNoAccessUnlocked(page, NoAccessPageBytes);
			if (at_end || state != run_state) {
				if (!Common::UffdWriteWatch::WriteProtect(run_start, std::min(page, end) - run_start, protect)) {
					return false;
				}
				run_start = page;
				run_state = state;
			}
		}
		return true;
	}

	static constexpr uint64_t NoAccessChunkBytes = 4ull << 20u;
	static constexpr uint64_t NoAccessPageBytes  = 4096;

	template <typename Visit>
	void ForEachNoAccessChunk(uint64_t start, uint64_t bytes, Visit&& visit) {
		const auto first = start / NoAccessPageBytes;
		const auto last  = (start + bytes + NoAccessPageBytes - 1) / NoAccessPageBytes;
		constexpr auto per_chunk = NoAccessChunkBytes / NoAccessPageBytes;
		for (auto page = first; page < last;) {
			const auto chunk = page / per_chunk;
			const auto stop  = std::min(last, (chunk + 1) * per_chunk);
			visit(chunk, static_cast<size_t>(page - chunk * per_chunk), static_cast<size_t>(stop - chunk * per_chunk));
			page = stop;
		}
	}

	[[nodiscard]] bool AnyNoAccessUnlocked(uint64_t start, uint64_t bytes) {
		if (m_no_access_pages.empty()) {
			return false;
		}
		bool any = false;
		ForEachNoAccessChunk(start, bytes, [&](uint64_t chunk, size_t first, size_t last) {
			const auto it = m_no_access_pages.find(chunk);
			if (any || it == m_no_access_pages.end()) {
				return;
			}
			for (auto page = first; page < last && !any; page++) {
				any = it->second.test(page);
			}
		});
		return any;
	}

	void SetNoAccessUnlocked(uint64_t start, uint64_t bytes, bool value) {
		if (!value && m_no_access_pages.empty()) {
			return;
		}
		ForEachNoAccessChunk(start, bytes, [&](uint64_t chunk, size_t first, size_t last) {
			auto it = m_no_access_pages.find(chunk);
			if (it == m_no_access_pages.end()) {
				if (!value) {
					return;
				}
				it = m_no_access_pages.emplace(chunk, std::bitset<NoAccessChunkBytes / NoAccessPageBytes> {}).first;
			}
			for (auto page = first; page < last; page++) {
				it->second.set(page, value);
			}
			if (!value && it->second.none()) {
				m_no_access_pages.erase(it);
			}
		});
	}

	std::unordered_map<uint64_t, std::bitset<NoAccessChunkBytes / NoAccessPageBytes>> m_no_access_pages;
#endif

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	static DWORD GetProtect(VirtualMemory::Mode mode) {
		switch (mode) {
			case VirtualMemory::Mode::Read: return PAGE_READONLY;
			case VirtualMemory::Mode::Write:
			case VirtualMemory::Mode::ReadWrite: return PAGE_READWRITE;
			case VirtualMemory::Mode::Execute: return PAGE_EXECUTE;
			case VirtualMemory::Mode::ExecuteRead: return PAGE_EXECUTE_READ;
			case VirtualMemory::Mode::ExecuteWrite:
			case VirtualMemory::Mode::ExecuteReadWrite: return PAGE_EXECUTE_READWRITE;
			case VirtualMemory::Mode::NoAccess:
			default: return PAGE_NOACCESS;
		}
	}
#endif

	void ReserveGuestRegions() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		constexpr uint64_t MinimumRegionSize = 0x1000000;
		const auto         process           = GetCurrentProcess();
		const auto         guest_end         = HOST_USER_MAX + 1u;
		auto               next_addr         = HOST_SYSTEM_MANAGED_MIN;

		while (next_addr < guest_end) {
			MEMORY_BASIC_INFORMATION info {};
			if (VirtualQuery(reinterpret_cast<const void*>(next_addr), &info, sizeof(info)) == 0) {
				EXIT("failed to inspect guest address space at 0x%016" PRIx64 "\n", next_addr);
			}

			const auto region_base = reinterpret_cast<uint64_t>(info.BaseAddress);
			const auto region_end =
			    std::min<uint64_t>(guest_end, region_base + static_cast<uint64_t>(info.RegionSize));
			const auto reserve_start =
			    AlignUp(std::max<uint64_t>(region_base, HOST_SYSTEM_MANAGED_MIN), m_granularity);
			const auto reserve_end = AlignDown(region_end, m_granularity);

			if (info.State == MEM_FREE && reserve_end > reserve_start &&
			    reserve_end - reserve_start > MinimumRegionSize) {
				auto* ptr = VirtualAlloc2(
				    process, reinterpret_cast<void*>(reserve_start), reserve_end - reserve_start,
				    MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
				if (reinterpret_cast<uint64_t>(ptr) != reserve_start) {
					EXIT("failed to reserve guest address space at 0x%016" PRIx64
					     ", size 0x%016" PRIx64 "\n",
					     reserve_start, reserve_end - reserve_start);
				}
				AddFreeUnlocked(reserve_start, reserve_end - reserve_start);
				m_owned.emplace_back(reserve_start, reserve_end - reserve_start);
			}

			if (region_end <= next_addr) {
				EXIT("guest address-space scan did not advance at 0x%016" PRIx64 "\n", next_addr);
			}
			next_addr = region_end;
		}
#else
		const std::array<std::pair<uint64_t, uint64_t>, 3> regions {{
		    {HOST_SYSTEM_MANAGED_MIN, HOST_SYSTEM_MANAGED_MAX + 1u},
		    {HOST_SYSTEM_RESERVED_MIN, HOST_SYSTEM_RESERVED_MAX + 1u},
		    {HOST_USER_MIN, HOST_USER_MAX + 1u},
		}};

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
		std::vector<std::pair<uint64_t, uint64_t>> occupied;
		FILE*                                      maps = fopen("/proc/self/maps", "r");
		EXIT_IF(maps == nullptr);

		char line[512];
		while (fgets(line, sizeof(line), maps) != nullptr) {
			unsigned long long mapping_start = 0;
			unsigned long long mapping_end   = 0;
			if (sscanf(line, "%llx-%llx", &mapping_start, &mapping_end) == 2) {
				occupied.emplace_back(static_cast<uint64_t>(mapping_start),
				                      static_cast<uint64_t>(mapping_end));
			}
		}
		fclose(maps);

		auto reserve_range = [this](uint64_t start, uint64_t end) {
			start = AlignUp(start, PageSize());
			end   = AlignDown(end, PageSize());
			if (start == 0 || end <= start) {
				return;
			}

			const auto size = end - start;
			int        flags = MAP_PRIVATE | MAP_ANON | MAP_NORESERVE;
#if defined(KYTY_LINKED_GUEST_ADDRESS_SPACE)
			flags |= MAP_FIXED;
#elif defined(MAP_FIXED_NOREPLACE)
			flags |= MAP_FIXED_NOREPLACE;
#endif

			void* ptr = mmap(reinterpret_cast<void*>(start), size, PROT_NONE, flags, -1, 0);
			if (ptr == MAP_FAILED || reinterpret_cast<uint64_t>(ptr) != start) {
				if (ptr != MAP_FAILED) {
					munmap(ptr, size);
				}
				return;
			}

			AddFreeUnlocked(start, size);
			// Free ranges merge across region boundaries, so owned ranges do as well (upstream
			// 2069acdf4).
			if (!m_owned.empty() && m_owned.back().first + m_owned.back().second == start) {
				m_owned.back().second += size;
			} else {
				m_owned.emplace_back(start, size);
			}
		};

		for (const auto& [region_start, region_end]: regions) {
			auto current = region_start;

			for (const auto& [mapping_start, mapping_end]: occupied) {
				if (mapping_end <= current) {
					continue;
				}
				if (mapping_start >= region_end) {
					break;
				}

				if (mapping_start > current) {
					reserve_range(current, std::min(mapping_start, region_end));
				}

				current = std::max(current, mapping_end);
				if (current >= region_end) {
					break;
				}
			}

			if (current < region_end) {
				reserve_range(current, region_end);
			}
		}
#else
		for (const auto& [start, end]: regions) {
			int flags = MAP_PRIVATE | MAP_ANON | MAP_NORESERVE;
#if defined(KYTY_LINKED_GUEST_ADDRESS_SPACE)
			flags |= MAP_FIXED;
#elif defined(MAP_FIXED_NOREPLACE)
			flags |= MAP_FIXED_NOREPLACE;
#endif
			void* ptr = mmap(reinterpret_cast<void*>(start), end - start, PROT_NONE, flags, -1, 0);
			if (ptr == MAP_FAILED || reinterpret_cast<uint64_t>(ptr) != start) {
				if (ptr != MAP_FAILED) {
					munmap(ptr, end - start);
				}
				EXIT("failed to reserve guest address space at 0x%016" PRIx64
				     ", size 0x%016" PRIx64 "\n",
				     start, end - start);
			}
			AddFreeUnlocked(start, end - start);
			m_owned.emplace_back(start, end - start);
		}
#endif
#endif
	}

	uint64_t FindFreeAlignedUnlocked(uint64_t search_start, uint64_t search_end, uint64_t size,
	                                 uint64_t alignment) {
		if (search_start >= search_end || size > search_end - search_start) {
			return 0;
		}
		// The free ranges are sorted and disjoint: a range below the one holding search_start can
		// hold no candidate, nor can one starting at or past search_end. Scanning every range from
		// the bottom of the address space, again for each guest reservation a hint-less mapping skips
		// (FindGuestFreeRange), held m_mutex long enough to stall ProtectTransient on the render
		// thread (chenxiao07/KytyPS5 839a57d26: up to 15 ms per wait while streaming). Same result.
		auto it = m_free.upper_bound(search_start);
		if (it != m_free.begin()) {
			--it;
		}
		for (; it != m_free.end() && it->first < search_end; ++it) {
			const auto& [base, range_size] = *it;
			const auto candidate           = AlignUp(std::max(base, search_start), alignment);
			if (candidate < search_end && size <= search_end - candidate &&
			    GuestFreeRangeContains(base, range_size, candidate, size)) {
				return candidate;
			}
		}
		return 0;
	}

	std::map<uint64_t, uint64_t>::iterator FindContaining(uint64_t vaddr, uint64_t size) {
		auto next = m_free.upper_bound(vaddr);
		if (next == m_free.begin()) {
			return m_free.end();
		}
		auto it  = std::prev(next);
		auto end = it->first + it->second;
		return (vaddr >= it->first && vaddr + size <= end ? it : m_free.end());
	}

	bool SplitUnlocked(std::map<uint64_t, uint64_t>::iterator it, uint64_t vaddr, uint64_t size) {
		const auto base = it->first;
		const auto end  = it->first + it->second;
		if (base == vaddr && end == vaddr + size) {
			return true;
		}

		if (base != vaddr) {
			const auto left_size = vaddr - base;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
			if (VirtualFree(reinterpret_cast<void*>(base), left_size,
			                MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == 0) {
				LOGF_COLOR(Log::Color::Red,
				           "\t guest placeholder split failed: base=0x%016" PRIx64
				           " size=0x%016" PRIx64 " requested=0x%016" PRIx64
				           " request_size=0x%016" PRIx64 " error=0x%08" PRIx32 "\n",
				           base, end - base, vaddr, size, static_cast<uint32_t>(GetLastError()));
				return false;
			}
#endif
			it->second = left_size;
			it         = m_free.emplace(vaddr, end - vaddr).first;
		}

		if (it->second != size) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
			if (VirtualFree(reinterpret_cast<void*>(it->first), size,
			                MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == 0) {
				LOGF_COLOR(Log::Color::Red,
				           "\t guest placeholder split failed: base=0x%016" PRIx64
				           " size=0x%016" PRIx64 " requested=0x%016" PRIx64
				           " request_size=0x%016" PRIx64 " error=0x%08" PRIx32 "\n",
				           it->first, it->second, vaddr, size,
				           static_cast<uint32_t>(GetLastError()));
				return false;
			}
#endif
			const auto right_start = it->first + size;
			const auto right_size  = it->second - size;
			it->second             = size;
			m_free.emplace(right_start, right_size);
		}

		return true;
	}

	void AddFreeUnlocked(uint64_t vaddr, uint64_t size) {
		if (vaddr == 0 || size == 0) {
			return;
		}
		auto [it, inserted] = m_free.emplace(vaddr, size);
		if (!inserted) {
			it->second = size;
		}

		auto base = it->first;
		auto end  = it->first + it->second;

		auto first = it;
		while (first != m_free.begin()) {
			auto prev = std::prev(first);
			if (prev->first + prev->second != base) {
				break;
			}
			base  = prev->first;
			first = prev;
		}

		auto last = std::next(it);
		while (last != m_free.end() && end == last->first) {
			end  = last->first + last->second;
			last = std::next(last);
		}

		if (base != it->first || end != it->first + it->second) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
			if (CoalescePlaceholders(base, end - base)) {
				m_free.erase(first, last);
				m_free.emplace(base, end - base);
			}
#else
			m_free.erase(first, last);
			m_free.emplace(base, end - base);
#endif
		}
	}

	void RestorePlaceholder(uint64_t vaddr, uint64_t size) {
#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
		// The address remains owned for the process lifetime; MAP_FIXED only replaces one of our
		// mappings and never acquires a new guest address.
		void* ptr = mmap(reinterpret_cast<void*>(vaddr), size, PROT_NONE,
		                 MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
		EXIT_IF(ptr == MAP_FAILED || reinterpret_cast<uint64_t>(ptr) != vaddr);
#else
		(void)vaddr;
		(void)size;
#endif
	}

	std::shared_mutex                          m_mutex;
	std::map<uint64_t, uint64_t>               m_free;
	std::map<uint64_t, MappedRegion>            m_mapped;
	// Advances on every change of m_mapped (under the exclusive lock; read under either):
	// KYTY_LAST_SHARED_MAPPING.
	std::atomic<uint64_t>                       m_mapped_generation {1};
	std::vector<std::pair<uint64_t, uint64_t>> m_owned;
	// AddLiveStack's ranges (KYTY_TRACKER_SPARE), host-page aligned: start to end.
	std::multimap<uint64_t, uint64_t>          m_live_stacks;
	uint64_t                                   m_granularity = 0x10000;
	GuestBackingStore*                         m_backing     = nullptr;
};
