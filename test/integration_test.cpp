#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "bgfm/dev_shell.hpp"
#include "bgfm/manager.hpp"
#include "bgfm/node.hpp"

using namespace bgfm;

namespace {
void require_status(const HttpResult& result, int expected) {
    ASSERT_TRUE(result.network_ok) << result.body;
    ASSERT_EQ(result.status, expected) << result.body;
}

void require_cancellation_recorded(const HttpResult& result) {
    ASSERT_TRUE(result.network_ok) << result.body;
    if (result.status == 503) {
        EXPECT_EQ(result.json().at("error").at("code"), "CANCEL_NOT_CONFIRMED");
        EXPECT_TRUE(result.json().at("error").at("retryable"));
        return;
    }
    ASSERT_TRUE(result.status == 200 || result.status == 202) << result.body;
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

std::string test_public_key() {
    return "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAI" + std::string(43, 'A');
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
        secure_create_directories(root / "ssh-home" / ".ssh");
        config.initial_price_micros_per_hour = 100;
        config.currency = "USD";
        config.runner.backend = "fake";
        config.runner.podman_binary = "/bin/false";
        config.runner.fake_delay_ms = 40;
        config.dev_shell.enabled = true;
        config.dev_shell.ssh_host = "127.0.0.1";
        config.dev_shell.ssh_port = 22;
        config.dev_shell.ssh_user = "bgfm-test";
        config.dev_shell.ssh_host_public_key = test_public_key();
        config.dev_shell.authorized_keys_file = (root / "ssh-home" / ".ssh" / "authorized_keys").string();
        config.dev_shell.agent_binary = "/bin/false";
        config.dev_shell.config_path = (root / "node.json").string();
        config.dev_shell.max_session_seconds = 30;
        config.dev_shell.grant_seconds = 30;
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

    JobRecord wait_running(const std::string& id, int timeout_ms = 5000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto result = alice().get("/v1/jobs/" + id);
            require_status(result, 200);
            auto job = job_from_json(result.json());
            if (job.status == JobStatus::RUNNING) return job;
            if (is_terminal(job.status)) throw std::runtime_error("job terminated before RUNNING: " + to_json(job).dump());
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        throw std::runtime_error("job did not reach RUNNING state: " + id);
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
        assigned.node_revision = 1;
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
            current.node_revision = 2;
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

TEST(ManagerDispatch, CancellationBeforeDelayedDispatchAckCannotOrphanNodeJob) {
    const auto root = fs::temp_directory_path() / ("bgfm-cancel-dispatch-race-" + random_hex(8));
    std::atomic<int> dispatches{0};
    std::atomic<int> cancellations{0};
    std::mutex mutex;
    std::condition_variable changed;
    bool dispatch_started = false;
    bool release_dispatch = false;
    bool dispatch_accepted = false;
    JobRecord remote;
    HttpServerThread fake_node;
    fake_node.server.new_task_queue = [] { return new httplib::ThreadPool(4); };
    fake_node.server.Post("/v1/internal/jobs", [&](const httplib::Request& request, httplib::Response& response) {
        ++dispatches;
        std::unique_lock<std::mutex> lock(mutex);
        remote = job_from_json(json::parse(request.body));
        remote.status = JobStatus::RUNNING;
        remote.node_revision = 2;
        remote.node_id = "node_cancel_race";
        remote.gpu_ids = {"gpu0"};
        remote.started_at_ms = now_ms();
        dispatch_started = true;
        changed.notify_all();
        changed.wait(lock, [&] { return release_dispatch; });
        dispatch_accepted = true;
        response.status = 202;
        response.set_content(to_json(remote).dump(), "application/json");
    });
    fake_node.server.Post(R"(/v1/internal/jobs/([^/]+)/cancel)", [&](const httplib::Request&, httplib::Response& response) {
        ++cancellations;
        std::lock_guard<std::mutex> lock(mutex);
        // The first cancel deliberately wins before the blocked dispatch ACK.
        if (!dispatch_accepted) {
            send_error(response, 404, "JOB_NOT_FOUND", "job does not exist on node");
            return;
        }
        remote.status = JobStatus::CANCELED;
        ++remote.node_revision;
        remote.finished_at_ms = now_ms();
        remote.updated_at_ms = remote.finished_at_ms;
        remote.runtime_ms = std::max<std::int64_t>(1, remote.finished_at_ms - remote.started_at_ms);
        send_json(response, 200, to_json(remote));
    });
    fake_node.server.Get(R"(/v1/internal/jobs/([^/]+))", [&](const httplib::Request&, httplib::Response& response) {
        std::lock_guard<std::mutex> lock(mutex);
        send_json(response, 200, to_json(remote));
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
    node.id = "node_cancel_race";
    node.token = "cancel-race-node-token";
    node.name = "cancel-race-node";
    node.callback_url = "http://127.0.0.1:" + std::to_string(port);
    node.owner_id = "alice";
    node.devices = {{"gpu0", "AMD", "Test GPU", 8192, "/dev/null"}};
    node.last_heartbeat_ms = now_ms();
    node.lease_expires_ms = node.last_heartbeat_ms + 10000;
    manager.store().put_node(node);

    ApiClient client(manager.base_url(), "alice-token-0123456789");
    const auto submitted = client.post("/v1/jobs", json(spec()), "cancel-dispatch-race-key");
    require_status(submitted, 202);
    const auto id = submitted.json().at("job_id").get<std::string>();
    {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait_for(lock, std::chrono::seconds(3), [&] { return dispatch_started; });
    }
    const auto early_cancel = client.post("/v1/jobs/" + id + "/cancel", json::object());
    {
        std::lock_guard<std::mutex> lock(mutex);
        release_dispatch = true;
    }
    changed.notify_all();
    require_status(early_cancel, 503);
    EXPECT_EQ(early_cancel.json().at("error").at("code"), "CANCEL_NOT_CONFIRMED");

    JobRecord final;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!is_terminal(final.status) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const auto current = client.get("/v1/jobs/" + id);
        require_status(current, 200);
        final = job_from_json(current.json());
    }
    EXPECT_EQ(final.status, JobStatus::CANCELED) << to_json(final).dump();
    EXPECT_TRUE(final.cancel_requested);
    EXPECT_EQ(dispatches.load(), 1);
    EXPECT_GE(cancellations.load(), 2);
    ASSERT_TRUE(manager.store().usage(id));
    EXPECT_GT(manager.store().usage(id)->runtime_ms, 0);
    manager.stop();
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

TEST(ManagerPolling, StaleLostDecisionDoesNotCancelNewlyLeasedDevShell) {
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    ASSERT_EQ(listen(listener, 8), 0);
    socklen_t address_size = sizeof(address);
    ASSERT_EQ(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_size), 0);
    const int port = ntohs(address.sin_port);

    std::atomic<bool> stop_server{false};
    std::atomic<int> cancellations{0};
    std::mutex mutex;
    std::condition_variable changed;
    bool first_request = false;
    bool release_first = false;
    std::thread server([&] {
        int request_number = 0;
        while (!stop_server.load()) {
            pollfd readable{listener, POLLIN, 0};
            if (poll(&readable, 1, 20) <= 0) continue;
            const int connection = accept(listener, nullptr, nullptr);
            if (connection < 0) continue;
            std::string request;
            char buffer[2048];
            while (request.find("\r\n\r\n") == std::string::npos) {
                pollfd input{connection, POLLIN, 0};
                if (poll(&input, 1, 2000) <= 0) break;
                const auto count = recv(connection, buffer, sizeof(buffer), 0);
                if (count <= 0) break;
                request.append(buffer, static_cast<std::size_t>(count));
            }
            ++request_number;
            if (request.rfind("POST ", 0) == 0 && request.find("/cancel HTTP/") != std::string::npos)
                ++cancellations;
            if (request_number == 1) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    first_request = true;
                }
                changed.notify_all();
                std::unique_lock<std::mutex> lock(mutex);
                changed.wait_for(lock, std::chrono::seconds(3),
                    [&] { return release_first || stop_server.load(); });
            }
            // No HTTP response: the manager must take its network-failure path.
            shutdown(connection, SHUT_RDWR);
            close(connection);
        }
    });

    const auto root = fs::temp_directory_path() / ("bgfm-stale-lost-" + random_hex(8));
    ManagerConfig config;
    config.state_directory = (root / "manager").string();
    config.bind_port = 0;
    config.poll_interval_ms = 5;
    config.lost_after_ms = 60000;
    config.users = {{"alice", "stale-lost-user-token", {"user"}}};
    ManagerService manager(config);
    NodeRecord node;
    node.id = "node_stale_lost";
    node.token = "stale-lost-node-token";
    node.name = "stale-lost-node";
    node.callback_url = "http://127.0.0.1:" + std::to_string(port);
    node.owner_id = "alice";
    node.lease_expires_ms = now_ms() + 60000;
    manager.store().put_node(node);
    JobRecord job;
    job.id = "job_0123456789abcdef0123456789abcdef";
    job.owner_id = "alice";
    job.node_id = node.id;
    job.spec = spec();
    job.dev_shell = true;
    job.status = JobStatus::RUNNING;
    job.started_at_ms = now_ms() - 61000;
    job.created_at_ms = job.started_at_ms;
    job.updated_at_ms = now_ms() - 60001;
    job.node_revision = 2;
    manager.store().put_job(job);
    manager.start();

    {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait_for(lock, std::chrono::seconds(3), [&] { return first_request; });
    }
    EXPECT_TRUE(first_request);
    // Represents a successful, newer lease PATCH while the stale GET is held.
    manager.store().mutate_job(job.id, [&](JobRecord& current) {
        current.node_revision = 3;
        current.updated_at_ms = now_ms();
        current.deadline_at_ms = current.updated_at_ms + 30000;
    });
    {
        std::lock_guard<std::mutex> lock(mutex);
        release_first = true;
    }
    changed.notify_all();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    EXPECT_EQ(cancellations.load(), 0);
    const auto current = manager.store().job(job.id);
    ASSERT_TRUE(current);
    EXPECT_EQ(current->status, JobStatus::RUNNING);
    EXPECT_EQ(current->node_revision, 3);
    EXPECT_FALSE(manager.store().usage(job.id));

    manager.stop();
    {
        std::lock_guard<std::mutex> lock(mutex);
        stop_server.store(true);
    }
    changed.notify_all();
    close(listener);
    server.join();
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

TEST_F(Cluster, DevShellLeaseGrantBillingAndTerminalCleanup) {
    auto value = spec("client script must be replaced by a keepalive");
    value.max_runtime_seconds = 2;
    const auto created = alice().post("/v1/dev-shells", json(value), "dev-shell-integration-key");
    require_status(created, 202);
    const auto id = created.json().at("job_id").get<std::string>();
    EXPECT_TRUE(created.json().at("dev_shell"));
    EXPECT_NE(created.json().at("spec").at("script").get<std::string>().find("sleep 3600"), std::string::npos);
    const auto repeated = alice().post("/v1/dev-shells", json(value), "dev-shell-integration-key");
    require_status(repeated, 200);
    EXPECT_EQ(repeated.json().at("job_id"), id);
    auto running = wait_running(id);
    ASSERT_EQ(running.lease_changes.size(), 1);
    EXPECT_EQ(running.lease_limit_at_ms, running.started_at_ms + 30000);
    require_status(bob().patch("/v1/jobs/" + id + "/dev-shell/lease", json{{"seconds", 8}}), 404);
    require_status(bob().post("/v1/jobs/" + id + "/dev-shell/grants", json{{"public_key", test_public_key()}}), 404);
    require_status(alice().post("/v1/jobs/" + id + "/dev-shell/grants",
        json{{"public_key", "ssh-ed25519 not-a-key"}}), 400);

    const auto live = alice().get("/v1/jobs/" + id + "/billing");
    require_status(live, 200);
    EXPECT_EQ(live.json().at("record_type"), "live_estimate");
    EXPECT_EQ(live.json().at("unit_price_micros_per_hour"), 100);
    EXPECT_EQ(live.json().at("estimated_cost_micros").get<std::int64_t>(),
              estimated_cost(live.json().at("billable_runtime_ms"), 100));
    const auto old_deadline = running.deadline_at_ms;
    const auto extended = alice().patch("/v1/jobs/" + id + "/dev-shell/lease", json{{"seconds", 8}});
    require_status(extended, 200);
    running = job_from_json(extended.json());
    EXPECT_GT(running.deadline_at_ms, old_deadline);
    ASSERT_EQ(running.lease_changes.size(), 2);
    EXPECT_EQ(running.lease_changes.back().previous_deadline_at_ms, old_deadline);
    EXPECT_EQ(running.lease_changes.back().new_deadline_at_ms, running.deadline_at_ms);
    require_status(alice().patch("/v1/jobs/" + id + "/dev-shell/lease", json{{"seconds", 31}}), 400);
    const auto absolute_cap = alice().patch("/v1/jobs/" + id + "/dev-shell/lease", json{{"seconds", 30}});
    require_status(absolute_cap, 400);
    EXPECT_EQ(absolute_cap.json().at("error").at("code"), "DEV_LEASE_LIMIT");

    const auto auth_path = root / "ssh-home" / ".ssh" / "authorized_keys";
    secure_create_directories(auth_path.parent_path());
    write_private_file(auth_path, "ssh-ed25519 AAAA administrator\n", 0600);
    const auto grant = alice().post("/v1/jobs/" + id + "/dev-shell/grants",
        json{{"public_key", test_public_key() + " local-comment"}});
    require_status(grant, 400);  // The API deliberately accepts only canonical two-field keys.
    const auto granted = alice().post("/v1/jobs/" + id + "/dev-shell/grants",
        json{{"public_key", test_public_key()}});
    require_status(granted, 201);
    const auto grant_id = granted.json().at("grant_id").get<std::string>();
    EXPECT_EQ(granted.json().at("endpoint").at("ssh_host"), "127.0.0.1");
    EXPECT_EQ(granted.json().at("endpoint").at("max_session_seconds"), 30);
    const auto published = read_text_file(auth_path, 16384);
    EXPECT_NE(published.find("administrator"), std::string::npos);
    EXPECT_NE(published.find("restrict,pty,expiry-time="), std::string::npos);
    EXPECT_NE(published.find("--grant " + grant_id), std::string::npos);
    EXPECT_EQ(published.find("alice-token"), std::string::npos);
    const auto replacement = alice().post("/v1/jobs/" + id + "/dev-shell/grants",
        json{{"public_key", test_public_key()}});
    require_status(replacement, 201);
    const auto replacement_id = replacement.json().at("grant_id").get<std::string>();
    EXPECT_NE(replacement_id, grant_id);
    const auto after_replacement = read_text_file(auth_path, 16384);
    EXPECT_EQ(after_replacement.find(grant_id), std::string::npos);
    EXPECT_NE(after_replacement.find(replacement_id), std::string::npos);
    EXPECT_FALSE(fs::exists(root / "node" / "dev-shell-grants" / (grant_id + ".json")));
    EXPECT_TRUE(fs::exists(root / "node" / "dev-shell-grants" / (replacement_id + ".json")));

    // The old two-second deadline must not terminate a dynamically extended lease.
    std::this_thread::sleep_until(std::chrono::system_clock::from_time_t(0) +
        std::chrono::milliseconds(old_deadline + 250));
    const auto still_running = alice().get("/v1/jobs/" + id);
    require_status(still_running, 200);
    EXPECT_EQ(still_running.json().at("status"), "RUNNING") << still_running.body;
    require_cancellation_recorded(alice().post("/v1/jobs/" + id + "/cancel", json::object()));
    require_status(alice().post("/v1/jobs/" + id + "/dev-shell/grants",
        json{{"public_key", test_public_key()}}), 409);
    require_status(alice().patch("/v1/jobs/" + id + "/dev-shell/lease", json{{"seconds", 8}}), 409);
    const auto final = wait_terminal(id);
    EXPECT_EQ(final.status, JobStatus::CANCELED);
    const auto final_auth = read_text_file(auth_path, 16384);
    EXPECT_EQ(final_auth.find(grant_id), std::string::npos);
    EXPECT_EQ(final_auth.find(replacement_id), std::string::npos);
    EXPECT_NE(final_auth.find("administrator"), std::string::npos);
    const auto terminal_billing = alice().get("/v1/jobs/" + id + "/billing");
    require_status(terminal_billing, 200);
    EXPECT_EQ(terminal_billing.json().at("record_type"), "terminal_ledger");
    ASSERT_TRUE(terminal_billing.json().at("lease_changes").size() >= 2);
    const auto usage = alice().get("/v1/usage/" + id);
    require_status(usage, 200);
    EXPECT_EQ(terminal_billing.json().at("billable_runtime_ms"), usage.json().at("runtime_ms"));
    EXPECT_EQ(terminal_billing.json().at("estimated_cost_micros"), usage.json().at("estimated_cost_micros"));
}

TEST_F(Cluster, DevShellGrantsRejectBatchAndIdempotencyIncludesOperationKind) {
    auto dev_spec = spec("client script");
    const auto created = alice().post("/v1/dev-shells", json(dev_spec), "operation-kind-dev");
    require_status(created, 202);
    require_status(alice().post("/v1/jobs", created.json().at("spec"), "operation-kind-dev"), 409);
    const auto canceled = alice().post("/v1/jobs/" + created.json().at("job_id").get<std::string>() +
        "/cancel", json::object());
    require_cancellation_recorded(canceled);
    wait_terminal(created.json().at("job_id").get<std::string>());

    auto batch_spec = spec();
    batch_spec.script = "while :; do sleep 3600; done\n";
    const auto batch = alice().post("/v1/jobs", json(batch_spec), "operation-kind-batch");
    require_status(batch, 202);
    require_status(alice().post("/v1/dev-shells", batch.json().at("spec"), "operation-kind-batch"), 409);

    auto running_spec = spec("SLEEP");
    running_spec.max_runtime_seconds = 10;
    const auto running_batch = alice().post("/v1/jobs", json(running_spec), "ordinary-running-grant-rejection");
    require_status(running_batch, 202);
    const auto id = running_batch.json().at("job_id").get<std::string>();
    wait_running(id);
    require_status(alice().post("/v1/jobs/" + id + "/dev-shell/grants",
        json{{"public_key", test_public_key()}}), 409);
    const auto node_token = read_json_file(root / "node" / "identity.json").at("node_token").get<std::string>();
    require_status(ApiClient(node->callback_url(), node_token).post(
        "/v1/internal/jobs/" + id + "/dev-shell/grants", json{{"public_key", test_public_key()}}), 409);
    require_cancellation_recorded(alice().post("/v1/jobs/" + id + "/cancel", json::object()));
    EXPECT_EQ(wait_terminal(id).status, JobStatus::CANCELED);
}

TEST_F(Cluster, LeaseHistoryAndOutstandingGrantsRemainBounded) {
    auto value = spec();
    value.max_runtime_seconds = 30;
    const auto created = alice().post("/v1/dev-shells", json(value), "bounded-lease-history");
    require_status(created, 202);
    const auto id = created.json().at("job_id").get<std::string>();
    wait_running(id);
    for (int update = 0; update < 70; ++update) {
        const auto changed = alice().patch("/v1/jobs/" + id + "/dev-shell/lease", json{{"seconds", 5}});
        require_status(changed, 200);
    }
    const auto current = alice().get("/v1/jobs/" + id);
    require_status(current, 200);
    EXPECT_LE(current.json().at("lease_changes").size(), 64);
    for (int request = 0; request < 3; ++request) {
        const auto grant = alice().post("/v1/jobs/" + id + "/dev-shell/grants",
            json{{"public_key", test_public_key()}});
        require_status(grant, 201);
        std::size_t managed_lines = 0;
        std::istringstream lines(read_text_file(root / "ssh-home" / ".ssh" / "authorized_keys", 16384));
        std::string line;
        while (std::getline(lines, line)) {
            if (line.find("bgfm-dev-shell:grant_") != std::string::npos) ++managed_lines;
        }
        EXPECT_EQ(managed_lines, 1);
    }
    std::size_t grant_files = 0;
    for ([[maybe_unused]] const auto& item : fs::directory_iterator(root / "node" / "dev-shell-grants"))
        ++grant_files;
    EXPECT_EQ(grant_files, 1);
    require_cancellation_recorded(alice().post("/v1/jobs/" + id + "/cancel", json::object()));
    wait_terminal(id);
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
    require_cancellation_recorded(cancellation);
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
    require_cancellation_recorded(cancellation);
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

TEST(NodeRecovery, DevShellRecoveryRevokesAndPruningRemovesAuthorization) {
    const auto root = fs::temp_directory_path() / ("bgfm-dev-recovery-" + random_hex(8));
    NodeConfig config;
    config.state_directory = root.string();
    config.runner.backend = "fake";
    config.runner.podman_binary = "/bin/false";
    config.devices = {{"gpu0", "AMD", "Test GPU", 8192, "/dev/null"}};
    config.dev_shell.enabled = true;
    config.dev_shell.ssh_host = "127.0.0.1";
    config.dev_shell.ssh_user = "bgfm-test";
    config.dev_shell.ssh_host_public_key = test_public_key();
    config.dev_shell.authorized_keys_file = (root / "ssh" / "authorized_keys").string();
    config.dev_shell.agent_binary = "/bin/false";
    config.dev_shell.config_path = (root / "node.json").string();
    config.dev_shell.max_session_seconds = 30;
    auto relative = config;
    relative.state_directory = "data/node";
    EXPECT_THROW(validate_dev_shell_config(relative), std::invalid_argument);
    secure_create_directories(root / "jobs");
    secure_create_directories(root / "ssh");
    fs::permissions(root / "ssh", fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec,
                    fs::perm_options::replace);

    JobRecord job;
    job.id = "job_0123456789abcdef0123456789abcdef";
    job.owner_id = "alice";
    job.node_id = "node_0123456789abcdef0123456789abcdef";
    job.spec = spec();
    job.dev_shell = true;
    job.status = JobStatus::RUNNING;
    job.node_revision = 2;
    job.started_at_ms = now_ms() - 100;
    job.deadline_at_ms = now_ms() + 30000;
    secure_create_directories(root / "jobs" / job.id / "sandbox");
    atomic_write_file(root / "jobs" / job.id / "metadata.json", to_json(job).dump());
    const auto issued = issue_dev_shell_grant(config, job, test_public_key());
    EXPECT_TRUE(fs::exists(root / "dev-shell-grants" / (issued.id + ".json")));
    EXPECT_NE(read_text_file(config.dev_shell.authorized_keys_file, 16384).find(issued.id), std::string::npos);
    EXPECT_EQ(fs::status(root / "ssh").permissions() & fs::perms::all,
              fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec);

    {
        NodeSupervisor recovered(root, config.devices, make_runner(config.runner), config);
        const auto state = recovered.get(job.id);
        ASSERT_TRUE(state);
        EXPECT_EQ(state->status, JobStatus::FAILED);
        EXPECT_TRUE(state->grants_closed);
        EXPECT_EQ(state->node_revision, 3);
        EXPECT_FALSE(fs::exists(root / "dev-shell-grants" / (issued.id + ".json")));
        EXPECT_EQ(read_text_file(config.dev_shell.authorized_keys_file, 16384).find(issued.id), std::string::npos);
        EXPECT_THROW(recovered.create_dev_shell_grant(job.id, test_public_key()), SupervisorError);

        // Simulate a leftover key from a previously interrupted cleanup and
        // verify retention removes it before deleting the job directory.
        DevShellGrant stale;
        stale.id = make_id("grant_");
        stale.job_id = job.id;
        stale.public_key = test_public_key();
        stale.expires_at_ms = now_ms() + 30000;
        atomic_write_file(root / "dev-shell-grants" / (stale.id + ".json"), json(stale).dump(), 0600);
        write_private_file(config.dev_shell.authorized_keys_file,
            "restrict " + stale.public_key + " bgfm-dev-shell:" + stale.id + "\n", 0600);
        recovered.prune(now_ms() + 1000);
        EXPECT_FALSE(recovered.get(job.id));
        EXPECT_EQ(read_text_file(config.dev_shell.authorized_keys_file, 16384).find(stale.id), std::string::npos);
        EXPECT_FALSE(fs::exists(root / "jobs" / job.id));
        EXPECT_FALSE(fs::exists(root / "dev-shell-grants" / (stale.id + ".json")));
    }
    fs::remove_all(root);
}

TEST(NodeRecovery, CleanupFailureStaysClosedAndRetriesArtifactRecovery) {
    class ThrowingStopRunner final : public IRunner {
    public:
        explicit ThrowingStopRunner(std::atomic<bool>& fail) : fail_(fail) {}
        bool preflight(std::string&) override { return true; }
        RunResult run(const JobRecord&, const fs::path&, const std::vector<GpuDevice>&,
                      std::atomic<bool>&, const LogSink&, const DeadlineProvider&) override {
            return {};
        }
        void stop(const JobRecord&) override {
            if (fail_.load()) throw std::runtime_error("injected container cleanup failure");
        }
    private:
        std::atomic<bool>& fail_;
    };
    std::atomic<bool> fail_stop{true};

    const auto root = fs::temp_directory_path() / ("bgfm-dev-recovery-cleanup-failure-" + random_hex(8));
    NodeConfig config;
    config.state_directory = root.string();
    config.runner.backend = "fake";
    config.runner.podman_binary = "/bin/false";
    config.devices = {{"gpu0", "AMD", "Test GPU", 8192, "/dev/null"}};
    config.dev_shell.enabled = true;
    config.dev_shell.ssh_host = "127.0.0.1";
    config.dev_shell.ssh_user = "bgfm-test";
    config.dev_shell.ssh_host_public_key = test_public_key();
    config.dev_shell.authorized_keys_file = (root / "ssh" / "authorized_keys").string();
    config.dev_shell.agent_binary = "/bin/false";
    config.dev_shell.config_path = (root / "node.json").string();
    config.dev_shell.max_session_seconds = 30;
    secure_create_directories(root / "ssh");

    JobRecord job;
    job.id = "job_0123456789abcdef0123456789abcdef";
    job.owner_id = "alice";
    job.node_id = "node_0123456789abcdef0123456789abcdef";
    job.spec = spec();
    job.dev_shell = true;
    job.status = JobStatus::RUNNING;
    job.node_revision = 2;
    job.started_at_ms = now_ms() - 100;
    job.deadline_at_ms = now_ms() + 30000;
    secure_create_directories(root / "jobs" / job.id / "sandbox" / "artifacts");
    atomic_write_file(root / "jobs" / job.id / "sandbox" / "artifacts" / "recovered.txt", "preserved");
    atomic_write_file(root / "jobs" / job.id / "metadata.json", to_json(job).dump());
    const auto issued = issue_dev_shell_grant(config, job, test_public_key());
    EXPECT_THROW({
        NodeSupervisor recovered(root, config.devices,
            std::make_unique<ThrowingStopRunner>(fail_stop), config);
        (void)recovered;
    }, std::runtime_error);

    const auto persisted = job_from_json(read_json_file(root / "jobs" / job.id / "metadata.json"));
    EXPECT_EQ(persisted.status, JobStatus::FAILED);
    EXPECT_TRUE(persisted.grants_closed);
    EXPECT_EQ(persisted.node_revision, 3);
    EXPECT_FALSE(fs::exists(root / "dev-shell-grants" / (issued.id + ".json")));
    EXPECT_EQ(read_text_file(config.dev_shell.authorized_keys_file, 16384).find(issued.id), std::string::npos);
    EXPECT_THROW(issue_dev_shell_grant(config, job, test_public_key()), SupervisorError);

    // Terminal authorization metadata is not evidence that artifact recovery
    // finished. The next successful cleanup must resume where this one failed.
    fail_stop.store(false);
    NodeSupervisor recovered(root, config.devices,
        std::make_unique<ThrowingStopRunner>(fail_stop), config);
    const auto completed = recovered.get(job.id);
    ASSERT_TRUE(completed);
    ASSERT_EQ(completed->artifacts.size(), 1);
    EXPECT_EQ(completed->artifacts[0].name, "recovered.txt");
    const auto repersisted = job_from_json(read_json_file(root / "jobs" / job.id / "metadata.json"));
    ASSERT_EQ(repersisted.artifacts.size(), 1);
    EXPECT_EQ(repersisted.artifacts[0].name, "recovered.txt");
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
