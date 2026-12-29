#include "bgfm/node.hpp"

#include "bgfm/dev_shell.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <fstream>
#include <regex>
#include <stdexcept>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace bgfm {
namespace {
template <typename T>
void config_value(const json& value, const char* key, T& output) {
    if (value.contains(key)) value.at(key).get_to(output);
}

bool safe_identifier(const std::string& value) {
    static const std::regex pattern("^(job|node)_[a-f0-9]{32}$");
    return std::regex_match(value, pattern);
}
}  // namespace

NodeConfig node_config_from_json(const json& value) {
    NodeConfig config;
    config_value(value, "manager_url", config.manager_url);
    config_value(value, "bind_host", config.bind_host);
    config_value(value, "bind_port", config.bind_port);
    config_value(value, "callback_url", config.callback_url);
    config_value(value, "state_directory", config.state_directory);
    config_value(value, "node_name", config.node_name);
    config_value(value, "owner_id", config.owner_id);
    config_value(value, "join_token", config.join_token);
    config_value(value, "devices", config.devices);
    config_value(value, "max_log_bytes", config.max_log_bytes);
    config_value(value, "max_artifact_files", config.max_artifact_files);
    config_value(value, "max_artifact_file_bytes", config.max_artifact_file_bytes);
    config_value(value, "max_artifact_total_bytes", config.max_artifact_total_bytes);
    config_value(value, "retention_seconds", config.retention_seconds);
    config_value(value, "initial_price_micros_per_hour", config.initial_price_micros_per_hour);
    config_value(value, "currency", config.currency);
    config_value(value, "allow_insecure_remote_http", config.allow_insecure_remote_http);
    if (value.contains("runner")) {
        const auto& runner = value.at("runner");
        config_value(runner, "backend", config.runner.backend);
        config_value(runner, "podman_binary", config.runner.podman_binary);
        config_value(runner, "runtime", config.runner.runtime);
        config_value(runner, "require_rootless", config.runner.require_rootless);
        config_value(runner, "require_isolated_runtime", config.runner.require_isolated_runtime);
        config_value(runner, "require_image_digest", config.runner.require_image_digest);
        config_value(runner, "allowed_image_prefixes", config.runner.allowed_image_prefixes);
        config_value(runner, "fake_delay_ms", config.runner.fake_delay_ms);
        config_value(runner, "cpu_limit", config.runner.cpu_limit);
        config_value(runner, "memory_limit", config.runner.memory_limit);
        config_value(runner, "pids_limit", config.runner.pids_limit);
        config_value(runner, "tmpfs_limit", config.runner.tmpfs_limit);
    }
    if (value.contains("dev_shell")) {
        const auto& shell = value.at("dev_shell");
        config_value(shell, "enabled", config.dev_shell.enabled);
        config_value(shell, "ssh_host", config.dev_shell.ssh_host);
        config_value(shell, "ssh_port", config.dev_shell.ssh_port);
        config_value(shell, "ssh_user", config.dev_shell.ssh_user);
        config_value(shell, "ssh_host_public_key", config.dev_shell.ssh_host_public_key);
        config_value(shell, "authorized_keys_file", config.dev_shell.authorized_keys_file);
        config_value(shell, "agent_binary", config.dev_shell.agent_binary);
        config_value(shell, "config_path", config.dev_shell.config_path);
        config_value(shell, "shell_path", config.dev_shell.shell_path);
        config_value(shell, "max_session_seconds", config.dev_shell.max_session_seconds);
        config_value(shell, "grant_seconds", config.dev_shell.grant_seconds);
    }
    return config;
}

SupervisorError::SupervisorError(std::string error_code, const std::string& message,
                                 bool is_retryable)
    : std::runtime_error(message), code(std::move(error_code)), retryable(is_retryable) {}

NodeSupervisor::NodeSupervisor(std::filesystem::path state_directory,
                               std::vector<GpuDevice> devices,
                               std::unique_ptr<IRunner> runner,
                               NodeConfig limits)
    : state_directory_(std::move(state_directory)),
      jobs_directory_(state_directory_ / "jobs"), devices_(std::move(devices)),
      runner_(std::move(runner)), limits_(std::move(limits)) {
    validate_dev_shell_config(limits_);
    if (devices_.empty()) throw std::invalid_argument("node has no discovered or configured GPU devices");
    std::set<std::string> ids;
    for (const auto& device : devices_) {
        if (device.id.empty() || device.id.size() > 128 ||
            (device.vendor != "NVIDIA" && device.vendor != "AMD") ||
            device.memory_mb < 0 || !ids.insert(device.id).second)
            throw std::invalid_argument("invalid or duplicate configured GPU device");
    }
    secure_create_directories(state_directory_);
    secure_create_directories(jobs_directory_);
    recover();
}

NodeSupervisor::~NodeSupervisor() {
    stop();
}

bool NodeSupervisor::preflight(std::string& error) {
    if (limits_.runner.backend == "podman") {
        for (const auto& device : devices_) {
            if (device.vendor == "AMD" && device.render_node.empty()) {
                error = "AMD device " + device.id + " lacks render_node";
                return false;
            }
        }
    }
    return runner_->preflight(error);
}

fs::path NodeSupervisor::job_directory(const std::string& id) const {
    if (!safe_identifier(id)) throw SupervisorError("INVALID_JOB_ID", "invalid job identifier");
    return jobs_directory_ / id;
}

void NodeSupervisor::persist(const Entry& entry) const {
    atomic_write_file(job_directory(entry.job.id) / "metadata.json",
                      to_json(entry.job).dump());
}

void NodeSupervisor::recover() {
    std::error_code error;
    for (fs::directory_iterator it(jobs_directory_, fs::directory_options::skip_permission_denied, error), end;
         it != end; it.increment(error)) {
        if (error) throw std::runtime_error("cannot enumerate node jobs: " + error.message());
        if (!it->is_directory() || !safe_identifier(it->path().filename().string())) continue;
        const auto metadata = it->path() / "metadata.json";
        if (!fs::exists(metadata)) continue;
        auto job = job_from_json(read_json_file(metadata));
        if (job.id != it->path().filename().string())
            throw std::runtime_error("job metadata ID does not match its directory");
        const auto recover_job = [&] {
            const bool unfinished = !is_terminal(job.status);
            // A NODE_RESTARTED record may already be terminal because the
            // authorization barrier was persisted before an interrupted
            // cleanup. Retry its artifact recovery on every later restart.
            const bool recover_artifacts = unfinished ||
                (job.status == JobStatus::FAILED && job.error &&
                 job.error->code == "NODE_RESTARTED");
            bool changed = false;
            if (unfinished) {
                const auto finished = now_ms();
                job.status = JobStatus::FAILED;
                job.error = ApiError{"NODE_RESTARTED", "agent restarted while job was unfinished", true};
                job.finished_at_ms = finished;
                job.updated_at_ms = finished;
                job.grants_closed = job.dev_shell || job.grants_closed;
                ++job.node_revision;
                changed = true;
                if (job.started_at_ms > 0) job.runtime_ms = finished - job.started_at_ms;
            } else if (job.dev_shell && !job.grants_closed) {
                job.grants_closed = true;
                ++job.node_revision;
                changed = true;
            }
            // Deny forced entry before any fallible container cleanup. If
            // runner stop throws, an independently invoked forced command still
            // observes durable terminal metadata and no authorized key.
            if (changed) atomic_write_file(metadata, to_json(job).dump());
            if (job.dev_shell) revoke_dev_shell_grants(limits_, job.id);
            runner_->stop(job);
            if (recover_artifacts) {
                std::string recovery_warning;
                job.artifacts = collect_artifacts(it->path() / "sandbox" / "artifacts",
                    limits_.max_artifact_files, limits_.max_artifact_file_bytes,
                    limits_.max_artifact_total_bytes, recovery_warning);
                atomic_write_file(metadata, to_json(job).dump());
            }
        };
        if (job.dev_shell) with_dev_shell_authorization(limits_, job.id, recover_job);
        else recover_job();
        auto entry = std::make_shared<Entry>();
        entry->job = std::move(job);
        const auto log_path = it->path() / "output.log";
        entry->log_size = fs::exists(log_path) ? fs::file_size(log_path) : 0;
        entries_[entry->job.id] = std::move(entry);
    }
    revoke_dev_shell_grants(limits_);
}

JobRecord NodeSupervisor::submit(JobRecord job) {
    if (!safe_identifier(job.id) || job.owner_id.empty() || job.owner_id.size() > 128)
        throw SupervisorError("INVALID_JOB", "job identity is invalid");
    try {
        validate_job_spec(job.spec);
        validate_image_policy(limits_.runner, job.spec.image);
        if (job.dev_shell && (!limits_.dev_shell.enabled ||
            job.spec.max_runtime_seconds > limits_.dev_shell.max_session_seconds))
            throw std::invalid_argument("dev shell is disabled or exceeds max_session_seconds");
    } catch (const std::invalid_argument& error) {
        throw SupervisorError("IMAGE_OR_JOB_POLICY_VIOLATION", error.what());
    }
    {
        std::lock_guard<std::mutex> lock(entries_mutex_);
        const auto existing = entries_.find(job.id);
        if (existing != entries_.end()) {
            if (json(existing->second->job.spec) != json(job.spec) ||
                existing->second->job.owner_id != job.owner_id ||
                existing->second->job.dev_shell != job.dev_shell)
                throw SupervisorError("JOB_ID_CONFLICT", "job ID was reused with a different owner or specification");
            return existing->second->job;
        }
    }

    std::unique_lock<std::mutex> worker_lock(workers_mutex_);
    if (stopping_) throw SupervisorError("AGENT_STOPPING", "node agent is stopping", true);
    worker_lock.unlock();

    std::vector<GpuDevice> selected;
    {
        std::lock_guard<std::mutex> lock(allocation_mutex_);
        for (const auto& device : devices_) {
            if (allocated_devices_.count(device.id) ||
                device.memory_mb < job.spec.min_gpu_memory_mb ||
                (!job.spec.gpu_vendor.empty() && device.vendor != job.spec.gpu_vendor) ||
                (!job.spec.gpu_model.empty() && device.model != job.spec.gpu_model)) continue;
            selected.push_back(device);
            if (static_cast<int>(selected.size()) == job.spec.gpu_count) break;
        }
        if (static_cast<int>(selected.size()) != job.spec.gpu_count)
            throw SupervisorError("GPU_UNAVAILABLE", "requested GPU allocation is unavailable", true);
        for (const auto& device : selected) allocated_devices_.insert(device.id);
    }
    struct AllocationGuard {
        std::mutex& mutex;
        std::set<std::string>& allocated;
        std::vector<GpuDevice> devices;
        bool active = true;
        ~AllocationGuard() {
            if (!active) return;
            std::lock_guard<std::mutex> lock(mutex);
            for (const auto& device : devices) allocated.erase(device.id);
        }
    } guard{allocation_mutex_, allocated_devices_, selected};

    auto entry = std::make_shared<Entry>();
    const auto time = now_ms();
    job.status = JobStatus::QUEUED;
    job.updated_at_ms = time;
    job.started_at_ms = 0;
    job.finished_at_ms = 0;
    job.runtime_ms = 0;
    job.node_revision = 1;
    job.grants_closed = false;
    job.cancel_requested = false;
    job.lease_limit_at_ms = 0;
    job.lease_changes.clear();
    job.error.reset();
    job.artifacts.clear();
    job.gpu_ids.clear();
    for (const auto& device : selected) job.gpu_ids.push_back(device.id);
    entry->job = std::move(job);
    const auto directory = job_directory(entry->job.id);
    try {
        secure_create_directories(directory);
        secure_create_directories(directory / "sandbox");
        secure_create_directories(directory / "sandbox" / "artifacts");
        write_private_file(directory / "sandbox" / "job.sh", entry->job.spec.script, 0600);
        persist(*entry);
        std::lock_guard<std::mutex> lock(entries_mutex_);
        entries_[entry->job.id] = entry;
    } catch (...) {
        std::error_code ignored;
        fs::remove_all(directory, ignored);
        throw;
    }

    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        ++active_workers_;
    }
    try {
        std::thread([this, entry, selected]() mutable {
        AllocationGuard worker_guard{allocation_mutex_, allocated_devices_, selected};
        try {
            run_job(entry, selected);
        } catch (const std::exception& error) {
            try {
                finish(*entry, JobStatus::FAILED,
                       ApiError{"SUPERVISOR_FAILURE", error.what(), true});
            } catch (...) {
                // finish updates memory before persistence; never escape a detached worker.
            }
        } catch (...) {
            try {
                finish(*entry, JobStatus::FAILED,
                       ApiError{"SUPERVISOR_FAILURE", "unknown supervisor failure", true});
            } catch (...) {
            }
        }
        {
            std::lock_guard<std::mutex> lock(workers_mutex_);
            --active_workers_;
        }
        workers_cv_.notify_one();
        }).detach();
        guard.active = false;
    } catch (...) {
        {
            std::lock_guard<std::mutex> lock(workers_mutex_);
            --active_workers_;
        }
        finish(*entry, JobStatus::FAILED,
               ApiError{"WORKER_START_FAILED", "could not start job supervisor thread", true});
        throw;
    }
    std::lock_guard<std::mutex> lock(entries_mutex_);
    return entry->job;
}

void NodeSupervisor::run_job(std::shared_ptr<Entry> entry, std::vector<GpuDevice> allocated) {
    if (entry->cancel_requested.load()) {
        finish(*entry, JobStatus::CANCELED);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(entries_mutex_);
        entry->job.status = JobStatus::RUNNING;
        ++entry->job.node_revision;
        entry->job.started_at_ms = now_ms();
        entry->job.updated_at_ms = entry->job.started_at_ms;
        entry->job.deadline_at_ms = entry->job.started_at_ms +
            static_cast<std::int64_t>(entry->job.spec.max_runtime_seconds) * 1000;
        if (entry->job.dev_shell) {
            entry->job.lease_limit_at_ms = entry->job.started_at_ms +
                static_cast<std::int64_t>(limits_.dev_shell.max_session_seconds) * 1000;
            entry->job.lease_changes.push_back({"container_started", entry->job.started_at_ms, 0,
                                                entry->job.deadline_at_ms});
        }
        persist(*entry);
    }
    const auto result = runner_->run(entry->job, job_directory(entry->job.id), allocated,
                                     entry->cancel_requested,
                                     [this, entry](const std::string& data) {
                                         append_log(*entry, data);
                                     },
                                     [this, entry]() {
                                         std::lock_guard<std::mutex> lock(entries_mutex_);
                                         return entry->job.deadline_at_ms;
                                     });
    std::string artifact_warning;
    auto artifacts = collect_artifacts(job_directory(entry->job.id) / "sandbox" / "artifacts",
        limits_.max_artifact_files, limits_.max_artifact_file_bytes,
        limits_.max_artifact_total_bytes, artifact_warning);
    if (!artifact_warning.empty()) append_log(*entry, "[artifact policy] " + artifact_warning + "\n");
    {
        std::lock_guard<std::mutex> lock(entries_mutex_);
        entry->job.runtime_ms = result.runtime_ms;
        entry->job.artifacts = std::move(artifacts);
    }
    if (result.canceled || entry->cancel_requested.load()) finish(*entry, JobStatus::CANCELED);
    else if (result.timed_out) {
        finish(*entry, JobStatus::TIMED_OUT,
               ApiError{"EXECUTION_TIMEOUT", "maximum execution time exceeded", false});
    } else if (result.exit_code != 0) {
        finish(*entry, JobStatus::FAILED,
               ApiError{"WORKLOAD_FAILED", result.failure.empty() ? "workload failed" : result.failure, false});
    } else {
        finish(*entry, JobStatus::SUCCEEDED);
    }
}

void NodeSupervisor::finish(Entry& entry, JobStatus status,
                            std::optional<ApiError> error) {
    const auto finalize = [&] {
        {
            std::lock_guard<std::mutex> lock(entries_mutex_);
            if (is_terminal(entry.job.status)) return;
            entry.job.status = status;
            entry.job.error = std::move(error);
            entry.job.updated_at_ms = now_ms();
            entry.job.finished_at_ms = entry.job.updated_at_ms;
            entry.job.grants_closed = entry.job.dev_shell || entry.job.grants_closed;
            ++entry.job.node_revision;
            if (entry.job.started_at_ms > 0 && entry.job.runtime_ms == 0)
                entry.job.runtime_ms = entry.job.finished_at_ms - entry.job.started_at_ms;
            persist(entry);
        }
        if (entry.job.dev_shell) {
            try { revoke_dev_shell_grants(limits_, entry.job.id); } catch (...) {
                // Persisted terminal/grants_closed metadata still fails closed.
            }
        }
    };
    if (entry.job.dev_shell)
        with_dev_shell_authorization(limits_, entry.job.id, finalize);
    else
        finalize();
}

void NodeSupervisor::append_log(Entry& entry, const std::string& data) {
    std::lock_guard<std::mutex> lock(entry.log_mutex);
    if (entry.log_size >= limits_.max_log_bytes) {
        if (!entry.truncation_recorded) {
            entry.truncation_recorded = true;
            const std::string marker = "\n[log truncated: configured byte limit reached]\n";
            const int fd = open((job_directory(entry.job.id) / "output.log").c_str(),
                                O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd >= 0) {
                const auto ignored = write(fd, marker.data(), marker.size());
                (void)ignored;
                close(fd);
            }
        }
        return;
    }
    const auto amount = std::min(data.size(), limits_.max_log_bytes - entry.log_size);
    const int fd = open((job_directory(entry.job.id) / "output.log").c_str(),
                        O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) throw std::runtime_error("cannot append private job log");
    std::size_t offset = 0;
    while (offset < amount) {
        const auto count = write(fd, data.data() + offset, amount - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            close(fd);
            throw std::runtime_error("cannot write private job log");
        }
        offset += static_cast<std::size_t>(count);
    }
    close(fd);
    entry.log_size += amount;
}

std::optional<JobRecord> NodeSupervisor::get(const std::string& id) const {
    std::lock_guard<std::mutex> lock(entries_mutex_);
    const auto it = entries_.find(id);
    if (it == entries_.end()) return std::nullopt;
    return it->second->job;
}

std::vector<JobRecord> NodeSupervisor::jobs() const {
    std::lock_guard<std::mutex> lock(entries_mutex_);
    std::vector<JobRecord> result;
    for (const auto& [id, entry] : entries_) {
        (void)id;
        result.push_back(entry->job);
    }
    return result;
}

JobRecord NodeSupervisor::cancel(const std::string& id) {
    auto found = get(id);
    if (!found) throw SupervisorError("JOB_NOT_FOUND", "job does not exist on node");
    std::shared_ptr<Entry> entry;
    const bool dev_shell = found->dev_shell;
    const auto cancel_job = [&] {
        {
            std::lock_guard<std::mutex> lock(entries_mutex_);
            const auto it = entries_.find(id);
            if (it == entries_.end()) throw SupervisorError("JOB_NOT_FOUND", "job does not exist on node");
            entry = it->second;
            entry->cancel_requested.store(true);
            if (!is_terminal(entry->job.status) || (dev_shell && !entry->job.grants_closed)) {
                // This durable denial is committed before stop/revoke. Grant issue
                // and forced entry cannot pass once this lock-protected write lands.
                if (dev_shell) entry->job.grants_closed = true;
                ++entry->job.node_revision;
                persist(*entry);
            }
        }
        if (!is_terminal(found->status)) runner_->stop(entry->job);
        if (dev_shell) {
            try { revoke_dev_shell_grants(limits_, id); } catch (...) {}
        }
    };
    if (dev_shell) with_dev_shell_authorization(limits_, id, cancel_job);
    else cancel_job();
    const auto current = get(id);
    if (!current) throw SupervisorError("JOB_NOT_FOUND", "job does not exist on node");
    return *current;
}

JobRecord NodeSupervisor::update_dev_lease(const std::string& id, int seconds) {
    if (seconds < 1 || seconds > limits_.dev_shell.max_session_seconds)
        throw SupervisorError("INVALID_DEV_LEASE", "seconds must be within the node authorization limit");
    if (!get(id)) throw SupervisorError("JOB_NOT_FOUND", "job does not exist on node");
    JobRecord updated;
    with_dev_shell_authorization(limits_, id, [&] {
        std::lock_guard<std::mutex> lock(entries_mutex_);
        const auto it = entries_.find(id);
        if (it == entries_.end()) throw SupervisorError("JOB_NOT_FOUND", "job does not exist on node");
        auto& job = it->second->job;
        if (!job.dev_shell)
            throw SupervisorError("NOT_A_DEV_SHELL", "lease control is restricted to dedicated dev shells");
        if (job.status != JobStatus::RUNNING || job.grants_closed)
            throw SupervisorError("DEV_SHELL_NOT_RUNNING", "only a RUNNING dev shell accepting authorization can change its lease");
        const auto time = now_ms();
        if (time >= job.deadline_at_ms || job.lease_limit_at_ms <= 0)
            throw SupervisorError("DEV_LEASE_EXPIRED", "the current authorization has expired");
        const auto requested = time + static_cast<std::int64_t>(seconds) * 1000;
        if (requested > job.lease_limit_at_ms)
            throw SupervisorError("DEV_LEASE_LIMIT", "requested lease exceeds the node's absolute session limit");
        if (job.lease_changes.size() >= 64)
            job.lease_changes.erase(job.lease_changes.begin());
        job.lease_changes.push_back({"client_lease_update", time, job.deadline_at_ms, requested});
        job.deadline_at_ms = requested;
        job.updated_at_ms = time;
        ++job.node_revision;
        persist(*it->second);
        updated = job;
    });
    return updated;
}

DevShellGrant NodeSupervisor::create_dev_shell_grant(const std::string& id,
                                                     const std::string& public_key) {
    const auto job = get(id);
    if (!job) throw SupervisorError("JOB_NOT_FOUND", "job does not exist on node");
    if (!job->dev_shell)
        throw SupervisorError("NOT_A_DEV_SHELL", "shell grants are restricted to dedicated dev shells");
    try {
        return issue_dev_shell_grant(limits_, *job, public_key);
    } catch (const std::invalid_argument& error) {
        throw SupervisorError("INVALID_SSH_PUBLIC_KEY", error.what());
    }
}

LogChunk NodeSupervisor::logs(const std::string& id, std::uint64_t cursor,
                              std::uint64_t maximum) const {
    std::shared_ptr<Entry> entry;
    {
        std::lock_guard<std::mutex> lock(entries_mutex_);
        const auto it = entries_.find(id);
        if (it == entries_.end()) throw SupervisorError("JOB_NOT_FOUND", "job does not exist on node");
        entry = it->second;
    }
    const auto path = job_directory(id) / "output.log";
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const std::uint64_t size = input ? static_cast<std::uint64_t>(input.tellg()) : 0;
    if (cursor > size) throw SupervisorError("LOG_CURSOR_OUT_OF_RANGE", "log cursor is beyond current output");
    LogChunk chunk;
    chunk.cursor = cursor;
    chunk.next_cursor = cursor;
    {
        std::lock_guard<std::mutex> lock(entries_mutex_);
        chunk.terminal = is_terminal(entry->job.status);
    }
    if (input && maximum > 0) {
        input.seekg(static_cast<std::streamoff>(cursor));
        std::string data(static_cast<std::size_t>(std::min(maximum, size - cursor)), '\0');
        input.read(data.data(), static_cast<std::streamsize>(data.size()));
        data.resize(static_cast<std::size_t>(input.gcount()));
        chunk.data = std::move(data);
        chunk.next_cursor += chunk.data.size();
    }
    return chunk;
}

std::optional<std::filesystem::path> NodeSupervisor::artifact(
    const std::string& id, const std::string& name) const {
    const auto job = get(id);
    if (!job) throw SupervisorError("JOB_NOT_FOUND", "job does not exist on node");
    const auto it = std::find_if(job->artifacts.begin(), job->artifacts.end(),
        [&](const Artifact& item) { return item.name == name; });
    if (it == job->artifacts.end()) return std::nullopt;
    const auto path = job_directory(id) / "sandbox" / "artifacts" / it->name;
    std::error_code error;
    if (!fs::is_regular_file(path, error) || fs::is_symlink(path, error)) return std::nullopt;
    if (fs::file_size(path, error) != it->size || sha256_file(path) != it->sha256)
        throw SupervisorError("ARTIFACT_INTEGRITY_ERROR", "artifact no longer matches recorded hash");
    return path;
}

void NodeSupervisor::prune(std::int64_t older_than_ms) {
    std::vector<fs::path> remove;
    for (const auto& candidate : jobs()) {
        if (!is_terminal(candidate.status) || candidate.finished_at_ms <= 0 ||
            candidate.finished_at_ms >= older_than_ms) continue;
        const auto prune_one = [&] {
            std::lock_guard<std::mutex> lock(entries_mutex_);
            const auto it = entries_.find(candidate.id);
            if (it == entries_.end() || !is_terminal(it->second->job.status) ||
                it->second->job.finished_at_ms != candidate.finished_at_ms) return;
            // Revoke before metadata and the per-job lock disappear.
            if (candidate.dev_shell) revoke_dev_shell_grants(limits_, candidate.id);
            remove.push_back(job_directory(it->first));
            entries_.erase(it);
        };
        if (candidate.dev_shell)
            with_dev_shell_authorization(limits_, candidate.id, prune_one);
        else
            prune_one();
    }
    std::error_code ignored;
    for (const auto& path : remove) fs::remove_all(path, ignored);
}

void NodeSupervisor::stop() {
    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        if (stopping_ && active_workers_ == 0) return;
        stopping_ = true;
    }
    std::vector<std::string> unfinished;
    {
        std::lock_guard<std::mutex> lock(entries_mutex_);
        for (const auto& [id, entry] : entries_) {
            if (!is_terminal(entry->job.status)) {
                // Set the worker-visible fallback before a per-job lock or disk
                // failure can make the richer cancellation path throw.
                entry->cancel_requested.store(true);
                unfinished.push_back(id);
            }
        }
    }
    for (const auto& id : unfinished) {
        try { cancel(id); } catch (...) {
            // Still request container/runner termination even when the durable
            // authorization lock cannot be acquired. Worker finish remains the
            // final state reconciliation path.
            try {
                const auto current = get(id);
                if (current && !is_terminal(current->status)) runner_->stop(*current);
            } catch (...) {}
        }
    }
    std::unique_lock<std::mutex> lock(workers_mutex_);
    workers_cv_.wait(lock, [this] { return active_workers_ == 0; });
}

NodeService::NodeService(NodeConfig config)
    : config_(std::move(config)),
      supervisor_(config_.state_directory,
                  config_.devices.empty() ? detect_gpus() : config_.devices,
                  make_runner(config_.runner), config_) {}

NodeService::~NodeService() {
    stop();
}

bool NodeService::authorized(const httplib::Request& request) const {
    std::lock_guard<std::mutex> lock(identity_mutex_);
    return !node_token_.empty() && secure_equals(
        bearer_token(request.get_header_value("Authorization")), node_token_);
}

std::string NodeService::node_id() const {
    std::lock_guard<std::mutex> lock(identity_mutex_);
    return node_id_;
}

bool NodeService::register_node() {
    fs::path identity_path = fs::path(config_.state_directory) / "identity.json";
    std::string requested_id;
    std::string credential = config_.join_token;
    if (fs::exists(identity_path)) {
        const auto identity = read_json_file(identity_path);
        requested_id = identity.at("node_id").get<std::string>();
        credential = identity.at("node_token").get<std::string>();
        if (!safe_identifier(requested_id) || credential.empty())
            throw std::runtime_error("invalid persisted node identity");
    }
    if (credential.empty()) throw std::invalid_argument("join_token is required for initial registration");
    json body{{"name", config_.node_name}, {"callback_url", callback_url_},
              {"owner_id", config_.owner_id}, {"devices", supervisor_.devices()},
              {"price_micros_per_hour", config_.initial_price_micros_per_hour},
              {"currency", config_.currency}};
    if (config_.dev_shell.enabled) {
        body["dev_shell"] = DevShellEndpoint{config_.dev_shell.ssh_host,
            config_.dev_shell.ssh_port, config_.dev_shell.ssh_user,
            config_.dev_shell.ssh_host_public_key, config_.dev_shell.max_session_seconds};
    }
    if (!requested_id.empty()) body["node_id"] = requested_id;
    const auto response = ApiClient(config_.manager_url, credential).post(
        "/v1/nodes/register", body);
    if (!response.network_ok) throw std::runtime_error("manager registration network failure: " + response.body);
    if (response.status != 200)
        throw std::runtime_error("manager registration rejected: HTTP " + std::to_string(response.status) + " " + response.body);
    json result;
    try {
        result = response.json();
    } catch (const std::exception& error) {
        throw std::runtime_error(std::string("manager returned malformed registration JSON: ") + error.what());
    }
    std::lock_guard<std::mutex> lock(identity_mutex_);
    node_id_ = result.at("node_id").get<std::string>();
    node_token_ = result.at("node_token").get<std::string>();
    lease_ms_ = result.at("heartbeat_lease_ms").get<std::int64_t>();
    if (!safe_identifier(node_id_) || node_token_.empty() || lease_ms_ < 300)
        throw std::runtime_error("manager returned invalid node credentials");
    atomic_write_file(identity_path,
        json{{"node_id", node_id_}, {"node_token", node_token_}}.dump());
    return true;
}

void NodeService::install_routes() {
    server_.Get("/healthz", [this](const httplib::Request&, httplib::Response& response) {
        send_json(response, 200, json{{"status", "ok"}, {"registered", ready_.load()}});
    });
    server_.Post("/v1/internal/jobs", [this](const httplib::Request& request, httplib::Response& response) {
        if (!authorized(request)) return send_error(response, 401, "UNAUTHORIZED", "valid node bearer token required");
        if (!ready_.load()) return send_error(response, 503, "NODE_NOT_READY", "node registration lease is not ready", true);
        try {
            auto job = job_from_json(json::parse(request.body));
            job.node_id = node_id();
            const auto accepted = supervisor_.submit(std::move(job));
            send_json(response, is_terminal(accepted.status) ? 200 : 202, to_json(accepted));
        } catch (const SupervisorError& error) {
            send_error(response, error.code == "GPU_UNAVAILABLE" ? 409 : 400, error.code, error.what(), error.retryable);
        } catch (const json::exception& error) {
            send_error(response, 400, "INVALID_JSON", error.what());
        } catch (const std::exception& error) {
            send_error(response, 500, "NODE_INTERNAL_ERROR", error.what());
        }
    });
    server_.Get(R"(/v1/internal/jobs/([^/]+))", [this](const httplib::Request& request, httplib::Response& response) {
        if (!authorized(request)) return send_error(response, 401, "UNAUTHORIZED", "valid node bearer token required");
        try {
            const auto job = supervisor_.get(request.matches[1]);
            if (!job) return send_error(response, 404, "JOB_NOT_FOUND", "job does not exist on node");
            send_json(response, 200, to_json(*job));
        } catch (const std::exception& error) {
            send_error(response, 400, "INVALID_JOB_ID", error.what());
        }
    });
    server_.Post(R"(/v1/internal/jobs/([^/]+)/dev-shell/grants)", [this](const httplib::Request& request, httplib::Response& response) {
        if (!authorized(request)) return send_error(response, 401, "UNAUTHORIZED", "valid node bearer token required");
        try {
            const auto body = json::parse(request.body);
            const auto grant = supervisor_.create_dev_shell_grant(
                request.matches[1], body.at("public_key").get<std::string>());
            send_json(response, 201, json(grant));
        } catch (const SupervisorError& error) {
            const int status = error.code == "JOB_NOT_FOUND" ? 404 :
                ((error.code == "DEV_SHELL_NOT_RUNNING" || error.code == "NOT_A_DEV_SHELL" ||
                  error.code == "DEV_SHELL_STATE_CHANGED") ? 409 : 400);
            send_error(response, status, error.code, error.what(), error.retryable);
        } catch (const json::exception& error) {
            send_error(response, 400, "INVALID_JSON", error.what());
        } catch (const std::exception& error) {
            send_error(response, 500, "SSH_GRANT_STORAGE", error.what());
        }
    });
    server_.Patch(R"(/v1/internal/jobs/([^/]+)/dev-shell/lease)", [this](const httplib::Request& request, httplib::Response& response) {
        if (!authorized(request)) return send_error(response, 401, "UNAUTHORIZED", "valid node bearer token required");
        try {
            const auto body = json::parse(request.body);
            const auto job = supervisor_.update_dev_lease(
                request.matches[1], body.at("seconds").get<int>());
            send_json(response, 200, to_json(job));
        } catch (const SupervisorError& error) {
            const int status = error.code == "JOB_NOT_FOUND" ? 404 :
                ((error.code == "DEV_SHELL_NOT_RUNNING" || error.code == "NOT_A_DEV_SHELL") ? 409 : 400);
            send_error(response, status, error.code, error.what(), error.retryable);
        } catch (const json::exception& error) {
            send_error(response, 400, "INVALID_JSON", error.what());
        } catch (const std::exception& error) {
            send_error(response, 500, "DEV_LEASE_STORAGE", error.what());
        }
    });
    server_.Post(R"(/v1/internal/jobs/([^/]+)/cancel)", [this](const httplib::Request& request, httplib::Response& response) {
        if (!authorized(request)) return send_error(response, 401, "UNAUTHORIZED", "valid node bearer token required");
        try {
            send_json(response, 200, to_json(supervisor_.cancel(request.matches[1])));
        } catch (const SupervisorError& error) {
            send_error(response, error.code == "JOB_NOT_FOUND" ? 404 : 400, error.code, error.what());
        }
    });
    server_.Get(R"(/v1/internal/jobs/([^/]+)/logs)", [this](const httplib::Request& request, httplib::Response& response) {
        if (!authorized(request)) return send_error(response, 401, "UNAUTHORIZED", "valid node bearer token required");
        try {
            bool valid_cursor, valid_maximum;
            const auto cursor_text = query_bytes(request, "cursor", 0,
                std::numeric_limits<std::uint64_t>::max(), valid_cursor);
            const auto maximum_text = query_bytes(request, "max_bytes", 16384, 65536, valid_maximum);
            if (!valid_cursor || !valid_maximum)
                return send_error(response, 400, "INVALID_LOG_RANGE", "invalid cursor or max_bytes");
            const auto chunk = supervisor_.logs(request.matches[1], std::stoull(cursor_text),
                                                std::stoull(maximum_text));
            send_json(response, 200, json{{"cursor", chunk.cursor}, {"next_cursor", chunk.next_cursor},
                                          {"data", chunk.data}, {"terminal", chunk.terminal}});
        } catch (const SupervisorError& error) {
            send_error(response, error.code == "JOB_NOT_FOUND" ? 404 : 400, error.code, error.what());
        }
    });
    server_.Get(R"(/v1/internal/jobs/([^/]+)/artifacts/([^/]+))", [this](const httplib::Request& request, httplib::Response& response) {
        if (!authorized(request)) return send_error(response, 401, "UNAUTHORIZED", "valid node bearer token required");
        try {
            const auto path = supervisor_.artifact(request.matches[1], percent_decode(request.matches[2]));
            if (!path) return send_error(response, 404, "ARTIFACT_NOT_FOUND", "artifact is not recorded");
            std::ifstream input(*path, std::ios::binary);
            const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
            response.status = 200;
            response.set_content(bytes, "application/octet-stream");
            response.set_header("Cache-Control", "no-store");
            response.set_header("X-Content-Type-Options", "nosniff");
        } catch (const SupervisorError& error) {
            send_error(response, error.code == "ARTIFACT_INTEGRITY_ERROR" ? 409 : 404, error.code, error.what());
        } catch (const std::exception& error) {
            send_error(response, 400, "INVALID_ARTIFACT_PATH", error.what());
        }
    });
}

int NodeService::start() {
    require_safe_plaintext(config_.bind_host, config_.allow_insecure_remote_http);
    if (config_.bind_port < 0 || config_.bind_port > 65535)
        throw std::invalid_argument("invalid node bind_port");
    std::string preflight_error;
    if (!supervisor_.preflight(preflight_error)) throw std::runtime_error(preflight_error);
    supervisor_.prune(now_ms() - config_.retention_seconds * 1000);
    install_routes();
    server_.set_payload_max_length(524288);
    server_.set_keep_alive_timeout(5);
    server_.set_read_timeout(5, 0);
    server_.set_write_timeout(5, 0);
    server_.new_task_queue = [] { return new httplib::ThreadPool(4); };
    bound_port_ = config_.bind_port == 0
        ? server_.bind_to_any_port(config_.bind_host)
        : (server_.bind_to_port(config_.bind_host, config_.bind_port) ? config_.bind_port : 0);
    if (bound_port_ <= 0) throw std::runtime_error("cannot bind node listener");
    callback_url_ = config_.callback_url;
    if (callback_url_.empty()) {
        if (config_.bind_host == "0.0.0.0" || config_.bind_host == "::")
            throw std::invalid_argument("callback_url is required for wildcard listeners");
        callback_url_ = "http://" + config_.bind_host + ":" + std::to_string(bound_port_);
    }
    validate_callback_url(callback_url_, config_.allow_insecure_remote_http);
    stopping_.store(false);
    server_thread_ = std::thread([this] { server_.listen_after_bind(); });
    try {
        bool reachable = false;
        for (int attempt = 0; attempt < 100 && !reachable; ++attempt) {
            const auto health = ApiClient(callback_url_).get("/healthz");
            reachable = health.network_ok && health.status == 200;
            if (!reachable) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!reachable) throw std::runtime_error("node listener did not become ready");
        register_node();
        ready_.store(true);
        heartbeat_thread_ = std::thread([this] { heartbeat_loop(); });
    } catch (...) {
        stop();
        throw;
    }
    return bound_port_;
}

void NodeService::heartbeat_loop() {
    int cycles = 0;
    while (!stopping_.load()) {
        try {
            std::string id, token;
            {
                std::lock_guard<std::mutex> lock(identity_mutex_);
                id = node_id_;
                token = node_token_;
            }
            const auto response = ApiClient(config_.manager_url, token).post(
                "/v1/nodes/" + id + "/heartbeat", json::object());
            if (response.network_ok && response.status == 200) {
                heartbeat_failures_ = 0;
                ready_.store(true);
            } else if (++heartbeat_failures_ >= 3) {
                ready_.store(false);
            }
            if (++cycles % 100 == 0)
                supervisor_.prune(now_ms() - config_.retention_seconds * 1000);
        } catch (...) {
            if (++heartbeat_failures_ >= 3) ready_.store(false);
        }
        const auto delay = std::max<std::int64_t>(100, lease_ms_ / 3);
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay);
        while (!stopping_.load() && std::chrono::steady_clock::now() < end)
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

void NodeService::stop() {
    const bool was_stopping = stopping_.exchange(true);
    ready_.store(false);
    server_.stop();
    if (server_thread_.joinable()) server_thread_.join();
    if (heartbeat_thread_.joinable()) heartbeat_thread_.join();
    supervisor_.stop();
    if (!was_stopping) heartbeat_failures_ = 0;
}

}  // namespace bgfm
