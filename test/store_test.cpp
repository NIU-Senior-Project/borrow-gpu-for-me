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
