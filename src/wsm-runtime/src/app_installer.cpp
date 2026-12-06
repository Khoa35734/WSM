#include "wsm/app_installer.hpp"
#include "wsm/guest_app_path.hpp"
#include "wsm/runtime_storage.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/xip_support.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace wsm::runtime {

namespace fs = std::filesystem;

namespace {

std::string jesc(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': break;
            case '\t': o += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) break;
                o += c;
        }
    }
    return o;
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// A file name that's safe on the remote command line; keeps compound extensions (.tar.gz).
std::string safe_remote_name(const std::string& name) {
    std::string o;
    for (char c : name) o += (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_') ? c : '_';
    return o.empty() ? std::string("package") : o;
}

std::vector<std::string> split(const std::string& s, char d) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == d) { out.push_back(cur); cur.clear(); }
        else cur += c;
    }
    out.push_back(cur);
    return out;
}

// Paths arrive as UTF-8 (HTTP body from the manager, Explorer handler, file picker). The narrow
// std::filesystem / CreateProcessA APIs read them in the ANSI code page instead, so any non-ASCII
// character (a Chinese, Cyrillic or accented folder name) made a present file "not found" (#123).
std::wstring widen(const std::string& s, UINT cp) {
    if (s.empty()) return {};
    const DWORD flags = cp == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0;
    int n = MultiByteToWideChar(cp, flags, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(cp, flags, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

// The file as Windows knows it: UTF-8 first, then the ANSI code page (older callers).
fs::path resolve_local(const std::string& utf8) {
    std::error_code ec;
    fs::path p(widen(utf8, CP_UTF8));
    if (!p.empty() && fs::exists(p, ec)) return p;
    fs::path a(widen(utf8, CP_ACP));
    if (!a.empty() && fs::exists(a, ec)) return a;
    return p.empty() ? a : p;
}

// Last path component of a UTF-8 path, without converting through the ANSI code page.
std::string utf8_filename(const std::string& path) {
    std::string p = path;
    while (!p.empty() && (p.back() == '\\' || p.back() == '/')) p.pop_back();
    const auto cut = p.find_last_of("\\/");
    return cut == std::string::npos ? p : p.substr(cut + 1);
}

std::string utf8_stem(const std::string& path) {
    std::string n = utf8_filename(path);
    const auto dot = n.find_last_of('.');
    return dot == std::string::npos || dot == 0 ? n : n.substr(0, dot);
}

int run_hidden_w(std::wstring cmdline, DWORD timeout_ms) {
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return -1;
    if (WaitForSingleObject(pi.hProcess, timeout_ms) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 255);
    DWORD code = 255;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

} // namespace

bool png_to_ico(const std::string& png_path, const std::string& ico_path) {
    std::ifstream in(png_path, std::ios::binary);
    if (!in) return false;
    std::string png((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (png.size() < 24 || png.compare(1, 3, "PNG") != 0) return false;
    auto u32 = [](uint32_t v, std::string& o) { for (int i = 0; i < 4; ++i) o += static_cast<char>((v >> (8 * i)) & 0xFF); };
    auto u16 = [](uint16_t v, std::string& o) { o += static_cast<char>(v & 0xFF); o += static_cast<char>(v >> 8); };
    std::string ico;
    u16(0, ico); u16(1, ico); u16(1, ico);               // ICONDIR: reserved, type=icon, count
    ico += '\0'; ico += '\0'; ico += '\0'; ico += '\0';  // 256x256 (0 = 256), no palette, reserved
    u16(1, ico); u16(32, ico);                           // planes, bpp
    u32(static_cast<uint32_t>(png.size()), ico);
    u32(22, ico);                                        // data offset
    ico += png;
    fs::create_directories(fs::path(ico_path).parent_path());
    std::ofstream out(ico_path, std::ios::binary | std::ios::trunc);
    out.write(ico.data(), static_cast<std::streamsize>(ico.size()));
    return static_cast<bool>(out);
}

AppInstaller::AppInstaller(std::string wsm_root, RuntimeHost& runtime, WindowStreamer& streamer,
                           AppRegistry& registry, std::mutex& registry_mu)
    : root_(std::move(wsm_root)), runtime_(runtime), streamer_(streamer), registry_(registry), registry_mu_(registry_mu) {}

AppInstaller::~AppInstaller() {
    if (worker_.joinable()) worker_.join();
}

uint64_t AppInstaller::start(const std::string& raw, bool open_after) {
    if (busy_.exchange(true)) return 0;
    std::string path = raw;
    while (!path.empty() && (path.back() == '\r' || path.back() == '\n' || path.back() == ' ' || path.back() == '"')) path.pop_back();
    while (!path.empty() && (path.front() == '"' || path.front() == ' ')) path.erase(0, 1);
    uint64_t job = next_job_.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(mu_);
        st_ = InstallStatus{};
        st_.job = job;
        st_.running = true;
        st_.file = utf8_filename(path);
        st_.stage = "Getting ready";
        st_.opens = open_after;
    }
    if (worker_.joinable()) worker_.join();
    worker_ = std::thread(&AppInstaller::run, this, job, path, open_after, false);
    return job;
}

uint64_t AppInstaller::start_builtin(const std::string& a, bool open_after) {
    if (!is_guest_app_path(a) || busy_.exchange(true)) return 0;
    uint64_t job = next_job_.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(mu_);
        st_ = InstallStatus{};
        st_.job = job;
        st_.running = true;
        st_.file = guest_app_name(a);
        st_.stage = "Getting ready";
        st_.opens = open_after;
    }
    if (worker_.joinable()) worker_.join();
    worker_ = std::thread(&AppInstaller::run, this, job, a, open_after, true);
    return job;
}

InstallStatus AppInstaller::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    return st_;
}

std::string AppInstaller::status_json() const {
    InstallStatus s = status();
    std::ostringstream o;
    o << "{\"job\":" << s.job << ",\"running\":" << (s.running ? "true" : "false")
      << ",\"done\":" << (s.done ? "true" : "false") << ",\"ok\":" << (s.ok ? "true" : "false")
      << ",\"percent\":" << s.percent << ",\"stage\":\"" << jesc(s.stage) << "\",\"error\":\"" << jesc(s.error)
      << "\",\"file\":\"" << jesc(s.file) << "\",\"opens\":" << (s.opens ? "true" : "false") << ",\"apps\":[";
    for (size_t i = 0; i < s.app_ids.size(); ++i)
        o << (i ? "," : "") << "{\"id\":\"" << jesc(s.app_ids[i]) << "\",\"name\":\"" << jesc(s.app_names[i]) << "\"}";
    o << "]}";
    return o.str();
}

void AppInstaller::set(int percent, const std::string& stage) {
    std::lock_guard<std::mutex> lk(mu_);
    st_.percent = percent;
    st_.stage = stage;
}

void AppInstaller::fail(const std::string& error) {
    std::lock_guard<std::mutex> lk(mu_);
    st_.running = false;
    st_.done = true;
    st_.ok = false;
    st_.error = error;
}

void AppInstaller::run(uint64_t, std::string path, bool open_after, bool builtin) {
    struct Release { std::atomic<bool>& b; ~Release() { b.store(false); } } release{busy_};
    std::error_code ec;
    fs::path source;
    bool is_dir = false;
    bool is_xip = false;
    uint64_t source_bytes = 0;
    std::string display_name;
    if (!builtin) {
        source = path.empty() ? fs::path() : resolve_local(path);
        if (source.empty() || !fs::exists(source, ec)) { fail("That file couldn't be found. It may have been moved."); return; }
        is_dir = fs::is_directory(source, ec);
        display_name = utf8_filename(path);
        is_xip = !is_dir && has_xip_extension(display_name);
        if (!is_dir) {
            source_bytes = fs::file_size(source, ec);
            if (ec) source_bytes = 0;
        }
    }

    // 1. Runtime awake and reachable.
    set(5, "Starting the macOS runtime");
    std::string err;
    const bool was_running = runtime_.status().state == RtState::Running;
    if (!runtime_.ensure_running(err)) { fail("The macOS runtime couldn't start: " + err); return; }
    if (!was_running || !streamer_.watching()) streamer_.kick();
    bool up = false;
    for (int i = 0; i < 120 && !up; ++i) {
        up = streamer_.guest_exec("true", nullptr, 15000) == 0;
        if (!up) Sleep(2000);
    }
    if (!up) { fail("The macOS runtime didn't respond. Try again in a minute."); return; }

    if (is_xip && source_bytes > 0) {
        set(10, "Checking free disk space");
        std::string df_out;
        uint64_t guest_used = 0, guest_avail = 0;
        if (streamer_.guest_exec("df -Pk /System/Volumes/Data", &df_out, 15000) == 0 &&
            parse_df_pk_output(df_out, guest_used, guest_avail)) {
            const uint64_t need_guest = required_xip_guest_free_bytes(source_bytes);
            if (guest_avail < need_guest) {
                fail("Not enough free space in the macOS runtime to install " + display_name +
                     " (needs about " + format_bytes_human(need_guest) + " free, " +
                     format_bytes_human(guest_avail) + " available). Try Settings > Free up space or remove unused Mac apps.");
                return;
            }
        }
        const fs::path root_path(widen(root_, CP_UTF8));
        const fs::path rt_dir = runtime_storage_path(root_path);
        const fs::path qcow2 = rt_dir / "vms" / "wsm-default" / "disk.qcow2";
        const uint64_t qcow2_bytes = fs::exists(qcow2, ec) ? fs::file_size(qcow2, ec) : 0;
        const fs::path probe_dir = fs::exists(rt_dir, ec) ? rt_dir : root_path;
        ULARGE_INTEGER host_avail{};
        if (GetDiskFreeSpaceExW(probe_dir.c_str(), &host_avail, nullptr, nullptr)) {
            const uint64_t need_host = required_xip_host_free_bytes(source_bytes, qcow2_bytes, guest_used);
            if (host_avail.QuadPart < need_host) {
                fail("Not enough free disk space on Windows to unpack " + display_name +
                     " (needs about " + format_bytes_human(need_host) + " free, " +
                     format_bytes_human(host_avail.QuadPart) + " available).");
                return;
            }
        }
    }

    const std::string inbox = "Library/Caches/WSM/inbox";
    streamer_.guest_exec("mkdir -p ~/" + inbox + " ~/Library/Caches/WSM/icons", nullptr, 20000);
    if (!streamer_.copy_to_guest(root_ + "\\src\\wsm-guest\\agent\\wsm-install.sh", "Library/Caches/WSM/wsm-install.sh")) {
        fail("The installer couldn't be copied into the macOS runtime."); return;
    }
    std::string install_cmd;
    if (builtin) {
        // Ships with macOS: nothing to copy, the script only reports it (path vetted in start_builtin).
        set(45, "Adding " + guest_app_name(path));
        const std::string command = "zsh ~/Library/Caches/WSM/wsm-install.sh --builtin " +
                                    guest_shell_quote(path) + " ~/Library/Caches/WSM/icons";
        // SSH is launched through the Windows ANSI API; encode UTF-8 commands so Unicode app
        // names arrive unchanged and shell metacharacters remain inside the quoted argument.
        install_cmd = "printf %s " + guest_command_base64(command) + " | base64 -D | zsh";
    } else {
    // 2. Copy in. A folder (.app on Windows) is packed first; regular files stream directly over SSH
    //    stdin so any Unicode path or drive copies without duplicating large archives on Windows.
    set(15, "Copying " + display_name);
    fs::path transfer_src = source;
    fs::path tmp_pack;
    std::string remote_name = safe_remote_name(display_name);
    if (is_dir) {
        const fs::path staging_dir = fs::path(widen(root_, CP_UTF8)) / "cache" / "tmp" / "wsm-import";
        fs::create_directories(staging_dir, ec);
        const fs::path pack = staging_dir / (L"wsm-pack-" + std::to_wstring(GetTickCount64()) + L".tar");
        std::wstring cmd = L"C:\\Windows\\System32\\tar.exe -cf \"" + pack.wstring() + L"\" -C \"" +
                           source.parent_path().wstring() + L"\" \"" + source.filename().wstring() + L"\"";
        if (run_hidden_w(cmd, 10 * 60 * 1000) != 0) { fail("The app folder couldn't be packed for copying."); return; }
        tmp_pack = pack;
        transfer_src = pack;
        remote_name += ".tar";
    }
    const bool copied = streamer_.copy_file_to_guest_with_progress(
        transfer_src, inbox + "/" + remote_name, 120 * 60 * 1000,
        [&](uint64_t sent, uint64_t total) {
            const std::string label = total >= (64ULL << 20)
                ? ("Copying " + display_name + " (" + format_bytes_human(sent) + " / " + format_bytes_human(total) + ")")
                : ("Copying " + display_name);
            set(copy_progress_percent(sent, total), label);
        });
    if (!tmp_pack.empty()) fs::remove(tmp_pack, ec);
    if (!copied) { fail("The file couldn't be copied into the macOS runtime."); return; }

    // 3. Install inside macOS.
    set(48, is_xip ? ("Verifying and unpacking " + utf8_stem(path)) : std::string("Installing"));
    install_cmd = "zsh ~/Library/Caches/WSM/wsm-install.sh ~/" + inbox + "/" + remote_name + " ~/Library/Caches/WSM/icons; "
                  "rc=$?; rm -f ~/" + inbox + "/" + remote_name + "; exit $rc";
    }
    struct Found { std::string id, name, ver, app, png; };
    std::vector<Found> found;
    std::string last_error;
    int unpack_pct = 50;
    std::string current_stage = is_xip ? ("Verifying and unpacking " + utf8_stem(path)) : std::string("Installing");
    int rc = streamer_.guest_exec(
        install_cmd,
        nullptr, 120 * 60 * 1000,   // Xcode: unpacking a .xip and its first-launch setup
        [&](const std::string& line) {
            if (line.rfind("PROGRESS_KB ", 0) == 0) {
                std::istringstream iss(line.substr(12));
                uint64_t used_kb = 0, xip_kb = 0;
                if (iss >> used_kb >> xip_kb) {
                    unpack_pct = xip_unpack_progress_percent(used_kb, xip_kb);
                    set(unpack_pct, current_stage);
                }
            } else if (line.rfind("STAGE ", 0) == 0) {
                current_stage = line.substr(6);
                int pct = is_xip ? std::max(unpack_pct, 50) : 60;
                if (current_stage.rfind("Preparing Xcode", 0) == 0) pct = 82;
                else if (current_stage == "Finishing") pct = 84;
                set(pct, current_stage);
            } else if (line.rfind("ERROR ", 0) == 0) {
                last_error = line.substr(6);
            } else if (line.rfind("APP ", 0) == 0) {
                auto f = split(line.substr(4), '\t');
                if (f.size() >= 5 && !f[0].empty()) found.push_back({f[0], f[1], f[2], f[3], f[4]});
            }
        });
    if (rc != 0 || found.empty()) {
        std::string why = last_error.empty() ? "the installer stopped unexpectedly" : last_error;
        fail(std::string(builtin ? "Couldn't add " : "Couldn't install ") +
             (builtin ? guest_app_name(path) : utf8_stem(path)) + ": " + why + ".");
        return;
    }

    // 4. Icons, registry, shortcuts.
    set(85, "Adding to Start menu and Desktop");
    std::vector<std::string> ids, names;
    for (auto& a : found) {
        std::string png = root_ + "\\runtime\\apps\\icons\\" + a.id + ".png";
        std::string ico = root_ + "\\runtime\\apps\\icons\\" + a.id + ".ico";
        fs::create_directories(root_ + "\\runtime\\apps\\icons", ec);
        if (streamer_.copy_from_guest(a.png, png)) png_to_ico(png, ico);

        AppBundleInfo info;
        info.id = a.id;
        info.name = a.name;
        info.version = a.ver;
        info.bundle_path = a.app;                         // path inside the runtime
        info.executable_path = a.app;
        info.icon_path = fs::exists(png, ec) ? png : std::string();
        info.arch = BinaryArch::Universal;
        {
            std::lock_guard<std::mutex> lk(registry_mu_);
            registry_.upsert(info);
            registry_.save();
        }
        std::string lnk;
        create_app_start_menu_shortcut(a.name, a.id, fs::exists(ico, ec) ? ico : std::string(), lnk);
        ids.push_back(a.id);
        names.push_back(a.name);
    }
    if (!builtin && !ids.empty()) {
        std::lock_guard<std::mutex> lk(registry_mu_);
        const fs::path hidden_path = fs::path(widen(root_, CP_UTF8)) / "runtime" / "config" / "hidden-apps.txt";
        if (fs::exists(hidden_path, ec)) {
            std::ifstream in(hidden_path);
            std::vector<std::string> kept;
            bool changed = false;
            for (std::string l; std::getline(in, l);) {
                if (!l.empty() && l.back() == '\r') l.pop_back();
                if (l.empty()) continue;
                if (std::find(ids.begin(), ids.end(), l) != ids.end()) { changed = true; continue; }
                kept.push_back(l);
            }
            in.close();
            if (changed) {
                std::ofstream out(hidden_path, std::ios::trunc);
                for (const auto& k : kept) out << k << "\n";
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        st_.app_ids = ids;
        st_.app_names = names;
    }

    // 5. Open it.
    if (open_after) {
        set(95, "Opening " + names.front());
        std::string lerr;
        streamer_.launch_app(ids.front(), lerr);
    }
    std::lock_guard<std::mutex> lk(mu_);
    st_.percent = 100;
    st_.stage = names.size() == 1 ? (names.front() + (builtin ? " is ready" : " is installed")) : (std::to_string(names.size()) + " apps installed");
    st_.running = false;
    st_.done = true;
    st_.ok = true;
}

} // namespace wsm::runtime
