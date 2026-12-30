#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>

#include "bgfm/runner.hpp"
#include "bgfm/util.hpp"

using namespace bgfm;

TEST(ImagePolicy, AcceptsACompleteDigestAndRejectsMutableOrMalformedReferences) {
    RunnerPolicy policy;
    policy.require_image_digest = true;
    policy.allowed_image_prefixes = {"docker.io/library/"};
    const std::string valid = "docker.io/library/debian@sha256:"
        "110eb7328fd5fe79e6ffe98b9049db1d444f645f6978f5b3575aefdf998d4dea";
    EXPECT_NO_THROW(validate_image_policy(policy, valid));
    EXPECT_THROW(validate_image_policy(policy, "docker.io/library/debian:13-slim"),
                 std::invalid_argument);
    EXPECT_THROW(validate_image_policy(policy, valid.substr(0, valid.size() - 1)),
                 std::invalid_argument);
    EXPECT_THROW(validate_image_policy(policy, "docker.io/library/debian@sha256:" + std::string(64, 'g')),
                 std::invalid_argument);
}

TEST(CommandCapture, OutputEofStillReapsShortLivedChild) {
    const auto root = fs::temp_directory_path() / ("bgfm-capture-reap-" + random_hex(8));
    secure_create_directories(root);
    const auto pid_path = root / "child.pid";
    const auto result = run_capture({"/bin/sh", "-c",
        "echo $$ > '" + pid_path.string() + "'; printf captured"}, std::chrono::seconds(2));
    EXPECT_EQ(result.exit_code, 0);
    EXPECT_EQ(result.output, "captured");
    std::ifstream input(pid_path);
    pid_t child = 0;
    input >> child;
    ASSERT_GT(child, 0);
    EXPECT_EQ(kill(child, 0), -1);
    EXPECT_EQ(errno, ESRCH);
    fs::remove_all(root);
}

TEST(PodmanRunner, LogSinkFailureStopsAndReapsChild) {
    const auto root = fs::temp_directory_path() / ("bgfm-runner-cleanup-" + random_hex(8));
    secure_create_directories(root);
    const auto fake_podman = root / "fake-podman";
    const auto pid_path = root / "podman.pid";
    const auto cleanup_path = root / "cleanup.marker";
    const std::string script =
        "#!/bin/sh\n"
        "if [ \"$1\" = container ] && [ \"$2\" = exists ]; then\n"
        "  exit 1\n"
        "fi\n"
        "if [ \"$1\" = run ]; then\n"
        "  echo $$ > '" + pid_path.string() + "'\n"
        "  printf 'podman-ready\\n'\n"
        "  while :; do sleep 1; done\n"
        "fi\n"
        "if [ \"$1\" = rm ] && [ -s '" + pid_path.string() + "' ]; then\n"
        "  kill \"$(cat '" + pid_path.string() + "')\" 2>/dev/null || :\n"
        "  printf removed > '" + cleanup_path.string() + "'\n"
        "fi\n"
        "exit 0\n";
    write_private_file(fake_podman, script, 0700);

    RunnerPolicy policy;
    policy.backend = "podman";
    policy.podman_binary = fake_podman.string();
    policy.require_rootless = false;
    policy.require_image_digest = false;
    auto runner = make_runner(policy);
    JobRecord job;
    job.id = "job_0123456789abcdef0123456789abcdef";
    job.spec.image = "unused.example/image:latest";
    job.spec.script = "true";
    job.deadline_at_ms = now_ms() + 10000;
    std::atomic<bool> canceled{false};
    int log_calls = 0;
    EXPECT_THROW(runner->run(job, root, {}, canceled,
        [&](const std::string&) {
            if (++log_calls == 2) throw std::runtime_error("injected log sink failure");
        }), std::runtime_error);

    ASSERT_TRUE(fs::exists(cleanup_path));
    std::ifstream input(pid_path);
    pid_t child = 0;
    input >> child;
    ASSERT_GT(child, 0);
    EXPECT_EQ(kill(child, 0), -1);
    EXPECT_EQ(errno, ESRCH);
    fs::remove_all(root);
}

TEST(PodmanRunner, AmdPreservesGroupsAndPassesOnlyExactAllocatedDevices) {
    const auto root = fs::temp_directory_path() / ("bgfm-amd-arguments-" + random_hex(8));
    secure_create_directories(root);
    const auto fake_podman = root / "fake-podman";
    const auto arguments_path = root / "arguments.txt";
    const std::string script =
        "#!/bin/sh\n"
        "if [ \"$1\" = run ]; then\n"
        "  printf '%s\\n' \"$@\" > '" + arguments_path.string() + "'\n"
        "fi\n"
        "if [ \"$1\" = container ] && [ \"$2\" = exists ]; then\n"
        "  exit 1\n"
        "fi\n"
        "exit 0\n";
    write_private_file(fake_podman, script, 0700);
    RunnerPolicy policy;
    policy.backend = "podman";
    policy.podman_binary = fake_podman.string();
    policy.require_rootless = false;
    policy.require_image_digest = false;
    auto runner = make_runner(policy);
    JobRecord job;
    job.id = "job_0123456789abcdef0123456789abcdef";
    job.spec.image = "unused.example/image:latest";
    job.spec.script = "true";
    job.deadline_at_ms = now_ms() + 10000;
    std::atomic<bool> canceled{false};
    std::vector<GpuDevice> devices{
        {"amd-0", "AMD", "test GPU 0", 16304, "/dev/dri/renderD128"},
        {"amd-1", "AMD", "test GPU 1", 16304, "/dev/dri/renderD129"},
    };
    std::string logs;
    const auto result = runner->run(job, root, devices, canceled,
        [&](const std::string& text) { logs += text; });
    EXPECT_EQ(result.exit_code, 0) << logs;
    const auto arguments = read_text_file(arguments_path, 16384);
    EXPECT_NE(arguments.find("--group-add\nkeep-groups\n"), std::string::npos);
    const auto kfd = arguments.find("/dev/kfd\n");
    ASSERT_NE(kfd, std::string::npos);
    EXPECT_EQ(arguments.find("/dev/kfd\n", kfd + 1), std::string::npos);
    EXPECT_NE(arguments.find("/dev/dri/renderD128\n"), std::string::npos);
    EXPECT_NE(arguments.find("/dev/dri/renderD129\n"), std::string::npos);
    EXPECT_EQ(arguments.find("/dev/dri/renderD130\n"), std::string::npos);
    fs::remove_all(root);
}

TEST(PodmanReal, NoGpuPolicyAndLifecycle) {
    const char* configured_image = std::getenv("BGFM_PODMAN_TEST_IMAGE");
    if (!configured_image || !*configured_image)
        GTEST_SKIP() << "set BGFM_PODMAN_TEST_IMAGE to a local digest-pinned image with /bin/bash";
    const std::string image = configured_image;
    RunnerPolicy policy;
    policy.backend = "podman";
    policy.require_rootless = true;
    policy.require_image_digest = true;
    policy.cpu_limit = "0.5";
    policy.memory_limit = "256m";
    policy.pids_limit = "64";
    policy.tmpfs_limit = "64m";
    auto runner = make_runner(policy);
    std::string preflight_error;
    ASSERT_TRUE(runner->preflight(preflight_error)) << preflight_error;
    ASSERT_NO_THROW(validate_image_policy(policy, image));

    const auto root = fs::temp_directory_path() / ("bgfm-real-podman-" + random_hex(8));
    secure_create_directories(root);
    auto execute = [&](const std::string& script, int runtime_seconds,
                       std::atomic<bool>& cancel, std::string& logs) {
        JobRecord job;
        job.id = make_id("job_");
        job.owner_id = "podman-acceptance";
        job.spec.image = image;
        job.spec.script = script;
        job.deadline_at_ms = now_ms() + static_cast<std::int64_t>(runtime_seconds) * 1000;
        const auto directory = root / job.id;
        secure_create_directories(directory / "sandbox" / "artifacts");
        write_private_file(directory / "sandbox" / "job.sh", script, 0600);
        const auto result = runner->run(job, directory, {}, cancel,
            [&](const std::string& data) { logs += data; });
        std::string name = "bgfm-" + job.id;
        std::replace(name.begin(), name.end(), '_', '-');
        EXPECT_NE(run_capture({"podman", "container", "exists", name},
                              std::chrono::seconds(2)).exit_code, 0)
            << "container was not removed: " << name;
        return std::make_pair(job, result);
    };

    const std::string success_script = R"BGFM(
set -euo pipefail
! touch /must-not-write 2>/dev/null
grep -q '^NoNewPrivs:[[:space:]]*1$' /proc/self/status
grep -q '^CapEff:[[:space:]]*0000000000000000$' /proc/self/status
[ "$(wc -l < /proc/net/route)" -le 1 ]
[ "$(cat /sys/fs/cgroup/cpu.max)" = "50000 100000" ]
[ "$(cat /sys/fs/cgroup/memory.max)" = "268435456" ]
[ "$(cat /sys/fs/cgroup/pids.max)" = "64" ]
printf 'real runner artifact\n' > /work/artifacts/probe.txt
printf 'REAL_RUNNER_POLICY_PASS\n'
)BGFM";
    std::atomic<bool> not_canceled{false};
    std::string success_logs;
    const auto success = execute(success_script, 20, not_canceled, success_logs);
    EXPECT_EQ(success.second.exit_code, 0) << success_logs;
    EXPECT_FALSE(success.second.timed_out);
    EXPECT_NE(success_logs.find("REAL_RUNNER_POLICY_PASS"), std::string::npos) << success_logs;
    EXPECT_EQ(read_text_file(root / success.first.id / "sandbox" / "artifacts" / "probe.txt", 1024),
              "real runner artifact\n");

    std::string failure_logs;
    const auto failure = execute("printf 'intentional failure\\n'; exit 7\n", 20,
                                 not_canceled, failure_logs);
    EXPECT_EQ(failure.second.exit_code, 7) << failure_logs;
    EXPECT_NE(failure.second.failure.find("7"), std::string::npos);

    std::string timeout_logs;
    const auto timeout = execute("printf 'timeout started\\n'; sleep 30\n", 1,
                                 not_canceled, timeout_logs);
    EXPECT_EQ(timeout.second.exit_code, 124) << timeout_logs;
    EXPECT_TRUE(timeout.second.timed_out);
    EXPECT_FALSE(timeout.second.canceled);
    EXPECT_LT(timeout.second.runtime_ms, 15000);

    std::atomic<bool> canceled{false};
    std::atomic<bool> workload_ready{false};
    JobRecord cancel_job;
    cancel_job.id = make_id("job_");
    cancel_job.owner_id = "podman-acceptance";
    cancel_job.spec.image = image;
    cancel_job.spec.script = "printf 'CONTAINER_READY\\n'; sleep 30\n";
    cancel_job.deadline_at_ms = now_ms() + 15000;
    const auto cancel_directory = root / cancel_job.id;
    secure_create_directories(cancel_directory / "sandbox" / "artifacts");
    write_private_file(cancel_directory / "sandbox" / "job.sh", cancel_job.spec.script, 0600);
    std::thread canceller([&] {
        for (int attempt = 0; attempt < 500 && !workload_ready.load(); ++attempt)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        canceled.store(true);
    });
    std::string cancel_logs;
    const auto cancel_result = runner->run(cancel_job, cancel_directory, {}, canceled,
        [&](const std::string& data) {
            cancel_logs += data;
            if (data.find("CONTAINER_READY") != std::string::npos) workload_ready.store(true);
        });
    canceller.join();
    EXPECT_TRUE(workload_ready.load()) << cancel_logs;
    EXPECT_TRUE(cancel_result.canceled) << cancel_logs;
    EXPECT_FALSE(cancel_result.timed_out) << cancel_logs;
    EXPECT_LT(cancel_result.runtime_ms, 15000);
    std::string cancel_name = "bgfm-" + cancel_job.id;
    std::replace(cancel_name.begin(), cancel_name.end(), '_', '-');
    EXPECT_NE(run_capture({"podman", "container", "exists", cancel_name},
                          std::chrono::seconds(2)).exit_code, 0);
    fs::remove_all(root);
}
