#include <gtest/gtest.h>

#include <cstdlib>
#include <optional>
#include <string>

#include "bgfm/client_config.hpp"
#include "bgfm/util.hpp"

using namespace bgfm;

namespace {

class EnvironmentGuard {
public:
    explicit EnvironmentGuard(std::string name) : name_(std::move(name)) {
        if (const char* value = std::getenv(name_.c_str())) previous_ = value;
    }
    ~EnvironmentGuard() {
        if (previous_) setenv(name_.c_str(), previous_->c_str(), 1);
        else unsetenv(name_.c_str());
    }
private:
    std::string name_;
    std::optional<std::string> previous_;
};

}  // namespace

TEST(ClientConfig, UsesXdgStorageAndRoundTripsWithoutExposingSecrets) {
    EnvironmentGuard xdg("XDG_CONFIG_HOME");
    EnvironmentGuard home("HOME");
    const auto root = fs::temp_directory_path() / ("bgfm-client-config-" + random_hex(8));
    secure_create_directories(root / "xdg");
    setenv("XDG_CONFIG_HOME", (root / "xdg").c_str(), 1);
    setenv("HOME", (root / "home").c_str(), 1);

    EXPECT_EQ(client_config_path(), root / "xdg" / "bgfm" / "config.json");
    const auto initial = load_client_config();
    EXPECT_EQ(initial.manager_url, "http://127.0.0.1:8080");
    EXPECT_TRUE(initial.token.empty());

    ClientConfig config;
    config.manager_url = "https://gpu.example.test/";
    config.token = "client-test-token-0123456789";
    save_client_config(config);
    const auto loaded = load_client_config();
    EXPECT_EQ(loaded.manager_url, "https://gpu.example.test");
    EXPECT_EQ(loaded.token, config.token);
    EXPECT_EQ(fs::status(client_config_directory()).permissions() & fs::perms::all,
              fs::perms::owner_all);
    EXPECT_EQ(fs::status(client_config_path()).permissions() & fs::perms::all,
              fs::perms::owner_read | fs::perms::owner_write);

    config.token.clear();
    save_client_config(config);
    EXPECT_TRUE(load_client_config().token.empty());
    EXPECT_EQ(read_text_file(client_config_path(), 16384).find("client-test-token"), std::string::npos);

    unsetenv("XDG_CONFIG_HOME");
    EXPECT_EQ(client_config_path(), root / "home" / ".config" / "bgfm" / "config.json");
    fs::remove_all(root);
}

TEST(ClientConfig, RejectsInvalidUrlsTokensAndUnsupportedFiles) {
    EnvironmentGuard xdg("XDG_CONFIG_HOME");
    const auto root = fs::temp_directory_path() / ("bgfm-client-config-invalid-" + random_hex(8));
    setenv("XDG_CONFIG_HOME", root.c_str(), 1);
    EXPECT_THROW(normalize_manager_url("file:///tmp/manager"), std::invalid_argument);
    EXPECT_THROW(normalize_manager_url("https://gpu.example.test/path"), std::invalid_argument);
    EXPECT_THROW(validate_client_token("short"), std::invalid_argument);
    EXPECT_THROW(validate_client_token("token with spaces 0123456789"), std::invalid_argument);

    atomic_write_file(client_config_path(), "{\"version\":999}\n", 0600);
    EXPECT_THROW(load_client_config(), std::invalid_argument);
    fs::remove_all(root);
}
