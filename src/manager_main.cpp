#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <thread>

#include "bgfm/manager.hpp"

namespace {
volatile std::sig_atomic_t stop_requested = 0;
void stop_handler(int) { stop_requested = 1; }
}

int main(int argc, char** argv) {
    try {
        std::string path;
        if (argc == 3 && std::string(argv[1]) == "--config") path = argv[2];
        else if (const char* env = std::getenv("BGFM_MANAGER_CONFIG")) path = env;
        else {
            std::cerr << "usage: bgfm-manager --config manager.json\n";
            return 2;
        }
        bgfm::ManagerService service(bgfm::manager_config_from_json(bgfm::read_json_file(path)));
        service.start();
        std::signal(SIGINT, stop_handler);
        std::signal(SIGTERM, stop_handler);
        std::cout << bgfm::json{{"component", "manager"}, {"url", service.base_url()}}.dump() << std::endl;
        while (!stop_requested) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        service.stop();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "bgfm-manager: " << error.what() << '\n';
        return 1;
    }
}
