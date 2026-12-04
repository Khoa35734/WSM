#pragma once
#include <algorithm>
#include <cctype>
#include <cstddef>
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
            line.find("installer reported a disk or update error") != std::string::npos ||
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

// True only when the entire guest scanout has no visible content at all (dead/uninitialized
// vGPU framebuffer). Critically, macOS's dark Apple boot/installer progress screen (~0.2% white
// pixels on #000000) has thousands of bright white logo/bar pixels and returns FALSE here.
inline bool frame_is_pure_black(const uint8_t* rgb, int width, int height) {
    if (!rgb || width <= 0 || height <= 0) return false;
    const size_t total = static_cast<size_t>(width) * static_cast<size_t>(height);
    size_t bright = 0;
    for (size_t i = 0; i < total; ++i) {
        const size_t off = i * 3;
        if (rgb[off] > 32 || rgb[off + 1] > 32 || rgb[off + 2] > 32) {
            if (++bright > 16) return false;
        }
    }
    return true;
}

// Extract cumulative top-level guest block device rd_bytes and wr_bytes from QEMU's
// `query-blockstats` JSON response without double-counting nested `parent` or `backing` nodes.
inline bool sum_qmp_block_io_bytes(const std::string& response, uint64_t& rd_bytes, uint64_t& wr_bytes) {
    rd_bytes = 0;
    wr_bytes = 0;
    if (response.find("\"return\"") == std::string::npos) return false;
    int brace_depth = 0;
    bool in_str = false;
    bool escape = false;
    bool found_any = false;
    for (size_t i = 0; i < response.size(); ++i) {
        const char c = response[i];
        if (in_str) {
            if (escape) { escape = false; continue; }
            if (c == '\\') { escape = true; continue; }
            if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') {
            // Top-level BlockStats entry's `"stats": { ... }` sits at brace depth 3:
            // { "return": [ { "stats": { "rd_bytes": N, "wr_bytes": M } } ] }
            if (brace_depth == 3) {
                auto match_key = [&](const char* key, uint64_t& acc) -> bool {
                    const size_t klen = std::char_traits<char>::length(key);
                    if (i + 1 + klen >= response.size()) return false;
                    if (response.compare(i + 1, klen, key) != 0 || response[i + 1 + klen] != '"') return false;
                    size_t p = i + 2 + klen;
                    while (p < response.size() && (response[p] == ' ' || response[p] == '\t' || response[p] == ':')) ++p;
                    if (p >= response.size() || !std::isdigit(static_cast<unsigned char>(response[p]))) return false;
                    uint64_t val = 0;
                    while (p < response.size() && std::isdigit(static_cast<unsigned char>(response[p]))) {
                        val = val * 10 + static_cast<uint64_t>(response[p] - '0');
                        ++p;
                    }
                    acc += val;
                    found_any = true;
                    return true;
                };
                match_key("rd_bytes", rd_bytes);
                match_key("wr_bytes", wr_bytes);
            }
            in_str = true;
            continue;
        }
        if (c == '{') ++brace_depth;
        else if (c == '}' && brace_depth > 0) --brace_depth;
    }
    return found_any;
}

// Detect macOS Update Assistant / Installer dark modal failure dialogs (e.g.
// "Storage system verify or repair failed. : (-69716)"), characterized by a dark Recovery
// backdrop, a compact centered amber/yellow warning triangle, and a centered macOS blue
// default action button ("OK") directly underneath it.
inline bool detect_installer_error_dialog(const uint8_t* rgb, int width, int height) {
    if (!rgb || width < 640 || height < 360) return false;
    auto pixel_dark = [&](double rx, double ry) {
        const int x = std::clamp(static_cast<int>(width * rx), 0, width - 1);
        const int y = std::clamp(static_cast<int>(height * ry), 0, height - 1);
        const size_t off = (static_cast<size_t>(y) * width + x) * 3;
        return rgb[off] < 80 && rgb[off + 1] < 80 && rgb[off + 2] < 80;
    };
    if (!pixel_dark(0.20, 0.50) || !pixel_dark(0.80, 0.50) ||
        !pixel_dark(0.20, 0.80) || !pixel_dark(0.80, 0.80)) {
        return false;
    }
    const int x0 = width * 38 / 100, x1 = width * 62 / 100;
    const int y_warn0 = height * 18 / 100, y_warn1 = height * 36 / 100;
    size_t yellow_px = 0;
    int y_min_x = width, y_max_x = 0, y_min_y = height, y_max_y = 0;
    for (int y = y_warn0; y < y_warn1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const size_t off = (static_cast<size_t>(y) * width + x) * 3;
            const int r = rgb[off], g = rgb[off + 1], b = rgb[off + 2];
            if (r >= 200 && g >= 145 && b <= 85 && (r - b) >= 130) {
                ++yellow_px;
                if (x < y_min_x) y_min_x = x;
                if (x > y_max_x) y_max_x = x;
                if (y < y_min_y) y_min_y = y;
                if (y > y_max_y) y_max_y = y;
            }
        }
    }
    const size_t min_yellow = std::max<size_t>(32, static_cast<size_t>(width) * height / 2500);
    if (yellow_px < min_yellow) return false;
    if ((y_max_x - y_min_x) > width / 8 || (y_max_y - y_min_y) > height / 6) return false;

    const int y_btn0 = std::max(y_max_y + 4, height * 30 / 100);
    const int y_btn1 = height * 48 / 100;
    size_t blue_px = 0;
    for (int y = y_btn0; y < y_btn1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const size_t off = (static_cast<size_t>(y) * width + x) * 3;
            const int r = rgb[off], g = rgb[off + 1], b = rgb[off + 2];
            if (r <= 55 && g >= 85 && g <= 170 && b >= 195) {
                ++blue_px;
            }
        }
    }
    const size_t min_blue = std::max<size_t>(80, static_cast<size_t>(width) * height / 800);
    return blue_px >= min_blue;
}

struct DiskActivityWindow {
    uint64_t total_disk_bytes = 0;
    uint64_t grown_bytes = 0;
    uint64_t recent_growth_bytes = 0;
    uint64_t recent_qmp_rd_bytes = 0;
    uint64_t recent_qmp_wr_bytes = 0;
    bool qmp_io_valid = false;
    int window_seconds = 0;
    int last_write_age_seconds = -1;
};

inline bool black_screen_recovery_due(const DiskActivityWindow& io,
                                      bool pure_black,
                                      int pure_black_seconds,
                                      int recoveries_used) {
    constexpr uint64_t kGiB = 1024ull * 1024 * 1024;
    constexpr uint64_t kQuietWriteBytes = 4ull * 1024 * 1024;
    constexpr uint64_t kQuietReadBytes = 16ull * 1024 * 1024;
    if (!pure_black || pure_black_seconds < 300 || recoveries_used >= 2) return false;
    if (io.grown_bytes < 10 * kGiB && io.total_disk_bytes < 30 * kGiB) return false;
    if (io.window_seconds < 300 || io.recent_growth_bytes > kQuietWriteBytes) return false;
    if (io.last_write_age_seconds >= 0 && io.last_write_age_seconds < 180) return false;
    if (io.qmp_io_valid) {
        if (io.recent_qmp_wr_bytes > kQuietWriteBytes || io.recent_qmp_rd_bytes > kQuietReadBytes) {
            return false;
        }
    } else if (io.last_write_age_seconds < 300) {
        // Without QMP block I/O telemetry, require a full 5-minute host file mtime idle period.
        return false;
    }
    return true;
}
}
