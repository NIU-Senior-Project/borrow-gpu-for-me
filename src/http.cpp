#include "bgfm/http.hpp"

#include <limits>
#include <string>

#include "bgfm/types.hpp"

namespace bgfm {

void send_json(httplib::Response& response, int status, const nlohmann::json& body) {
    response.status = status;
    response.set_content(body.dump(), "application/json");
    response.set_header("Cache-Control", "no-store");
    response.set_header("X-Content-Type-Options", "nosniff");
}

void send_error(httplib::Response& response, int status, const std::string& code,
                const std::string& message, bool retryable) {
    send_json(response, status, error_body(code, message, retryable));
}

nlohmann::json HttpResult::json() const {
    return nlohmann::json::parse(body);
}

ApiClient::ApiClient(std::string base_url, std::string token)
    : base_url_(std::move(base_url)), token_(std::move(token)) {}

HttpResult ApiClient::request(const std::string& method, const std::string& path,
                              const nlohmann::json* body,
                              const std::string& idempotency_key) const {
    httplib::Client client(base_url_);
    client.set_connection_timeout(std::chrono::seconds(2));
    client.set_read_timeout(std::chrono::seconds(5));
    client.set_write_timeout(std::chrono::seconds(5));
    client.set_follow_location(false);
    client.set_decompress(true);
    httplib::Headers extra{{"Accept", "application/json"}};
    if (!token_.empty()) extra.emplace("Authorization", "Bearer " + token_);
    if (!idempotency_key.empty()) extra.emplace("Idempotency-Key", idempotency_key);
    httplib::Result result;
    if (method == "GET") result = client.Get(path, extra);
    else if (method == "POST" && body) result = client.Post(path, extra, body->dump(), "application/json");
    else if (method == "PATCH" && body) result = client.Patch(path, extra, body->dump(), "application/json");
    else throw std::invalid_argument("unsupported API request");
    if (!result) return HttpResult{false, 0, httplib::to_string(result.error()), ""};
    return HttpResult{true, result->status, result->body, result->get_header_value("Content-Type")};
}

HttpResult ApiClient::get(const std::string& path) const {
    return request("GET", path);
}

HttpResult ApiClient::post(const std::string& path, const nlohmann::json& body,
                           const std::string& idempotency_key) const {
    return request("POST", path, &body, idempotency_key);
}

HttpResult ApiClient::patch(const std::string& path, const nlohmann::json& body) const {
    return request("PATCH", path, &body);
}

std::string query_bytes(const httplib::Request& request, const std::string& key,
                        std::uint64_t default_value, std::uint64_t maximum,
                        bool& valid) {
    valid = true;
    if (!request.has_param(key.c_str())) return std::to_string(default_value);
    const auto value = request.get_param_value(key.c_str());
    try {
        std::size_t consumed = 0;
        const auto parsed = std::stoull(value, &consumed);
        if (consumed != value.size() || parsed > maximum) {
            valid = false;
            return "0";
        }
        return std::to_string(parsed);
    } catch (...) {
        valid = false;
        return "0";
    }
}

}  // namespace bgfm
