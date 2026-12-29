#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "bgfm/types.hpp"

namespace bgfm {
namespace fs = std::filesystem;

std::int64_t now_ms();
std::string random_hex(std::size_t bytes);
std::string make_id(const std::string& prefix);
bool secure_equals(const std::string& a, const std::string& b);
std::string bearer_token(const std::string& authorization);
std::string json_bearer(const std::string& token);

json read_json_file(const fs::path& path);
std::string read_text_file(const fs::path& path, std::size_t max_bytes);
void secure_create_directories(const fs::path& path);
void atomic_write_file(const fs::path& path, const std::string& data,
                       unsigned mode = 0600);
void write_private_file(const fs::path& path, const std::string& data,
                        unsigned mode = 0600);
std::string sha256_file(const fs::path& path);
std::string percent_encode(const std::string& value);
std::string percent_decode(const std::string& value);
// OpenSSH brackets every non-default-port destination, but never a default-port
// IPv6 address. This is solely public host-key pinning metadata.
std::string ssh_known_hosts_name(const std::string& host, int port);
bool is_loopback_host(const std::string& host);
std::string host_from_url(const std::string& url);
void require_safe_plaintext(const std::string& bind_host, bool allow_remote);
void validate_callback_url(const std::string& url, bool allow_remote);

struct LogChunk {
    std::uint64_t cursor = 0;
    std::uint64_t next_cursor = 0;
    std::string data;
    bool terminal = false;
};

std::vector<Artifact> collect_artifacts(const fs::path& directory,
                                        std::size_t max_files,
                                        std::uint64_t max_file_bytes,
                                        std::uint64_t max_total_bytes,
                                        std::string& warning);

// Fixed external commands only; used for vendor discovery and runtime preflight.
struct CommandResult {
    int exit_code = -1;
    std::string output;
};
CommandResult run_capture(const std::vector<std::string>& argv,
                          std::chrono::milliseconds timeout);
std::vector<GpuDevice> detect_gpus();

std::int64_t estimated_cost(std::int64_t runtime_ms, std::int64_t hourly_micros);

}  // namespace bgfm
