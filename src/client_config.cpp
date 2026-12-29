#include "bgfm/client_config.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <stdexcept>

#include "bgfm/util.hpp"

namespace bgfm {

fs::path client_config_directory() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    fs::path root;
    if (xdg && *xdg) {
        root = xdg;
    } else {
        const char* home = std::getenv("HOME");
        if (!home || !*home) throw std::runtime_error("HOME is required to locate client configuration");
        root = fs::path(home) / ".config";
    }
    if (!root.is_absolute()) throw std::invalid_argument("client configuration root must be an absolute path");
    return root / "bgfm";
}

fs::path client_config_path() {
    return client_config_directory() / "config.json";
}

std::string normalize_manager_url(std::string url) {
    while (!url.empty() && url.back() == '/') url.pop_back();
    const auto scheme = url.find("://");
    if (scheme == std::string::npos ||
        (url.substr(0, scheme) != "http" && url.substr(0, scheme) != "https"))
        throw std::invalid_argument("manager URL must start with http:// or https://");
    const auto authority = url.substr(scheme + 3);
    if (authority.empty() || authority.size() > 2048 ||
        authority.find_first_of("/?#") != std::string::npos ||
        std::any_of(url.begin(), url.end(), [](unsigned char c) { return std::iscntrl(c) || c == ' '; }))
        throw std::invalid_argument("manager URL must be an HTTP(S) origin without a path, query or fragment");
    return url;
}

void validate_client_token(const std::string& token) {
    if (token.size() < 16 || token.size() > 4096 ||
        std::any_of(token.begin(), token.end(), [](unsigned char c) { return c <= 0x20 || c == 0x7f; }))
        throw std::invalid_argument("token must be 16-4096 printable bytes without whitespace");
}

ClientConfig load_client_config() {
    const auto path = client_config_path();
    std::error_code error;
    if (!fs::exists(path, error)) {
        if (error) throw std::runtime_error("cannot inspect client configuration: " + error.message());
        return {};
    }
    const auto value = json::parse(read_text_file(path, 16384));
    if (!value.is_object() || value.value("version", 0) != 1)
        throw std::invalid_argument("unsupported client configuration; run bgfm login again");
    ClientConfig config;
    if (value.contains("manager_url")) {
        if (!value.at("manager_url").is_string())
            throw std::invalid_argument("client manager_url must be a string");
        config.manager_url = normalize_manager_url(value.at("manager_url").get<std::string>());
    }
    if (value.contains("token")) {
        if (!value.at("token").is_string()) throw std::invalid_argument("client token must be a string");
        config.token = value.at("token").get<std::string>();
        validate_client_token(config.token);
    }
    return config;
}

void save_client_config(const ClientConfig& config) {
    json value{{"version", 1}, {"manager_url", normalize_manager_url(config.manager_url)}};
    if (!config.token.empty()) {
        validate_client_token(config.token);
        value["token"] = config.token;
    }
    atomic_write_file(client_config_path(), value.dump(2) + "\n", 0600);
}

}  // namespace bgfm
