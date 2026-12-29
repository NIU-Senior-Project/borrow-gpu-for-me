#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <thread>

#include "bgfm/node.hpp"
#include "bgfm/dev_shell.hpp"

namespace {
volatile std::sig_atomic_t stop_requested = 0;
void stop_handler(int) { stop_requested = 1; }
}

int main(int argc, char** argv) {
    try {
        if (argc == 6 && std::string(argv[1]) == "--dev-shell" &&
            std::string(argv[2]) == "--config" && std::string(argv[4]) == "--grant") {
            const auto config = bgfm::node_config_from_json(bgfm::read_json_file(argv[3]));
            bgfm::enter_dev_shell(config, argv[5]);
        }
        std::string path;
        if (argc == 3 && std::string(argv[1]) == "--config") path = argv[2];
        else if (const char* env = std::getenv("BGFM_NODE_CONFIG")) path = env;
        else {
            std::cerr << "usage: bgfm-node-agent --config node.json\n";
            return 2;
        }
        bgfm::NodeService service(bgfm::node_config_from_json(bgfm::read_json_file(path)));
        service.start();
        std::signal(SIGINT, stop_handler);
        std::signal(SIGTERM, stop_handler);
        std::cout << bgfm::json{{"component", "node-agent"}, {"node_id", service.node_id()},
                                 {"callback_url", service.callback_url()},
                                 {"backend", "see protected configuration"}}.dump() << std::endl;
        while (!stop_requested) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        service.stop();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "bgfm-node-agent: " << error.what() << '\n';
        return 1;
    }
}
