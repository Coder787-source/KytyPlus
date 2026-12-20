#ifndef KYTY_COMMON_EXFAT_IMAGE_H_
#define KYTY_COMMON_EXFAT_IMAGE_H_

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Common {

// Read-only exFAT volume image (a PS5 game dump written to an exFAT image: .exfat, .ffpkg). The
// file is the raw volume, boot sector first. Nothing is ever written to it. Directories are parsed
// on first use; file data is read straight from the cluster heap (contiguous files with the
// NoFatChain flag need no FAT at all). Names compare case-insensitively like exFAT itself.
class ExFatImage {
public:
	struct Entry {
		uint64_t id;
		uint64_t size;
		bool     is_file;
	};
	struct DirItem {
		std::string name;
		bool        is_file;
	};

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

	std::optional<Entry> Find(std::string_view member) {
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

	std::vector<DirItem> List(std::string_view member) {
		const auto entry = Find(member);
		if (!entry || entry->is_file) {
			return {};
		}
		std::lock_guard lock(m_mutex);
		LoadChildren(entry->id);
		std::vector<DirItem> result;
		for (const auto& [name, child]: m_nodes[entry->id].children) {
			result.push_back({name, !m_nodes[child].is_dir});
		}
		return result;
	}

	uint64_t Read(uint64_t id, uint64_t offset, uint32_t size, void* data) {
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

} // namespace Common

#endif /* KYTY_COMMON_EXFAT_IMAGE_H_ */
