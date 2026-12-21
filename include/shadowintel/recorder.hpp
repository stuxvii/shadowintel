#pragma once

#include "shadowintel/config.hpp"

namespace shadowintel {

// Runs the Windows desktop-capture replay daemon, or handles --dump-now / --status / --list-monitors.
int run_recorder(const Config& config);

} // namespace shadowintel
