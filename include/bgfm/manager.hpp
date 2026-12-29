#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>

#include "bgfm/http.hpp"
#include "bgfm/store.hpp"
#include "bgfm/types.hpp"
#include "bgfm/util.hpp"

namespace bgfm {

struct ManagerConfig {
    std::string bind_host = "127.0.0.1";
    int bind_port = 8080;
    std::string state_directory = "./data/manager";
    std::string join_token;
    std::vector<User> users;
    std::int64_t heartbeat_lease_ms = 5000;
    std::int64_t lost_after_ms = 12000;
    std::int64_t poll_interval_ms = 100;
    std::int64_t retention_seconds = 86400;
    bool allow_insecure_remote_http = false;
};

ManagerConfig manager_config_from_json(const json& value);

class ManagerService {
public:
    explicit ManagerService(ManagerConfig config);
    ~ManagerService();
    int start();
    void stop();
    int bound_port() const { return bound_port_; }
    std::string base_url() const;
    Store& store() { return store_; }

private:
    std::optional<User> authenticate(const httplib::Request& request) const;
    bool authorize_job(const httplib::Request& request, httplib::Response& response,
                       const std::string& job_id, JobRecord& job,
                       std::optional<UsageRecord>* usage = nullptr);
    void install_routes();
    void background_loop();
    void dispatch_once();
    void poll_once();
    enum class DispatchOutcome { ACCEPTED, RETRY_OTHER, RETRY_SAME, REJECTED };
    DispatchOutcome dispatch_to_node(JobRecord job, const NodeRecord& node);
    void finalize_usage(const JobRecord& job);
    void audit(const std::string& actor, const std::string& action,
               const std::string& resource);
    bool node_authenticated(const httplib::Request& request,
                            const std::string& node_id) const;

    ManagerConfig config_;
    Store store_;
    httplib::Server server_;
    std::thread server_thread_;
    std::thread background_thread_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> background_healthy_{true};
    int bound_port_ = 0;
    mutable std::mutex audit_mutex_;
    std::mutex submission_mutex_;
};

}  // namespace bgfm
