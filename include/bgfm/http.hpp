#pragma once

#include <chrono>
#include <optional>
#include <string>

#include <httplib.h>
#include <nlohmann/json.hpp>

namespace bgfm {

void send_json(httplib::Response& response, int status, const nlohmann::json& body);
void send_error(httplib::Response& response, int status, const std::string& code,
                const std::string& message, bool retryable = false);

struct HttpResult {
    bool network_ok = false;
    int status = 0;
    std::string body;
    std::string content_type;
    nlohmann::json json() const;
};

class ApiClient {
public:
    explicit ApiClient(std::string base_url, std::string token = {});
    HttpResult request(const std::string& method, const std::string& path,
                       const nlohmann::json* body = nullptr,
                       const std::string& idempotency_key = {}) const;
    HttpResult get(const std::string& path) const;
    HttpResult post(const std::string& path, const nlohmann::json& body,
                    const std::string& idempotency_key = {}) const;
    HttpResult patch(const std::string& path, const nlohmann::json& body) const;

private:
    std::string base_url_;
    std::string token_;
};

std::string query_bytes(const httplib::Request& request, const std::string& key,
                        std::uint64_t default_value, std::uint64_t maximum,
                        bool& valid);

}  // namespace bgfm
