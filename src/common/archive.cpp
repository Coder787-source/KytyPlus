#include "common/archive.h"

#include "common/cpuPlacement.h"
#include "common/stringUtils.h"

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <zarchive/zarchivereader.h>

// POSIX hosts and MinGW's pthread-backed libstdc++ have cancellable condition waits.
// MSVC/ClangCL and MinGW's native Win32 threading backend do not use pthread waits.
#if !defined(_WIN32) || defined(_GLIBCXX_GCC_GTHR_POSIX_H)
#include <pthread.h>
#define KYTY_ARCHIVE_PTHREAD_CANCELLATION
#endif

namespace Common {

// Backends expose immutable metadata and offset-based reads. Cursor management, path routing,
// reader lifetime and the host-stack worker are shared by every archive format.
class ArchiveReader {
public:
	struct Entry {
		uint64_t id;
		uint64_t size;
		bool     is_file;
	};

	virtual ~ArchiveReader()                                                       = default;
	virtual std::optional<Entry>        Find(std::string_view member)              = 0;
	virtual std::vector<File::DirEntry> List(std::string_view member)              = 0;
	virtual uint64_t Read(uint64_t id, uint64_t offset, uint32_t size, void* data) = 0;
};

namespace {

class ZArchiveReaderBackend final: public ArchiveReader {
public:
	explicit ZArchiveReaderBackend(std::unique_ptr<ZArchiveReader> reader)
	    : m_reader(std::move(reader)) {}

	std::optional<Entry> Find(std::string_view member) override {
		const auto node = m_reader->LookUp(member);
		if (node == ZARCHIVE_INVALID_NODE) {
			return {};
		}
		return Entry {node, m_reader->GetFileSize(node), m_reader->IsFile(node)};
	}

	std::vector<File::DirEntry> List(std::string_view member) override {
		const auto node = m_reader->LookUp(member);
		if (!m_reader->IsDirectory(node)) {
			return {};
		}
		const auto count = m_reader->GetDirEntryCount(node);
		if (count > (1u << 20u)) {
			return {};
		}
		std::vector<File::DirEntry> result;
		result.reserve(count);
		for (uint32_t index = 0; index < count; ++index) {
			ZArchiveReader::DirEntry entry {};
			if (m_reader->GetDirEntry(node, index, entry)) {
				result.push_back({std::string(entry.name), entry.isFile});
			}
		}
		return result;
	}

	uint64_t Read(uint64_t id, uint64_t offset, uint32_t size, void* data) override {
		// ZArchiveReader already serializes access to its stream and decompression cache.
		return m_reader->ReadFromFile(static_cast<ZArchiveNodeHandle>(id), offset, size, data);
	}

private:
	std::unique_ptr<ZArchiveReader> m_reader;
};

std::shared_ptr<ArchiveReader> OpenZArchive(const std::filesystem::path& path) {
	auto reader = std::unique_ptr<ZArchiveReader>(ZArchiveReader::OpenFromFile(path));
	return reader ? std::make_shared<ZArchiveReaderBackend>(std::move(reader)) : nullptr;
}

struct ArchiveFormat {
	std::string_view extension;
	std::shared_ptr<ArchiveReader> (*open)(const std::filesystem::path&);
};

// Read-only exFAT volume image (a PS5 game dump written to an exFAT image: .exfat, .ffpkg). The
// file is the raw volume, boot sector first. Nothing is ever written to it. Directories are parsed
// on first use; file data is read straight from the cluster heap (contiguous files with the
// NoFatChain flag need no FAT at all). Names compare case-insensitively like exFAT itself.
class ExFatReaderBackend final: public ArchiveReader {
public:
	bool Init(const std::filesystem::path& path) {
		m_file.open(path, std::ios::binary);
		if (!m_file) {
			return false;
		}
		uint8_t boot[512] = {};
		if (!RawRead(0, sizeof(boot), boot) || std::memcmp(boot + 3, "EXFAT   ", 8) != 0 ||
		    boot[0x6C] < 9 || boot[0x6C] > 12 || boot[0x6D] > 25 || boot[0x6C] + boot[0x6D] > 25) {
			return false;
		}
		m_bps           = 1u << boot[0x6C];
		m_cluster_bytes = m_bps << boot[0x6D];
		m_fat_offset    = static_cast<uint64_t>(U32(boot + 0x50)) * m_bps;
		m_heap_offset   = static_cast<uint64_t>(U32(boot + 0x58)) * m_bps;
		m_cluster_count = U32(boot + 0x5C);
		const auto root = U32(boot + 0x60);
		if (m_cluster_count == 0 || root < 2 || root >= m_cluster_count + 2) {
			return false;
		}
		Node node;
		node.first_cluster = root;
		node.is_dir        = true;
		node.size          = DirectorySizeFromChain(root);
		node.valid         = node.size;
		m_nodes.push_back(std::move(node));
		return true;
	}

	std::optional<Entry> Find(std::string_view member) override {
		std::lock_guard lock(m_mutex);
		uint64_t        id = 0;
		while (!member.empty()) {
			const auto separator = member.find('/');
			const auto component = member.substr(0, separator);
			member.remove_prefix(separator == std::string_view::npos ? member.size() : separator + 1);
			if (component.empty()) {
				continue;
			}
			if (!m_nodes[id].is_dir) {
				return {};
			}
			LoadChildren(id);
			bool found = false;
			for (const auto& [name, child]: m_nodes[id].children) {
				if (SameName(name, component)) {
					id    = child;
					found = true;
					break;
				}
			}
			if (!found) {
				return {};
			}
		}
		const auto& node = m_nodes[id];
		return Entry {id, node.is_dir ? 0 : node.size, !node.is_dir};
	}

	std::vector<File::DirEntry> List(std::string_view member) override {
		const auto entry = Find(member);
		if (!entry || entry->is_file) {
			return {};
		}
		std::lock_guard lock(m_mutex);
		LoadChildren(entry->id);
		std::vector<File::DirEntry> result;
		for (const auto& [name, child]: m_nodes[entry->id].children) {
			result.push_back({name, !m_nodes[child].is_dir});
		}
		return result;
	}

	uint64_t Read(uint64_t id, uint64_t offset, uint32_t size, void* data) override {
		std::lock_guard lock(m_mutex);
		if (id >= m_nodes.size() || m_nodes[id].is_dir) {
			return 0;
		}
		return ReadNode(m_nodes[id], offset, size, static_cast<uint8_t*>(data));
	}

private:
	struct Node {
		uint32_t                                       first_cluster = 0;
		uint64_t                                       size          = 0;
		uint64_t                                       valid         = 0;
		bool                                           is_dir        = false;
		bool                                           contiguous    = false;
		bool                                           loaded        = false;
		bool                                           chain_loaded  = false;
		std::vector<uint32_t>                          chain;
		std::vector<std::pair<std::string, uint64_t>> children;
	};

	static uint16_t U16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
	static uint32_t U32(const uint8_t* p) {
		return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
		       (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
	}
	static uint64_t U64(const uint8_t* p) { return U32(p) | (static_cast<uint64_t>(U32(p + 4)) << 32); }

	static char Lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; }
	static bool SameName(std::string_view a, std::string_view b) {
		return a.size() == b.size() &&
		       std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return Lower(x) == Lower(y); });
	}

	bool RawRead(uint64_t offset, uint64_t size, void* data) {
		m_file.clear();
		m_file.seekg(static_cast<std::streamoff>(offset));
		m_file.read(static_cast<char*>(data), static_cast<std::streamsize>(size));
		return m_file.good() || (m_file.eof() && m_file.gcount() == static_cast<std::streamsize>(size));
	}

	// Next cluster of a FAT chain; 0 ends it (end mark, free or bad cluster, outside the heap).
	uint32_t NextCluster(uint32_t cluster) {
		constexpr uint64_t block_bytes = 1u << 17u;
		const uint64_t     position    = static_cast<uint64_t>(cluster) * 4u;
		const uint64_t     block       = position / block_bytes;
		if (!m_fat_valid || block != m_fat_block) {
			m_fat_cache.assign(block_bytes, 0);
			m_fat_valid = RawRead(m_fat_offset + block * block_bytes, block_bytes, m_fat_cache.data()) ||
			              m_file.gcount() > 0;
			m_fat_block = block;
		}
		const auto next = U32(m_fat_cache.data() + (position - block * block_bytes));
		return next >= 2 && next < m_cluster_count + 2 ? next : 0;
	}

	uint64_t DirectorySizeFromChain(uint32_t first) {
		uint64_t count   = 0;
		auto     cluster = first;
		while (cluster != 0 && count < (1u << 20u)) {
			++count;
			cluster = NextCluster(cluster);
		}
		return count * m_cluster_bytes;
	}

	void LoadChain(Node& node) {
		if (node.chain_loaded) {
			return;
		}
		node.chain_loaded = true;
		const auto count  = (node.size + m_cluster_bytes - 1) / m_cluster_bytes;
		if (node.contiguous) {
			return; // clusters are first_cluster + index
		}
		node.chain.reserve(static_cast<size_t>(count));
		auto cluster = node.first_cluster;
		while (cluster != 0 && node.chain.size() < count) {
			node.chain.push_back(cluster);
			cluster = NextCluster(cluster);
		}
	}

	// Cluster of cluster index `index` of the node, 0 when its chain is shorter.
	uint32_t ClusterAt(Node& node, uint64_t index) {
		LoadChain(node);
		if (node.contiguous) {
			const auto cluster = static_cast<uint64_t>(node.first_cluster) + index;
			return cluster < m_cluster_count + 2 ? static_cast<uint32_t>(cluster) : 0;
		}
		return index < node.chain.size() ? node.chain[static_cast<size_t>(index)] : 0;
	}

	uint64_t ReadNode(Node& node, uint64_t offset, uint64_t size, uint8_t* out) {
		if (offset >= node.size) {
			return 0;
		}
		size = std::min<uint64_t>(size, node.size - offset);
		uint64_t done = 0;
		while (done < size) {
			const auto position = offset + done;
			const auto index    = position / m_cluster_bytes;
			const auto inside   = position % m_cluster_bytes;
			const auto cluster  = ClusterAt(node, index);
			if (cluster == 0) {
				break;
			}
			// Extend over following clusters that are physically adjacent.
			uint64_t run = m_cluster_bytes - inside;
			while (done + run < size) {
				const auto following = ClusterAt(node, index + (inside + run) / m_cluster_bytes);
				if (following != cluster + (inside + run) / m_cluster_bytes) {
					break;
				}
				run += m_cluster_bytes;
			}
			run = std::min<uint64_t>(run, size - done);
			const auto host = m_heap_offset + static_cast<uint64_t>(cluster - 2) * m_cluster_bytes + inside;
			if (!RawRead(host, run, out + done)) {
				break;
			}
			done += run;
		}
		// Bytes past the valid data length read as zero.
		if (node.valid < node.size) {
			for (uint64_t i = std::max<uint64_t>(offset, node.valid); i < offset + done; ++i) {
				out[i - offset] = 0;
			}
		}
		return done;
	}

	static void AppendUtf8(std::string& out, uint32_t cp) {
		if (cp < 0x80) {
			out += static_cast<char>(cp);
		} else if (cp < 0x800) {
			out += static_cast<char>(0xC0 | (cp >> 6));
			out += static_cast<char>(0x80 | (cp & 0x3F));
		} else if (cp < 0x10000) {
			out += static_cast<char>(0xE0 | (cp >> 12));
			out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
			out += static_cast<char>(0x80 | (cp & 0x3F));
		} else {
			out += static_cast<char>(0xF0 | (cp >> 18));
			out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
			out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
			out += static_cast<char>(0x80 | (cp & 0x3F));
		}
	}

	void LoadChildren(uint64_t id) {
		if (m_nodes[id].loaded) {
			return;
		}
		m_nodes[id].loaded = true;
		const auto size    = m_nodes[id].size;
		if (size == 0 || size > (64ull << 20u)) {
			return;
		}
		std::vector<uint8_t> dir(static_cast<size_t>(size));
		dir.resize(static_cast<size_t>(ReadNode(m_nodes[id], 0, size, dir.data())));
		std::vector<std::pair<std::string, uint64_t>> children;
		for (size_t i = 0; i + 32 <= dir.size();) {
			const uint8_t type = dir[i];
			if (type == 0x00) {
				break;
			}
			if (type != 0x85) {
				i += 32;
				continue;
			}
			const size_t   secondary = dir[i + 1];
			const uint16_t attrs     = U16(&dir[i + 4]);
			if (secondary < 2 || i + 32 * (secondary + 1) > dir.size() || dir[i + 32] != 0xC0) {
				i += 32;
				continue;
			}
			const uint8_t* stream      = &dir[i + 32];
			const size_t   name_length = stream[3];
			std::u16string name16;
			for (size_t s = 2; s <= secondary && name16.size() < name_length; ++s) {
				const uint8_t* part = &dir[i + 32 * s];
				if (part[0] != 0xC1) {
					break;
				}
				for (int c = 0; c < 15 && name16.size() < name_length; ++c) {
					name16 += static_cast<char16_t>(U16(part + 2 + 2 * c));
				}
			}
			std::string name;
			for (size_t c = 0; c < name16.size(); ++c) {
				uint32_t cp = name16[c];
				if (cp >= 0xD800 && cp < 0xDC00 && c + 1 < name16.size() && name16[c + 1] >= 0xDC00 &&
				    name16[c + 1] < 0xE000) {
					cp = 0x10000 + ((cp - 0xD800) << 10u) + (name16[c + 1] - 0xDC00);
					++c;
				}
				AppendUtf8(name, cp);
			}
			// A name that could leave the directory is not exposed.
			if (!name.empty() && name != "." && name != ".." && name.find_first_of("/\\") == std::string::npos &&
			    name.find('!') == std::string::npos) {
				Node node;
				node.is_dir        = (attrs & 0x10) != 0;
				node.contiguous    = (stream[1] & 0x02) != 0;
				node.valid         = U64(stream + 8);
				node.first_cluster = U32(stream + 20);
				node.size          = U64(stream + 24);
				if (node.valid > node.size) {
					node.valid = node.size;
				}
				if (node.size != 0 && (node.first_cluster < 2 || node.first_cluster >= m_cluster_count + 2)) {
					node.size = node.valid = 0;
				}
				children.emplace_back(std::move(name), m_nodes.size());
				m_nodes.push_back(std::move(node));
			}
			i += 32 * (secondary + 1);
		}
		m_nodes[id].children = std::move(children);
	}

	std::mutex            m_mutex;
	std::ifstream         m_file;
	uint32_t              m_bps           = 0;
	uint32_t              m_cluster_bytes = 0;
	uint64_t              m_fat_offset    = 0;
	uint64_t              m_heap_offset   = 0;
	uint32_t              m_cluster_count = 0;
	std::vector<Node>     m_nodes;
	std::vector<uint8_t>  m_fat_cache;
	uint64_t              m_fat_block = 0;
	bool                  m_fat_valid = false;
};

std::shared_ptr<ArchiveReader> OpenExFatImage(const std::filesystem::path& path) {
	auto reader = std::make_shared<ExFatReaderBackend>();
	return reader->Init(path) ? reader : nullptr;
}

// ".exfat" and ".ffpkg" images are exFAT volumes. The boot sector is checked on opening, so a file
// with one of these extensions that holds something else is simply not opened.
constexpr ArchiveFormat Formats[] = {
    {".zar", OpenZArchive}, {".exfat", OpenExFatImage}, {".ffpkg", OpenExFatImage}};
using NativeView                  = std::basic_string_view<std::filesystem::path::value_type>;

const ArchiveFormat* FindFormat(NativeView path) {
	for (const auto& format: Formats) {
		if (path.size() < format.extension.size()) {
			continue;
		}
		const auto extension = path.substr(path.size() - format.extension.size());
		if (std::equal(
		        extension.begin(), extension.end(), format.extension.begin(),
		        [](auto a, char b) { return (a >= 'A' && a <= 'Z' ? a + ('a' - 'A') : a) == b; })) {
			return &format;
		}
	}
	return nullptr;
}

size_t FindMarker(NativeView path) {
	// Native files use this check on every operation. The usual path has no marker and allocates
	// nothing.
	for (auto marker = path.find('!'); marker != NativeView::npos;
	     marker      = path.find('!', marker + 1)) {
		if ((marker + 1 == path.size() || path[marker + 1] == '/' || path[marker + 1] == '\\') &&
		    FindFormat(path.substr(0, marker)) != nullptr) {
			return marker;
		}
	}
	return NativeView::npos;
}

struct ParsedPath {
	std::filesystem::path archive;
	std::string           member;
};

std::optional<ParsedPath> ParsePath(const std::filesystem::path& path) {
	const auto& native = path.native();
	const auto  marker = FindMarker(native);
	if (marker == NativeView::npos) {
		return {};
	}
	ParsedPath parsed {.archive = std::filesystem::path(native.substr(0, marker))};
	auto       member = PathToGenericString(std::filesystem::path(native.substr(marker + 1)));
	std::replace(member.begin(), member.end(), '\\', '/');
	std::string_view remaining = member;
	while (!remaining.empty()) {
		const auto separator = remaining.find('/');
		const auto component = remaining.substr(0, separator);
		remaining.remove_prefix(separator == std::string_view::npos ? remaining.size() : separator + 1);
		if (component.empty() || component == ".") {
			continue;
		}
		if (component == "..") {
			if (parsed.member.empty()) {
				return {};
			}
			const auto separator = parsed.member.rfind('/');
			parsed.member.resize(separator == std::string::npos ? 0 : separator);
		} else {
			if (!parsed.member.empty()) {
				parsed.member += '/';
			}
			parsed.member += component;
		}
	}
	return parsed;
}

std::mutex                                                              g_readers_mutex;
std::unordered_map<std::filesystem::path, std::weak_ptr<ArchiveReader>> g_readers;

// Guest stacks can be only 64 KiB. Decompress on an ordinary host stack, then copy into guest
// memory on the caller so GPU-tracked writes use its fault handler. A single worker bounds host
// threads and avoids duplicating the archive's own block cache. Requests live on waiting callers.
class ArchiveIoThread {
public:
	static ArchiveIoThread& Instance() {
		// Guest exit can run static destructors while other guest threads are still reading.
		// Keep the worker alive until process termination, as with the guest threads themselves.
		static auto* instance = new ArchiveIoThread;
		return *instance;
	}

	uint64_t Read(ArchiveReader& reader, uint64_t id, uint64_t offset, uint32_t size, void* data) {
		Request          request {reader, id, offset, size, data};
		std::unique_lock lock(m_mutex);
		if (m_last != nullptr) {
			m_last->next = &request;
		} else {
			m_first = &request;
		}
		m_last = &request;
		m_wake.notify_one();
		request.ready.wait(lock, [&] { return request.done; });
		return request.result;
	}

	KYTY_CLASS_NO_COPY(ArchiveIoThread);

private:
	struct Request {
		ArchiveReader&          reader;
		uint64_t                id;
		uint64_t                offset;
		uint32_t                size;
		void*                   data;
		Request*                next   = nullptr;
		uint64_t                result = 0;
		bool                    done   = false;
		std::condition_variable ready {};
	};

	ArchiveIoThread() {
		std::thread([this] { Loop(); }).detach();
	}

	void Loop() {
		Common::PlaceCurrentThreadCold(); // file I/O
		for (;;) {
			Request* request;
			{
				std::unique_lock lock(m_mutex);
				m_wake.wait(lock, [this] { return m_first != nullptr; });
				request = m_first;
				m_first = request->next;
				if (m_first == nullptr) {
					m_last = nullptr;
				}
			}
			const auto result =
			    request->reader.Read(request->id, request->offset, request->size, request->data);
			{
				std::lock_guard lock(m_mutex);
				request->result = result;
				request->done   = true;
				// Notify before releasing the mutex: the waiting caller owns the condition
				// variable.
				request->ready.notify_one();
			}
		}
	}

	std::mutex              m_mutex;
	std::condition_variable m_wake;
	Request*                m_first = nullptr;
	Request*                m_last  = nullptr;
};

} // namespace

struct ArchiveFile::Private {
	std::shared_ptr<ArchiveReader> reader;
	ArchiveReader::Entry           entry;
	uint64_t                       position = 0;
	// Immutable archive members can safely reuse a small read-ahead window.
	std::vector<uint8_t> read_ahead;
	uint64_t read_ahead_begin = 0;
	uint32_t read_ahead_valid = 0;
};

ArchiveFile::ArchiveFile(std::unique_ptr<Private> p): m_p(std::move(p)) {}
ArchiveFile::~ArchiveFile() = default;

uint64_t ArchiveFile::Size() const {
	return m_p->entry.size;
}
uint64_t ArchiveFile::Tell() const {
	return m_p->position;
}
bool ArchiveFile::Seek(uint64_t offset) {
	m_p->position = offset;
	return true;
}

void ArchiveFile::Read(void* data, uint32_t size, uint32_t* bytes_read) {
#if defined(KYTY_ARCHIVE_PTHREAD_CANCELLATION)
	// A pending cancellation must not destroy the waiting request or its TLS buffer while the
	// worker still uses them. Restore the caller's state only after the copy is complete.
	int cancellation_state = PTHREAD_CANCEL_ENABLE;
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancellation_state);
#endif
	constexpr uint32_t                chunk_size = 1u << 20u;
	thread_local std::vector<uint8_t> chunk;
	uint32_t                          read = 0;
	if (data != nullptr && size != 0 && m_p->position < Size()) {
		const auto requested =
		    static_cast<uint32_t>(std::min<uint64_t>(size, Size() - m_p->position));
		// Asset databases frequently issue tens of thousands of tiny positioned reads.
		// A worker round-trip for every 24/56-byte read dominates the actual I/O.
		// Cache at most 16 KiB per open member and preserve the guest cursor exactly.
		constexpr uint32_t small_read = 4096;
		constexpr uint32_t window_size = 16u * 1024u;
		if (requested <= small_read) {
			const auto contains = [&] {
				return m_p->position >= m_p->read_ahead_begin &&
				       m_p->position - m_p->read_ahead_begin <= m_p->read_ahead_valid &&
				       requested <= m_p->read_ahead_valid - (m_p->position - m_p->read_ahead_begin);
			};
			if (!contains()) {
				const auto window = static_cast<uint32_t>(
				    std::min<uint64_t>(window_size, Size() - m_p->position));
				m_p->read_ahead.resize(window);
				m_p->read_ahead_begin = m_p->position;
				const auto got = ArchiveIoThread::Instance().Read(
				    *m_p->reader, m_p->entry.id, m_p->position, window, m_p->read_ahead.data());
				m_p->read_ahead_valid = got <= window ? static_cast<uint32_t>(got) : 0;
			}
			if (contains()) {
				const auto offset = m_p->position - m_p->read_ahead_begin;
				std::memcpy(data, m_p->read_ahead.data() + offset, requested);
				m_p->position += requested;
				read = requested;
			}
			// If read-ahead encountered damage or a short read beyond the requested
			// bytes, fall back to the original exact-sized read and error semantics.
		}
		if (read < requested && chunk.size() < std::min(chunk_size, requested)) {
			chunk.resize(std::min(chunk_size, requested));
		}
		while (read < requested) {
			const auto step = std::min(chunk_size, requested - read);
			const auto got  = ArchiveIoThread::Instance().Read(*m_p->reader, m_p->entry.id,
			                                                   m_p->position, step, chunk.data());
			if (got == 0 || got > step) {
				break;
			}
			std::memcpy(static_cast<uint8_t*>(data) + read, chunk.data(), got);
			read += static_cast<uint32_t>(got);
			m_p->position += got;
			if (got < step) {
				break;
			}
		}
	}
	if (bytes_read != nullptr) {
		*bytes_read = read;
	}
#if defined(KYTY_ARCHIVE_PTHREAD_CANCELLATION)
	pthread_setcancelstate(cancellation_state, nullptr);
#endif
}

std::filesystem::path MakeArchivePath(const std::filesystem::path& archive,
                                      const std::filesystem::path& member) {
	auto root = archive;
	root += "!";
	return member.empty() ? root : root / member.relative_path();
}

bool IsSupportedArchive(const std::filesystem::path& path) {
	return FindFormat(path.native()) != nullptr;
}

bool IsArchivePath(const std::filesystem::path& path) {
	return FindMarker(path.native()) != NativeView::npos;
}

std::filesystem::path GetArchiveHostPath(const std::filesystem::path& path) {
	const auto marker = FindMarker(path.native());
	return marker == NativeView::npos ? std::filesystem::path {}
	                                  : std::filesystem::path(path.native().substr(0, marker));
}

std::shared_ptr<ArchiveReader> OpenArchive(const std::filesystem::path& path) {
	const auto  archive = IsArchivePath(path) ? GetArchiveHostPath(path) : path;
	const auto* format  = FindFormat(archive.native());
	if (format == nullptr) {
		return {};
	}
	std::error_code error;
	auto            key = std::filesystem::absolute(archive, error);
	if (error) {
		return {};
	}
	{
		std::lock_guard lock(g_readers_mutex);
		if (auto it = g_readers.find(key); it != g_readers.end()) {
			if (auto reader = it->second.lock()) {
				return reader;
			}
		}
	}
	// Do not hold the cache mutex while opening an unrelated archive from disk.
	auto reader = format->open(archive);
	if (reader == nullptr) {
		return {};
	}
	std::lock_guard lock(g_readers_mutex);
	std::erase_if(g_readers, [](const auto& entry) { return entry.second.expired(); });
	auto& cached = g_readers[key];
	if (auto existing = cached.lock()) {
		return existing;
	}
	cached = reader;
	return reader;
}

std::optional<File::Info> GetArchiveInfo(const std::filesystem::path& path) {
	const auto parsed = ParsePath(path);
	if (parsed) {
		if (auto reader = OpenArchive(parsed->archive)) {
			if (auto entry = reader->Find(parsed->member)) {
				return File::Info {entry->is_file, entry->size};
			}
		}
	}
	return {};
}

std::vector<File::DirEntry> GetArchiveDirEntries(const std::filesystem::path& path) {
	const auto parsed = ParsePath(path);
	if (parsed) {
		if (auto reader = OpenArchive(parsed->archive)) {
			return reader->List(parsed->member);
		}
	}
	return {};
}

std::unique_ptr<ArchiveFile> OpenArchiveFile(const std::filesystem::path& path) {
	auto parsed = ParsePath(path);
	if (!parsed) {
		return {};
	}
	auto       reader = OpenArchive(parsed->archive);
	const auto entry  = reader ? reader->Find(parsed->member) : std::nullopt;
	if (!entry || !entry->is_file) {
		return {};
	}
	auto p     = std::make_unique<ArchiveFile::Private>();
	p->reader  = std::move(reader);
	p->entry   = *entry;
	return std::unique_ptr<ArchiveFile>(new ArchiveFile(std::move(p)));
}

} // namespace Common
