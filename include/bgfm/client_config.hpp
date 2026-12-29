#pragma once

#include <filesystem>
#include <string>

#include "bgfm/types.hpp"

namespace bgfm {
namespace fs = std::filesystem;

struct ClientConfig {
    std::string manager_url = "http://127.0.0.1:8080";
    std::string token;
};

fs::path client_config_directory();
fs::path client_config_path();
ClientConfig load_client_config();
void save_client_config(const ClientConfig& config);
std::string normalize_manager_url(std::string url);
void validate_client_token(const std::string& token);

}  // namespace bgfm
