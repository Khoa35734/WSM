#pragma once
#include "wsm/guest_app_path.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace wsm::runtime {

// Returns true if `raw` names a file with a `.xip` extension (case-insensitive, non-empty stem).
inline bool has_xip_extension(std::string_view raw) {
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t' || raw.front() == '\r' ||
                            raw.front() == '\n' || raw.front() == '"' || raw.front() == '\'')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' ||
                            raw.back() == '\n' || raw.back() == '"' || raw.back() == '\'' ||
                            raw.back() == '/' || raw.back() == '\\')) {
        raw.remove_suffix(1);
    }
    const size_t slash = raw.find_last_of("/\\");
    const std::string_view name = slash == std::string_view::npos ? raw : raw.substr(slash + 1);
    if (name.size() <= 4) return false;
    const std::string_view ext = name.substr(name.size() - 4);
    return ext[0] == '.' &&
           std::tolower(static_cast<unsigned char>(ext[1])) == 'x' &&
           std::tolower(static_cast<unsigned char>(ext[2])) == 'i' &&
           std::tolower(static_cast<unsigned char>(ext[3])) == 'p';
}

// Pre-copy guest APFS `/System/Volumes/Data` requirement: 1x inbox archive + ~2.5x expanded app + 512 MiB headroom.
inline uint64_t required_xip_guest_free_bytes(uint64_t archive_bytes) {
    constexpr uint64_t kHeadroom = 512ULL << 20;
    if (archive_bytes > (std::numeric_limits<uint64_t>::max() - kHeadroom) / 7ULL) {
        return std::numeric_limits<uint64_t>::max();
    }
    return (archive_bytes * 7ULL) / 2ULL + kHeadroom;
}

// Host Windows disk space needed, accounting for uncompacted qcow2 slack already allocated on disk.
inline uint64_t required_xip_host_free_bytes(uint64_t archive_bytes, uint64_t qcow2_file_bytes,
                                             uint64_t guest_used_bytes) {
    constexpr uint64_t kMinFloor = 1ULL << 30; // 1 GiB minimum floor
    const uint64_t needed_guest = required_xip_guest_free_bytes(archive_bytes);
    const uint64_t slack = qcow2_file_bytes > guest_used_bytes ? (qcow2_file_bytes - guest_used_bytes) : 0;
    if (needed_guest <= slack) return kMinFloor;
    const uint64_t remaining = needed_guest - slack;
    return std::max(remaining, kMinFloor);
}

// Parses POSIX `df -Pk <path>` output into byte counts (`Used` and `Available` columns).
inline bool parse_df_pk_output(const std::string& df_output, uint64_t& out_used_bytes,
                               uint64_t& out_avail_bytes) {
    auto parse_u64 = [](const std::string& tok, uint64_t& val) -> bool {
        if (tok.empty()) return false;
        uint64_t acc = 0;
        for (unsigned char c : tok) {
            if (!std::isdigit(c)) return false;
            const uint64_t digit = static_cast<uint64_t>(c - '0');
            if (acc > (std::numeric_limits<uint64_t>::max() - digit) / 10ULL) return false;
            acc = acc * 10ULL + digit;
        }
        val = acc;
        return true;
    };

    std::istringstream lines(df_output);
    std::string line;
    bool found = false;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;

        std::istringstream toks(line);
        std::vector<std::string> fields;
        std::string tok;
        while (toks >> tok) fields.push_back(tok);
        if (fields.size() < 5) continue;

        // Locate the Capacity% field so device/filesystem names containing spaces still parse.
        size_t cap_idx = std::string::npos;
        for (size_t i = 3; i < fields.size(); ++i) {
            const std::string& f = fields[i];
            if (f.size() >= 2 && f.back() == '%' && std::isdigit(static_cast<unsigned char>(f[0]))) {
                cap_idx = i;
                break;
            }
        }
        if (cap_idx == std::string::npos || cap_idx < 3) continue;

        uint64_t total_kb = 0, used_kb = 0, avail_kb = 0;
        if (!parse_u64(fields[cap_idx - 3], total_kb)) continue;
        if (!parse_u64(fields[cap_idx - 2], used_kb)) continue;
        if (!parse_u64(fields[cap_idx - 1], avail_kb)) continue;
        if (used_kb > (std::numeric_limits<uint64_t>::max() >> 10) ||
            avail_kb > (std::numeric_limits<uint64_t>::max() >> 10)) {
            continue;
        }
        out_used_bytes = used_kb << 10;
        out_avail_bytes = avail_kb << 10;
        found = true;
    }
    return found;
}

inline std::string format_bytes_human(uint64_t bytes) {
    char buf[64]{};
    if (bytes >= (1ULL << 30)) {
        std::snprintf(buf, sizeof(buf), "%.1f GB", static_cast<double>(bytes) / 1073741824.0);
    } else {
        uint64_t mb = bytes >> 20;
        if (bytes > 0 && mb == 0) mb = 1;
        std::snprintf(buf, sizeof(buf), "%llu MB", static_cast<unsigned long long>(mb));
    }
    return std::string(buf);
}

inline int copy_progress_percent(uint64_t sent_bytes, uint64_t total_bytes) {
    if (total_bytes == 0) return 20;
    const uint64_t clamped = std::min(sent_bytes, total_bytes);
    const int pct = 15 + static_cast<int>((clamped * 30ULL) / total_bytes);
    return std::clamp(pct, 15, 45);
}

inline int xip_unpack_progress_percent(uint64_t unpacked_kb, uint64_t archive_kb) {
    if (archive_kb == 0) return 60;
    const uint64_t expected_kb = (archive_kb * 28ULL) / 10ULL;
    if (expected_kb == 0) return 60;
    const uint64_t clamped = std::min(unpacked_kb, expected_kb);
    const int pct = 50 + static_cast<int>((clamped * 30ULL) / expected_kb);
    return std::clamp(pct, 50, 80);
}

// Built-in macOS apps offered/seeded by WSM (protected from deletion on Uninstall).
inline bool is_builtin_system_app_id(std::string_view id) {
    static constexpr std::string_view kBuiltinIds[] = {
        "com.apple.Safari",
        "com.apple.AppStore",
        "com.apple.finder",
        "com.apple.systempreferences",
        "com.apple.Console",
        "com.apple.DiskUtility",
        "com.apple.MobileSMS",
        "com.apple.FaceTime",
        "com.apple.Terminal",
        "com.apple.ActivityMonitor",
        "com.apple.calculator",
        "com.apple.iCal",
        "com.apple.Notes",
        "com.apple.reminders",
        "com.apple.Preview",
        "com.apple.Photos",
        "com.apple.Music",
        "com.apple.mail",
        "com.apple.Maps",
        "com.apple.weather",
        "com.apple.clock",
        "com.apple.AddressBook",
        "com.apple.QuickTimePlayerX",
        "com.apple.shortcuts",
        "com.apple.freeform",
        "com.apple.Stickies",
        "com.apple.FontBook",
        "com.apple.ScriptEditor2",
        "com.apple.SystemProfiler",
        "com.apple.screenshot.launcher",
        "com.apple.Automator",
        "com.apple.podcasts",
        "com.apple.TV",
        "com.apple.iBooksX",
        "com.apple.Passwords",
        "com.apple.PhotoBooth",
        "com.apple.VoiceMemos",
        "com.apple.stocks",
        "com.apple.Chess",
        "com.apple.Dictionary",
    };
    for (std::string_view b : kBuiltinIds) {
        if (id == b) return true;
    }
    return false;
}

// Allows real deletion from `/Applications/<App>.app` for user-installed apps (including Apple apps
// like `com.apple.dt.Xcode`), while blocking built-in macOS apps and nested/system paths.
inline bool can_uninstall_guest_app(const std::string& bundle_id, const std::string& bundle_path) {
    if (!is_guest_app_path(bundle_path)) return false;
    if (is_builtin_system_app_id(bundle_id)) return false;
    if (bundle_path.rfind("/Applications/", 0) != 0) return false;
    if (bundle_path == "/Applications/Safari.app") return false;
    if (bundle_path.size() <= 18) return false;
    if (bundle_path.find('/', 14) != std::string::npos) return false;
    return true;
}

} // namespace wsm::runtime
