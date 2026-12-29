#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <fstream>
#include <string>

#include "bgfm/runner.hpp"
#include "bgfm/util.hpp"

using namespace bgfm;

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
