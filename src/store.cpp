#include "bgfm/store.hpp"

#include <algorithm>
#include <stdexcept>

#include "bgfm/util.hpp"

namespace bgfm {
namespace {
UsageRecord usage_for_job(const JobRecord& job) {
    UsageRecord usage;
    usage.job_id = job.id;
    usage.owner_id = job.owner_id;
    usage.node_id = job.node_id;
    usage.currency = job.currency.empty() ? "USD" : job.currency;
    usage.runtime_ms = std::max<std::int64_t>(0, job.runtime_ms);
    usage.unit_price_micros_per_hour = job.accepted_price_micros_per_hour;
    usage.estimated_cost_micros = estimated_cost(usage.runtime_ms,
        usage.unit_price_micros_per_hour);
    usage.started_at_ms = job.started_at_ms;
    usage.finished_at_ms = job.finished_at_ms;
    return usage;
}

bool has_usage(const std::vector<UsageRecord>& records, const std::string& job_id) {
    return std::any_of(records.begin(), records.end(), [&](const UsageRecord& usage) {
        return usage.job_id == job_id;
    });
}
}  // namespace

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

bool Store::mutate_job_if(const std::string& id,
                          const std::function<bool(const JobRecord&)>& condition,
                          const std::function<void(JobRecord&)>& mutation) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(jobs_.begin(), jobs_.end(),
        [&](const JobRecord& item) { return item.id == id; });
    if (it == jobs_.end() || !condition(*it)) return false;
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

std::optional<JobSnapshot> Store::job_snapshot(const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto job_it = std::find_if(jobs_.begin(), jobs_.end(),
        [&](const JobRecord& item) { return item.id == id; });
    if (job_it == jobs_.end()) return std::nullopt;
    JobSnapshot snapshot{*job_it, std::nullopt};
    const auto usage_it = std::find_if(usage_.begin(), usage_.end(),
        [&](const UsageRecord& item) { return item.job_id == id; });
    if (usage_it != usage_.end()) snapshot.usage = *usage_it;
    return snapshot;
}

NodeJobMergeResult Store::merge_node_job(const JobRecord& expected,
                                         const JobRecord& remote) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(jobs_.begin(), jobs_.end(),
        [&](const JobRecord& item) { return item.id == expected.id; });
    if (it == jobs_.end()) return {NodeJobMergeStatus::NOT_FOUND, std::nullopt};

    const auto& current = *it;
    if (remote.id != expected.id || remote.owner_id != expected.owner_id ||
        remote.node_id != expected.node_id || remote.dev_shell != expected.dev_shell ||
        current.owner_id != expected.owner_id || current.node_id != expected.node_id ||
        current.dev_shell != expected.dev_shell || json(remote.spec) != json(expected.spec)) {
        return {NodeJobMergeStatus::CONFLICT, current};
    }
    // A local timeout/LOST/cancellation record, and especially its immutable
    // ledger, can never be resurrected by a delayed node HTTP response.
    if (is_terminal(current.status))
        return {NodeJobMergeStatus::UNCHANGED, current};
    if (remote.node_revision < current.node_revision)
        return {NodeJobMergeStatus::STALE, current};

    auto candidate = remote;
    candidate.owner_id = current.owner_id;
    candidate.idempotency_key = current.idempotency_key;
    candidate.spec = current.spec;
    candidate.created_at_ms = current.created_at_ms;
    candidate.queue_deadline_ms = current.queue_deadline_ms;
    candidate.accepted_price_micros_per_hour = current.accepted_price_micros_per_hour;
    candidate.currency = current.currency;
    candidate.cancel_requested = current.cancel_requested;
    if (!is_terminal(candidate.status)) candidate.updated_at_ms = now_ms();

    if (remote.node_revision == current.node_revision) {
        auto comparable = candidate;
        comparable.updated_at_ms = current.updated_at_ms;
        if (to_json(comparable) == to_json(current))
            return {NodeJobMergeStatus::UNCHANGED, current};
        // Equal revisions with different metadata are not ordered. Refusing the
        // response is safer than accepting a same-generation rollback.
        return {NodeJobMergeStatus::STALE, current};
    }

    const auto before_jobs = jobs_;
    const auto before_usage = usage_;
    try {
        *it = candidate;
        if (is_terminal(candidate.status) && candidate.started_at_ms > 0 &&
            !has_usage(usage_, candidate.id)) {
            usage_.push_back(usage_for_job(candidate));
        }
        save_locked();
    } catch (...) {
        jobs_ = before_jobs;
        usage_ = before_usage;
        throw;
    }
    return {NodeJobMergeStatus::APPLIED, candidate};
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

std::size_t Store::reconcile_usage() {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto before = usage_;
    std::size_t added = 0;
    try {
        for (const auto& job : jobs_) {
            if (is_terminal(job.status) && job.started_at_ms > 0 &&
                !has_usage(usage_, job.id)) {
                usage_.push_back(usage_for_job(job));
                ++added;
            }
        }
        if (added > 0) save_locked();
    } catch (...) {
        usage_ = before;
        throw;
    }
    return added;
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
