#pragma once
#include <cstdint>
#include <sstream>
#include <string>
namespace wsm::runtime {
// Older builds did not write wsm-installing. Recover their last recorded launch,
// but never treat a new VM, a failed installer or account setup as an active install.
inline bool legacy_install_needs_resume(const std::string& log) {
    bool pending = false;
    std::istringstream input(log); std::string line;
    while (std::getline(input, line)) {
        if (line.find("[downloading]") != std::string::npos || line.find("[creating]") != std::string::npos ||
            line.find("[disk]") != std::string::npos || line.find("[copying]") != std::string::npos ||
            line.find("[first_boot]") != std::string::npos || line.find("[finishing]") != std::string::npos ||
            line.find("[ready]") != std::string::npos ||
            line.find("installer reported an error") != std::string::npos ||
            line.find("couldn't start the macOS installation command") != std::string::npos) pending = false;
        if (line.find("guest$ ") != std::string::npos && line.find("/Resources/startosinstall") != std::string::npos &&
            line.find("--agreetolicense --volume") != std::string::npos) pending = true;
    }
    return pending;
}

enum class GuestQmpState { Unreachable, Running, PausedOrFaulted };

// Distinguish an actively running QEMU guest from one that paused or faulted
// (for example on WHPX exit code 4 during a macOS installer warm reset).
inline GuestQmpState classify_qmp_status(bool executed, const std::string& response) {
    if (!executed) return GuestQmpState::Unreachable;
    if (response.find("\"running\":true") != std::string::npos ||
        response.find("\"running\": true") != std::string::npos) {
        return GuestQmpState::Running;
    }
    if (response.find("\"running\":false") != std::string::npos ||
        response.find("\"running\": false") != std::string::npos) {
        return GuestQmpState::PausedOrFaulted;
    }
    return GuestQmpState::Running;
}

inline bool black_screen_recovery_due(uint64_t total_disk_bytes, uint64_t grown_bytes,
                                      uint64_t recent_growth_bytes, int recent_window_s,
                                      int black_seconds, int recoveries_used) {
    constexpr uint64_t kGiB = 1024ull * 1024 * 1024;
    constexpr uint64_t kQuietBytes = 4ull * 1024 * 1024;
    return recoveries_used < 2 &&
           (grown_bytes >= 10 * kGiB || total_disk_bytes >= 30 * kGiB) &&
           recent_window_s >= 240 &&
           recent_growth_bytes <= kQuietBytes &&
           black_seconds >= 180;
}
}
