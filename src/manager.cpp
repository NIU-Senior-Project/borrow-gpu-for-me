#include "bgfm/manager.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <regex>
#include <set>
#include <stdexcept>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace bgfm {
namespace {
template <typename T>
void config_value(const json& value, const char* key, T& output) {
    if (value.contains(key)) value.at(key).get_to(output);
}

bool idempotency_valid(const std::string& key) {
    return key.size() >= 8 && key.size() <= 128 &&
        std::all_of(key.begin(), key.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '-' || c == '_' || c == '.';
        });
}

bool capacity_available(const NodeRecord& node, const JobSpec& spec,
                        const std::vector<JobRecord>& jobs) {
    std::set<std::string> allocated;
    for (const auto& job : jobs) {
        if (job.node_id == node.id && !is_terminal(job.status)) {
            allocated.insert(job.gpu_ids.begin(), job.gpu_ids.end());
        }
    }
    int available = 0;
    for (const auto& device : node.devices) {
        if (!allocated.count(device.id) && device.memory_mb >= spec.min_gpu_memory_mb &&
            (spec.gpu_vendor.empty() || device.vendor == spec.gpu_vendor) &&
            (spec.gpu_model.empty() || device.model == spec.gpu_model)) ++available;
    }
    return available >= spec.gpu_count;
}

// Paths use the same percent encoding as the public CLI.
}  // namespace

ManagerConfig manager_config_from_json(const json& value) {
    ManagerConfig config;
    config_value(value, "bind_host", config.bind_host);
    config_value(value, "bind_port", config.bind_port);
    config_value(value, "state_directory", config.state_directory);
    config_value(value, "join_token", config.join_token);
    config_value(value, "users", config.users);
    config_value(value, "heartbeat_lease_ms", config.heartbeat_lease_ms);
    config_value(value, "lost_after_ms", config.lost_after_ms);
    config_value(value, "poll_interval_ms", config.poll_interval_ms);
    config_value(value, "retention_seconds", config.retention_seconds);
    config_value(value, "allow_insecure_remote_http", config.allow_insecure_remote_http);
    return config;
}

ManagerService::ManagerService(ManagerConfig config)
    : config_(std::move(config)), store_(config_.state_directory) {
    if (config_.users.empty()) throw std::invalid_argument("at least one configured user is required");
    if (config_.heartbeat_lease_ms < 300 || config_.lost_after_ms < config_.heartbeat_lease_ms)
        throw std::invalid_argument("invalid heartbeat/lost-after timing");
    std::set<std::string> ids;
    for (const auto& user : config_.users) {
        if (user.id.empty() || user.id.size() > 128 || user.token.size() < 16 ||
            !ids.insert(user.id).second)
            throw std::invalid_argument("user IDs must be unique and tokens at least 16 bytes");
    }
}

ManagerService::~ManagerService() {
    stop();
}

std::string ManagerService::base_url() const {
    return "http://" + config_.bind_host + ":" + std::to_string(bound_port_);
}

std::optional<User> ManagerService::authenticate(const httplib::Request& request) const {
    const auto token = bearer_token(request.get_header_value("Authorization"));
    if (token.empty()) return std::nullopt;
    for (const auto& user : config_.users) {
        if (secure_equals(token, user.token)) return user;
    }
    return std::nullopt;
}

bool ManagerService::node_authenticated(const httplib::Request& request,
                                        const std::string& node_id) const {
    const auto node = store_.node(node_id);
    return node && secure_equals(bearer_token(request.get_header_value("Authorization")), node->token);
}

bool ManagerService::authorize_job(const httplib::Request& request,
                                   httplib::Response& response,
                                   const std::string& job_id, JobRecord& job) {
    const auto user = authenticate(request);
    if (!user) {
        send_error(response, 401, "UNAUTHORIZED", "valid user bearer token required");
        return false;
    }
    const auto found = store_.job(job_id);
    if (!found || (found->owner_id != user->id && !user->is_admin())) {
        send_error(response, 404, "JOB_NOT_FOUND", "job does not exist");
        return false;
    }
    job = *found;
    return true;
}

void ManagerService::audit(const std::string& actor, const std::string& action,
                           const std::string& resource) {
    std::lock_guard<std::mutex> lock(audit_mutex_);
    const auto path = fs::path(config_.state_directory) / "audit.jsonl";
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return;
    const json record{{"timestamp_ms", now_ms()}, {"actor", actor},
                      {"action", action}, {"resource", resource}};
    const auto bytes = record.dump() + "\n";
    const auto ignored = write(fd, bytes.data(), bytes.size());
    (void)ignored;
    close(fd);
}

void ManagerService::install_routes() {
    server_.Get("/healthz", [](const httplib::Request&, httplib::Response& response) {
        send_json(response, 200, json{{"status", "ok"}});
    });
    server_.Get("/readyz", [this](const httplib::Request&, httplib::Response& response) {
        if (!background_healthy_.load())
            return send_json(response, 503, json{{"status", "not_ready"},
                                                  {"reason", "background reconciliation failure"}});
        send_json(response, 200, json{{"status", "ready"}, {"schema_version", 1}});
    });

    server_.Post("/v1/nodes/register", [this](const httplib::Request& request, httplib::Response& response) {
        try {
            const auto body = json::parse(request.body);
            const std::string requested_id = body.value("node_id", "");
            NodeRecord existing;
            const bool renewing = !requested_id.empty();
            if (renewing) {
                const auto saved = store_.node(requested_id);
                if (!saved || !node_authenticated(request, requested_id)) {
                    return send_error(response, 401, "UNAUTHORIZED", "existing node credential is invalid");
                }
                existing = *saved;
            } else if (!secure_equals(bearer_token(request.get_header_value("Authorization")), config_.join_token) ||
                       config_.join_token.empty()) {
                return send_error(response, 401, "UNAUTHORIZED", "valid cluster join token required");
            }
            NodeRecord node = existing;
            if (!renewing) {
                node.id = make_id("node_");
                node.token = random_hex(32);
                node.price_micros_per_hour = body.at("price_micros_per_hour").get<std::int64_t>();
                node.currency = body.at("currency").get<std::string>();
                node.owner_id = body.at("owner_id").get<std::string>();
            }
            node.name = body.at("name").get<std::string>();
            node.callback_url = body.at("callback_url").get<std::string>();
            node.devices = body.at("devices").get<std::vector<GpuDevice>>();
            if (node.name.empty() || node.name.size() > 128 || node.owner_id.empty() ||
                node.owner_id.size() > 128 || node.devices.empty() || node.devices.size() > 64 ||
                node.price_micros_per_hour < 0 ||
                node.price_micros_per_hour > MAX_PRICE_MICROS_PER_HOUR || node.currency.size() != 3 ||
                !std::all_of(node.currency.begin(), node.currency.end(), [](unsigned char c) {
                    return c >= 'A' && c <= 'Z';
                })) return send_error(response, 400, "INVALID_NODE", "invalid node identity, money, or capability data");
            std::set<std::string> devices;
            for (const auto& device : node.devices) {
                if (device.id.empty() || device.memory_mb < 0 ||
                    (device.vendor != "NVIDIA" && device.vendor != "AMD") ||
                    !devices.insert(device.id).second)
                    return send_error(response, 400, "INVALID_GPU", "invalid or duplicate GPU device");
            }
            validate_callback_url(node.callback_url, config_.allow_insecure_remote_http);
            node.last_heartbeat_ms = now_ms();
            node.lease_expires_ms = node.last_heartbeat_ms + config_.heartbeat_lease_ms;
            store_.put_node(node);
            audit(node.owner_id, renewing ? "node.reregister" : "node.register", node.id);
            send_json(response, 200, json{{"node_id", node.id}, {"node_token", node.token},
                                           {"heartbeat_lease_ms", config_.heartbeat_lease_ms}});
        } catch (const json::exception& error) {
            send_error(response, 400, "INVALID_JSON", error.what());
        } catch (const std::invalid_argument& error) {
            send_error(response, 400, "INVALID_NODE", error.what());
        }
    });

    server_.Post(R"(/v1/nodes/([^/]+)/heartbeat)", [this](const httplib::Request& request, httplib::Response& response) {
        const std::string id = request.matches[1];
        if (!node_authenticated(request, id))
            return send_error(response, 401, "UNAUTHORIZED", "valid node bearer token required");
        NodeRecord result;
        if (!store_.mutate_node(id, [&](NodeRecord& node) {
            node.last_heartbeat_ms = now_ms();
            node.lease_expires_ms = node.last_heartbeat_ms + config_.heartbeat_lease_ms;
            result = node;
        })) return send_error(response, 404, "NODE_NOT_FOUND", "node does not exist");
        send_json(response, 200, json{{"node_id", id}, {"lease_expires_ms", result.lease_expires_ms},
                                      {"draining", result.draining}});
    });

    server_.Get("/v1/nodes", [this](const httplib::Request& request, httplib::Response& response) {
        if (!authenticate(request)) return send_error(response, 401, "UNAUTHORIZED", "valid user bearer token required");
        json result = json::array();
        const auto time = now_ms();
        for (const auto& node : store_.nodes()) {
            auto object = to_json(node, false);
            object["online"] = node.lease_expires_ms > time;
            result.push_back(std::move(object));
        }
        send_json(response, 200, json{{"nodes", result}});
    });

    server_.Patch(R"(/v1/nodes/([^/]+))", [this](const httplib::Request& request, httplib::Response& response) {
        const auto user = authenticate(request);
        if (!user) return send_error(response, 401, "UNAUTHORIZED", "valid user bearer token required");
        const auto id = static_cast<std::string>(request.matches[1]);
        const auto node = store_.node(id);
        if (!node) return send_error(response, 404, "NODE_NOT_FOUND", "node does not exist");
        if (!user->is_admin() && user->id != node->owner_id)
            return send_error(response, 403, "FORBIDDEN", "only node owner or administrator may update it");
        try {
            const auto body = json::parse(request.body);
            if (body.contains("price_micros_per_hour")) {
                const auto price = body.at("price_micros_per_hour").get<std::int64_t>();
                if (price < 0 || price > MAX_PRICE_MICROS_PER_HOUR)
                    return send_error(response, 400, "INVALID_PRICE", "price is outside the supported range");
            }
            if (body.contains("currency")) {
                const auto currency = body.at("currency").get<std::string>();
                if (currency.size() != 3 || !std::all_of(currency.begin(), currency.end(), [](unsigned char c) {
                    return c >= 'A' && c <= 'Z';
                })) return send_error(response, 400, "INVALID_CURRENCY", "currency must be a three-letter uppercase code");
            }
            store_.mutate_node(id, [&](NodeRecord& current) {
                if (body.contains("draining")) current.draining = body.at("draining").get<bool>();
                if (body.contains("price_micros_per_hour"))
                    current.price_micros_per_hour = body.at("price_micros_per_hour").get<std::int64_t>();
                if (body.contains("currency")) current.currency = body.at("currency").get<std::string>();
            });
            audit(user->id, "node.update", id);
            auto object = to_json(*store_.node(id), false);
            object["online"] = store_.node(id)->lease_expires_ms > now_ms();
            send_json(response, 200, object);
        } catch (const json::exception& error) {
            send_error(response, 400, "INVALID_JSON", error.what());
        }
    });

    server_.Post("/v1/jobs", [this](const httplib::Request& request, httplib::Response& response) {
        const auto user = authenticate(request);
        if (!user) return send_error(response, 401, "UNAUTHORIZED", "valid user bearer token required");
        std::lock_guard<std::mutex> submission_lock(submission_mutex_);
        try {
            JobSpec spec = json::parse(request.body).get<JobSpec>();
            validate_job_spec(spec);
            std::string key = request.get_header_value("Idempotency-Key");
            if (key.empty()) key = random_hex(16);
            if (!idempotency_valid(key)) return send_error(response, 400, "INVALID_IDEMPOTENCY_KEY", "key must be 8-128 safe characters");
            if (const auto previous = store_.job_by_idempotency_key(user->id, key)) {
                if (json(previous->spec) != json(spec))
                    return send_error(response, 409, "IDEMPOTENCY_CONFLICT", "key was used with a different job specification");
                return send_json(response, 200, to_json(*previous));
            }
            JobRecord job;
            job.id = make_id("job_");
            job.owner_id = user->id;
            job.idempotency_key = key;
            job.spec = spec;
            job.created_at_ms = now_ms();
            job.updated_at_ms = job.created_at_ms;
            job.queue_deadline_ms = job.created_at_ms + static_cast<std::int64_t>(spec.queue_timeout_seconds) * 1000;
            store_.put_job(job);
            audit(user->id, "job.submit", job.id);
            send_json(response, 202, to_json(job));
        } catch (const json::exception& error) {
            send_error(response, 400, "INVALID_JSON", error.what());
        } catch (const std::invalid_argument& error) {
            send_error(response, 400, "INVALID_JOB_SPEC", error.what());
        }
    });

    server_.Get("/v1/jobs", [this](const httplib::Request& request, httplib::Response& response) {
        const auto user = authenticate(request);
        if (!user) return send_error(response, 401, "UNAUTHORIZED", "valid user bearer token required");
        auto jobs = store_.jobs();
        jobs.erase(std::remove_if(jobs.begin(), jobs.end(), [&](const JobRecord& job) {
            return !user->is_admin() && job.owner_id != user->id;
        }), jobs.end());
        std::sort(jobs.begin(), jobs.end(), [](const JobRecord& a, const JobRecord& b) {
            return a.created_at_ms > b.created_at_ms;
        });
        if (jobs.size() > 100) jobs.resize(100);
        json result = json::array();
        for (const auto& job : jobs) result.push_back(to_json(job));
        send_json(response, 200, json{{"jobs", result}, {"limit", 100}});
    });

    server_.Get(R"(/v1/jobs/([^/]+)/logs)", [this](const httplib::Request& request, httplib::Response& response) {
        JobRecord job;
        if (!authorize_job(request, response, request.matches[1], job)) return;
        if (job.node_id.empty()) {
            return send_json(response, 200, json{{"cursor", 0}, {"next_cursor", 0}, {"data", ""},
                                                  {"terminal", is_terminal(job.status)}});
        }
        const auto node = store_.node(job.node_id);
        if (!node) return send_error(response, 409, "NODE_NOT_FOUND", "assigned node record no longer exists");
        bool valid_cursor, valid_max;
        const auto cursor = query_bytes(request, "cursor", 0, std::numeric_limits<std::uint64_t>::max(), valid_cursor);
        const auto maximum = query_bytes(request, "max_bytes", 16384, 65536, valid_max);
        if (!valid_cursor || !valid_max) return send_error(response, 400, "INVALID_LOG_RANGE", "invalid cursor or max_bytes");
        const auto result = ApiClient(node->callback_url, node->token).get(
            "/v1/internal/jobs/" + percent_encode(job.id) + "/logs?cursor=" + cursor + "&max_bytes=" + maximum);
        if (!result.network_ok) return send_error(response, 503, "NODE_UNAVAILABLE", "cannot retrieve logs from node", true);
        response.status = result.status;
        response.set_content(result.body, "application/json");
    });

    server_.Get(R"(/v1/jobs/([^/]+)/artifacts)", [this](const httplib::Request& request, httplib::Response& response) {
        JobRecord job;
        if (!authorize_job(request, response, request.matches[1], job)) return;
        send_json(response, 200, json{{"job_id", job.id}, {"artifacts", job.artifacts}});
    });

    server_.Get(R"(/v1/jobs/([^/]+)/artifacts/([^/]+))", [this](const httplib::Request& request, httplib::Response& response) {
        JobRecord job;
        if (!authorize_job(request, response, request.matches[1], job)) return;
        const auto name = percent_decode(request.matches[2]);
        const auto artifact = std::find_if(job.artifacts.begin(), job.artifacts.end(),
            [&](const Artifact& item) { return item.name == name; });
        if (artifact == job.artifacts.end()) return send_error(response, 404, "ARTIFACT_NOT_FOUND", "artifact is not recorded");
        const auto node = store_.node(job.node_id);
        if (!node) return send_error(response, 404, "NODE_NOT_FOUND", "assigned node no longer exists");
        const auto result = ApiClient(node->callback_url, node->token).get(
            "/v1/internal/jobs/" + percent_encode(job.id) + "/artifacts/" + percent_encode(name));
        if (!result.network_ok) return send_error(response, 503, "NODE_UNAVAILABLE", "cannot retrieve artifact", true);
        if (result.status != 200) {
            response.status = result.status;
            response.set_content(result.body, "application/json");
            return;
        }
        if (result.body.size() != artifact->size)
            return send_error(response, 502, "ARTIFACT_LENGTH_MISMATCH", "node returned unexpected artifact size");
        response.status = 200;
        response.set_content(result.body, "application/octet-stream");
        response.set_header("X-Checksum-Sha256", artifact->sha256);
        response.set_header("Cache-Control", "no-store");
    });

    server_.Post(R"(/v1/jobs/([^/]+)/cancel)", [this](const httplib::Request& request, httplib::Response& response) {
        JobRecord job;
        if (!authorize_job(request, response, request.matches[1], job)) return;
        if (is_terminal(job.status)) return send_json(response, 200, to_json(job));
        if (job.node_id.empty() && (job.status == JobStatus::QUEUED || job.status == JobStatus::DISPATCHING)) {
            store_.mutate_job(job.id, [](JobRecord& current) {
                current.status = JobStatus::CANCELED;
                current.finished_at_ms = now_ms();
                current.updated_at_ms = current.finished_at_ms;
            });
            audit(job.owner_id, "job.cancel", job.id);
            return send_json(response, 200, to_json(*store_.job(job.id)));
        }
        const auto node = store_.node(job.node_id);
        if (!node) return send_error(response, 503, "NODE_UNAVAILABLE", "cannot confirm cancellation without node", true);
        const auto result = ApiClient(node->callback_url, node->token).post(
            "/v1/internal/jobs/" + percent_encode(job.id) + "/cancel", json::object());
        if (!result.network_ok || (result.status != 200 && result.status != 202))
            return send_error(response, 503, "CANCEL_NOT_CONFIRMED", "node did not confirm cancellation", true);
        audit(job.owner_id, "job.cancel", job.id);
        send_json(response, 202, to_json(*store_.job(job.id)));
    });

    server_.Get(R"(/v1/usage/([^/]+))", [this](const httplib::Request& request, httplib::Response& response) {
        JobRecord job;
        if (!authorize_job(request, response, request.matches[1], job)) return;
        const auto usage = store_.usage(job.id);
        if (!usage) return send_error(response, 404, "USAGE_NOT_FOUND", "usage is available after a terminal state");
        send_json(response, 200, to_json(*usage));
    });

    server_.Get("/v1/metrics", [this](const httplib::Request& request, httplib::Response& response) {
        const auto user = authenticate(request);
        if (!user) return send_error(response, 401, "UNAUTHORIZED", "valid user bearer token required");
        if (!user->is_admin()) return send_error(response, 403, "FORBIDDEN", "administrator role required");
        std::map<std::string, int> states;
        for (const auto& job : store_.jobs()) states[to_string(job.status)]++;
        json currencies = json::object();
        for (const auto& usage : store_.usage_records())
            currencies[usage.currency] = currencies.value(usage.currency, static_cast<std::int64_t>(0)) + usage.estimated_cost_micros;
        int online = 0;
        for (const auto& node : store_.nodes()) online += node.lease_expires_ms > now_ms();
        send_json(response, 200, json{{"jobs_by_status", states}, {"nodes_online", online},
                                       {"estimated_usage_micros_by_currency", currencies}});
    });

    server_.Get(R"(/v1/jobs/([^/]+))", [this](const httplib::Request& request, httplib::Response& response) {
        JobRecord job;
        if (!authorize_job(request, response, request.matches[1], job)) return;
        auto object = to_json(job);
        const auto usage = store_.usage(job.id);
        if (usage) object["usage"] = to_json(*usage);
        else object["usage"] = nullptr;
        send_json(response, 200, object);
    });
}

ManagerService::DispatchOutcome ManagerService::dispatch_to_node(JobRecord job, const NodeRecord& node) {
    const auto result = ApiClient(node.callback_url, node.token).post("/v1/internal/jobs", to_json(job));
    if (!result.network_ok) return DispatchOutcome::RETRY_SAME;
    if (result.status == 409) return DispatchOutcome::RETRY_OTHER;
    if (result.status >= 500) return DispatchOutcome::RETRY_SAME;
    if (result.status != 200 && result.status != 202) {
        store_.mutate_job(job.id, [&](JobRecord& current) {
            current.status = JobStatus::FAILED;
            current.error = ApiError{"NODE_REJECTED", "node rejected dispatch with HTTP " + std::to_string(result.status), false};
            current.finished_at_ms = now_ms();
            current.updated_at_ms = current.finished_at_ms;
        });
        return DispatchOutcome::REJECTED;
    }
    try {
        auto accepted = job_from_json(result.json());
        accepted.idempotency_key = job.idempotency_key;
        accepted.accepted_price_micros_per_hour = job.accepted_price_micros_per_hour;
        accepted.currency = job.currency;
        store_.put_job(accepted);
        finalize_usage(accepted);
        return DispatchOutcome::ACCEPTED;
    } catch (...) {
        return DispatchOutcome::RETRY_SAME;
    }
}

void ManagerService::dispatch_once() {
    auto jobs = store_.jobs();
    std::sort(jobs.begin(), jobs.end(), [](const JobRecord& a, const JobRecord& b) {
        return a.created_at_ms < b.created_at_ms;
    });
    for (const auto& queued : jobs) {
        // A node may acknowledge allocation while its worker is still QUEUED.
        // Such an assigned job belongs to poll_once: redispatching it would see
        // its own GPU reservation as unavailable and could hit the queue deadline.
        if (queued.status != JobStatus::QUEUED || !queued.node_id.empty()) continue;
        if (queued.queue_deadline_ms <= now_ms()) {
            store_.mutate_job(queued.id, [](JobRecord& job) {
                job.status = JobStatus::FAILED;
                job.error = ApiError{"QUEUE_DEADLINE_EXCEEDED", "no eligible allocation before queue deadline", true};
                job.finished_at_ms = now_ms();
                job.updated_at_ms = job.finished_at_ms;
            });
            finalize_usage(*store_.job(queued.id));
            continue;
        }
        for (const auto& node : store_.nodes()) {
            if (node.draining || node.lease_expires_ms <= now_ms() ||
                (!queued.spec.target_node.empty() && queued.spec.target_node != node.id) ||
                queued.spec.max_price_micros_per_hour < node.price_micros_per_hour) continue;
            if (!capacity_available(node, queued.spec, store_.jobs())) continue;
            store_.mutate_job(queued.id, [&](JobRecord& job) {
                job.status = JobStatus::DISPATCHING;
                job.node_id = node.id;
                job.accepted_price_micros_per_hour = node.price_micros_per_hour;
                job.currency = node.currency;
                job.updated_at_ms = now_ms();
                job.error.reset();
            });
            const auto dispatching = store_.job(queued.id);
            if (!dispatching || dispatching->status != JobStatus::DISPATCHING) break;
            const auto outcome = dispatch_to_node(*dispatching, node);
            if (outcome == DispatchOutcome::ACCEPTED || outcome == DispatchOutcome::REJECTED ||
                outcome == DispatchOutcome::RETRY_SAME) break;
            store_.mutate_job(queued.id, [](JobRecord& job) {
                if (job.status == JobStatus::DISPATCHING) {
                    job.status = JobStatus::QUEUED;
                    job.node_id.clear();
                    job.gpu_ids.clear();
                    job.error = ApiError{"RETRYING_DISPATCH", "another candidate will be tried", true};
                }
            });
        }
    }
}

void ManagerService::poll_once() {
    for (const auto& snapshot : store_.jobs()) {
        // Assigned QUEUED is a real node-side state and must be polled until
        // the worker starts; only unassigned queue entries are excluded here.
        if (is_terminal(snapshot.status) || snapshot.node_id.empty()) continue;
        const auto node = store_.node(snapshot.node_id);
        if (!node) continue;
        const auto result = ApiClient(node->callback_url, node->token).get(
            "/v1/internal/jobs/" + percent_encode(snapshot.id));
        if (result.network_ok && result.status == 200) {
            try {
                auto remote = job_from_json(result.json());
                remote.idempotency_key = snapshot.idempotency_key;
                remote.accepted_price_micros_per_hour = snapshot.accepted_price_micros_per_hour;
                remote.currency = snapshot.currency;
                if (!is_terminal(snapshot.status)) remote.updated_at_ms = now_ms();
                store_.put_job(remote);
                finalize_usage(remote);
            } catch (...) {
                // Keep the last known state; a bad response is not evidence of completion.
            }
        } else if (result.network_ok && result.status == 404 && snapshot.status == JobStatus::DISPATCHING) {
            // A reachable node authoritatively confirms that the ambiguous dispatch never started.
            store_.mutate_job(snapshot.id, [](JobRecord& job) {
                job.status = JobStatus::QUEUED;
                job.node_id.clear();
                job.gpu_ids.clear();
                job.updated_at_ms = now_ms();
            });
        } else if (!result.network_ok && now_ms() - snapshot.updated_at_ms >= config_.lost_after_ms) {
            store_.mutate_job(snapshot.id, [&](JobRecord& job) {
                job.status = JobStatus::LOST;
                job.error = ApiError{"NODE_CONTACT_LOST", "node did not return a verifiable job state", true};
                job.finished_at_ms = now_ms();
                job.updated_at_ms = job.finished_at_ms;
                if (job.started_at_ms > 0) job.runtime_ms = job.finished_at_ms - job.started_at_ms;
            });
            ApiClient(node->callback_url, node->token).post(
                "/v1/internal/jobs/" + percent_encode(snapshot.id) + "/cancel", json::object());
            finalize_usage(*store_.job(snapshot.id));
        }
    }
}

void ManagerService::finalize_usage(const JobRecord& job) {
    if (!is_terminal(job.status) || job.started_at_ms <= 0) return;
    UsageRecord usage;
    usage.job_id = job.id;
    usage.owner_id = job.owner_id;
    usage.node_id = job.node_id;
    usage.currency = job.currency.empty() ? "USD" : job.currency;
    usage.runtime_ms = std::max<std::int64_t>(0, job.runtime_ms);
    usage.unit_price_micros_per_hour = job.accepted_price_micros_per_hour;
    usage.estimated_cost_micros = estimated_cost(usage.runtime_ms, usage.unit_price_micros_per_hour);
    usage.started_at_ms = job.started_at_ms;
    usage.finished_at_ms = job.finished_at_ms;
    store_.put_usage_if_absent(usage);
}

void ManagerService::background_loop() {
    int cycles = 0;
    while (!stopping_.load()) {
        try {
            dispatch_once();
            poll_once();
            if (++cycles % 100 == 0)
                store_.prune_terminal(now_ms() - config_.retention_seconds * 1000);
        } catch (...) {
            // Health can remain live while storage reconciliation is unavailable,
            // but readiness must fail closed instead of silently stopping work.
            background_healthy_.store(false);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(config_.poll_interval_ms));
    }
}

int ManagerService::start() {
    require_safe_plaintext(config_.bind_host, config_.allow_insecure_remote_http);
    if (config_.bind_port < 0 || config_.bind_port > 65535)
        throw std::invalid_argument("invalid manager bind_port");
    for (const auto& job : store_.jobs()) {
        if (job.status == JobStatus::DISPATCHING && job.node_id.empty()) {
            store_.mutate_job(job.id, [](JobRecord& current) {
                current.status = JobStatus::QUEUED;
                current.updated_at_ms = now_ms();
            });
        }
    }
    install_routes();
    server_.set_payload_max_length(524288);
    server_.set_keep_alive_timeout(5);
    server_.set_read_timeout(5, 0);
    server_.set_write_timeout(5, 0);
    server_.new_task_queue = [] { return new httplib::ThreadPool(8); };
    bound_port_ = config_.bind_port == 0
        ? server_.bind_to_any_port(config_.bind_host)
        : (server_.bind_to_port(config_.bind_host, config_.bind_port) ? config_.bind_port : 0);
    if (bound_port_ <= 0) throw std::runtime_error("cannot bind manager listener");
    stopping_.store(false);
    background_healthy_.store(true);
    server_thread_ = std::thread([this] { server_.listen_after_bind(); });
    bool reachable = false;
    for (int attempt = 0; attempt < 100 && !reachable; ++attempt) {
        const auto health = ApiClient(base_url()).get("/healthz");
        reachable = health.network_ok && health.status == 200;
        if (!reachable) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!reachable) {
        stop();
        throw std::runtime_error("manager listener did not become ready");
    }
    background_thread_ = std::thread([this] { background_loop(); });
    return bound_port_;
}

void ManagerService::stop() {
    stopping_.store(true);
    server_.stop();
    if (server_thread_.joinable()) server_thread_.join();
    if (background_thread_.joinable()) background_thread_.join();
}

}  // namespace bgfm
