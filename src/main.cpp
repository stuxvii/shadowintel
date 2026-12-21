#include "shadowintel/config.hpp"
#include "shadowintel/recorder.hpp"

#include <exception>
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    using namespace shadowintel;
    try {
        for (int i = 1; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--help" || std::string_view(argv[i]) == "-h") {
                std::cout << usage_text();
                return 0;
            }
        }
        const Config config = parse_config(argc, argv);
        if (config.self_test) {
            std::cout << "Use the shadowintel_core_tests target for the portable core tests.\n";
            return 0;
        }
        return run_recorder(config);
    } catch (const std::exception& error) {
        std::cerr << "shadowintel: " << error.what() << '\n';
        return 1;
    }
}
