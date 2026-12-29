#pragma once

#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "bgfm/types.hpp"

namespace bgfm {

struct JobSnapshot {
    JobRecord job;
    std::optional<UsageRecord> usage;
};

enum class NodeJobMergeStatus {
    APPLIED,
    UNCHANGED,
    STALE,
    CONFLICT,
    NOT_FOUND,
};

struct NodeJobMergeResult {
    NodeJobMergeStatus status = NodeJobMergeStatus::NOT_FOUND;
    std::optional<JobRecord> job;
};

class Store {
public:
    explicit Store(std::filesystem::path state_directory);
    explicit Store(std::filesystem::path state_directory, bool load_existing);

    void put_node(const NodeRecord& node);
    bool mutate_node(const std::string& id,
                     const std::function<void(NodeRecord&)>& mutation);
    std::optional<NodeRecord> node(const std::string& id) const;
    std::vector<NodeRecord> nodes() const;

    void put_job(const JobRecord& job);
    bool mutate_job(const std::string& id,
                    const std::function<void(JobRecord&)>& mutation);
    // Atomically verify a local precondition before transitioning a job. A
    // false precondition performs no write and cannot overwrite a newer state.
    bool mutate_job_if(const std::string& id,
                       const std::function<bool(const JobRecord&)>& condition,
                       const std::function<void(JobRecord&)>& mutation);
    std::optional<JobRecord> job(const std::string& id) const;
    std::optional<JobSnapshot> job_snapshot(const std::string& id) const;
    // Merge a node response using its revision while holding one Store lock.
    // Terminal manager state is immutable and manager-owned fields are kept.
    NodeJobMergeResult merge_node_job(const JobRecord& expected,
                                      const JobRecord& remote);
    std::optional<JobRecord> job_by_idempotency_key(
        const std::string& owner, const std::string& key) const;
    std::vector<JobRecord> jobs() const;

    bool put_usage_if_absent(const UsageRecord& usage);
    // Idempotently repair terminal jobs whose ledger commit was interrupted.
    std::size_t reconcile_usage();
    std::optional<UsageRecord> usage(const std::string& job_id) const;
    std::vector<UsageRecord> usage_records() const;

    void prune_terminal(std::int64_t older_than_ms);

private:
    void load();
    void save_locked() const;

    std::filesystem::path directory_;
    std::filesystem::path snapshot_path_;
    mutable std::mutex mutex_;
    std::vector<NodeRecord> nodes_;
    std::vector<JobRecord> jobs_;
    std::vector<UsageRecord> usage_;
};

}  // namespace bgfm
