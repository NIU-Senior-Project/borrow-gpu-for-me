#include "bgfm/util.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <map>
#include <limits>
#include <poll.h>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>

#include <fcntl.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace bgfm {
namespace {
std::string trim(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::vector<std::string> split(const std::string& value, char delimiter) {
    std::vector<std::string> result;
    std::stringstream stream(value);
    std::string item;
    while (std::getline(stream, item, delimiter)) result.push_back(trim(item));
    return result;
}
}  // namespace

std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string random_hex(std::size_t bytes) {
    std::vector<unsigned char> buffer(bytes);
    if (bytes == 0 || RAND_bytes(buffer.data(), static_cast<int>(bytes)) != 1)
        throw std::runtime_error("secure random generation failed");
    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (const auto byte : buffer) output << std::setw(2) << static_cast<int>(byte);
    return output.str();
}

std::string make_id(const std::string& prefix) {
    return prefix + random_hex(16);
}

bool secure_equals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    if (a.empty()) return true;
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

std::string bearer_token(const std::string& authorization) {
    constexpr std::string_view prefix = "Bearer ";
    if (authorization.size() <= prefix.size() ||
        authorization.compare(0, prefix.size(), prefix) != 0) return "";
    return authorization.substr(prefix.size());
}

std::string json_bearer(const std::string& token) {
    return token.empty() ? "" : "Bearer " + token;
}

json read_json_file(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) throw std::runtime_error("cannot open JSON file: " + path.string());
    json value;
    stream >> value;
    return value;
}

std::string read_text_file(const fs::path& path, std::size_t max_bytes) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) throw std::runtime_error("cannot open file: " + path.string());
    std::string result;
    std::array<char, 8192> buffer{};
    while (stream) {
        stream.read(buffer.data(), buffer.size());
        const auto count = stream.gcount();
        if (count > 0) {
            if (result.size() + static_cast<std::size_t>(count) > max_bytes)
                throw std::runtime_error("file exceeds configured limit: " + path.string());
            result.append(buffer.data(), static_cast<std::size_t>(count));
        }
    }
    return result;
}

void secure_create_directories(const fs::path& path) {
    std::error_code error;
    fs::create_directories(path, error);
    if (error) throw std::runtime_error("cannot create state directory: " + error.message());
    if (!fs::is_directory(path)) throw std::runtime_error("state path is not a directory");
    fs::permissions(path, fs::perms::owner_all, fs::perm_options::replace, error);
    if (error) throw std::runtime_error("cannot protect state directory: " + error.message());
}

void write_private_file(const fs::path& path, const std::string& data, unsigned mode) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
                        static_cast<mode_t>(mode));
    if (fd < 0) throw std::runtime_error("open failed: " + path.string() + ": " + std::strerror(errno));
    std::size_t offset = 0;
    try {
        while (offset < data.size()) {
            const auto count = write(fd, data.data() + offset, data.size() - offset);
            if (count < 0) {
                if (errno == EINTR) continue;
                throw std::runtime_error("write failed: " + path.string());
            }
            offset += static_cast<std::size_t>(count);
        }
        if (fsync(fd) != 0) throw std::runtime_error("fsync failed: " + path.string());
        if (close(fd) != 0) throw std::runtime_error("close failed: " + path.string());
    } catch (...) {
        close(fd);
        throw;
    }
}

void atomic_write_file(const fs::path& path, const std::string& data, unsigned mode) {
    secure_create_directories(path.parent_path());
    const auto temporary = path.parent_path() / ("." + path.filename().string() + "." + random_hex(8));
    try {
        write_private_file(temporary, data, mode);
        std::error_code error;
        fs::rename(temporary, path, error);
        if (error) throw std::runtime_error("atomic rename failed: " + error.message());
        fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write,
                        fs::perm_options::replace, error);
        if (error) throw std::runtime_error("cannot protect file: " + error.message());
        const int directory = open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory >= 0) {
            fsync(directory);
            close(directory);
        }
    } catch (...) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw;
    }
}

std::string sha256_file(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) throw std::runtime_error("cannot hash artifact");
    const auto size = fs::file_size(path);
    const auto bytes = read_text_file(path, static_cast<std::size_t>(size + 1));
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest.data());
    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (const auto byte : digest) output << std::setw(2) << static_cast<int>(byte);
    return output.str();
}

std::string percent_encode(const std::string& value) {
    std::ostringstream output;
    output << std::hex << std::uppercase << std::setfill('0');
    for (const unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') output << c;
        else output << '%' << std::setw(2) << static_cast<int>(c);
    }
    return output.str();
}

std::string percent_decode(const std::string& value) {
    std::string output;
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] != '%') {
            output += value[i];
            continue;
        }
        if (i + 2 >= value.size() || !std::isxdigit(value[i + 1]) || !std::isxdigit(value[i + 2]))
            throw std::invalid_argument("invalid percent encoding");
        const auto hex = value.substr(i + 1, 2);
        output += static_cast<char>(std::stoi(hex, nullptr, 16));
        i += 2;
    }
    return output;
}

std::string ssh_known_hosts_name(const std::string& host, int port) {
    if (port == 22) return host;
    return "[" + host + "]:" + std::to_string(port);
}

std::string host_from_url(const std::string& url) {
    const auto scheme = url.find("://");
    if (scheme == std::string::npos) return "";
    auto remainder = url.substr(scheme + 3);
    const auto slash = remainder.find('/');
    if (slash != std::string::npos) remainder = remainder.substr(0, slash);
    if (!remainder.empty() && remainder.front() == '[') {
        const auto close = remainder.find(']');
        return close == std::string::npos ? "" : remainder.substr(1, close - 1);
    }
    const auto colon = remainder.rfind(':');
    if (colon != std::string::npos) remainder = remainder.substr(0, colon);
    return remainder;
}

bool is_loopback_host(const std::string& host) {
    return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

void require_safe_plaintext(const std::string& bind_host, bool allow_remote) {
    if (!allow_remote && !is_loopback_host(bind_host))
        throw std::invalid_argument("remote plaintext HTTP is disabled; use loopback or set allow_insecure_remote_http explicitly");
}

void validate_callback_url(const std::string& url, bool allow_remote) {
    const auto scheme = url.find("://");
    if (scheme == std::string::npos || url.find('/', scheme + 3) != std::string::npos)
        throw std::invalid_argument("callback_url must be an HTTP(S) origin without a path");
    const auto protocol = url.substr(0, scheme);
    if (protocol != "http" && protocol != "https")
        throw std::invalid_argument("callback_url must use HTTP or HTTPS");
    if (protocol == "http") require_safe_plaintext(host_from_url(url), allow_remote);
}

std::vector<Artifact> collect_artifacts(const fs::path& directory,
                                        std::size_t max_files,
                                        std::uint64_t max_file_bytes,
                                        std::uint64_t max_total_bytes,
                                        std::string& warning) {
    std::vector<Artifact> artifacts;
    warning.clear();
    std::error_code error;
    if (!fs::exists(directory, error)) return artifacts;
    std::vector<std::string> warnings;
    std::uint64_t total = 0;
    for (fs::directory_iterator it(directory, fs::directory_options::skip_permission_denied, error), end;
         it != end; it.increment(error)) {
        if (error) {
            warnings.push_back("artifact directory iteration failed");
            break;
        }
        const auto& entry = *it;
        std::error_code type_error;
        if (!entry.is_regular_file(type_error) || entry.is_symlink(type_error)) {
            warnings.push_back("ignored non-regular artifact entry");
            continue;
        }
        if (artifacts.size() >= max_files) {
            warnings.push_back("artifact file count limit reached");
            break;
        }
        const auto size = entry.file_size(type_error);
        if (type_error || size > max_file_bytes || total + size > max_total_bytes) {
            warnings.push_back("ignored artifact over size quota: " + entry.path().filename().string());
            continue;
        }
        const std::string name = entry.path().filename().string();
        if (name.empty() || name == "." || name == ".." ||
            std::any_of(name.begin(), name.end(), [](unsigned char c) { return std::iscntrl(c); })) {
            warnings.push_back("ignored artifact with invalid file name");
            continue;
        }
        artifacts.push_back(Artifact{name, size, sha256_file(entry.path())});
        total += size;
    }
    for (std::size_t i = 0; i < warnings.size() && i < 4; ++i) {
        if (!warning.empty()) warning += "; ";
        warning += warnings[i];
    }
    std::sort(artifacts.begin(), artifacts.end(), [](const Artifact& a, const Artifact& b) {
        return a.name < b.name;
    });
    return artifacts;
}

CommandResult run_capture(const std::vector<std::string>& argv,
                          std::chrono::milliseconds timeout) {
    if (argv.empty()) throw std::invalid_argument("empty command");
    int pipefd[2];
    if (pipe(pipefd) != 0) throw std::runtime_error("pipe creation failed");
    const pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        throw std::runtime_error("fork failed");
    }
    if (pid == 0) {
        setsid();
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        std::vector<char*> arguments;
        arguments.reserve(argv.size() + 1);
        for (const auto& value : argv) arguments.push_back(const_cast<char*>(value.c_str()));
        arguments.push_back(nullptr);
        execvp(arguments[0], arguments.data());
        _exit(127);
    }
    close(pipefd[1]);
    CommandResult result;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    bool child_done = false;
    int status = 0;
    while (true) {
        pollfd descriptor{pipefd[0], POLLIN, 0};
        const int ready = poll(&descriptor, 1, 20);
        if (ready > 0 && (descriptor.revents & (POLLIN | POLLHUP))) {
            char buffer[4096];
            const auto count = read(pipefd[0], buffer, sizeof(buffer));
            if (count > 0) {
                const auto remaining = result.output.size() < 65536 ? 65536 - result.output.size() : 0;
                result.output.append(buffer, std::min<std::size_t>(remaining, static_cast<std::size_t>(count)));
            } else if (count == 0) break;
        }
        if (!child_done) {
            const auto waited = waitpid(pid, &status, WNOHANG);
            if (waited == pid) child_done = true;
        }
        if (!child_done && std::chrono::steady_clock::now() >= deadline) {
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            child_done = true;
            result.exit_code = 124;
        }
        if (child_done && ready == 0) {
            char buffer[4096];
            const auto count = read(pipefd[0], buffer, sizeof(buffer));
            if (count <= 0) break;
            if (result.output.size() < 65536)
                result.output.append(buffer, std::min<std::size_t>(static_cast<std::size_t>(count), 65536 - result.output.size()));
        }
    }
    close(pipefd[0]);
    // EOF on the output pipe does not prove that waitpid reaped the child.
    // Keep the same deadline, then reap every exit path to avoid zombies.
    while (!child_done) {
        const auto waited = waitpid(pid, &status, WNOHANG);
        if (waited == pid) {
            child_done = true;
            break;
        }
        if (waited < 0 && errno != EINTR)
            throw std::runtime_error("cannot inspect captured child process");
        if (std::chrono::steady_clock::now() >= deadline) {
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            child_done = true;
            result.exit_code = 124;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (result.exit_code != 124) {
        if (WIFEXITED(status)) result.exit_code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) result.exit_code = 128 + WTERMSIG(status);
    }
    return result;
}

std::vector<GpuDevice> detect_gpus() {
    std::vector<GpuDevice> devices;
    const auto nvidia = run_capture({"nvidia-smi", "--query-gpu=index,uuid,name,memory.total",
                                     "--format=csv,noheader,nounits"},
                                    std::chrono::seconds(3));
    if (nvidia.exit_code == 0) {
        std::stringstream lines(nvidia.output);
        std::string line;
        while (std::getline(lines, line)) {
            const auto fields = split(line, ',');
            if (fields.size() < 4) continue;
            try {
                devices.push_back(GpuDevice{fields[1].empty() ? "nvidia-" + fields[0] : fields[1],
                                            "NVIDIA", fields[2], std::stoi(fields[3]), ""});
            } catch (...) {
                return {};
            }
        }
        if (!devices.empty()) return devices;
    }

    const auto amd = run_capture({"rocm-smi", "--showproductname", "--showmeminfo", "vram"},
                                 std::chrono::seconds(4));
    if (amd.exit_code != 0) return {};
    std::map<int, GpuDevice> by_index;
    std::regex model_pattern(R"(GPU\[([0-9]+)\].*Card [Ss]eries:[[:space:]]*(.*))");
    std::regex memory_pattern(R"(GPU\[([0-9]+)\].*VRAM Total Memory[^:]*:[[:space:]]*([0-9]+))");
    std::stringstream lines(amd.output);
    std::string line;
    while (std::getline(lines, line)) {
        std::smatch match;
        if (std::regex_search(line, match, model_pattern)) {
            const int index = std::stoi(match[1]);
            by_index[index].id = "amd-" + std::to_string(index);
            by_index[index].vendor = "AMD";
            by_index[index].model = trim(match[2]);
            by_index[index].render_node = "/dev/dri/renderD" + std::to_string(128 + index);
        } else if (std::regex_search(line, match, memory_pattern)) {
            const int index = std::stoi(match[1]);
            by_index[index].memory_mb = static_cast<int>(std::stoll(match[2]) / 1048576);
        }
    }
    for (auto& [index, device] : by_index) {
        (void)index;
        if (device.model.empty()) device.model = "Unknown AMD GPU";
        devices.push_back(device);
    }
    return devices;
}

std::int64_t estimated_cost(std::int64_t runtime_ms, std::int64_t hourly_micros) {
    if (runtime_ms <= 0 || hourly_micros <= 0) return 0;
    const __int128 numerator = static_cast<__int128>(runtime_ms) * hourly_micros;
    constexpr __int128 denominator = static_cast<__int128>(3600) * 1000;
    const __int128 result = (numerator + denominator - 1) / denominator;
    if (result > std::numeric_limits<std::int64_t>::max())
        throw std::overflow_error("usage cost overflow");
    return static_cast<std::int64_t>(result);
}

}  // namespace bgfm
