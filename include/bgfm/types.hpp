#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace bgfm {
using nlohmann::json;
constexpr std::int64_t MAX_PRICE_MICROS_PER_HOUR = 1000000000000000LL;

enum class JobStatus {
    QUEUED,
    DISPATCHING,
    RUNNING,
    SUCCEEDED,
    FAILED,
    CANCELED,
    TIMED_OUT,
    LOST,
};

std::string to_string(JobStatus status);
JobStatus job_status_from_string(const std::string& value);
bool is_terminal(JobStatus status);

struct ApiError {
    std::string code;
    std::string message;
    bool retryable = false;
};

struct User {
    std::string id;
    std::string token;
    std::vector<std::string> roles;
    bool is_admin() const;
};

struct GpuDevice {
    std::string id;
    std::string vendor;
    std::string model;
    int memory_mb = 0;
    std::string render_node;
};

struct JobSpec {
    std::string image;
    std::string script;
    int gpu_count = 1;
    int min_gpu_memory_mb = 0;
    std::string gpu_vendor;
    std::string gpu_model;
    std::string target_node;
    int max_runtime_seconds = 300;
    int queue_timeout_seconds = 300;
    std::int64_t max_price_micros_per_hour = 0;
};

struct Artifact {
    std::string name;
    std::uint64_t size = 0;
    std::string sha256;
};

struct UsageRecord {
    std::string job_id;
    std::string owner_id;
    std::string node_id;
    std::string currency;
    std::int64_t runtime_ms = 0;
    std::int64_t unit_price_micros_per_hour = 0;
    std::int64_t estimated_cost_micros = 0;
    std::int64_t started_at_ms = 0;
    std::int64_t finished_at_ms = 0;
    bool estimated = true;
};

struct JobRecord {
    std::string id;
    std::string owner_id;
    std::string idempotency_key;
    JobSpec spec;
    JobStatus status = JobStatus::QUEUED;
    std::string node_id;
    std::vector<std::string> gpu_ids;
    std::optional<ApiError> error;
    std::int64_t created_at_ms = 0;
    std::int64_t updated_at_ms = 0;
    std::int64_t started_at_ms = 0;
    std::int64_t finished_at_ms = 0;
    std::int64_t queue_deadline_ms = 0;
    std::int64_t deadline_at_ms = 0;
    std::int64_t accepted_price_micros_per_hour = 0;
    std::string currency;
    std::int64_t runtime_ms = 0;
    std::vector<Artifact> artifacts;
};

struct NodeRecord {
    std::string id;
    std::string token;
    std::string name;
    std::string callback_url;
    std::string owner_id;
    std::vector<GpuDevice> devices;
    std::int64_t last_heartbeat_ms = 0;
    std::int64_t lease_expires_ms = 0;
    bool draining = false;
    std::int64_t price_micros_per_hour = 0;
    std::string currency = "USD";
};

void from_json(const json& j, User& value);
void to_json(json& j, const ApiError& value);
void to_json(json& j, const JobSpec& value);
void from_json(const json& j, JobSpec& value);
void to_json(json& j, const GpuDevice& value);
void from_json(const json& j, GpuDevice& value);
void to_json(json& j, const Artifact& value);
void from_json(const json& j, Artifact& value);
json to_json(const JobRecord& value);
JobRecord job_from_json(const json& value);
json to_json(const NodeRecord& value, bool include_secret = false);
NodeRecord node_from_json(const json& value);
json to_json(const UsageRecord& value);
UsageRecord usage_from_json(const json& value);
json error_body(const std::string& code, const std::string& message,
                bool retryable = false);

// Throws std::invalid_argument with a stable validation message.
void validate_job_spec(const JobSpec& spec);

}  // namespace bgfm
