#ifndef KYTY_COMMON_FFPFSC_IMAGE_H_
#define KYTY_COMMON_FFPFSC_IMAGE_H_

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <unistd.h>
#include <sys/wait.h>
#endif

namespace Common {

// Read-only PS5 ".ffpfsc" game image (a compressed PFS container). The container is decoded by the
// helper next to the emulator (naps/kyty_naps_extractor, started with --serve-image), which
// lists every file once and then serves byte ranges over its standard input and output. No game
// file is extracted to disk. Protocol, all little-endian: the helper sends "KYTYIMG1", a u32 file
// count and per file {u32 UTF-8 path length, path, u64 size}; a request is {u32 file index,
// u64 offset, u32 length} and is answered with an i32 length and the bytes, or -1 on failure.
// KYTY_NAPS_HELPER names another helper executable.
class FfpfscImage {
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

	FfpfscImage() = default;
	FfpfscImage(const FfpfscImage&)            = delete;
	FfpfscImage& operator=(const FfpfscImage&) = delete;
	~FfpfscImage() { Close(); }

	bool Init(const std::filesystem::path& image) {
		const auto helper = HelperPath();
		if (helper.empty() || !std::filesystem::exists(helper)) {
			return Fail("the game-image helper is missing (expected naps/kyty_naps_extractor next to the emulator)");
		}
		if (!Start(image, helper)) {
			return false;
		}
		char magic[8] = {};
		if (!Receive(magic, 8) || std::memcmp(magic, "KYTYIMG1", 8) != 0) {
			return Fail("the helper did not return a valid file index (is the .NET runtime installed?)");
		}
		uint32_t count = 0;
		if (!Receive(&count, 4) || count == 0 || count > 1000000) {
			return Fail("invalid file count in the image index");
		}
		m_files.reserve(count);
		m_dirs.push_back({});
		m_dir_keys.emplace("", 0);
		uint64_t names_size = 0;
		for (uint32_t i = 0; i < count; ++i) {
			uint32_t length = 0;
			if (!Receive(&length, 4) || length == 0 || length > 16384 ||
			    (names_size += length) > (128u << 20u)) {
				return Fail("image index path limit exceeded");
			}
			std::string name(length, '\0');
			uint64_t    size = 0;
			if (!Receive(name.data(), length) || !Receive(&size, 8)) {
				return Fail("truncated image index");
			}
			if (size > static_cast<uint64_t>(INT64_MAX) || !AddFile(name, size)) {
				return Fail("unsafe or duplicate path in the image index");
			}
		}
		if (m_file_keys.find("eboot.bin") == m_file_keys.end()) {
			return Fail("the game image has no eboot.bin");
		}
		return true;
	}

	const std::string& Error() const { return m_error; }

	std::optional<Entry> Find(std::string_view member) const {
		const auto key = Key(member);
		if (const auto it = m_file_keys.find(key); it != m_file_keys.end()) {
			return Entry {it->second, m_files[it->second].size, true};
		}
		if (const auto it = m_dir_keys.find(key); it != m_dir_keys.end()) {
			return Entry {m_files.size() + it->second, 0, false};
		}
		return {};
	}

	std::vector<DirItem> List(std::string_view member) const {
		const auto it = m_dir_keys.find(Key(member));
		return it == m_dir_keys.end() ? std::vector<DirItem> {} : m_dirs[it->second];
	}

	uint64_t Read(uint64_t id, uint64_t offset, uint32_t size, void* data) {
		if (id >= m_files.size() || offset >= m_files[id].size) {
			return 0;
		}
		size = static_cast<uint32_t>(std::min<uint64_t>(size, m_files[id].size - offset));
		std::lock_guard lock(m_mutex);
		auto*           target = static_cast<uint8_t*>(data);
		uint32_t        done   = 0;
		while (done < size) {
			uint32_t take  = std::min<uint32_t>(size - done, 1u << 20u);
			uint32_t index = static_cast<uint32_t>(id);
			uint64_t at    = offset + done;
			int32_t  result = 0;
			if (!Send(&index, 4) || !Send(&at, 8) || !Send(&take, 4) || !Receive(&result, 4) ||
			    result != static_cast<int32_t>(take) || !Receive(target + done, take)) {
				break;
			}
			done += take;
		}
		return done;
	}

private:
	struct FileItem {
		std::string name;
		uint64_t    size;
	};

	static std::string Key(std::string_view path) {
		std::string result;
		size_t      begin = 0;
		while (begin <= path.size()) {
			auto end       = path.find_first_of("/\\", begin);
			auto component = path.substr(begin, end == std::string_view::npos ? end : end - begin);
			if (!component.empty() && component != ".") {
				if (!result.empty()) {
					result += '/';
				}
				result.append(component);
			}
			if (end == std::string_view::npos) {
				break;
			}
			begin = end + 1;
		}
		std::transform(result.begin(), result.end(), result.begin(),
		               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return result;
	}

	bool AddFile(const std::string& path, uint64_t size) {
		std::string parent; // original-case path of the directory being built
		size_t      begin = 0;
		while (begin < path.size()) {
			const auto end       = path.find('/', begin);
			const auto component = path.substr(begin, end == std::string::npos ? end : end - begin);
			if (component.empty() || component == "." || component == ".." ||
			    component.find_first_of(":\\") != std::string::npos) {
				return false;
			}
			const bool is_dir = end != std::string::npos;
			const auto child  = parent.empty() ? component : parent + '/' + component;
			if (is_dir) {
				const auto key = Key(child);
				if (m_file_keys.count(key) != 0) {
					return false;
				}
				if (m_dir_keys.emplace(key, m_dirs.size()).second) {
					m_dirs.push_back({});
					m_dirs[m_dir_keys[Key(parent)]].push_back({component, false});
				}
				parent = child;
				begin  = end + 1;
			} else {
				const auto key = Key(child);
				if (m_dir_keys.count(key) != 0 || !m_file_keys.emplace(key, m_files.size()).second) {
					return false;
				}
				m_dirs[m_dir_keys[Key(parent)]].push_back({component, true});
				m_files.push_back({child, size});
				return true;
			}
		}
		return false;
	}

	bool Fail(const char* message) {
		m_error = message;
		std::printf("IMAGE_MOUNT_ERROR=%s\n", message);
		std::fflush(stdout);
		return false;
	}

	static std::filesystem::path HelperPath() {
		if (const char* env = std::getenv("KYTY_NAPS_HELPER"); env != nullptr && env[0] != '\0') {
			return std::filesystem::path(env);
		}
		std::filesystem::path executable;
#ifdef _WIN32
		static wchar_t module[32768];
		const auto     length = GetModuleFileNameW(nullptr, module, 32768);
		if (length != 0 && length < 32768) {
			executable = module;
		}
		return executable.empty() ? executable : executable.parent_path() / "naps" / "kyty_naps_extractor.exe";
#else
		std::error_code error;
		executable = std::filesystem::read_symlink("/proc/self/exe", error);
		return error || executable.empty() ? std::filesystem::path {}
		                                   : executable.parent_path() / "naps" / "kyty_naps_extractor";
#endif
	}

#ifdef _WIN32
	bool Start(const std::filesystem::path& image, const std::filesystem::path& helper) {
		SECURITY_ATTRIBUTES security {sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
		HANDLE              input = nullptr, output = nullptr;
		if (!CreatePipe(&input, &m_write, &security, 0)) {
			return Fail("cannot create the image input pipe");
		}
		if (!CreatePipe(&m_read, &output, &security, 0)) {
			CloseHandle(input);
			return Fail("cannot create the image output pipe");
		}
		SetHandleInformation(m_write, HANDLE_FLAG_INHERIT, 0);
		SetHandleInformation(m_read, HANDLE_FLAG_INHERIT, 0);
		HANDLE error = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
		                           OPEN_EXISTING, 0, nullptr);
		// Attribute-list inheritance restricts the child to these three handles.
		SIZE_T bytes = 0;
		InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
		std::vector<uint8_t> attributes(bytes);
		auto*                list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
		if (!InitializeProcThreadAttributeList(list, 1, 0, &bytes)) {
			CloseHandle(input);
			CloseHandle(output);
			if (error != INVALID_HANDLE_VALUE) {
				CloseHandle(error);
			}
			return Fail("cannot configure the image helper");
		}
		HANDLE handles[] {input, output, error};
		const bool configured =
		    error != INVALID_HANDLE_VALUE &&
		    UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles),
		                              nullptr, nullptr);
		STARTUPINFOEXW startup {};
		startup.StartupInfo.cb         = sizeof(startup);
		startup.lpAttributeList        = list;
		startup.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
		startup.StartupInfo.hStdInput  = input;
		startup.StartupInfo.hStdOutput = output;
		startup.StartupInfo.hStdError  = error;
		PROCESS_INFORMATION process {};
		std::wstring        command = L"\"" + helper.wstring() + L"\" --serve-image \"" + image.wstring() + L"\"";
		const bool          ok      = configured && CreateProcessW(helper.c_str(), command.data(), nullptr, nullptr, TRUE,
		                                                           CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
		                                                           nullptr, nullptr, &startup.StartupInfo, &process);
		DeleteProcThreadAttributeList(list);
		CloseHandle(input);
		CloseHandle(output);
		if (error != INVALID_HANDLE_VALUE) {
			CloseHandle(error);
		}
		if (!ok) {
			return Fail("cannot start the game-image helper (check naps/ and the .NET runtime)");
		}
		m_child = process.hProcess;
		CloseHandle(process.hThread);
		return true;
	}

	bool Receive(void* target, uint32_t size) {
		auto* bytes = static_cast<uint8_t*>(target);
		while (size != 0) {
			DWORD got = 0;
			if (!ReadFile(m_read, bytes, size, &got, nullptr) || got == 0) {
				return false;
			}
			bytes += got;
			size -= got;
		}
		return true;
	}

	bool Send(const void* source, uint32_t size) {
		auto* bytes = static_cast<const uint8_t*>(source);
		while (size != 0) {
			DWORD sent = 0;
			if (!WriteFile(m_write, bytes, size, &sent, nullptr) || sent == 0) {
				return false;
			}
			bytes += sent;
			size -= sent;
		}
		return true;
	}

	void Close() {
		if (m_write != nullptr) {
			CloseHandle(m_write);
			m_write = nullptr;
		}
		if (m_read != nullptr) {
			CloseHandle(m_read);
			m_read = nullptr;
		}
		if (m_child != nullptr) {
			if (WaitForSingleObject(m_child, 1000) == WAIT_TIMEOUT) {
				TerminateProcess(m_child, 1);
				WaitForSingleObject(m_child, 1000);
			}
			CloseHandle(m_child);
			m_child = nullptr;
		}
	}

	HANDLE m_read = nullptr, m_write = nullptr, m_child = nullptr;
#else
	bool Start(const std::filesystem::path& image, const std::filesystem::path& helper) {
		int in[2], out[2];
		if (pipe(in) != 0) {
			return Fail("cannot create the image input pipe");
		}
		if (pipe(out) != 0) {
			close(in[0]);
			close(in[1]);
			return Fail("cannot create the image output pipe");
		}
		m_child = fork();
		if (m_child == 0) {
			dup2(in[0], STDIN_FILENO);
			dup2(out[1], STDOUT_FILENO);
			close(in[0]);
			close(in[1]);
			close(out[0]);
			close(out[1]);
			execl(helper.c_str(), helper.c_str(), "--serve-image", image.c_str(), static_cast<char*>(nullptr));
			_exit(127);
		}
		close(in[0]);
		close(out[1]);
		m_write = in[1];
		m_read  = out[0];
		return m_child > 0 || Fail("cannot start the game-image helper");
	}

	bool Receive(void* target, uint32_t size) {
		auto* bytes = static_cast<uint8_t*>(target);
		while (size != 0) {
			const auto got = ::read(m_read, bytes, size);
			if (got < 0 && errno == EINTR) {
				continue;
			}
			if (got <= 0) {
				return false;
			}
			bytes += got;
			size -= static_cast<uint32_t>(got);
		}
		return true;
	}

	bool Send(const void* source, uint32_t size) {
		auto* bytes = static_cast<const uint8_t*>(source);
		while (size != 0) {
			const auto sent = ::write(m_write, bytes, size);
			if (sent < 0 && errno == EINTR) {
				continue;
			}
			if (sent <= 0) {
				return false;
			}
			bytes += sent;
			size -= static_cast<uint32_t>(sent);
		}
		return true;
	}

	void Close() {
		if (m_write >= 0) {
			::close(m_write);
			m_write = -1;
		}
		if (m_read >= 0) {
			::close(m_read);
			m_read = -1;
		}
		if (m_child > 0) {
			if (waitpid(m_child, nullptr, WNOHANG) == 0) {
				kill(m_child, SIGTERM);
				waitpid(m_child, nullptr, 0);
			}
			m_child = -1;
		}
	}

	int   m_read = -1, m_write = -1;
	pid_t m_child = -1;
#endif

	std::mutex                        m_mutex;
	std::string                       m_error;
	std::vector<FileItem>             m_files;
	std::vector<std::vector<DirItem>> m_dirs;                 // directory index -> children
	std::map<std::string, uint64_t>   m_file_keys;            // lower-case path -> file index
	std::map<std::string, uint64_t>   m_dir_keys;             // lower-case path -> directory index
};

} // namespace Common

#endif /* KYTY_COMMON_FFPFSC_IMAGE_H_ */
