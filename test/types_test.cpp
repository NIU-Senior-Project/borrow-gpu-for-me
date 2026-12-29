#include <gtest/gtest.h>
#include "bgfm/types.hpp"
#include "bgfm/util.hpp"

using namespace bgfm;

JobSpec valid_spec() {
    JobSpec spec;
    spec.image = "fake:latest";
    spec.script = "echo ok";
    spec.max_runtime_seconds = 2;
    spec.max_price_micros_per_hour = 100;
    return spec;
}

TEST(Types, JobRoundTripPreservesStateAndEscapedScript) {
    JobRecord job;
    job.id = "job_0123456789abcdef0123456789abcdef";
    job.owner_id = "alice";
    job.spec = valid_spec();
    job.spec.script = "echo \"ok\"\nC:\\tmp\n\tend";
    job.error = ApiError{"WORKLOAD_FAILED", "exit 7", false};
    job.status = JobStatus::FAILED;
    job.dev_shell = true;
    job.node_revision = 7;
    job.grants_closed = true;
    job.cancel_requested = true;
    job.lease_limit_at_ms = 9000;
    job.lease_changes = {{"client_lease_update", 1000, 2000, 8000}};
    const auto copy = job_from_json(to_json(job));
    EXPECT_EQ(copy.spec.script, job.spec.script);
    EXPECT_EQ(copy.status, JobStatus::FAILED);
    EXPECT_EQ(copy.error->code, "WORKLOAD_FAILED");
    EXPECT_TRUE(copy.dev_shell);
    EXPECT_EQ(copy.node_revision, 7);
    EXPECT_TRUE(copy.grants_closed);
    EXPECT_TRUE(copy.cancel_requested);
    ASSERT_EQ(copy.lease_changes.size(), 1);
    EXPECT_EQ(copy.lease_changes[0].new_deadline_at_ms, 8000);
    EXPECT_EQ(copy.lease_limit_at_ms, 9000);
}

TEST(Types, LegacyMetadataDefaultsNewSecurityFields) {
    JobRecord job;
    job.id = "job_0123456789abcdef0123456789abcdef";
    job.owner_id = "alice";
    job.spec = valid_spec();
    auto legacy = to_json(job);
    legacy.erase("node_revision");
    legacy.erase("grants_closed");
    legacy.erase("cancel_requested");
    legacy.erase("dev_shell");
    legacy.erase("lease_limit_at_ms");
    legacy.erase("lease_changes");
    const auto restored = job_from_json(legacy);
    EXPECT_EQ(restored.node_revision, 0);
    EXPECT_FALSE(restored.grants_closed);
    EXPECT_FALSE(restored.cancel_requested);
    EXPECT_FALSE(restored.dev_shell);
    EXPECT_TRUE(restored.lease_changes.empty());
}

TEST(Types, InvalidLimitsRejected) {
    auto spec = valid_spec();
    spec.gpu_count = 0;
    EXPECT_THROW(validate_job_spec(spec), std::invalid_argument);
    spec = valid_spec();
    spec.max_price_micros_per_hour = -1;
    EXPECT_THROW(validate_job_spec(spec), std::invalid_argument);
}

TEST(Types, TerminalStatesAreExhaustive) {
    EXPECT_TRUE(is_terminal(JobStatus::TIMED_OUT));
    EXPECT_TRUE(is_terminal(JobStatus::LOST));
    EXPECT_FALSE(is_terminal(JobStatus::RUNNING));
}

TEST(Security, CredentialComparisonHandlesAllConfiguredTokenLengths) {
    EXPECT_TRUE(secure_equals("bob-token-0123456789ab", "bob-token-0123456789ab"));
    EXPECT_FALSE(secure_equals("bob-token-0123456789ab", "alice-token-0123456789"));
    EXPECT_FALSE(secure_equals("short", "longer-token"));
}

TEST(Security, KnownHostsFormattingMatchesOpenSSHPortRules) {
    EXPECT_EQ(ssh_known_hosts_name("gpu.example", 22), "gpu.example");
    EXPECT_EQ(ssh_known_hosts_name("192.0.2.1", 22), "192.0.2.1");
    EXPECT_EQ(ssh_known_hosts_name("2001:db8::1", 22), "2001:db8::1");
    EXPECT_EQ(ssh_known_hosts_name("2001:db8::1", 2222), "[2001:db8::1]:2222");
    EXPECT_EQ(ssh_known_hosts_name("gpu.example", 2222), "[gpu.example]:2222");
}

TEST(Money, UsesCeilingWithoutFloatingPoint) {
    EXPECT_EQ(estimated_cost(1, 1), 1);
    EXPECT_EQ(estimated_cost(3600000, 2500000), 2500000);
    EXPECT_EQ(estimated_cost(0, 2500000), 0);
}
