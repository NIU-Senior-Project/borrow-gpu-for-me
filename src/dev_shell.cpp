#include "bgfm/dev_shell.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <regex>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "bgfm/util.hpp"

namespace bgfm {
namespace {

const std::string kManagedComment = "bgfm-dev-shell:";
constexpr std::size_t MAX_GRANT_BYTES = 16384;
constexpr std::size_t MAX_AUTH_KEYS_BYTES = 1048576;

struct FdGuard {
    int fd = -1;
    ~FdGuard() { if (fd >= 0) close(fd); }
};

bool safe_id(const std::string& value, const std::string& prefix) {
    return value.size() == prefix.size() + 32 && value.rfind(prefix, 0) == 0 &&
        std::all_of(value.begin() + prefix.size(), value.end(), [](unsigned char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        });
}

bool safe_process_argument(const std::string& value, bool absolute) {
    if (value.empty() || (absolute && value.front() != '/')) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '-' || c == '.' || c == '/' ||
               c == ':' || c == '@' || c == '%' || c == '+' || c == '=' || c == ',';
    });
}

std::string trim_right(std::string value) {
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n' ||
                              value.back() == ' ' || value.back() == '\t')) value.pop_back();
    return value;
}

std::string public_key_without_comment(const std::string& public_key) {
    std::istringstream input(public_key);
    std::string type, encoded, extra;
    if (!(input >> type >> encoded) || (input >> extra))
        throw std::invalid_argument("SSH public key must contain exactly a type and base64 key");
    return type + " " + encoded;
}

std::string command_for(const DevShellNodeConfig& config, const std::string& grant_id) {
    return config.agent_binary + " --dev-shell --config " + config.config_path +
           " --grant " + grant_id;
}

std::string original_command_for(const std::string& grant_id) {
    return "bgfm-dev-shell " + grant_id;
}

std::string expiry_timestamp(std::int64_t milliseconds) {
    // OpenSSH has second precision. Rounding up avoids publishing an already
    // expired key for a subsecond grant; forced entry retains the exact ms check.
    const std::time_t value = static_cast<std::time_t>((milliseconds + 999) / 1000);
    std::tm utc{};
    if (!gmtime_r(&value, &utc)) throw std::runtime_error("cannot format SSH grant expiry");
    char output[32]{};
    if (std::strftime(output, sizeof(output), "%Y%m%d%H%M%SZ", &utc) == 0)
        throw std::runtime_error("cannot format SSH grant expiry");
    return output;
}

fs::path grants_directory(const NodeConfig& config) {
    return fs::path(config.state_directory) / "dev-shell-grants";
}

fs::path grant_path(const NodeConfig& config, const std::string& id) {
    if (!safe_id(id, "grant_")) throw SupervisorError("INVALID_GRANT", "invalid dev shell grant ID");
    return grants_directory(config) / (id + ".json");
}

fs::path job_metadata_path(const NodeConfig& config, const std::string& id) {
    if (!safe_id(id, "job_")) throw SupervisorError("INVALID_JOB_ID", "invalid job identifier");
    return fs::path(config.state_directory) / "jobs" / id / "metadata.json";
}

void write_all(int fd, const char* data, std::size_t size, const char* what) {
    std::size_t offset = 0;
    while (offset < size) {
        const auto count = write(fd, data + offset, size - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw SupervisorError("SSH_GRANT_STORAGE", what);
        offset += static_cast<std::size_t>(count);
    }
}

std::string read_regular_fd(int fd, std::size_t maximum, const char* error) {
    struct stat metadata {};
    if (fstat(fd, &metadata) != 0 || !S_ISREG(metadata.st_mode) ||
        metadata.st_uid != geteuid() || metadata.st_size < 0 ||
        static_cast<std::uint64_t>(metadata.st_size) > maximum)
        throw SupervisorError("SSH_GRANT_STORAGE", error);
    std::string output(static_cast<std::size_t>(metadata.st_size), '\0');
    std::size_t offset = 0;
    while (offset < output.size()) {
        const auto count = pread(fd, output.data() + offset, output.size() - offset,
                                 static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw SupervisorError("SSH_GRANT_STORAGE", error);
        offset += static_cast<std::size_t>(count);
    }
    return output;
}

json read_json_path_nofollow(const fs::path& path, std::size_t maximum = 1048576) {
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) throw SupervisorError("SSH_GRANT_STORAGE", "cannot open protected dev-shell metadata");
    FdGuard guard{fd};
    return json::parse(read_regular_fd(fd, maximum, "invalid dev-shell metadata file"));
}

JobRecord load_live_dev_shell(const NodeConfig& config, const std::string& job_id) {
    const auto job = job_from_json(read_json_path_nofollow(job_metadata_path(config, job_id)));
    if (job.id != job_id || !job.dev_shell)
        throw SupervisorError("NOT_A_DEV_SHELL", "shell access is restricted to dedicated dev shells");
    if (job.status != JobStatus::RUNNING || job.node_id.empty() || job.grants_closed ||
        job.deadline_at_ms <= now_ms())
        throw SupervisorError("DEV_SHELL_NOT_RUNNING", "job is not accepting shell connections");
    return job;
}

// The configured parent is opened directly instead of passing through helpers
// that chmod existing directories. All key-file operations are dirfd-relative.
template <typename Mutation>
void mutate_authorized_keys(const NodeConfig& config, Mutation mutation) {
    const auto& settings = config.dev_shell;
    if (!settings.enabled || settings.authorized_keys_file.empty())
        throw SupervisorError("DEV_SHELL_DISABLED", "dev shell is disabled on this node");
    const fs::path path(settings.authorized_keys_file);
    const auto filename = path.filename().string();
    if (!path.is_absolute() || filename.empty() || filename == "." || filename == "..")
        throw SupervisorError("DEV_SHELL_CONFIG", "authorized_keys_file must name an absolute regular file");

    const int directory = open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (directory < 0)
        throw SupervisorError("SSH_GRANT_STORAGE", "authorized_keys parent must be a pre-created private directory");
    FdGuard directory_guard{directory};
    struct stat parent_metadata {};
    if (fstat(directory, &parent_metadata) != 0 || !S_ISDIR(parent_metadata.st_mode) ||
        parent_metadata.st_uid != geteuid())
        throw SupervisorError("SSH_GRANT_STORAGE", "authorized_keys parent has an unsafe owner or type");

    const auto lock_name = filename + ".lock";
    const int lock_fd = openat(directory, lock_name.c_str(),
        O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock_fd < 0) throw SupervisorError("SSH_GRANT_STORAGE", "cannot open authorized_keys lock");
    FdGuard lock_guard{lock_fd};
    if (flock(lock_fd, LOCK_EX) != 0)
        throw SupervisorError("SSH_GRANT_STORAGE", "cannot lock authorized_keys");

    std::vector<std::string> lines;
    const int input_fd = openat(directory, filename.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (input_fd >= 0) {
        FdGuard input_guard{input_fd};
        const auto content = read_regular_fd(input_fd, MAX_AUTH_KEYS_BYTES,
                                             "authorized_keys is not a safe bounded regular file");
        std::istringstream input(content);
        std::string line;
        while (std::getline(input, line)) lines.push_back(line);
    } else if (errno != ENOENT) {
        throw SupervisorError("SSH_GRANT_STORAGE", "cannot read authorized_keys");
    }

    mutation(lines);
    std::string output;
    for (const auto& line : lines) {
        if (!line.empty() && line.back() != '\n') output += line + "\n";
    }
    if (output.size() > MAX_AUTH_KEYS_BYTES)
        throw SupervisorError("SSH_GRANT_STORAGE", "authorized_keys exceeds its one-megabyte limit");

    const auto temporary = "." + filename + "." + random_hex(8);
    int output_fd = openat(directory, temporary.c_str(),
        O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (output_fd < 0) throw SupervisorError("SSH_GRANT_STORAGE", "cannot create temporary authorized_keys");
    bool renamed = false;
    try {
        write_all(output_fd, output.data(), output.size(), "cannot write authorized_keys");
        if (fchmod(output_fd, 0600) != 0 || fsync(output_fd) != 0)
            throw SupervisorError("SSH_GRANT_STORAGE", "cannot protect authorized_keys");
        const int close_result = close(output_fd);
        output_fd = -1;
        if (close_result != 0)
            throw SupervisorError("SSH_GRANT_STORAGE", "cannot close authorized_keys");
        if (renameat(directory, temporary.c_str(), directory, filename.c_str()) != 0)
            throw SupervisorError("SSH_GRANT_STORAGE", "cannot replace authorized_keys");
        renamed = true;
        fsync(directory);
    } catch (...) {
        if (output_fd >= 0) close(output_fd);
        if (!renamed) unlinkat(directory, temporary.c_str(), 0);
        throw;
    }
}

bool has_marker(const std::string& line, const std::string& id = {}) {
    const auto marker = kManagedComment + id;
    const auto position = line.find(marker);
    if (position == std::string::npos || position == 0 || line[position - 1] != ' ') return false;
    if (!id.empty()) return trim_right(line.substr(position)) == marker;
    const auto suffix = trim_right(line.substr(position + kManagedComment.size()));
    return safe_id(suffix, "grant_");
}

void insert_authorized_key(const NodeConfig& config, const DevShellGrant& grant) {
    mutate_authorized_keys(config, [&](std::vector<std::string>& lines) {
        lines.erase(std::remove_if(lines.begin(), lines.end(), [&](const std::string& line) {
            return has_marker(line, grant.id);
        }), lines.end());
        const auto line = "restrict,pty,expiry-time=\"" + expiry_timestamp(grant.expires_at_ms) +
            "\",command=\"" + command_for(config.dev_shell, grant.id) + "\" " +
            grant.public_key + " " + kManagedComment + grant.id;
        lines.push_back(line);
    });
}

std::size_t remove_authorized_keys(const NodeConfig& config, const std::set<std::string>& ids) {
    std::size_t removed = 0;
    if (ids.empty()) return 0;
    mutate_authorized_keys(config, [&](std::vector<std::string>& lines) {
        const auto previous = lines.size();
        lines.erase(std::remove_if(lines.begin(), lines.end(), [&](const std::string& line) {
            return std::any_of(ids.begin(), ids.end(), [&](const std::string& id) {
                return has_marker(line, id);
            });
        }), lines.end());
        removed = previous - lines.size();
    });
    return removed;
}

std::string container_name(const std::string& job_id) {
    std::string result = "bgfm-" + job_id;
    std::replace(result.begin(), result.end(), '_', '-');
    return result;
}

}  // namespace

void validate_dev_shell_public_key(const std::string& public_key) {
    const auto normalized = public_key_without_comment(public_key);
    std::istringstream input(normalized);
    std::string type, encoded;
    input >> type >> encoded;
    if (type != "ssh-ed25519" || encoded.size() != 68 ||
        !std::all_of(encoded.begin(), encoded.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '+' || c == '/' || c == '=';
        })) {
        throw std::invalid_argument("only a canonical single-line ssh-ed25519 public key is supported");
    }
}

void validate_dev_shell_config(const NodeConfig& config) {
    if (!config.dev_shell.enabled) return;
    const auto& shell = config.dev_shell;
    if (!safe_process_argument(shell.agent_binary, true) ||
        !safe_process_argument(shell.config_path, true) ||
        !safe_process_argument(shell.shell_path, true) ||
        !safe_process_argument(config.runner.podman_binary, true) ||
        !fs::path(config.state_directory).is_absolute() ||
        shell.authorized_keys_file.empty() ||
        shell.authorized_keys_file.front() != '/' ||
        shell.ssh_host.empty() || shell.ssh_host.size() > 253 ||
        !std::all_of(shell.ssh_host.begin(), shell.ssh_host.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '.' || c == '_' || c == '-' || c == ':';
        }) || shell.ssh_user.empty() || shell.ssh_user.size() > 64 ||
        !std::all_of(shell.ssh_user.begin(), shell.ssh_user.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '_' || c == '-';
        }) || shell.ssh_port < 1 || shell.ssh_port > 65535 ||
        shell.max_session_seconds < 1 || shell.max_session_seconds > 86400 ||
        shell.grant_seconds < 5 || shell.grant_seconds > 900) {
        throw std::invalid_argument("invalid dev_shell connection, absolute path, or lifetime configuration");
    }
    try {
        validate_dev_shell_public_key(shell.ssh_host_public_key);
    } catch (const std::exception& error) {
        throw std::invalid_argument(std::string("invalid dev_shell host key: ") + error.what());
    }
}

void with_dev_shell_authorization(const NodeConfig& config, const std::string& job_id,
                                  const std::function<void()>& action) {
    const auto path = job_metadata_path(config, job_id).parent_path() / ".authorization.lock";
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) throw SupervisorError("SSH_GRANT_STORAGE", "cannot open per-job authorization lock");
    FdGuard guard{fd};
    if (flock(fd, LOCK_EX) != 0)
        throw SupervisorError("SSH_GRANT_STORAGE", "cannot lock per-job authorization");
    action();
}

DevShellGrant issue_dev_shell_grant(const NodeConfig& config, const JobRecord& expected,
                                    const std::string& public_key) {
    validate_dev_shell_config(config);
    const auto normalized = public_key_without_comment(public_key);
    validate_dev_shell_public_key(normalized);
    DevShellGrant grant;
    with_dev_shell_authorization(config, expected.id, [&] {
        const auto job = load_live_dev_shell(config, expected.id);
        if (expected.id != job.id || expected.owner_id != job.owner_id ||
            expected.node_id != job.node_id || !expected.dev_shell)
            throw SupervisorError("DEV_SHELL_STATE_CHANGED", "job changed before its grant could be issued");
        // One outstanding key per job bounds both grant storage and key-file work.
        revoke_dev_shell_grants(config, job.id);
        revoke_dev_shell_grants(config);
        grant.id = make_id("grant_");
        grant.job_id = job.id;
        grant.public_key = normalized;
        grant.expires_at_ms = std::min(now_ms() +
            static_cast<std::int64_t>(config.dev_shell.grant_seconds) * 1000,
            job.deadline_at_ms);
        if (grant.expires_at_ms <= now_ms())
            throw SupervisorError("DEV_SHELL_NOT_RUNNING", "job lease expired before the grant could be issued");
        secure_create_directories(grants_directory(config));
        atomic_write_file(grant_path(config, grant.id), json(grant).dump(), 0600);
        try {
            insert_authorized_key(config, grant);
        } catch (...) {
            std::error_code ignored;
            fs::remove(grant_path(config, grant.id), ignored);
            throw;
        }
    });
    return grant;
}

void revoke_dev_shell_grants(const NodeConfig& config, const std::string& job_id) {
    if (!config.dev_shell.enabled) return;
    std::vector<fs::path> files;
    std::set<std::string> ids;
    const auto time = now_ms();
    std::error_code error;
    const auto directory = grants_directory(config);
    if (!fs::exists(directory, error)) return;
    for (fs::directory_iterator it(directory, fs::directory_options::skip_permission_denied, error), end;
         it != end; it.increment(error)) {
        if (error) throw SupervisorError("SSH_GRANT_STORAGE", "cannot enumerate SSH grants");
        std::error_code type_error;
        if (!it->is_regular_file(type_error) || it->is_symlink(type_error) ||
            it->path().extension() != ".json") continue;
        const auto id = it->path().stem().string();
        if (!safe_id(id, "grant_")) continue;
        try {
            const auto saved = read_json_path_nofollow(it->path(), MAX_GRANT_BYTES).get<DevShellGrant>();
            if (saved.id != id || (!job_id.empty() && saved.job_id != job_id)) continue;
            if (!job_id.empty() || saved.expires_at_ms <= time) {
                ids.insert(id);
                files.push_back(it->path());
            }
        } catch (...) {
            if (!job_id.empty()) continue;
            ids.insert(id);
            files.push_back(it->path());
        }
    }
    // One read/replace operation removes an entire cleanup batch, not one write per key.
    remove_authorized_keys(config, ids);
    for (const auto& path : files) {
        fs::remove(path, error);
        if (error) throw SupervisorError("SSH_GRANT_STORAGE", "cannot remove revoked dev-shell grant");
    }
}

[[noreturn]] void enter_dev_shell(const NodeConfig& config, const std::string& grant_id) {
    try {
        validate_dev_shell_config(config);
        const char* connection = std::getenv("SSH_CONNECTION");
        const char* tty = std::getenv("SSH_TTY");
        const char* original = std::getenv("SSH_ORIGINAL_COMMAND");
        if (!connection || !*connection || !tty || !*tty || !original ||
            original_command_for(grant_id) != original)
            throw SupervisorError("SSH_CONTEXT_REQUIRED", "grant requires its designated interactive SSH command");

        // Never let sshd-supplied connection redirection select a remote Podman.
        for (const char* name : {"CONTAINER_HOST", "CONTAINER_SSHKEY", "DOCKER_HOST", "PODMAN_HOST"})
            unsetenv(name);

        secure_create_directories(grants_directory(config));
        const auto path = grant_path(config, grant_id);
        const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) throw SupervisorError("GRANT_NOT_FOUND", "dev shell grant is absent or already consumed");
        FdGuard descriptor{fd};
        if (flock(fd, LOCK_EX) != 0) throw SupervisorError("SSH_GRANT_STORAGE", "cannot lock dev shell grant");
        struct stat opened {}, current {};
        if (fstat(fd, &opened) != 0 || stat(path.c_str(), &current) != 0 ||
            opened.st_dev != current.st_dev || opened.st_ino != current.st_ino)
            throw SupervisorError("GRANT_NOT_FOUND", "dev shell grant was already consumed");
        const auto grant = json::parse(read_regular_fd(fd, MAX_GRANT_BYTES,
            "invalid dev-shell grant file")).get<DevShellGrant>();
        if (grant.id != grant_id || !safe_id(grant.job_id, "job_") ||
            grant.expires_at_ms <= now_ms())
            throw SupervisorError("GRANT_EXPIRED", "dev shell grant is invalid or expired");
        validate_dev_shell_public_key(grant.public_key);

        with_dev_shell_authorization(config, grant.job_id, [&] {
            // Cancellation/finalization takes this same lock before changing the
            // persisted authorization bit. Nothing can pass both checks afterward.
            const auto job = load_live_dev_shell(config, grant.job_id);
            if (remove_authorized_keys(config, {grant.id}) == 0)
                throw SupervisorError("GRANT_NOT_FOUND", "authorized key was revoked");
            if (unlink(path.c_str()) != 0)
                throw SupervisorError("SSH_GRANT_STORAGE", "cannot consume dev shell grant");

            const auto name = container_name(job.id);
            bool exists = false;
            const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            for (int attempt = 0; attempt < 300 && !exists; ++attempt) {
                const auto result = run_capture({config.runner.podman_binary, "container", "exists", name},
                                                std::chrono::seconds(2));
                exists = result.exit_code == 0;
                if (exists) break;
                if (result.exit_code != 1 || std::chrono::steady_clock::now() >= ready_deadline)
                    throw SupervisorError("CONTAINER_NOT_READY", "container is unavailable or is still starting");
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }

            // Revalidate at the execution boundary while retaining the lock.
            // A shortened lease, cancellation or final state cannot slip between
            // the container wait and exec because those transitions need the lock.
            load_live_dev_shell(config, grant.job_id);
            std::vector<std::string> arguments{config.runner.podman_binary, "exec", "--interactive", "--tty",
                                               "--workdir", "/work", name, config.dev_shell.shell_path};
            std::vector<char*> argv;
            for (auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
            argv.push_back(nullptr);
            execv(argv[0], argv.data());
            constexpr char message[] = "bgfm: cannot execute the container shell\n";
            const auto ignored = write(STDERR_FILENO, message, sizeof(message) - 1);
            (void)ignored;
            _exit(127);
        });
        _exit(126);
    } catch (const std::exception& error) {
        const std::string message = std::string("bgfm: dev shell denied: ") + error.what() + "\n";
        const auto ignored = write(STDERR_FILENO, message.data(), message.size());
        (void)ignored;
        _exit(126);
    }
}

}  // namespace bgfm
