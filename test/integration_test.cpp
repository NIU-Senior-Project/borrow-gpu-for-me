#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include "bgfm/manager.hpp"
#include "bgfm/node.hpp"

using namespace bgfm;

namespace {
void require_status(const HttpResult& result, int expected) {
    ASSERT_TRUE(result.network_ok) << result.body;
    ASSERT_EQ(result.status, expected) << result.body;
}

JobSpec spec(std::string script = "echo ok") {
    JobSpec value;
    value.image = "fake:latest";
    value.script = std::move(script);
    value.max_runtime_seconds = 5;
    value.queue_timeout_seconds = 3;
    value.max_price_micros_per_hour = 100;
    return value;
}

class Cluster : public ::testing::Test {
protected:
    void SetUp() override {
        root = fs::temp_directory_path() / ("bgfm-integration-" + random_hex(8));
        manager_config.state_directory = (root / "manager").string();
        manager_config.bind_port = 0;
        manager_config.join_token = "0123456789abcdef0123456789abcdef";
        manager_config.users = {{"alice", "alice-token-0123456789", {"user"}},
                                {"bob", "bob-token-0123456789ab", {"user"}},
                                {"admin", "admin-token-0123456789", {"admin"}}};
        manager_config.heartbeat_lease_ms = 600;
        manager_config.lost_after_ms = 1600;
        manager_config.poll_interval_ms = 20;
        manager = std::make_unique<ManagerService>(manager_config);
        manager->start();
        manager_url = manager->base_url();
        start_node(2);
    }

    void start_node(int gpu_count) {
        NodeConfig config;
        config.manager_url = manager_url;
        config.bind_port = 0;
        config.state_directory = (root / "node").string();
        config.node_name = "test-node";
        config.owner_id = "alice";
        config.join_token = manager_config.join_token;
        config.initial_price_micros_per_hour = 100;
        config.currency = "USD";
        config.runner.backend = "fake";
        config.runner.fake_delay_ms = 40;
        for (int i = 0; i < gpu_count; ++i)
            config.devices.push_back({"gpu" + std::to_string(i), "AMD", "Test GPU", 8192, "/dev/null"});
        node = std::make_unique<NodeService>(config);
        node->start();
        node_id = node->node_id();
    }

    void TearDown() override {
        if (node) node->stop();
        if (manager) manager->stop();
        node.reset();
        manager.reset();
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }

    ApiClient alice() { return ApiClient(manager_url, "alice-token-0123456789"); }
    ApiClient bob() { return ApiClient(manager_url, "bob-token-0123456789ab"); }

    JobRecord submit(const JobSpec& value, const std::string& key = "integration-key-0001") {
        const auto result = alice().post("/v1/jobs", json(value), key + random_hex(4));
        require_status(result, 202);
        return job_from_json(result.json());
    }

    JobRecord wait_terminal(const std::string& id, int timeout_ms = 5000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto result = alice().get("/v1/jobs/" + id);
            require_status(result, 200);
            auto job = job_from_json(result.json());
            if (is_terminal(job.status)) return job;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        throw std::runtime_error("job did not reach terminal state: " + id);
    }

    fs::path root;
    ManagerConfig manager_config;
    std::unique_ptr<ManagerService> manager;
    std::unique_ptr<NodeService> node;
    std::string manager_url;
    std::string node_id;
};

struct HttpServerThread {
    httplib::Server server;
    std::thread worker;
    ~HttpServerThread() {
        server.stop();
        if (worker.joinable()) worker.join();
    }
};
}  // namespace

TEST(ManagerDispatch, AssignedQueuedJobIsPolledPastItsQueueDeadline) {
    const auto root = fs::temp_directory_path() / ("bgfm-assigned-queued-" + random_hex(8));
    std::atomic<int> dispatches{0};
    std::atomic<int> status_polls{0};
    JobRecord assigned;
    std::mutex assigned_mutex;
    HttpServerThread fake_node;
    fake_node.server.Post("/v1/internal/jobs", [&](const httplib::Request& request, httplib::Response& response) {
        ++dispatches;
        std::lock_guard<std::mutex> lock(assigned_mutex);
        assigned = job_from_json(json::parse(request.body));
        assigned.status = JobStatus::QUEUED;
        assigned.node_id = "node_delayed";
        assigned.gpu_ids = {"gpu0"};
        response.status = 202;
        response.set_content(to_json(assigned).dump(), "application/json");
    });
    fake_node.server.Get(R"(/v1/internal/jobs/([^/]+))", [&](const httplib::Request&, httplib::Response& response) {
        ++status_polls;
        std::lock_guard<std::mutex> lock(assigned_mutex);
        auto current = assigned;
        if (now_ms() - assigned.updated_at_ms >= 1300) {
            current.status = JobStatus::SUCCEEDED;
            current.started_at_ms = assigned.updated_at_ms + 100;
            current.finished_at_ms = now_ms();
            current.runtime_ms = current.finished_at_ms - current.started_at_ms;
        }
        response.set_content(to_json(current).dump(), "application/json");
    });
    const auto port = fake_node.server.bind_to_any_port("127.0.0.1");
    ASSERT_GT(port, 0);
    fake_node.worker = std::thread([&] { fake_node.server.listen_after_bind(); });

    ManagerConfig config;
    config.state_directory = (root / "manager").string();
    config.bind_port = 0;
    config.poll_interval_ms = 20;
    config.users = {{"alice", "alice-token-0123456789", {"user"}}};
    ManagerService manager(config);
    manager.start();
    NodeRecord node;
    node.id = "node_delayed";
    node.token = "delayed-node-token";
    node.name = "delayed-ack-node";
    node.callback_url = "http://127.0.0.1:" + std::to_string(port);
    node.owner_id = "alice";
    node.devices = {{"gpu0", "AMD", "Test GPU", 8192, "/dev/null"}};
    node.last_heartbeat_ms = now_ms();
    node.lease_expires_ms = node.last_heartbeat_ms + 5000;
    manager.store().put_node(node);

    auto value = spec();
    value.queue_timeout_seconds = 1;
    ApiClient client(manager.base_url(), "alice-token-0123456789");
    const auto submitted = client.post("/v1/jobs", json(value), "assigned-queued-key");
    require_status(submitted, 202);
    auto job = job_from_json(submitted.json());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!is_terminal(job.status) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const auto current = client.get("/v1/jobs/" + job.id);
        require_status(current, 200);
        job = job_from_json(current.json());
    }
    EXPECT_EQ(job.status, JobStatus::SUCCEEDED) << to_json(job).dump();
    EXPECT_EQ(job.error.has_value(), false);
    EXPECT_EQ(dispatches.load(), 1);
    EXPECT_GT(status_polls.load(), 0);
    EXPECT_TRUE(manager.store().usage(job.id).has_value());
    manager.stop();
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

TEST_F(Cluster, AuthenticatedSanitizedNodesAndMetrics) {
    require_status(ApiClient(manager_url).get("/v1/nodes"), 401);
    const auto nodes = alice().get("/v1/nodes");
    require_status(nodes, 200);
    const auto listed = nodes.json().at("nodes").at(0);
    EXPECT_EQ(listed.at("node_id"), node_id);
    EXPECT_TRUE(listed.at("online"));
    EXPECT_FALSE(listed.contains("node_token"));
    require_status(alice().get("/v1/metrics"), 403);
    require_status(ApiClient(manager_url, "admin-token-0123456789").get("/v1/metrics"), 200);
    const auto identity = read_json_file(root / "node" / "identity.json");
    const auto token = identity.at("node_token").get<std::string>();
    require_status(ApiClient(node->callback_url(), manager_config.join_token).get(
        "/v1/internal/jobs/job_0123456789abcdef0123456789abcdef"), 401);
    EXPECT_EQ(token.size(), 64);
}

TEST_F(Cluster, SuccessLogsArtifactsOwnershipAndUsage) {
    const auto bob_nodes = bob().get("/v1/nodes");
    require_status(bob_nodes, 200);
    const auto queued = submit(spec("echo \"quoted\"\nnewline"));
    const auto repeated = alice().post("/v1/jobs", json(queued.spec), queued.idempotency_key);
    require_status(repeated, 200);
    EXPECT_EQ(job_from_json(repeated.json()).id, queued.id);
    auto conflict = queued.spec;
    conflict.script = "different";
    require_status(alice().post("/v1/jobs", json(conflict), queued.idempotency_key), 409);

    const auto job = wait_terminal(queued.id);
    EXPECT_EQ(job.status, JobStatus::SUCCEEDED) << to_json(job).dump();
    ASSERT_EQ(job.gpu_ids.size(), 1);
    EXPECT_EQ(job.gpu_ids[0], "gpu0");
    ASSERT_EQ(job.artifacts.size(), 1);
    EXPECT_EQ(job.artifacts[0].name, "result.txt");
    EXPECT_EQ(job.artifacts[0].sha256.size(), 64);

    const auto log = alice().get("/v1/jobs/" + job.id + "/logs?cursor=0&max_bytes=4");
    require_status(log, 200);
    EXPECT_EQ(log.json().at("data"), "FAKE");
    EXPECT_EQ(log.json().at("next_cursor"), 4);
    const auto remainder = alice().get("/v1/jobs/" + job.id + "/logs?cursor=4&max_bytes=65536");
    require_status(remainder, 200);
    EXPECT_TRUE(remainder.json().at("terminal"));
    const auto text = log.json().at("data").get<std::string>() + remainder.json().at("data").get<std::string>();
    EXPECT_NE(text.find("allocated_devices=gpu0"), std::string::npos);

    const auto artifact = alice().get("/v1/jobs/" + job.id + "/artifacts/result.txt");
    require_status(artifact, 200);
    EXPECT_NE(artifact.body.find("fake result"), std::string::npos);
    require_status(bob().get("/v1/jobs/" + job.id), 404);
    require_status(bob().get("/v1/jobs/" + job.id + "/logs"), 404);
    require_status(bob().get("/v1/jobs/" + job.id + "/artifacts/result.txt"), 404);
    const auto usage = alice().get("/v1/usage/" + job.id);
    require_status(usage, 200);
    EXPECT_EQ(usage.json().at("unit_price_micros_per_hour"), 100);
    EXPECT_GE(usage.json().at("estimated_cost_micros").get<std::int64_t>(), 1);
}

TEST_F(Cluster, ExitStatusTimeoutCancellationAndDeviceReuse) {
    const auto failed = wait_terminal(submit(spec("FAIL")).id);
    EXPECT_EQ(failed.status, JobStatus::FAILED);
    ASSERT_TRUE(failed.error);
    EXPECT_EQ(failed.error->code, "WORKLOAD_FAILED");
    EXPECT_NE(failed.error->message.find("7"), std::string::npos);

    auto timeout_spec = spec("SLEEP");
    timeout_spec.max_runtime_seconds = 1;
    const auto timeout = wait_terminal(submit(std::move(timeout_spec)).id);
    EXPECT_EQ(timeout.status, JobStatus::TIMED_OUT);
    EXPECT_EQ(timeout.error->code, "EXECUTION_TIMEOUT");

    auto cancel_spec = spec("SLEEP");
    cancel_spec.max_runtime_seconds = 10;
    const auto running = submit(std::move(cancel_spec));
    const auto cancellation = alice().post("/v1/jobs/" + running.id + "/cancel", json::object());
    ASSERT_TRUE(cancellation.network_ok);
    ASSERT_TRUE(cancellation.status == 200 || cancellation.status == 202) << cancellation.body;
    const auto canceled = wait_terminal(running.id);
    EXPECT_EQ(canceled.status, JobStatus::CANCELED);

    const auto reused = wait_terminal(submit(spec()).id);
    EXPECT_EQ(reused.status, JobStatus::SUCCEEDED);
    ASSERT_EQ(reused.gpu_ids.size(), 1);
    EXPECT_EQ(reused.gpu_ids[0], "gpu0");
}

TEST_F(Cluster, NoEligibleGpuFailsAtQueueDeadlineInsteadOfPollingForever) {
    auto impossible = spec();
    impossible.gpu_model = "not installed";
    impossible.queue_timeout_seconds = 1;
    const auto job = wait_terminal(submit(std::move(impossible)).id);
    EXPECT_EQ(job.status, JobStatus::FAILED);
    ASSERT_TRUE(job.error);
    EXPECT_EQ(job.error->code, "QUEUE_DEADLINE_EXCEEDED");
}

TEST_F(Cluster, OwnerDrainAndPriceUpdatesAreAuthorized) {
    require_status(bob().patch("/v1/nodes/" + node_id, json{{"draining", true}}), 403);
    require_status(alice().patch("/v1/nodes/" + node_id,
        json{{"draining", true}, {"price_micros_per_hour", 1000}, {"currency", "USD"}}), 200);
    auto queued = spec();
    queued.max_price_micros_per_hour = 100;
    queued.queue_timeout_seconds = 1;
    const auto rejected = wait_terminal(submit(std::move(queued)).id);
    EXPECT_EQ(rejected.status, JobStatus::FAILED);
    EXPECT_EQ(rejected.error->code, "QUEUE_DEADLINE_EXCEEDED");
    require_status(alice().patch("/v1/nodes/" + node_id,
        json{{"draining", false}, {"price_micros_per_hour", 100}}), 200);
}

TEST_F(Cluster, FragmentedHttpBodyIsFramedByContentLength) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(fd, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(manager->bound_port());
    ASSERT_EQ(inet_pton(AF_INET, "127.0.0.1", &address.sin_addr), 1);
    ASSERT_EQ(connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    const std::string body = json(spec("echo fragmented\n\"done\"")).dump();
    std::string headers = "POST /v1/jobs HTTP/1.1\r\nHost: 127.0.0.1\r\n"
        "Authorization: Bearer alice-token-0123456789\r\n"
        "Idempotency-Key: fragmented-123456\r\nContent-Type: application/json\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
    ASSERT_EQ(send(fd, headers.data(), headers.size(), 0), static_cast<ssize_t>(headers.size()));
    for (std::size_t offset = 0; offset < body.size(); offset += 3) {
        const auto amount = std::min<std::size_t>(3, body.size() - offset);
        ASSERT_EQ(send(fd, body.data() + offset, amount, 0), static_cast<ssize_t>(amount));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::string response;
    char buffer[4096];
    ssize_t count;
    while ((count = recv(fd, buffer, sizeof(buffer), 0)) > 0) response.append(buffer, count);
    close(fd);
    EXPECT_NE(response.find("HTTP/1.1 202"), std::string::npos) << response;
    const auto json_position = response.find("\r\n\r\n");
    ASSERT_NE(json_position, std::string::npos);
    const auto job = job_from_json(json::parse(response.substr(json_position + 4)));
    EXPECT_EQ(wait_terminal(job.id).status, JobStatus::SUCCEEDED);
}

TEST_F(Cluster, ManagerRestartReattachesToRunningJob) {
    auto value = spec("SLEEP");
    value.max_runtime_seconds = 10;
    const auto submitted = submit(std::move(value));
    JobRecord running;
    for (int attempt = 0; attempt < 100; ++attempt) {
        running = job_from_json(alice().get("/v1/jobs/" + submitted.id).json());
        if (running.status == JobStatus::RUNNING) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ASSERT_EQ(running.status, JobStatus::RUNNING);
    const int port = manager->bound_port();
    manager->stop();
    manager.reset();
    manager_config.bind_port = port;
    manager = std::make_unique<ManagerService>(manager_config);
    manager->start();
    ASSERT_EQ(manager_url, manager->base_url());
    const auto cancellation = alice().post("/v1/jobs/" + submitted.id + "/cancel", json::object());
    ASSERT_TRUE(cancellation.network_ok);
    ASSERT_TRUE(cancellation.status == 200 || cancellation.status == 202);
    EXPECT_EQ(wait_terminal(submitted.id).status, JobStatus::CANCELED);
}

TEST_F(Cluster, LostNodeProducesExplicitTerminalStateAndUsage) {
    auto value = spec("SLEEP");
    value.max_runtime_seconds = 10;
    const auto submitted = submit(std::move(value));
    JobRecord running;
    for (int attempt = 0; attempt < 100; ++attempt) {
        running = job_from_json(alice().get("/v1/jobs/" + submitted.id).json());
        if (running.status == JobStatus::RUNNING) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ASSERT_EQ(running.status, JobStatus::RUNNING);
    ASSERT_TRUE(manager->store().mutate_node(node_id, [](NodeRecord& current) {
        current.callback_url = "http://127.0.0.1:1";
    }));
    const auto lost = wait_terminal(submitted.id, 6000);
    EXPECT_EQ(lost.status, JobStatus::LOST);
    ASSERT_TRUE(lost.error);
    EXPECT_EQ(lost.error->code, "NODE_CONTACT_LOST");
    const auto usage = alice().get("/v1/usage/" + submitted.id);
    require_status(usage, 200);
    EXPECT_GE(usage.json().at("runtime_ms").get<std::int64_t>(), 0);
}

TEST(ManagerReadiness, PersistentBackgroundFailureCannotRemainReady) {
    const auto root = fs::temp_directory_path() / ("bgfm-readiness-" + random_hex(8));
    ManagerConfig config;
    config.bind_port = 0;
    config.state_directory = (root / "manager").string();
    config.poll_interval_ms = 20;
    config.users = {{"alice", "alice-token-0123456789", {"user"}}};
    ManagerService manager(config);
    manager.start();
    ApiClient client(manager.base_url(), "alice-token-0123456789");
    require_status(client.get("/readyz"), 200);
    auto value = spec();
    value.queue_timeout_seconds = 1;
    require_status(client.post("/v1/jobs", json(value), "readiness-storage-test"), 202);

    const auto snapshot = root / "manager" / "state.json";
    const auto backup = root / "manager" / "state.backup";
    fs::rename(snapshot, backup);
    fs::create_directory(snapshot);
    bool not_ready = false;
    for (int attempt = 0; attempt < 200 && !not_ready; ++attempt) {
        const auto ready = client.get("/readyz");
        ASSERT_TRUE(ready.network_ok) << ready.body;
        not_ready = ready.status == 503;
        if (!not_ready) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_TRUE(not_ready);
    manager.stop();
    fs::remove(snapshot);
    fs::rename(backup, snapshot);
    Store reloaded(config.state_directory);
    ASSERT_EQ(reloaded.jobs().size(), 1);
    EXPECT_EQ(reloaded.jobs()[0].status, JobStatus::QUEUED);
    fs::remove_all(root);
}

TEST(NodeRecovery, UnfinishedPersistedMetadataBecomesFailed) {
    const auto root = fs::temp_directory_path() / ("bgfm-recovery-" + random_hex(8));
    JobRecord job;
    job.id = "job_0123456789abcdef0123456789abcdef";
    job.owner_id = "alice";
    job.spec = spec();
    job.status = JobStatus::RUNNING;
    job.started_at_ms = now_ms() - 100;
    secure_create_directories(root / "jobs" / job.id / "sandbox");
    atomic_write_file(root / "jobs" / job.id / "metadata.json", to_json(job).dump());
    NodeConfig config;
    config.runner.backend = "fake";
    config.devices = {{"gpu0", "AMD", "Test GPU", 8192, "/dev/null"}};
    NodeSupervisor supervisor(root, config.devices, make_runner(config.runner), config);
    const auto recovered = supervisor.get(job.id);
    ASSERT_TRUE(recovered);
    EXPECT_EQ(recovered->status, JobStatus::FAILED);
    ASSERT_TRUE(recovered->error);
    EXPECT_EQ(recovered->error->code, "NODE_RESTARTED");
    fs::remove_all(root);
}

TEST(SecurityBoundary, RemotePlaintextRequiresExplicitOverride) {
    ManagerConfig config;
    config.bind_host = "0.0.0.0";
    config.state_directory = (fs::temp_directory_path() / ("bgfm-security-" + random_hex(8))).string();
    config.users = {{"admin", "admin-token-0123456789", {"admin"}}};
    ManagerService manager(config);
    EXPECT_THROW(manager.start(), std::invalid_argument);
    fs::remove_all(config.state_directory);
}
