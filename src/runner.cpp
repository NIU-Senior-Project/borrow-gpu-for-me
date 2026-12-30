#include "bgfm/runner.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <poll.h>
#include <stdexcept>
#include <thread>

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "bgfm/util.hpp"

namespace bgfm {
namespace {
std::string trim_copy(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    return value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
}

std::string container_name(const JobRecord& job) {
    std::string result = "bgfm-" + job.id;
    std::replace(result.begin(), result.end(), '_', '-');
    return result;
}

class FakeRunner final : public IRunner {
public:
    explicit FakeRunner(RunnerPolicy policy) : policy_(std::move(policy)) {}

    bool preflight(std::string& error) override {
        if (policy_.fake_delay_ms < 0) {
            error = "fake_delay_ms must not be negative";
            return false;
        }
        error.clear();
        return true;
    }

    RunResult run(const JobRecord& job, const fs::path& job_directory,
                  const std::vector<GpuDevice>& devices,
                  std::atomic<bool>& cancel_requested,
                  const LogSink& log_sink,
                  const DeadlineProvider& deadline_provider = {}) override {
        const auto started = now_ms();
        log_sink("FAKE backend: job accepted by isolated test runner\n");
        std::string allocated;
        for (const auto& device : devices) allocated += (allocated.empty() ? "" : ",") + device.id;
        log_sink("allocated_devices=" + allocated + "\n");
        const int duration = job.dev_shell ? 86400000 :
            (job.spec.script.find("SLEEP") != std::string::npos ? 5000 : policy_.fake_delay_ms);
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(duration);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto deadline_ms = deadline_provider ? deadline_provider() : job.deadline_at_ms;
            if (deadline_ms > 0 && now_ms() >= deadline_ms) {
                log_sink("FAKE backend: execution deadline exceeded\n");
                return RunResult{124, false, true, "maximum execution time exceeded", now_ms() - started};
            }
            if (cancel_requested.load()) {
                log_sink("FAKE backend: cancellation acknowledged\n");
                return RunResult{-1, true, false, "", now_ms() - started};
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const auto sandbox = job_directory / "sandbox";
        if (job.spec.script.find("NO_ARTIFACT") == std::string::npos) {
            secure_create_directories(sandbox / "artifacts");
            write_private_file(sandbox / "artifacts" / "result.txt",
                               "fake result\n" + job.spec.image + "\n", 0600);
        }
        if (job.spec.script.find("FAIL") != std::string::npos) {
            log_sink("fake requested failure\n");
            return RunResult{7, false, false, "fake workload exited with status 7", now_ms() - started};
        }
        log_sink("fake execution succeeded\n");
        return RunResult{0, false, false, "", now_ms() - started};
    }

    void stop(const JobRecord&) override {}

private:
    RunnerPolicy policy_;
};

class PodmanRunner final : public IRunner {
public:
    explicit PodmanRunner(RunnerPolicy policy) : policy_(std::move(policy)) {}

    bool preflight(std::string& error) override {
        const auto version = run_capture({policy_.podman_binary, "--version"},
                                         std::chrono::seconds(3));
        if (version.exit_code != 0) {
            error = "podman is unavailable: " + version.output;
            return false;
        }
        if (policy_.require_rootless) {
            const auto info = run_capture({policy_.podman_binary, "info", "--format",
                                           "{{.Host.Security.Rootless}}"},
                                          std::chrono::seconds(5));
            if (info.exit_code != 0 || trim_copy(info.output) != "true") {
                error = "Podman rootless preflight failed: " + info.output;
                return false;
            }
        }
        if (policy_.require_isolated_runtime) {
            const bool allowed = policy_.runtime == "runsc" ||
                                 policy_.runtime.rfind("kata", 0) == 0;
            if (!allowed) {
                error = "require_isolated_runtime needs an explicitly configured runsc or kata runtime";
                return false;
            }
            const auto check = run_capture({policy_.podman_binary, "info", "--format",
                                            "{{.Host.OCIRuntime.Name}}"},
                                           std::chrono::seconds(5));
            if (check.exit_code != 0) {
                error = "cannot inspect configured OCI runtimes: " + check.output;
                return false;
            }
        }
        error.clear();
        return true;
    }

    RunResult run(const JobRecord& job, const fs::path& job_directory,
                  const std::vector<GpuDevice>& devices,
                  std::atomic<bool>& cancel_requested,
                  const LogSink& log_sink,
                  const DeadlineProvider& deadline_provider = {}) override {
        const auto started = now_ms();
        const auto sandbox = fs::absolute(job_directory / "sandbox");
        const std::string name = container_name(job);
        stop(job);
        if (cancel_requested.load()) return RunResult{-1, true, false, "", now_ms() - started};

        std::vector<std::string> arguments{policy_.podman_binary, "run", "--rm",
            "--name", name, "--network", "none", "--cap-drop", "ALL",
            "--security-opt", "no-new-privileges", "--read-only",
            "--tmpfs", "/tmp:rw,noexec,nosuid,size=" + policy_.tmpfs_limit,
            "--pids-limit", policy_.pids_limit, "--memory", policy_.memory_limit,
            "--cpus", policy_.cpu_limit, "--workdir", "/work",
            "--mount", "type=bind,src=" + sandbox.string() + ",dst=/work,rw,z"};
        if (!policy_.runtime.empty()) {
            arguments.push_back("--runtime");
            arguments.push_back(policy_.runtime);
        }
        bool amd = false;
        for (const auto& device : devices) {
            if (device.vendor == "NVIDIA") {
                arguments.push_back("--device");
                arguments.push_back("nvidia.com/gpu=" + device.id);
            } else if (device.vendor == "AMD") {
                if (!amd) {
                    // Device nodes commonly require render/video supplementary
                    // groups. Rootless Podman drops those groups by default.
                    arguments.push_back("--group-add");
                    arguments.push_back("keep-groups");
                    arguments.push_back("--device");
                    arguments.push_back("/dev/kfd");
                    amd = true;
                }
                if (device.render_node.empty()) {
                    return RunResult{-1, false, false, "AMD device has no configured render_node",
                                     now_ms() - started};
                }
                arguments.push_back("--device");
                arguments.push_back(device.render_node);
            }
        }
        arguments.push_back(job.spec.image);
        arguments.push_back("/bin/bash");
        arguments.push_back("/work/job.sh");

        int output_pipe[2];
        if (pipe(output_pipe) != 0)
            return RunResult{-1, false, false, "cannot create process output pipe", now_ms() - started};
        const pid_t pid = fork();
        if (pid < 0) {
            close(output_pipe[0]);
            close(output_pipe[1]);
            return RunResult{-1, false, false, "cannot fork Podman runner", now_ms() - started};
        }
        if (pid == 0) {
            setsid();
            const int null_fd = open("/dev/null", O_RDONLY);
            if (null_fd >= 0) {
                dup2(null_fd, STDIN_FILENO);
                close(null_fd);
            }
            dup2(output_pipe[1], STDOUT_FILENO);
            dup2(output_pipe[1], STDERR_FILENO);
            close(output_pipe[0]);
            close(output_pipe[1]);
            std::vector<char*> argv;
            argv.reserve(arguments.size() + 1);
            for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
            argv.push_back(nullptr);
            execvp(argv[0], argv.data());
            constexpr char message[] = "execvp(Podman) failed\n";
            write(STDERR_FILENO, message, sizeof(message) - 1);
            _exit(127);
        }
        close(output_pipe[1]);
        int status = 0;
        bool done = false;
        bool timed_out = false;
        bool canceled = false;
        bool stop_requested = false;
        try {
            log_sink("podman runner started; container=" + name + "\n");
            while (true) {
                pollfd descriptor{output_pipe[0], POLLIN, 0};
                const int ready = poll(&descriptor, 1, 25);
                if (ready > 0 && (descriptor.revents & (POLLIN | POLLHUP))) {
                    std::array<char, 4096> buffer{};
                    const auto count = read(output_pipe[0], buffer.data(), buffer.size());
                    if (count > 0) log_sink(std::string(buffer.data(), static_cast<std::size_t>(count)));
                }
                const pid_t waited = waitpid(pid, &status, WNOHANG);
                if (waited == pid) {
                    done = true;
                    // Drain bytes already written to the pipe before closing it.
                    while (true) {
                        std::array<char, 4096> buffer{};
                        const auto count = read(output_pipe[0], buffer.data(), buffer.size());
                        if (count <= 0) break;
                        log_sink(std::string(buffer.data(), static_cast<std::size_t>(count)));
                    }
                    break;
                }
                if (waited < 0 && errno != EINTR)
                    throw std::runtime_error("cannot monitor Podman child process");
                const auto deadline_ms = deadline_provider ? deadline_provider() : job.deadline_at_ms;
                const auto deadline = std::chrono::system_clock::from_time_t(0) +
                    std::chrono::milliseconds(deadline_ms);
                if (!stop_requested &&
                    (cancel_requested.load() || (deadline_ms > 0 && std::chrono::system_clock::now() >= deadline))) {
                    timed_out = !cancel_requested.load();
                    canceled = cancel_requested.load();
                    stop_requested = true;
                    stop(job);
                    kill(-pid, SIGKILL);
                    kill(pid, SIGKILL);
                }
            }
        } catch (...) {
            // A failed log/artifact sink must never orphan the named container.
            try { stop(job); } catch (...) {}
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            close(output_pipe[0]);
            while (!done && waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            done = true;
            throw;
        }
        close(output_pipe[0]);
        if (!done) waitpid(pid, &status, 0);
        if (canceled || cancel_requested.load())
            return RunResult{-1, true, false, "", now_ms() - started};
        if (timed_out)
            return RunResult{124, false, true, "maximum execution time exceeded", now_ms() - started};
        int exit_code = -1;
        if (WIFEXITED(status)) exit_code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) exit_code = 128 + WTERMSIG(status);
        std::string failure;
        if (exit_code != 0) failure = "container exited with status " + std::to_string(exit_code);
        return RunResult{exit_code, false, false, failure, now_ms() - started};
    }

    void stop(const JobRecord& job) override {
        // A sub-second outer timeout would kill only the Podman CLI while the
        // workload survived. Disable the graceful stop wait and allow cleanup
        // enough time to finish before reporting timeout/cancellation.
        const auto name = container_name(job);
        run_capture({policy_.podman_binary, "rm", "-f", "-t", "0", name},
                    std::chrono::seconds(15));
        for (int attempt = 0; attempt < 50; ++attempt) {
            const auto exists = run_capture({policy_.podman_binary, "container", "exists", name},
                                            std::chrono::seconds(2));
            if (exists.exit_code == 1) return;
            if (exists.exit_code != 0)
                throw std::runtime_error("cannot verify Podman container cleanup: " + exists.output);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        throw std::runtime_error("Podman container still exists after forced cleanup: " + name);
    }

private:
    RunnerPolicy policy_;
};

}  // namespace

void validate_image_policy(const RunnerPolicy& policy, const std::string& image) {
    if (!policy.allowed_image_prefixes.empty()) {
        const bool allowed = std::any_of(policy.allowed_image_prefixes.begin(),
            policy.allowed_image_prefixes.end(), [&](const std::string& prefix) {
                return !prefix.empty() && image.rfind(prefix, 0) == 0;
            });
        if (!allowed) throw std::invalid_argument("image is not in allowed_image_prefixes");
    }
    if (policy.require_image_digest) {
        const auto marker = image.rfind("@sha256:");
        if (marker == std::string::npos || image.size() - marker != 72 ||
            !std::all_of(image.begin() + marker + 8, image.end(), [](unsigned char c) {
                return std::isxdigit(c);
            })) {
            throw std::invalid_argument("image must be pinned with a full @sha256: digest");
        }
    }
}

std::unique_ptr<IRunner> make_runner(const RunnerPolicy& policy) {
    if (policy.backend == "fake") return std::make_unique<FakeRunner>(policy);
    if (policy.backend == "podman") return std::make_unique<PodmanRunner>(policy);
    throw std::invalid_argument("runner.backend must be fake or podman");
}

}  // namespace bgfm
