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

TEST(Store, LocalCompareAndSwapCannotOverwriteCanceledJob) {
    const auto directory = fs::temp_directory_path() / ("bgfm-store-local-cas-" + random_hex(8));
    Store store(directory);
    JobRecord queued;
    queued.id = "job_0123456789abcdef0123456789abcdef";
    queued.owner_id = "alice";
    queued.spec.image = "fake:latest";
    queued.spec.script = "ok";
    queued.status = JobStatus::QUEUED;
    store.put_job(queued);

    ASSERT_TRUE(store.mutate_job_if(queued.id,
        [](const JobRecord& current) {
            return current.status == JobStatus::QUEUED && current.node_id.empty();
        },
        [](JobRecord& current) {
            current.cancel_requested = true;
            current.status = JobStatus::CANCELED;
            current.finished_at_ms = 100;
            current.updated_at_ms = 100;
        }));
    EXPECT_FALSE(store.mutate_job_if(queued.id,
        [](const JobRecord& current) {
            return current.status == JobStatus::QUEUED && current.node_id.empty() &&
                !current.cancel_requested;
        },
        [](JobRecord& current) {
            current.status = JobStatus::DISPATCHING;
            current.node_id = "node_0123456789abcdef0123456789abcdef";
        }));
    const auto current = store.job(queued.id);
    ASSERT_TRUE(current);
    EXPECT_EQ(current->status, JobStatus::CANCELED);
    EXPECT_TRUE(current->cancel_requested);
    EXPECT_TRUE(current->node_id.empty());
    fs::remove_all(directory);
}

TEST(Store, NodeRevisionsRejectStaleAndTerminalResurrections) {
    const auto directory = fs::temp_directory_path() / ("bgfm-store-revisions-" + random_hex(8));
    Store store(directory);
    JobRecord current;
    current.id = "job_0123456789abcdef0123456789abcdef";
    current.owner_id = "alice";
    current.node_id = "node_0123456789abcdef0123456789abcdef";
    current.dev_shell = true;
    current.status = JobStatus::RUNNING;
    current.spec.image = "fake:latest";
    current.spec.script = "keepalive";
    current.accepted_price_micros_per_hour = 3600000;
    current.created_at_ms = 1000;
    current.started_at_ms = 10000;
    current.deadline_at_ms = 15000;
    current.node_revision = 10;
    current.cancel_requested = true;
    store.put_job(current);

    auto newer_lease = current;
    newer_lease.cancel_requested = false;  // A node response must not erase manager intent.
    newer_lease.node_revision = 11;
    newer_lease.deadline_at_ms = 25000;
    newer_lease.lease_changes = {{"client_lease_update", 11000, 15000, 25000}};
    ASSERT_EQ(store.merge_node_job(current, newer_lease).status, NodeJobMergeStatus::APPLIED);
    EXPECT_EQ(store.job(current.id)->deadline_at_ms, 25000);
    EXPECT_TRUE(store.job(current.id)->cancel_requested);

    auto terminal = newer_lease;
    terminal.node_revision = 12;
    terminal.status = JobStatus::SUCCEEDED;
    terminal.finished_at_ms = 22000;
    terminal.updated_at_ms = 22000;
    terminal.runtime_ms = 12000;
    terminal.grants_closed = true;
    ASSERT_EQ(store.merge_node_job(newer_lease, terminal).status, NodeJobMergeStatus::APPLIED);
    ASSERT_TRUE(store.usage(current.id));
    EXPECT_EQ(store.usage(current.id)->estimated_cost_micros, 12000);
    const auto coherent = store.job_snapshot(current.id);
    ASSERT_TRUE(coherent && coherent->usage);
    EXPECT_EQ(coherent->job.status, JobStatus::SUCCEEDED);

    // Even a forged/delayed higher revision cannot resurrect a terminal
    // manager state or change the immutable terminal ledger.
    auto resurrect = terminal;
    resurrect.node_revision = 99;
    resurrect.status = JobStatus::RUNNING;
    resurrect.deadline_at_ms = 99000;
    resurrect.finished_at_ms = 0;
    resurrect.runtime_ms = 0;
    resurrect.grants_closed = false;
    const auto blocked = store.merge_node_job(terminal, resurrect);
    EXPECT_EQ(blocked.status, NodeJobMergeStatus::UNCHANGED);
    EXPECT_EQ(store.job(current.id)->status, JobStatus::SUCCEEDED);
    EXPECT_EQ(store.job(current.id)->deadline_at_ms, 25000);
    EXPECT_EQ(store.usage(current.id)->runtime_ms, 12000);

    auto old = newer_lease;
    old.node_revision = 11;
    const auto before = store.job(current.id);
    store.mutate_job(current.id, [](JobRecord& job) { job.status = JobStatus::RUNNING; });
    const auto stale = store.merge_node_job(*before, old);
    EXPECT_EQ(stale.status, NodeJobMergeStatus::STALE);
    EXPECT_EQ(store.job(current.id)->status, JobStatus::RUNNING);
    EXPECT_EQ(store.job(current.id)->deadline_at_ms, 25000);
    fs::remove_all(directory);
}

TEST(Store, ReconcileUsageRepairsInterruptedTerminalLedgerCommit) {
    const auto directory = fs::temp_directory_path() / ("bgfm-store-reconcile-" + random_hex(8));
    JobRecord terminal;
    terminal.id = "job_0123456789abcdef0123456789abcdef";
    terminal.owner_id = "alice";
    terminal.spec.image = "fake";
    terminal.spec.script = "ok";
    terminal.status = JobStatus::FAILED;
    terminal.started_at_ms = 1000;
    terminal.finished_at_ms = 2001;
    terminal.runtime_ms = 999;
    terminal.accepted_price_micros_per_hour = 1;
    {
        Store store(directory);
        store.put_job(terminal);  // Simulates a crash before the separate ledger commit.
        EXPECT_FALSE(store.usage(terminal.id));
    }
    {
        Store reloaded(directory);
        EXPECT_EQ(reloaded.reconcile_usage(), 1);
        ASSERT_TRUE(reloaded.usage(terminal.id));
        EXPECT_EQ(reloaded.usage(terminal.id)->runtime_ms, 999);
        EXPECT_EQ(reloaded.usage(terminal.id)->estimated_cost_micros, 1);
        EXPECT_EQ(reloaded.reconcile_usage(), 0);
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
