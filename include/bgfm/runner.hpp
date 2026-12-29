#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "bgfm/types.hpp"

namespace bgfm {

struct RunnerPolicy {
    std::string backend = "fake";
    std::string podman_binary = "podman";
    std::string runtime;
    bool require_rootless = true;
    bool require_isolated_runtime = false;
    bool require_image_digest = false;
    std::vector<std::string> allowed_image_prefixes;
    int fake_delay_ms = 50;
    std::string cpu_limit = "1.0";
    std::string memory_limit = "2g";
    std::string pids_limit = "256";
    std::string tmpfs_limit = "64m";
};

struct RunResult {
    int exit_code = -1;
    bool canceled = false;
    bool timed_out = false;
    std::string failure;
    std::int64_t runtime_ms = 0;
};

class IRunner {
public:
    using LogSink = std::function<void(const std::string&)>;
    using DeadlineProvider = std::function<std::int64_t()>;
    virtual ~IRunner() = default;
    virtual bool preflight(std::string& error) = 0;
    virtual RunResult run(const JobRecord& job,
                          const std::filesystem::path& job_directory,
                          const std::vector<GpuDevice>& devices,
                          std::atomic<bool>& cancel_requested,
                          const LogSink& log_sink,
                          const DeadlineProvider& deadline_provider = {}) = 0;
    virtual void stop(const JobRecord& job) = 0;
};

std::unique_ptr<IRunner> make_runner(const RunnerPolicy& policy);
void validate_image_policy(const RunnerPolicy& policy, const std::string& image);

}  // namespace bgfm
