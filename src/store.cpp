#include "bgfm/store.hpp"

#include <algorithm>
#include <stdexcept>

#include "bgfm/util.hpp"

namespace bgfm {
// Persistent collections are mutated only under the owning Store mutex.
Store::Store(std::filesystem::path state_directory)
    : Store(std::move(state_directory), true) {}

Store::Store(std::filesystem::path state_directory, bool load_existing)
    : directory_(std::move(state_directory)), snapshot_path_(directory_ / "state.json") {
    secure_create_directories(directory_);
    if (load_existing && fs::exists(snapshot_path_)) load();
    else save_locked();
}

void Store::load() {
    const json root = read_json_file(snapshot_path_);
    if (root.at("schema_version").get<int>() != 1)
        throw std::runtime_error("unsupported manager state schema_version");
    nodes_.clear();
    jobs_.clear();
    usage_.clear();
    for (const auto& item : root.at("nodes")) nodes_.push_back(node_from_json(item));
    for (const auto& item : root.at("jobs")) jobs_.push_back(job_from_json(item));
    for (const auto& item : root.at("usage")) usage_.push_back(usage_from_json(item));
}

void Store::save_locked() const {
    json nodes = json::array();
    json jobs = json::array();
    json usage = json::array();
    for (const auto& item : nodes_) nodes.push_back(to_json(item, true));
    for (const auto& item : jobs_) jobs.push_back(to_json(item));
    for (const auto& item : usage_) usage.push_back(to_json(item));
    atomic_write_file(snapshot_path_, json{{"schema_version", 1}, {"nodes", nodes},
                                           {"jobs", jobs}, {"usage", usage}}.dump());
}

void Store::put_node(const NodeRecord& node) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto before = nodes_;
    auto it = std::find_if(nodes_.begin(), nodes_.end(),
                           [&](const NodeRecord& item) { return item.id == node.id; });
    if (it == nodes_.end()) nodes_.push_back(node);
    else *it = node;
    try { save_locked(); }
    catch (...) { nodes_ = before; throw; }
}

bool Store::mutate_node(const std::string& id,
                        const std::function<void(NodeRecord&)>& mutation) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(nodes_.begin(), nodes_.end(),
                           [&](const NodeRecord& item) { return item.id == id; });
    if (it == nodes_.end()) return false;
    auto before = nodes_;
    try {
        mutation(*it);
        save_locked();
    } catch (...) {
        nodes_ = std::move(before);
        throw;
    }
    return true;
}

std::optional<NodeRecord> Store::node(const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(nodes_.begin(), nodes_.end(),
                           [&](const NodeRecord& item) { return item.id == id; });
    if (it == nodes_.end()) return std::nullopt;
    return *it;
}

std::vector<NodeRecord> Store::nodes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return nodes_;
}

void Store::put_job(const JobRecord& job) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto before = jobs_;
    auto it = std::find_if(jobs_.begin(), jobs_.end(),
                           [&](const JobRecord& item) { return item.id == job.id; });
    if (it == jobs_.end()) jobs_.push_back(job);
    else *it = job;
    try { save_locked(); }
    catch (...) { jobs_ = before; throw; }
}

bool Store::mutate_job(const std::string& id,
                       const std::function<void(JobRecord&)>& mutation) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(jobs_.begin(), jobs_.end(),
                           [&](const JobRecord& item) { return item.id == id; });
    if (it == jobs_.end()) return false;
    auto before = jobs_;
    try {
        mutation(*it);
        save_locked();
    } catch (...) {
        jobs_ = std::move(before);
        throw;
    }
    return true;
}

std::optional<JobRecord> Store::job(const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(jobs_.begin(), jobs_.end(),
                           [&](const JobRecord& item) { return item.id == id; });
    if (it == jobs_.end()) return std::nullopt;
    return *it;
}

std::optional<JobRecord> Store::job_by_idempotency_key(
    const std::string& owner, const std::string& key) const {
    if (key.empty()) return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(jobs_.begin(), jobs_.end(), [&](const JobRecord& item) {
        return item.owner_id == owner && item.idempotency_key == key;
    });
    if (it == jobs_.end()) return std::nullopt;
    return *it;
}

std::vector<JobRecord> Store::jobs() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return jobs_;
}

bool Store::put_usage_if_absent(const UsageRecord& usage_record) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(usage_.begin(), usage_.end(), [&](const UsageRecord& item) {
        return item.job_id == usage_record.job_id;
    });
    if (it != usage_.end()) return false;
    usage_.push_back(usage_record);
    try { save_locked(); }
    catch (...) { usage_.pop_back(); throw; }
    return true;
}

std::optional<UsageRecord> Store::usage(const std::string& job_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(usage_.begin(), usage_.end(), [&](const UsageRecord& item) {
        return item.job_id == job_id;
    });
    if (it == usage_.end()) return std::nullopt;
    return *it;
}

std::vector<UsageRecord> Store::usage_records() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return usage_;
}

void Store::prune_terminal(std::int64_t older_than_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto before_jobs = jobs_;
    const auto before_usage = usage_;
    const auto old_jobs = jobs_.size();
    jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [&](const JobRecord& job) {
        return is_terminal(job.status) && job.finished_at_ms > 0 &&
               job.finished_at_ms < older_than_ms;
    }), jobs_.end());
    if (jobs_.size() == old_jobs) return;
    const auto cutoff = older_than_ms;
    usage_.erase(std::remove_if(usage_.begin(), usage_.end(), [&](const UsageRecord& item) {
        return item.finished_at_ms < cutoff;
    }), usage_.end());
    try { save_locked(); }
    catch (...) {
        jobs_ = before_jobs;
        usage_ = before_usage;
        throw;
    }
}

}  // namespace bgfm
