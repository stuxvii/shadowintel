#pragma once

#include <string>

namespace shadowintel {

struct PlatformResult {
    bool supported{false};
    std::string message;
};

// Acquires the per-user Windows singleton mutex and verifies an Intel DXGI adapter.
// The returned message explains the current platform readiness level.
[[nodiscard]] PlatformResult initialize_platform();
void release_platform() noexcept;

} // namespace shadowintel
