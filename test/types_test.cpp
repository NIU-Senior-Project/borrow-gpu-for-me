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
    const auto copy = job_from_json(to_json(job));
    EXPECT_EQ(copy.spec.script, job.spec.script);
    EXPECT_EQ(copy.status, JobStatus::FAILED);
    EXPECT_EQ(copy.error->code, "WORKLOAD_FAILED");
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

TEST(Money, UsesCeilingWithoutFloatingPoint) {
    EXPECT_EQ(estimated_cost(1, 1), 1);
    EXPECT_EQ(estimated_cost(3600000, 2500000), 2500000);
    EXPECT_EQ(estimated_cost(0, 2500000), 0);
}
