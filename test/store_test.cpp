#include <gtest/gtest.h>
#include "bgfm/store.hpp"
#include "bgfm/util.hpp"

using namespace bgfm;

TEST(Store, PersistsAndIsolatesIdempotencyKeys) {
    const auto directory = fs::temp_directory_path() / ("bgfm-store-test-" + random_hex(8));
    {
        Store store(directory);
        JobRecord job;
        job.id = "job_0123456789abcdef0123456789abcdef";
        job.owner_id = "alice";
        job.idempotency_key = "request-1234";
        job.spec.image = "fake";
        job.spec.script = "ok";
        store.put_job(job);
    }
    {
        Store store(directory);
        ASSERT_TRUE(store.job_by_idempotency_key("alice", "request-1234"));
        EXPECT_FALSE(store.job_by_idempotency_key("bob", "request-1234"));
        const auto info = fs::status(directory / "state.json").permissions();
        EXPECT_EQ(info & fs::perms::all, fs::perms::owner_read | fs::perms::owner_write);
    }
    fs::remove_all(directory);
}

TEST(Store, FailedPersistenceRollsBackVisibleMemoryAndPreservesSnapshot) {
    const auto directory = fs::temp_directory_path() / ("bgfm-store-rollback-" + random_hex(8));
    Store store(directory);
    JobRecord original;
    original.id = "job_0123456789abcdef0123456789abcdef";
    original.owner_id = "alice";
    original.spec.image = "fake";
    original.spec.script = "original";
    store.put_job(original);

    store.mutate_job(original.id, [](JobRecord& job) { job.spec.script = "before-failure"; });
    const auto backup = directory / "state.backup";
    const auto snapshot = directory / "state.json";
    fs::rename(snapshot, backup);
    fs::create_directory(snapshot);

    JobRecord rejected = original;
    rejected.id = "job_fedcba9876543210fedcba9876543210";
    rejected.spec.script = "must-not-be-visible";
    EXPECT_THROW(store.put_job(rejected), std::runtime_error);
    EXPECT_FALSE(store.job(rejected.id));
    EXPECT_THROW(store.mutate_job(original.id,
        [](JobRecord& job) { job.spec.script = "also-rolled-back"; }), std::runtime_error);
    ASSERT_TRUE(store.job(original.id));
    EXPECT_EQ(store.job(original.id)->spec.script, "before-failure");

    fs::remove(snapshot);
    fs::rename(backup, snapshot);
    Store reloaded(directory);
    ASSERT_TRUE(reloaded.job(original.id));
    EXPECT_EQ(reloaded.job(original.id)->spec.script, "before-failure");
    EXPECT_FALSE(reloaded.job(rejected.id));
    fs::remove_all(directory);
}
