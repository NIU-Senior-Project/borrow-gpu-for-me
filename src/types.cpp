#include "bgfm/types.hpp"

#include <algorithm>
#include <cctype>
#include <limits>
#include <stdexcept>

namespace bgfm {
namespace {
template <typename T>
void assign_if_present(const json& j, const char* key, T& output) {
    if (j.contains(key)) j.at(key).get_to(output);
}

std::string require_nonempty(const std::string& value, const std::string& name) {
    if (value.empty()) throw std::invalid_argument(name + " must not be empty");
    return value;
}
}  // namespace

std::string to_string(JobStatus status) {
    switch (status) {
        case JobStatus::QUEUED: return "QUEUED";
        case JobStatus::DISPATCHING: return "DISPATCHING";
        case JobStatus::RUNNING: return "RUNNING";
        case JobStatus::SUCCEEDED: return "SUCCEEDED";
        case JobStatus::FAILED: return "FAILED";
        case JobStatus::CANCELED: return "CANCELED";
        case JobStatus::TIMED_OUT: return "TIMED_OUT";
        case JobStatus::LOST: return "LOST";
    }
    return "FAILED";
}

JobStatus job_status_from_string(const std::string& value) {
    if (value == "QUEUED") return JobStatus::QUEUED;
    if (value == "DISPATCHING") return JobStatus::DISPATCHING;
    if (value == "RUNNING") return JobStatus::RUNNING;
    if (value == "SUCCEEDED") return JobStatus::SUCCEEDED;
    if (value == "FAILED") return JobStatus::FAILED;
    if (value == "CANCELED") return JobStatus::CANCELED;
    if (value == "TIMED_OUT") return JobStatus::TIMED_OUT;
    if (value == "LOST") return JobStatus::LOST;
    throw std::invalid_argument("unknown job status: " + value);
}

bool is_terminal(JobStatus status) {
    return status == JobStatus::SUCCEEDED || status == JobStatus::FAILED ||
           status == JobStatus::CANCELED || status == JobStatus::TIMED_OUT ||
           status == JobStatus::LOST;
}

void from_json(const json& j, User& value) {
    j.at("id").get_to(value.id);
    j.at("token").get_to(value.token);
    if (j.contains("roles")) j.at("roles").get_to(value.roles);
}

bool User::is_admin() const {
    return std::find(roles.begin(), roles.end(), "admin") != roles.end();
}

void to_json(json& j, const ApiError& value) {
    j = json{{"code", value.code}, {"message", value.message},
             {"retryable", value.retryable}};
}

void to_json(json& j, const JobSpec& value) {
    j = json{{"image", value.image},
             {"script", value.script},
             {"gpu_count", value.gpu_count},
             {"min_gpu_memory_mb", value.min_gpu_memory_mb},
             {"gpu_vendor", value.gpu_vendor},
             {"gpu_model", value.gpu_model},
             {"target_node", value.target_node},
             {"max_runtime_seconds", value.max_runtime_seconds},
             {"queue_timeout_seconds", value.queue_timeout_seconds},
             {"max_price_micros_per_hour", value.max_price_micros_per_hour}};
}

void from_json(const json& j, JobSpec& value) {
    j.at("image").get_to(value.image);
    j.at("script").get_to(value.script);
    j.at("max_runtime_seconds").get_to(value.max_runtime_seconds);
    j.at("max_price_micros_per_hour").get_to(value.max_price_micros_per_hour);
    assign_if_present(j, "gpu_count", value.gpu_count);
    assign_if_present(j, "min_gpu_memory_mb", value.min_gpu_memory_mb);
    assign_if_present(j, "gpu_vendor", value.gpu_vendor);
    assign_if_present(j, "gpu_model", value.gpu_model);
    assign_if_present(j, "target_node", value.target_node);
    assign_if_present(j, "queue_timeout_seconds", value.queue_timeout_seconds);
}

void to_json(json& j, const GpuDevice& value) {
    j = json{{"id", value.id}, {"vendor", value.vendor}, {"model", value.model},
             {"memory_mb", value.memory_mb}, {"render_node", value.render_node}};
}

void from_json(const json& j, GpuDevice& value) {
    j.at("id").get_to(value.id);
    j.at("vendor").get_to(value.vendor);
    j.at("model").get_to(value.model);
    j.at("memory_mb").get_to(value.memory_mb);
    assign_if_present(j, "render_node", value.render_node);
}

void to_json(json& j, const Artifact& value) {
    j = json{{"name", value.name}, {"size", value.size}, {"sha256", value.sha256}};
}

void from_json(const json& j, Artifact& value) {
    j.at("name").get_to(value.name);
    j.at("size").get_to(value.size);
    j.at("sha256").get_to(value.sha256);
}

void to_json(json& j, const LeaseChange& value) {
    j = json{{"action", value.action}, {"changed_at_ms", value.changed_at_ms},
             {"previous_deadline_at_ms", value.previous_deadline_at_ms},
             {"new_deadline_at_ms", value.new_deadline_at_ms}};
}

void from_json(const json& j, LeaseChange& value) {
    j.at("action").get_to(value.action);
    j.at("changed_at_ms").get_to(value.changed_at_ms);
    j.at("previous_deadline_at_ms").get_to(value.previous_deadline_at_ms);
    j.at("new_deadline_at_ms").get_to(value.new_deadline_at_ms);
}

void to_json(json& j, const DevShellEndpoint& value) {
    j = json{{"ssh_host", value.ssh_host}, {"ssh_port", value.ssh_port},
             {"ssh_user", value.ssh_user}, {"ssh_host_public_key", value.ssh_host_public_key},
             {"max_session_seconds", value.max_session_seconds}};
}

void from_json(const json& j, DevShellEndpoint& value) {
    j.at("ssh_host").get_to(value.ssh_host);
    j.at("ssh_port").get_to(value.ssh_port);
    j.at("ssh_user").get_to(value.ssh_user);
    j.at("ssh_host_public_key").get_to(value.ssh_host_public_key);
    j.at("max_session_seconds").get_to(value.max_session_seconds);
}

void to_json(json& j, const DevShellGrant& value) {
    j = json{{"grant_id", value.id}, {"job_id", value.job_id},
             {"public_key", value.public_key}, {"expires_at_ms", value.expires_at_ms}};
}

void from_json(const json& j, DevShellGrant& value) {
    j.at("grant_id").get_to(value.id);
    j.at("job_id").get_to(value.job_id);
    j.at("public_key").get_to(value.public_key);
    j.at("expires_at_ms").get_to(value.expires_at_ms);
}

json to_json(const JobRecord& value) {
    json j{{"job_id", value.id},
           {"owner_id", value.owner_id},
           {"idempotency_key", value.idempotency_key},
           {"spec", value.spec},
           {"status", to_string(value.status)},
           {"node_id", value.node_id},
           {"gpu_ids", value.gpu_ids},
           {"created_at_ms", value.created_at_ms},
           {"updated_at_ms", value.updated_at_ms},
           {"started_at_ms", value.started_at_ms},
           {"finished_at_ms", value.finished_at_ms},
           {"queue_deadline_ms", value.queue_deadline_ms},
           {"deadline_at_ms", value.deadline_at_ms},
           {"accepted_price_micros_per_hour", value.accepted_price_micros_per_hour},
           {"currency", value.currency},
           {"runtime_ms", value.runtime_ms},
           {"artifacts", value.artifacts},
           {"dev_shell", value.dev_shell},
           {"node_revision", value.node_revision},
           {"grants_closed", value.grants_closed},
           {"cancel_requested", value.cancel_requested},
           {"lease_limit_at_ms", value.lease_limit_at_ms},
           {"lease_changes", value.lease_changes}};
    if (value.error) j["error"] = *value.error;
    else j["error"] = nullptr;
    return j;
}

JobRecord job_from_json(const json& value) {
    JobRecord job;
    value.at("job_id").get_to(job.id);
    value.at("owner_id").get_to(job.owner_id);
    assign_if_present(value, "idempotency_key", job.idempotency_key);
    job.spec = value.at("spec").get<JobSpec>();
    job.status = job_status_from_string(value.at("status").get<std::string>());
    assign_if_present(value, "node_id", job.node_id);
    assign_if_present(value, "gpu_ids", job.gpu_ids);
    if (value.contains("error") && !value.at("error").is_null()) {
        const auto& e = value.at("error");
        job.error = ApiError{e.at("code").get<std::string>(),
                             e.at("message").get<std::string>(),
                             e.value("retryable", false)};
    }
    assign_if_present(value, "created_at_ms", job.created_at_ms);
    assign_if_present(value, "updated_at_ms", job.updated_at_ms);
    assign_if_present(value, "started_at_ms", job.started_at_ms);
    assign_if_present(value, "finished_at_ms", job.finished_at_ms);
    assign_if_present(value, "queue_deadline_ms", job.queue_deadline_ms);
    assign_if_present(value, "deadline_at_ms", job.deadline_at_ms);
    assign_if_present(value, "accepted_price_micros_per_hour",
                      job.accepted_price_micros_per_hour);
    assign_if_present(value, "currency", job.currency);
    assign_if_present(value, "runtime_ms", job.runtime_ms);
    assign_if_present(value, "artifacts", job.artifacts);
    assign_if_present(value, "dev_shell", job.dev_shell);
    assign_if_present(value, "node_revision", job.node_revision);
    assign_if_present(value, "grants_closed", job.grants_closed);
    assign_if_present(value, "cancel_requested", job.cancel_requested);
    assign_if_present(value, "lease_limit_at_ms", job.lease_limit_at_ms);
    assign_if_present(value, "lease_changes", job.lease_changes);
    return job;
}

json to_json(const NodeRecord& value, bool include_secret) {
    json devices = json::array();
    for (const auto& device : value.devices) devices.push_back(device);
    json j{{"node_id", value.id},
           {"name", value.name},
           {"callback_url", value.callback_url},
           {"owner_id", value.owner_id},
           {"devices", devices},
           {"last_heartbeat_ms", value.last_heartbeat_ms},
           {"lease_expires_ms", value.lease_expires_ms},
           {"online", value.lease_expires_ms > 0},
           {"draining", value.draining},
           {"price_micros_per_hour", value.price_micros_per_hour},
           {"currency", value.currency}};
    if (value.dev_shell) j["dev_shell"] = *value.dev_shell;
    else j["dev_shell"] = nullptr;
    if (include_secret) j["node_token"] = value.token;
    return j;
}

NodeRecord node_from_json(const json& value) {
    NodeRecord node;
    value.at("node_id").get_to(node.id);
    value.at("node_token").get_to(node.token);
    value.at("name").get_to(node.name);
    value.at("callback_url").get_to(node.callback_url);
    value.at("owner_id").get_to(node.owner_id);
    node.devices = value.at("devices").get<std::vector<GpuDevice>>();
    assign_if_present(value, "last_heartbeat_ms", node.last_heartbeat_ms);
    assign_if_present(value, "lease_expires_ms", node.lease_expires_ms);
    assign_if_present(value, "draining", node.draining);
    assign_if_present(value, "price_micros_per_hour", node.price_micros_per_hour);
    assign_if_present(value, "currency", node.currency);
    if (value.contains("dev_shell") && value.at("dev_shell").is_object())
        node.dev_shell = value.at("dev_shell").get<DevShellEndpoint>();
    return node;
}

json to_json(const UsageRecord& value) {
    return json{{"job_id", value.job_id},
                {"owner_id", value.owner_id},
                {"node_id", value.node_id},
                {"currency", value.currency},
                {"runtime_ms", value.runtime_ms},
                {"unit_price_micros_per_hour", value.unit_price_micros_per_hour},
                {"estimated_cost_micros", value.estimated_cost_micros},
                {"started_at_ms", value.started_at_ms},
                {"finished_at_ms", value.finished_at_ms},
                {"estimated", value.estimated}};
}

UsageRecord usage_from_json(const json& value) {
    UsageRecord usage;
    value.at("job_id").get_to(usage.job_id);
    value.at("owner_id").get_to(usage.owner_id);
    value.at("node_id").get_to(usage.node_id);
    value.at("currency").get_to(usage.currency);
    value.at("runtime_ms").get_to(usage.runtime_ms);
    value.at("unit_price_micros_per_hour").get_to(usage.unit_price_micros_per_hour);
    value.at("estimated_cost_micros").get_to(usage.estimated_cost_micros);
    value.at("started_at_ms").get_to(usage.started_at_ms);
    value.at("finished_at_ms").get_to(usage.finished_at_ms);
    usage.estimated = value.value("estimated", true);
    return usage;
}

json error_body(const std::string& code, const std::string& message, bool retryable) {
    return json{{"error", json{{"code", code}, {"message", message},
                                 {"retryable", retryable}}}};
}

void validate_job_spec(const JobSpec& spec) {
    require_nonempty(spec.image, "image");
    require_nonempty(spec.script, "script");
    if (spec.image.size() > 256) throw std::invalid_argument("image exceeds 256 bytes");
    if (spec.script.size() > 262144) throw std::invalid_argument("script exceeds 262144 bytes");
    if (std::any_of(spec.image.begin(), spec.image.end(), [](unsigned char c) {
            return std::isspace(c) || std::iscntrl(c);
        })) {
        throw std::invalid_argument("image contains whitespace or control characters");
    }
    if (spec.gpu_count < 1 || spec.gpu_count > 8)
        throw std::invalid_argument("gpu_count must be between 1 and 8");
    if (spec.min_gpu_memory_mb < 0)
        throw std::invalid_argument("min_gpu_memory_mb must not be negative");
    if (!spec.gpu_vendor.empty() && spec.gpu_vendor != "NVIDIA" && spec.gpu_vendor != "AMD")
        throw std::invalid_argument("gpu_vendor must be NVIDIA, AMD, or empty");
    if (spec.gpu_model.size() > 128) throw std::invalid_argument("gpu_model exceeds 128 bytes");
    if (spec.max_runtime_seconds < 1 || spec.max_runtime_seconds > 86400)
        throw std::invalid_argument("max_runtime_seconds must be between 1 and 86400");
    if (spec.queue_timeout_seconds < 1 || spec.queue_timeout_seconds > 86400)
        throw std::invalid_argument("queue_timeout_seconds must be between 1 and 86400");
    if (spec.max_price_micros_per_hour < 0 ||
        spec.max_price_micros_per_hour > MAX_PRICE_MICROS_PER_HOUR)
        throw std::invalid_argument("max_price_micros_per_hour is outside the supported range");
    if (spec.target_node.size() > 64) throw std::invalid_argument("target_node is invalid");
}

}  // namespace bgfm
