#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>

#include "bgfm/http.hpp"
#include "bgfm/runner.hpp"
#include "bgfm/types.hpp"
#include "bgfm/util.hpp"

namespace bgfm {

struct NodeConfig {
    std::string manager_url = "http://127.0.0.1:8080";
    std::string bind_host = "127.0.0.1";
    int bind_port = 8081;
    std::string callback_url;
    std::string state_directory = "./data/node";
    std::string node_name = "node";
    std::string owner_id = "owner";
    std::string join_token;
    std::vector<GpuDevice> devices;
    RunnerPolicy runner;
    std::size_t max_log_bytes = 1048576;
    std::size_t max_artifact_files = 16;
    std::uint64_t max_artifact_file_bytes = 10485760;
    std::uint64_t max_artifact_total_bytes = 20971520;
    std::int64_t retention_seconds = 86400;
    std::int64_t initial_price_micros_per_hour = 0;
    std::string currency = "USD";
    DevShellNodeConfig dev_shell;
    bool allow_insecure_remote_http = false;
};

NodeConfig node_config_from_json(const json& value);

class SupervisorError : public std::runtime_error {
public:
    SupervisorError(std::string code, const std::string& message, bool retryable = false);
    const std::string code;
    const bool retryable;
};

class NodeSupervisor {
public:
    NodeSupervisor(std::filesystem::path state_directory,
                   std::vector<GpuDevice> devices,
                   std::unique_ptr<IRunner> runner,
                   NodeConfig limits);
    ~NodeSupervisor();

    bool preflight(std::string& error);
    JobRecord submit(JobRecord job);
    std::optional<JobRecord> get(const std::string& id) const;
    std::vector<JobRecord> jobs() const;
    const std::vector<GpuDevice>& devices() const { return devices_; }
    JobRecord cancel(const std::string& id);
    JobRecord update_dev_lease(const std::string& id, int seconds);
    DevShellGrant create_dev_shell_grant(const std::string& id,
                                         const std::string& public_key);
    LogChunk logs(const std::string& id, std::uint64_t cursor,
                  std::uint64_t maximum) const;
    std::optional<std::filesystem::path> artifact(const std::string& id,
                                                  const std::string& name) const;
    void prune(std::int64_t older_than_ms);
    void stop();

private:
    struct Entry {
        JobRecord job;
        std::atomic<bool> cancel_requested{false};
        std::mutex log_mutex;
        std::uint64_t log_size = 0;
        bool truncation_recorded = false;
    };

    std::filesystem::path job_directory(const std::string& id) const;
    void persist(const Entry& entry) const;
    void run_job(std::shared_ptr<Entry> entry, std::vector<GpuDevice> allocated);
    void append_log(Entry& entry, const std::string& data);
    void finish(Entry& entry, JobStatus status,
                std::optional<ApiError> error = std::nullopt);
    void recover();

    std::filesystem::path state_directory_;
    std::filesystem::path jobs_directory_;
    std::vector<GpuDevice> devices_;
    std::unique_ptr<IRunner> runner_;
    NodeConfig limits_;
    mutable std::mutex entries_mutex_;
    std::map<std::string, std::shared_ptr<Entry>> entries_;
    std::mutex allocation_mutex_;
    std::set<std::string> allocated_devices_;
    std::mutex workers_mutex_;
    std::condition_variable workers_cv_;
    std::size_t active_workers_ = 0;
    bool stopping_ = false;
};

class NodeService {
public:
    explicit NodeService(NodeConfig config);
    ~NodeService();
    int start();
    void stop();
    int bound_port() const { return bound_port_; }
    std::string callback_url() const { return callback_url_; }
    std::string node_id() const;
    NodeSupervisor& supervisor() { return supervisor_; }

private:
    void install_routes();
    bool authorized(const httplib::Request& request) const;
    void heartbeat_loop();
    bool register_node();

    NodeConfig config_;
    NodeSupervisor supervisor_;
    httplib::Server server_;
    std::thread server_thread_;
    std::thread heartbeat_thread_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> ready_{false};
    int bound_port_ = 0;
    std::string callback_url_;
    mutable std::mutex identity_mutex_;
    std::string node_id_;
    std::string node_token_;
    std::int64_t lease_ms_ = 15000;
    int heartbeat_failures_ = 0;
};

}  // namespace bgfm
