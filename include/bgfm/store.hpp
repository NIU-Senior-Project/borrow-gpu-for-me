#pragma once

#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "bgfm/types.hpp"

namespace bgfm {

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
    std::optional<JobRecord> job(const std::string& id) const;
    std::optional<JobRecord> job_by_idempotency_key(
        const std::string& owner, const std::string& key) const;
    std::vector<JobRecord> jobs() const;

    bool put_usage_if_absent(const UsageRecord& usage);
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
