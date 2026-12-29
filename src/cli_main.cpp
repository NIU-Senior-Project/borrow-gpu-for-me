#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "bgfm/client_config.hpp"
#include "bgfm/http.hpp"
#include "bgfm/types.hpp"
#include "bgfm/util.hpp"

namespace {
using bgfm::ApiClient;
using bgfm::JobSpec;
using bgfm::json;

const char* usage = R"(borrow-gpu-for-me v1

Usage: bgfm COMMAND [ARGS] [OPTIONS]
  login --manager URL            Read a user token from stdin and save client config
  logout                         Remove the saved client config and token
  config show | config path | config set --manager URL
  nodes
  jobs
  submit --file SCRIPT --image IMAGE [--node ID] [--gpus N]
         [--memory-mb N] [--vendor NVIDIA|AMD] [--gpu-model MODEL]
         [--timeout SECONDS] [--queue-timeout SECONDS] [--max-price MICROS]
  run [submit options]          Stream logs, then exit with job success/failure
  dev-shell [--image IMAGE --gpus N --node ID --timeout SECONDS ...]
  dev-shell JOB                Create a leased shell, or reconnect to a RUNNING job
  lease JOB --seconds N        Set the remaining authorization for your dev shell
  billing JOB                  Show verifiable live estimate or terminal ledger
  status JOB | wait JOB | cancel JOB | usage JOB
  logs JOB [--cursor N] [--max-bytes N] [--follow] [--json]
  artifacts JOB
  download JOB NAME --output PATH
  price NODE --price MICROS [--currency USD]
  drain NODE | undrain NODE
  metrics | health | version

Client config: ${XDG_CONFIG_HOME:-~/.config}/bgfm/config.json (managed by bgfm).
Connection overrides: --manager URL, --token-file PATH.
Environment overrides: BGFM_MANAGER_URL, BGFM_TOKEN.
Prices are integer micro-units/hour; --max-price defaults to zero (free nodes only).
)";

struct Arguments {
    std::string command;
    std::vector<std::string> positional;
    std::map<std::string, std::string> options;
    std::set<std::string> flags;
};

Arguments parse_arguments(int argc, char** argv) {
    if (argc < 2) throw std::invalid_argument("missing command");
    Arguments parsed;
    parsed.command = argv[1];
    const std::set<std::string> value_options{
        "--manager", "--token-file", "--file", "--image", "--node", "--gpus",
        "--memory-mb", "--vendor", "--gpu-model", "--timeout", "--queue-timeout",
        "--max-price", "--cursor", "--max-bytes", "--output", "--price", "--currency",
        "--idempotency-key", "--seconds"};
    const std::set<std::string> boolean_options{"--follow", "--json"};
    for (int i = 2; i < argc; ++i) {
        const std::string argument = argv[i];
        if (value_options.count(argument)) {
            if (i + 1 >= argc) throw std::invalid_argument(argument + " needs a value");
            parsed.options[argument] = argv[++i];
        } else if (boolean_options.count(argument)) {
            parsed.flags.insert(argument);
        } else if (!argument.empty() && argument[0] == '-') {
            throw std::invalid_argument("unknown option: " + argument);
        } else {
            parsed.positional.push_back(argument);
        }
    }
    return parsed;
}

std::string option(const Arguments& arguments, const std::string& name,
                   const std::string& fallback = "") {
    const auto it = arguments.options.find(name);
    return it == arguments.options.end() ? fallback : it->second;
}

std::int64_t integer_option(const Arguments& arguments, const std::string& name,
                            std::int64_t fallback, std::int64_t minimum,
                            std::int64_t maximum) {
    const auto text = option(arguments, name);
    if (text.empty()) return fallback;
    try {
        std::size_t consumed = 0;
        const auto value = std::stoll(text, &consumed);
        if (consumed != text.size() || value < minimum || value > maximum)
            throw std::invalid_argument("range");
        return value;
    } catch (...) {
        throw std::invalid_argument(name + " must be an integer in the allowed range");
    }
}

void require_positionals(const Arguments& arguments, std::size_t count) {
    if (arguments.positional.size() != count)
        throw std::invalid_argument("wrong number of positional arguments for " + arguments.command);
}

std::string read_token(const Arguments& arguments, const std::string& saved_token) {
    const auto file = option(arguments, "--token-file");
    if (!file.empty()) {
        auto token = bgfm::read_text_file(file, 4096);
        while (!token.empty() && (token.back() == '\n' || token.back() == '\r')) token.pop_back();
        return token;
    }
    if (const char* token = std::getenv("BGFM_TOKEN")) return token;
    return saved_token;
}

std::string read_token_from_stdin() {
    std::string token;
    char next = 0;
    while (std::cin.get(next)) {
        if (token.size() >= 4098) throw std::invalid_argument("stdin token exceeds 4096 bytes");
        token.push_back(next);
    }
    if (!token.empty() && token.back() == '\n') token.pop_back();
    if (!token.empty() && token.back() == '\r') token.pop_back();
    bgfm::validate_client_token(token);
    return token;
}

json config_summary(const bgfm::ClientConfig& config) {
    return json{{"manager_url", config.manager_url},
                {"token_configured", !config.token.empty()},
                {"config_path", bgfm::client_config_path().string()}};
}

void print_json(const json& value) {
    std::cout << value.dump(2) << '\n';
}

bgfm::HttpResult checked(bgfm::HttpResult result) {
    if (!result.network_ok) throw std::runtime_error("network error: " + result.body);
    if (result.status < 200 || result.status >= 300)
        throw std::runtime_error("HTTP " + std::to_string(result.status) + ": " + result.body);
    return result;
}

JobSpec job_spec(const Arguments& arguments, bool dev_shell = false) {
    JobSpec spec;
    spec.image = option(arguments, "--image");
    spec.script = dev_shell ? "while :; do sleep 3600; done\n" :
        bgfm::read_text_file(option(arguments, "--file"), 262144);
    spec.target_node = option(arguments, "--node");
    spec.gpu_count = static_cast<int>(integer_option(arguments, "--gpus", 1, 1, 8));
    spec.min_gpu_memory_mb = static_cast<int>(integer_option(arguments, "--memory-mb", 0, 0, 1048576));
    spec.gpu_vendor = option(arguments, "--vendor");
    spec.gpu_model = option(arguments, "--gpu-model");
    spec.max_runtime_seconds = static_cast<int>(integer_option(arguments, "--timeout",
        dev_shell ? 3600 : 300, 1, 86400));
    spec.queue_timeout_seconds = static_cast<int>(integer_option(arguments, "--queue-timeout", 300, 1, 86400));
    spec.max_price_micros_per_hour = integer_option(arguments, "--max-price", 0, 0,
                                                     bgfm::MAX_PRICE_MICROS_PER_HOUR);
    bgfm::validate_job_spec(spec);
    return spec;
}

bgfm::JobRecord get_job(ApiClient& client, const std::string& id) {
    return bgfm::job_from_json(checked(client.get("/v1/jobs/" + bgfm::percent_encode(id))).json());
}

bgfm::JobRecord submit(ApiClient& client, const Arguments& arguments) {
    const auto key = option(arguments, "--idempotency-key", bgfm::random_hex(16));
    const auto result = checked(client.post("/v1/jobs", json(job_spec(arguments)), key));
    return bgfm::job_from_json(result.json());
}

int follow_logs(ApiClient& client, const std::string& id, std::uint64_t cursor,
                bool output_json) {
    while (true) {
        const auto path = "/v1/jobs/" + bgfm::percent_encode(id) +
            "/logs?cursor=" + std::to_string(cursor) + "&max_bytes=65536";
        const auto chunk = checked(client.get(path)).json();
        const auto data = chunk.at("data").get<std::string>();
        if (output_json) print_json(chunk);
        else std::cout << data << std::flush;
        const auto next = chunk.at("next_cursor").get<std::uint64_t>();
        const bool terminal = chunk.at("terminal").get<bool>();
        cursor = next;
        if (terminal && data.empty()) break;
        if (data.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return 0;
}

struct TemporaryDirectory {
    bgfm::fs::path path;
    ~TemporaryDirectory() {
        std::error_code ignored;
        bgfm::fs::remove_all(path, ignored);
    }
};

std::string canonical_public_key(const std::string& value) {
    std::istringstream input(value);
    std::string type, encoded;
    if (!(input >> type >> encoded) || type != "ssh-ed25519" || encoded.size() != 68)
        throw std::runtime_error("expected a supported Ed25519 public key");
    return type + " " + encoded;
}

int exec_ssh(const std::vector<std::string>& arguments) {
    const pid_t pid = fork();
    if (pid < 0) throw std::runtime_error("cannot start local ssh client");
    if (pid == 0) {
        std::vector<char*> argv;
        for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) throw std::runtime_error("cannot wait for local ssh client");
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

int dev_shell(ApiClient& client, const Arguments& arguments) {
    if (arguments.positional.size() > 1)
        throw std::invalid_argument("dev-shell accepts zero arguments to create or one job ID to attach");
    if (!option(arguments, "--file").empty())
        throw std::invalid_argument("dev-shell manages its own keepalive; do not use --file");
    bgfm::JobRecord job;
    if (arguments.positional.empty()) {
        if (option(arguments, "--image").empty())
            throw std::invalid_argument("dev-shell creation requires --image");
        const auto spec = job_spec(arguments, true);
        const auto key = option(arguments, "--idempotency-key", bgfm::random_hex(16));
        job = bgfm::job_from_json(checked(client.post("/v1/dev-shells", json(spec), key)).json());
        const auto wait_until = std::chrono::steady_clock::now() +
            std::chrono::seconds(spec.queue_timeout_seconds + 15);
        while (job.status != bgfm::JobStatus::RUNNING) {
            if (bgfm::is_terminal(job.status))
                throw std::runtime_error("dev shell did not start: " + bgfm::to_json(job).dump());
            if (std::chrono::steady_clock::now() >= wait_until)
                throw std::runtime_error("local startup wait exceeded; remote job remains: " + job.id);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            job = get_job(client, job.id);
        }
    } else {
        job = get_job(client, arguments.positional[0]);
        if (!job.dev_shell)
            throw std::invalid_argument("reconnect is restricted to a dedicated dev-shell job");
        if (job.status != bgfm::JobStatus::RUNNING)
            throw std::invalid_argument("reconnect requires a RUNNING job; create a new dev-shell instead");
    }

    TemporaryDirectory temporary{bgfm::fs::temp_directory_path() /
        ("bgfm-ssh-" + bgfm::random_hex(16))};
    bgfm::secure_create_directories(temporary.path);
    chmod(temporary.path.c_str(), 0700);
    const auto private_key = temporary.path / "id_ed25519";
    const auto generated = bgfm::run_capture({"ssh-keygen", "-q", "-t", "ed25519", "-N", "",
        "-C", "bgfm-dev-shell", "-f", private_key.string()}, std::chrono::seconds(10));
    if (generated.exit_code != 0) throw std::runtime_error("local ssh-keygen failed");
    struct stat key_metadata {};
    if (lstat(private_key.c_str(), &key_metadata) != 0 || !S_ISREG(key_metadata.st_mode) ||
        (key_metadata.st_mode & 0777) != 0600 || key_metadata.st_uid != getuid())
        throw std::runtime_error("local ssh-keygen did not create a private 0600 regular key");
    const auto public_key = canonical_public_key(bgfm::read_text_file(private_key.string() + ".pub", 4096));
    const auto connection = checked(client.post("/v1/jobs/" + bgfm::percent_encode(job.id) +
        "/dev-shell/grants", json{{"public_key", public_key}})).json();
    const auto endpoint = connection.at("endpoint");
    const auto grant = connection.at("grant_id").get<std::string>();
    const auto host = endpoint.at("ssh_host").get<std::string>();
    const auto user = endpoint.at("ssh_user").get<std::string>();
    const int port = endpoint.at("ssh_port").get<int>();
    const auto host_key = canonical_public_key(endpoint.at("ssh_host_public_key").get<std::string>());
    const auto known_hosts = temporary.path / "known_hosts";
    bgfm::write_private_file(known_hosts, bgfm::ssh_known_hosts_name(host, port) + " " + host_key + "\n", 0600);
    std::cerr << "job=" << job.id << "; leaving SSH keeps the container alive until its lease/cancel deadline\n";
    return exec_ssh({"ssh", "-tt",
        "-i", private_key.string(),
        "-o", "IdentitiesOnly=yes", "-o", "BatchMode=yes",
        "-o", "StrictHostKeyChecking=yes", "-o", "UserKnownHostsFile=" + known_hosts.string(),
        "-o", "GlobalKnownHostsFile=/dev/null", "-o", "PasswordAuthentication=no",
        "-o", "KbdInteractiveAuthentication=no", "-o", "PubkeyAuthentication=yes",
        "-o", "ClearAllForwardings=yes", "-o", "PermitLocalCommand=no",
        "-p", std::to_string(port), "-l", user, host, "bgfm-dev-shell " + grant});
}
}  // namespace

int main(int argc, char** argv) {
    try {
        const auto arguments = parse_arguments(argc, argv);
        if (arguments.command == "help" || arguments.command == "--help") {
            std::cout << usage;
            return 0;
        }
        if (arguments.command == "version") {
            print_json(json{{"version", "1.0.0"}, {"api", "v1"}});
            return 0;
        }
        if (arguments.command == "login") {
            require_positionals(arguments, 0);
            if (arguments.options.count("--token-file"))
                throw std::invalid_argument("login reads the token from stdin; --token-file is not used");
            bgfm::ClientConfig config;
            const auto manager = option(arguments, "--manager");
            if (manager.empty()) config = bgfm::load_client_config();
            else config.manager_url = manager;
            config.token = read_token_from_stdin();
            bgfm::save_client_config(config);
            print_json(json{{"status", "logged_in"}, {"config", config_summary(config)}});
            return 0;
        }
        if (arguments.command == "logout") {
            require_positionals(arguments, 0);
            const auto path = bgfm::client_config_path();
            std::error_code error;
            bgfm::fs::remove(path, error);
            if (error) throw std::runtime_error("cannot remove client config: " + error.message());
            print_json(json{{"status", "logged_out"}, {"config_path", path.string()}});
            return 0;
        }
        if (arguments.command == "config") {
            require_positionals(arguments, 1);
            const auto& operation = arguments.positional[0];
            if (operation == "path") {
                std::cout << bgfm::client_config_path().string() << '\n';
                return 0;
            }
            if (operation == "set") {
                auto config = bgfm::load_client_config();
                const auto manager = option(arguments, "--manager");
                if (manager.empty()) throw std::invalid_argument("config set requires --manager URL");
                config.manager_url = bgfm::normalize_manager_url(manager);
                bgfm::save_client_config(config);
                print_json(config_summary(config));
                return 0;
            }
            if (operation != "show") throw std::invalid_argument("config supports show, path and set");
            print_json(config_summary(bgfm::load_client_config()));
            return 0;
        }
        const auto saved = bgfm::load_client_config();
        std::string manager = option(arguments, "--manager");
        if (manager.empty()) {
            if (const char* value = std::getenv("BGFM_MANAGER_URL")) manager = value;
            else manager = saved.manager_url;
        }
        manager = bgfm::normalize_manager_url(manager);
        ApiClient client(manager, read_token(arguments, saved.token));
        const auto& command = arguments.command;
        if (command == "health") {
            require_positionals(arguments, 0);
            print_json(checked(client.get("/healthz")).json());
        } else if (command == "nodes") {
            require_positionals(arguments, 0);
            print_json(checked(client.get("/v1/nodes")).json());
        } else if (command == "jobs") {
            require_positionals(arguments, 0);
            print_json(checked(client.get("/v1/jobs")).json());
        } else if (command == "dev-shell") {
            return dev_shell(client, arguments);
        } else if (command == "lease") {
            require_positionals(arguments, 1);
            if (option(arguments, "--seconds").empty())
                throw std::invalid_argument("lease requires --seconds");
            const auto seconds = integer_option(arguments, "--seconds", 0, 1, 86400);
            print_json(checked(client.patch("/v1/jobs/" + bgfm::percent_encode(arguments.positional[0]) +
                "/dev-shell/lease", json{{"seconds", seconds}})).json());
        } else if (command == "billing") {
            require_positionals(arguments, 1);
            print_json(checked(client.get("/v1/jobs/" + bgfm::percent_encode(arguments.positional[0]) +
                "/billing")).json());
        } else if (command == "submit") {
            require_positionals(arguments, 0);
            if (option(arguments, "--file").empty() || option(arguments, "--image").empty())
                throw std::invalid_argument("submit requires --file and --image");
            print_json(bgfm::to_json(submit(client, arguments)));
        } else if (command == "run") {
            require_positionals(arguments, 0);
            if (option(arguments, "--file").empty() || option(arguments, "--image").empty())
                throw std::invalid_argument("run requires --file and --image");
            const auto job = submit(client, arguments);
            const auto deadline = std::chrono::steady_clock::now() +
                std::chrono::seconds(job.spec.queue_timeout_seconds + job.spec.max_runtime_seconds + 15);
            while (true) {
                const auto current = get_job(client, job.id);
                if (bgfm::is_terminal(current.status) ||
                    current.status == bgfm::JobStatus::RUNNING) break;
                if (std::chrono::steady_clock::now() > deadline)
                    throw std::runtime_error("local wait deadline exceeded; use status/logs to reconnect");
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            follow_logs(client, job.id, 0, false);
            auto final = get_job(client, job.id);
            while (!bgfm::is_terminal(final.status)) {
                if (std::chrono::steady_clock::now() > deadline) {
                    std::cerr << "local wait deadline exceeded; job remains remote: " << job.id << '\n';
                    return 2;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                final = get_job(client, job.id);
            }
            std::cerr << bgfm::to_json(final).dump(2) << '\n';
            return final.status == bgfm::JobStatus::SUCCEEDED ? 0 : 1;
        } else if (command == "status" || command == "usage" || command == "cancel" ||
                   command == "wait" || command == "logs" || command == "artifacts") {
            require_positionals(arguments, 1);
            const auto& id = arguments.positional[0];
            if (command == "status") print_json(bgfm::to_json(get_job(client, id)));
            else if (command == "usage") print_json(checked(client.get("/v1/usage/" + bgfm::percent_encode(id))).json());
            else if (command == "cancel") print_json(checked(client.post("/v1/jobs/" + bgfm::percent_encode(id) + "/cancel", json::object())).json());
            else if (command == "artifacts") print_json(checked(client.get("/v1/jobs/" + bgfm::percent_encode(id) + "/artifacts")).json());
            else if (command == "logs") {
                const auto cursor = static_cast<std::uint64_t>(integer_option(arguments, "--cursor", 0, 0,
                    std::numeric_limits<std::int64_t>::max()));
                const auto maximum = integer_option(arguments, "--max-bytes", 16384, 1, 65536);
                if (arguments.flags.count("--follow")) follow_logs(client, id, cursor, arguments.flags.count("--json"));
                else {
                    const auto path = "/v1/jobs/" + bgfm::percent_encode(id) + "/logs?cursor=" +
                        std::to_string(cursor) + "&max_bytes=" + std::to_string(maximum);
                    const auto chunk = checked(client.get(path)).json();
                    if (arguments.flags.count("--json")) print_json(chunk);
                    else std::cout << chunk.at("data").get<std::string>();
                }
            } else {
                const auto timeout = std::chrono::steady_clock::now() + std::chrono::hours(25);
                while (true) {
                    const auto job = get_job(client, id);
                    if (bgfm::is_terminal(job.status)) {
                        print_json(bgfm::to_json(job));
                        return job.status == bgfm::JobStatus::SUCCEEDED ? 0 : 1;
                    }
                    if (std::chrono::steady_clock::now() > timeout) return 2;
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
                }
            }
        } else if (command == "download") {
            require_positionals(arguments, 2);
            const auto& id = arguments.positional[0];
            const auto& name = arguments.positional[1];
            const auto output = option(arguments, "--output");
            if (output.empty()) throw std::invalid_argument("download requires --output");
            const auto metadata = checked(client.get("/v1/jobs/" + bgfm::percent_encode(id) + "/artifacts")).json();
            const auto files = metadata.at("artifacts");
            const auto it = std::find_if(files.begin(), files.end(), [&](const json& item) {
                return item.at("name") == name;
            });
            if (it == files.end()) throw std::invalid_argument("artifact is not in job metadata");
            const auto result = checked(client.get("/v1/jobs/" + bgfm::percent_encode(id) +
                "/artifacts/" + bgfm::percent_encode(name)));
            bgfm::write_private_file(output, result.body, 0600);
            if (bgfm::sha256_file(output) != it->at("sha256").get<std::string>()) {
                std::error_code ignored;
                bgfm::fs::remove(output, ignored);
                throw std::runtime_error("downloaded artifact hash mismatch; file removed");
            }
            print_json(json{{"output", output}, {"size", result.body.size()},
                            {"sha256", it->at("sha256")}});
        } else if (command == "price" || command == "drain" || command == "undrain") {
            require_positionals(arguments, 1);
            json body;
            if (command == "price") {
                if (option(arguments, "--price").empty())
                    throw std::invalid_argument("price requires --price");
                body["price_micros_per_hour"] = integer_option(arguments, "--price", 0, 0,
                    bgfm::MAX_PRICE_MICROS_PER_HOUR);
                body["currency"] = option(arguments, "--currency", "USD");
            } else body["draining"] = command == "drain";
            print_json(checked(client.patch("/v1/nodes/" + bgfm::percent_encode(arguments.positional[0]), body)).json());
        } else if (command == "metrics") {
            require_positionals(arguments, 0);
            print_json(checked(client.get("/v1/metrics")).json());
        } else {
            throw std::invalid_argument("unknown command: " + command);
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "bgfm: " << error.what() << "\n\n" << usage;
        return 2;
    }
}
