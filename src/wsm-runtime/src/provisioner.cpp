#include "wsm/provisioner.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/setup_assistant.hpp"
#include "wsm/ssh_private_key.hpp"
#include "wsm/setup_memory.hpp"
#include "wsm/qemu_extra_args.hpp"
#include "wsm/guest_app_path.hpp"
#include "wsm/runtime_storage.hpp"
#include "wsm/recovery_script.hpp"
#include "wsm/setup_resume.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <random>
#include <sstream>
#include <utility>

namespace fs = std::filesystem;

namespace wsm::runtime {
namespace {

std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o.push_back('\\'); o.push_back(c); }
        else if (c == '\n') o += "\\n";
        else if (static_cast<unsigned char>(c) >= 0x20) o.push_back(c);
    }
    return o;
}

// Colour-coded result channel. Recovery has no network and no shared disk, so a command's
// outcome is reported by painting Terminal's window green (success) or red (failure), which
// the host reads from a QMP screendump. Robust across fonts, languages and resolutions.
constexpr const char* kColourFns =
    "G(){ printf '\\033[42m'; printf '\\033[2J\\033[3J\\033[H'; i=0; while [ $i -lt 40 ]; do printf '%130s\\n' ''; i=$((i+1)); done; printf '\\033[0m'; };"
    "R(){ printf '\\033[41m'; printf '\\033[2J\\033[3J\\033[H'; i=0; while [ $i -lt 40 ]; do printf '%130s\\n' ''; i=$((i+1)); done; printf '\\033[0m'; };";

enum class Verdict { None, Green, Red };
std::string read_all(const std::string& path);

} // namespace

const char* prov_state_name(ProvState s) {
    switch (s) {
        case ProvState::Idle: return "idle";
        case ProvState::Preparing: return "preparing";
        case ProvState::Downloading: return "downloading";
        case ProvState::CreatingRuntime: return "creating";
        case ProvState::BootingRecovery: return "booting";
        case ProvState::PreparingDisk: return "disk";
        case ProvState::CopyingInstaller: return "copying";
        case ProvState::Installing: return "installing";
        case ProvState::FirstBoot: return "first_boot";
        case ProvState::Finishing: return "finishing";
        case ProvState::Ready: return "ready";
        case ProvState::Failed: return "failed";
    }
    return "unknown";
}

Provisioner::Provisioner(std::string root) : root_(std::move(root)) {
    vm_dir_ = root_ + "\\runtime\\reims-ctl\\vms\\wsm-default";
    reims_ctl_ = root_ + "\\cache\\cargo\\bin\\reims-ctl.exe";
    qemu_img_ = root_ + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-img.exe";
    share_dir_ = root_ + "\\fs";
    if (fs::exists(root_ + "\\runtime\\config\\runtime-ready.json")) {
        snap_.state = ProvState::Ready; snap_.percent = 100; snap_.title = "macOS is ready";
    }
}

Provisioner::~Provisioner() { if (worker_.joinable()) worker_.detach(); }

void Provisioner::log(const std::string& line) const {
    fs::create_directories(root_ + "\\logs");
    std::ofstream f(root_ + "\\logs\\provision.log", std::ios::app);
    SYSTEMTIME st; GetLocalTime(&st);
    char ts[32]; snprintf(ts, sizeof(ts), "%02d:%02d:%02d ", st.wHour, st.wMinute, st.wSecond);
    f << ts << line << "\n";
}

void Provisioner::set(ProvState s, double pct, const std::string& title, const std::string& detail) {
    std::lock_guard<std::mutex> l(mu_);
    snap_.state = s; snap_.percent = pct; snap_.title = title; snap_.detail = detail;
    log(std::string("[") + prov_state_name(s) + "] " + title + (detail.empty() ? "" : " — " + detail));
}

void Provisioner::fail(const std::string& why) {
    {
        std::lock_guard<std::mutex> l(mu_);
        snap_.state = ProvState::Failed; snap_.error = why;
    }
    log("[failed] " + why);
}

ProvSnapshot Provisioner::snapshot() const { std::lock_guard<std::mutex> l(mu_); return snap_; }

std::string Provisioner::to_json() const {
    auto s = snapshot();
    std::ostringstream o;
    o << "{\"state\":\"" << prov_state_name(s.state) << "\",\"percent\":" << s.percent
      << ",\"title\":\"" << esc(s.title) << "\",\"detail\":\"" << esc(s.detail)
      << "\",\"error\":\"" << esc(s.error) << "\",\"busy\":" << (running_ ? "true" : "false") << "}";
    return o.str();
}

// ---------------------------------------------------------------- discovery

ProvPlan Provisioner::plan() const {
    ProvPlan p;
    const auto whpx = wsm::core::probe_whpx(true);
    p.whpx_ready = whpx.hypervisor_present && whpx.partition_create_verified;
    std::error_code ec;
    fs::path inst = fs::path(root_) / "runtime" / "reims-ctl" / "installers";
    for (auto& e : fs::directory_iterator(inst, ec)) {
        auto n = e.path().filename().string();
        // A complete offline installer image is 13-20 GB; a partial download ends in .part.
        if (n.find("-offline-installer.img") != std::string::npos && n.find(".part") == std::string::npos &&
            e.file_size(ec) > 10ull * 1000 * 1000 * 1000) {
            p.reuse_installer = true; p.installer_path = e.path().string();
            if (n.rfind("macOS-", 0) == 0) {
                auto rest = n.substr(6);
                auto dash = rest.find('-');
                p.macos_name = "macOS " + rest.substr(0, dash) + " " + rest.substr(dash + 1, rest.find('-', dash + 1) - dash - 1);
            }
        }
    }
    p.download_bytes = p.reuse_installer ? 0 : 19700000000ull;
    p.disk_needed_bytes = (p.reuse_installer ? 0 : 19700000000ull) + 40000000000ull;
    const auto storage = runtime_storage_path(root_);
    p.drive = storage.root_name().string();
    ULARGE_INTEGER freeb{};
    if (GetDiskFreeSpaceExW(storage.c_str(), &freeb, nullptr, nullptr)) p.free_bytes = freeb.QuadPart;
    p.minutes = p.reuse_installer ? 45 : 75;
    return p;
}

// ---------------------------------------------------------------- process helpers

int Provisioner::reims(const std::string& args, std::string* out) const {
    std::string cmd = "\"" + reims_ctl_ + "\" " + args;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    CreatePipe(&rd, &wr, &sa, 0);
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    // An empty input: with wsmd's own (a background service has none worth reading) the macOS
    // download in `reims-ctl create` waited on it forever and setup stuck at 2 %.
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    si.hStdOutput = wr; si.hStdError = wr; si.hStdInput = nul;
    PROCESS_INFORMATION pi{};
    // reims-ctl keeps its VMs and downloads under XDG_DATA_HOME; QEMU must never open a visible window.
    std::string env_data = root_ + "\\runtime", env_cache = root_ + "\\cache";
    SetEnvironmentVariableA("XDG_DATA_HOME", env_data.c_str());
    SetEnvironmentVariableA("XDG_CACHE_HOME", env_cache.c_str());
    std::vector<char> buf(cmd.begin(), cmd.end()); buf.push_back(0);
    BOOL started = CreateProcessA(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, root_.c_str(), &si, &pi);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) {
        CloseHandle(rd); CloseHandle(wr);
        log("could not start reims-ctl: " + std::to_string(GetLastError()));
        return -1;
    }
    CloseHandle(wr);
    std::string acc; char chunk[4096]; DWORD n = 0;
    while (ReadFile(rd, chunk, sizeof(chunk), &n, nullptr) && n) {
        acc.append(chunk, n);
        // Surface download progress lines ("... 41% ...") to the wizard.
        auto pct = acc.rfind('%');
        if (pct != std::string::npos && pct >= 2) {
            size_t b = pct; while (b > 0 && (isdigit(static_cast<unsigned char>(acc[b - 1])) || acc[b - 1] == '.')) --b;
            if (b < pct) {
                double v = atof(acc.substr(b, pct - b).c_str());
                std::lock_guard<std::mutex> l(mu_);
                // reims-ctl reports percentages for individual download/verification steps,
                // not the total installer. They can legitimately return to zero.
                if (snap_.state == ProvState::Downloading && v >= 0 && v <= 100) {
                    snap_.detail = "Current download step: " + acc.substr(b, pct - b) +
                        "% (the download has several steps)";
                }
            }
        }
    }
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    log("reims-ctl " + args + " -> " + std::to_string(code) + "\n" + acc.substr(acc.size() > 4000 ? acc.size() - 4000 : 0));
    if (out) *out = acc;
    return static_cast<int>(code);
}

bool Provisioner::vm_running() const {
    std::string resp;
    return wsm::core::QmpUnixClient(vm_dir_ + "\\qmp.sock").execute("{\"execute\":\"query-status\"}", resp, 1500);
}

GuestQmpState Provisioner::vm_qmp_state(std::string* raw_out) const {
    std::string resp;
    const bool ok = wsm::core::QmpUnixClient(vm_dir_ + "\\qmp.sock").execute("{\"execute\":\"query-status\"}", resp, 1500);
    if (raw_out) *raw_out = resp;
    return classify_qmp_status(ok, resp);
}

uint64_t Provisioner::disk_bytes() const {
    std::error_code ec; auto s = fs::file_size(vm_dir_ + "\\disk.qcow2", ec); return ec ? 0 : s;
}

int Provisioner::disk_write_age_seconds() const {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExA((vm_dir_ + "\\disk.qcow2").c_str(), GetFileExInfoStandard, &fad)) return -1;
    FILETIME now_ft{};
    GetSystemTimeAsFileTime(&now_ft);
    ULARGE_INTEGER wt{}, nt{};
    wt.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    wt.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    nt.LowPart = now_ft.dwLowDateTime;
    nt.HighPart = now_ft.dwHighDateTime;
    if (nt.QuadPart <= wt.QuadPart) return 0;
    return static_cast<int>((nt.QuadPart - wt.QuadPart) / 10000000ull);
}

bool Provisioner::query_block_io_bytes(uint64_t& rd_bytes, uint64_t& wr_bytes) const {
    std::string resp;
    if (!wsm::core::QmpUnixClient(vm_dir_ + "\\qmp.sock").execute("{\"execute\":\"query-blockstats\"}", resp, 1500)) {
        return false;
    }
    return sum_qmp_block_io_bytes(resp, rd_bytes, wr_bytes);
}

bool Provisioner::screen_dump(std::vector<uint8_t>& rgb, int& w, int& h) const {
    std::string ppm = root_ + "\\cache\\tmp\\prov_screen.ppm", err;
    fs::create_directories(root_ + "\\cache\\tmp");
    if (!wsm::core::QmpUnixClient(vm_dir_ + "\\qmp.sock").capture_screendump_ppm(ppm, err)) return false;
    std::ifstream f(ppm, std::ios::binary);
    std::string magic; int maxv = 0;
    f >> magic >> w >> h >> maxv;
    int sep = f.get();
    if (sep == '\r' && f.peek() == '\n') f.get();
    if (magic != "P6" || w <= 0 || h <= 0) return false;
    rgb.resize(static_cast<size_t>(w) * h * 3);
    f.read(reinterpret_cast<char*>(rgb.data()), rgb.size());
    return static_cast<size_t>(f.gcount()) == rgb.size();
}

static double frame_fraction_nonblack(const std::vector<uint8_t>& px, int w, int h) {
    if (w <= 0 || h <= 0) return -1;
    size_t lit = 0, total = static_cast<size_t>(w) * h;
    if (px.size() < total * 3) return -1;
    for (size_t i = 0; i < total; i += 7) if (px[i * 3] + px[i * 3 + 1] + px[i * 3 + 2] > 60) ++lit;
    return static_cast<double>(lit) / (total / 7.0);
}

static bool frame_has_terminal(const std::vector<uint8_t>& px, int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (px.size() < static_cast<size_t>(w) * h * 3) return false;
    size_t hit = 0, n = 0;
    for (int y = 0; y < h; y += 6)
        for (int x = 0; x < w; x += 6, ++n) {
            const uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 3];
            if (std::abs(p[0] - 38) <= 9 && std::abs(p[1] - 44) <= 9 && std::abs(p[2] - 56) <= 9 && p[2] >= p[0] + 10) ++hit;
        }
    return n && hit * 20 > n;   // > 5 % of the screen
}

double Provisioner::screen_fraction_nonblack() const {
    std::vector<uint8_t> px; int w = 0, h = 0;
    if (!screen_dump(px, w, h)) return -1;
    return frame_fraction_nonblack(px, w, h);
}

static Verdict read_verdict(const std::vector<uint8_t>& px, int w, int h) {
    size_t green = 0, red = 0, total = static_cast<size_t>(w) * h;
    for (size_t i = 0; i < total; i += 3) {
        int r = px[i * 3], g = px[i * 3 + 1], b = px[i * 3 + 2];
        // Relative, so any Terminal theme works (Tahoe's Recovery paints a muted 108,170,113).
        if (g > 120 && g > r + 40 && g > b + 40) ++green;
        else if (r > 140 && r > g + 50 && r > b + 50) ++red;
    }
    double gf = green / (total / 3.0), rf = red / (total / 3.0);
    if (gf > 0.04 && gf > rf) return Verdict::Green;
    if (rf > 0.04) return Verdict::Red;
    return Verdict::None;
}

bool Provisioner::guest_shell(const std::string& cmd, const std::string& failure_log) {
    wsm::core::QmpUnixClient q(vm_dir_ + "\\qmp.sock");
    // Paint neutral first so a stale green from a previous command can't be misread.
    const std::string failure = failure_log.empty() ? "R" :
        "{ R; printf '\\033[H'; tail -n 20 '" + failure_log + "'; }";
    std::string line = std::string(kColourFns) + " printf '\\033[0m'; printf '\\033[2J\\033[3J\\033[H';\n( " + cmd + "\n) && G || " + failure;
    log("guest$ " + cmd);
    // Keystrokes reach the guest after type_ascii_text returns, so the previous command's green
    // could still be on screen when the next verdict is read, and pass a command that hadn't
    // even run yet. Clear to neutral first and wait until the screen really shows no verdict.
    // (The leading empty line also absorbs a keystroke lost while Terminal's window comes up.)
    if (!q.type_ascii_text("\nprintf '\\033[0m\\033[2J\\033[3J\\033[H'\n")) {
        log("failed to send Recovery Terminal reset command");
        return false;
    }
    for (int i = 0; i < 60; ++i) {
        std::vector<uint8_t> px; int w = 0, h = 0;
        if (screen_dump(px, w, h) && read_verdict(px, w, h) == Verdict::None) break;
        Sleep(1000);
    }
    if (!q.type_ascii_text(line + "\n")) {
        log("failed to send Recovery Terminal command");
        return false;
    }
    return true;
}

// Waits for the colour verdict of the last guest_shell command.
static Verdict wait_verdict(Provisioner* self, const std::function<bool(std::vector<uint8_t>&, int&, int&)>& dump,
                            int timeout_s, const std::function<void(int)>& tick) {
    for (int t = 0; t < timeout_s; t += 3) {
        std::vector<uint8_t> px; int w = 0, h = 0;
        if (dump(px, w, h)) { auto v = read_verdict(px, w, h); if (v != Verdict::None) return v; }
        if (tick) tick(t);
        Sleep(3000);
    }
    (void)self;
    return Verdict::None;
}

bool Provisioner::wait_for_marker(const std::string&, int, const std::function<void(int)>&) { return false; }

// Recovery's menu bar is at the top; Utilities > Terminal is the third item of the Utilities menu.
// Positions are fractions of the guest display, so they hold at any resolution. Each attempt is
// verified through the colour channel before anything destructive runs.
// Terminal's window: its slate background (about 38,44,56) over a real part of the screen.
// Recovery itself is neutral grey and Apple's setup screens don't use this colour, so nothing is
// ever typed into the installer's or Recovery's own windows.
bool Provisioner::terminal_visible() const {
    std::vector<uint8_t> px; int w = 0, h = 0;
    if (!screen_dump(px, w, h)) return false;
    return frame_has_terminal(px, w, h);
}

// Recovery (the installer's, or the installed disk's): Utilities > Terminal by its shortcut
// (Shift+Cmd+T, any resolution), else through the menu. Verified twice: Terminal's window on
// screen before anything is typed, then a command's green verdict.
bool Provisioner::open_recovery_terminal() {
    wsm::core::QmpUnixClient q(vm_dir_ + "\\qmp.sock");
    auto dump = [this](std::vector<uint8_t>& p, int& w, int& h) { return screen_dump(p, w, h); };
    for (int attempt = 0; attempt < 4; ++attempt) {
        q.send_key_qcode("esc");
        Sleep(800);
        if (!q.send_key_combo({"shift", "meta_l", "t"}, 100)) log("couldn't send Recovery Terminal shortcut");
        Sleep(6000);
        if (!terminal_visible()) {
            q.send_mouse_click(static_cast<int>(122.0 / 872 * 32767), static_cast<int>(7.0 / 492 * 32767));
            Sleep(1200);
            q.send_mouse_click(static_cast<int>(125.0 / 872 * 32767), static_cast<int>(48.0 / 492 * 32767));
            Sleep(5000);
        }
        if (terminal_visible()) {
            // A previous interrupted command may have left Bash at a continuation prompt.
            q.send_key_combo({"ctrl", "c"}, 100);
            Sleep(3000);
            if (guest_shell("true") && wait_verdict(this, dump, 30, nullptr) == Verdict::Green) return true;
        }
        log("Terminal not confirmed, retrying");
        q.send_key_qcode("esc");
        Sleep(5000);
    }
    return false;
}

// ---------------------------------------------------------------- steps

bool Provisioner::step_create_runtime() {
    if (fs::exists(vm_dir_ + "\\vm.toml")) { log("reusing existing runtime definition"); return true; }
    auto p = plan();
    set(p.reuse_installer ? ProvState::CreatingRuntime : ProvState::Downloading, 2,
        p.reuse_installer ? "Preparing macOS" : "Downloading macOS from Apple",
        p.reuse_installer ? "Using the installer already on this PC" : "About 19.7 GB");
    // reims-util reuses a complete installer image in the downloads folder and resumes a partial one.
    std::string create_output;
    // The first macOS boot can speak Setup Assistant prompts before the account exists.
    // Keep only this VM silent during installation; enable its audio after offline setup.
    MEMORYSTATUSEX memory{}; memory.dwLength = sizeof(memory);
    const uint64_t host_mib = GlobalMemoryStatusEx(&memory) ? memory.ullTotalPhys / (1024 * 1024) : 16384;
    const std::string memory_arg = std::to_string(setup_memory_mib(host_mib)) + "M";
    int rc = reims("create wsm-default --macos tahoe --offline --memory " + memory_arg + " --cpus 4 --ssh-port 2222 --network false --audio false", &create_output);
    if (rc != 0) {
        if (create_output.find("a VM named wsm-default already exists") != std::string::npos)
            fail("A WSM runtime with this name is already registered elsewhere. Save a diagnostic report so the existing runtime can be located safely.");
        else
            fail("macOS couldn't be prepared. Save a diagnostic report to check what went wrong, then try again.");
        return false;
    }
    reims("set wsm-default --env REIMS_VGPU_WINDOW=1");
    return true;
}

bool Provisioner::step_boot_recovery(bool* setup_detected) {
    if (setup_detected) *setup_detected = false;
    set(ProvState::BootingRecovery, 42, "Starting the macOS installer");
    if (!vm_running() && reims("start wsm-default") != 0) { fail("The macOS installer didn't start."); return false; }
    // Recovery's desktop is a mostly-dark full-screen picture; wait until it has drawn and settled.
    for (int t = 0; t < 600; t += 5) {
        double lit = screen_fraction_nonblack();
        if (lit > 0.02) { Sleep(15000); break; }
        Sleep(5000);
        if (t >= 595) { fail("The macOS installer didn't finish starting within 10 minutes."); return false; }
    }
    // If macOS is already installed on the disk, booting without Cmd+R lands on Setup Assistant
    // (e.g. Country) or the already-configured desktop/MiniBuddy (SSH reachable). Detect both
    // before open_recovery_terminal(), because sending Esc on Setup Assistant opens VoiceOver
    // Tutorial and makes Recovery Terminal retries fail.
    if (ssh_ok(8000, false)) {
        log("booting recovery: installed macOS account is already reachable; preserving disk and continuing sign-in");
        std::error_code ec;
        fs::remove(vm_dir_ + "\\wsm-installing", ec);
        if (setup_detected) *setup_detected = true;
        return true;
    }
    std::vector<uint8_t> frame; int fw = 0, fh = 0;
    if (screen_dump(frame, fw, fh)) {
        const auto first = recognize_setup_assistant(frame.data(), fw, fh);
        if (first.step != SetupAssistantStep::Unknown) {
            Sleep(2000);
            std::vector<uint8_t> confirm; int cw = 0, ch = 0;
            if (screen_dump(confirm, cw, ch) &&
                recognize_setup_assistant(confirm.data(), cw, ch).step == first.step) {
                log("booting recovery: installed macOS Setup Assistant detected; preserving disk and continuing account setup");
                std::error_code ec;
                fs::remove(vm_dir_ + "\\wsm-installing", ec);
                if (setup_detected) *setup_detected = true;
                return true;
            }
        }
    }
    if (!open_recovery_terminal()) { fail("WSM couldn't take control of the macOS installer."); return false; }
    return true;
}

bool Provisioner::step_install() {
    auto dump = [this](std::vector<uint8_t>& p, int& w, int& h) { return screen_dump(p, w, h); };
    auto verdict = [this, &dump](int timeout, const char* step, const std::function<void(int)>& tick) {
        const auto result = wait_verdict(this, dump, timeout, tick);
        log(std::string(step) + " verdict: " + (result == Verdict::Green ? "success" : result == Verdict::Red ? "command failed" : "no verdict before timeout"));
        if (result != Verdict::Green) {
            std::error_code ec;
            fs::copy_file(root_ + "\\cache\\tmp\\prov_screen.ppm", root_ + "\\logs\\installer-error-screen.ppm",
                          fs::copy_options::overwrite_existing, ec);
        }
        return result;
    };
    // Inspect structured diskutil data, not human-readable labels which vary across macOS
    // versions. The exact mount point and writable flag both have to match.
    const std::string pick_target =
        "V=; for c in '/Volumes/Macintosh HD' /Volumes/MacintoshHD; do "
        "I=$(diskutil info -plist \"$c\" 2>/dev/null) || continue; "
        "M=$(printf '%s' \"$I\" | plutil -extract MountPoint raw -o - - 2>/dev/null); "
        "W=$(printf '%s' \"$I\" | plutil -extract WritableVolume raw -o - - 2>/dev/null); "
        "[ \"$M\" = \"$c\" ] && [ \"$W\" = true ] && V=$c; done; [ -n \"$V\" ]";
    set(ProvState::PreparingDisk, 46, "Preparing the disk");
    // The system disk is the internal physical disk that holds neither OpenCore nor the installer.
    // If it already carries "Macintosh HD" with the Install app (an interrupted earlier run), keep it.
    if (!guest_shell(
        "if ( " + pick_target + " ); then true; "
        "elif [ -e '/Volumes/Macintosh HD' ] || [ -e /Volumes/MacintoshHD ]; then false; else "
        "T=; for d in $(diskutil list internal physical | grep '^/dev/disk' | cut -d' ' -f1); do "
        "diskutil list $d | grep -qE 'OPENCORE|Installer|RECOVERY' || T=$d; done; "
        "[ -n \"$T\" ] && diskutil eraseDisk APFS 'Macintosh HD' GPT $T; fi")) {
        fail("WSM couldn't send the disk preparation command. Save a diagnostic report."); return false;
    }
    if (verdict(180, "disk preparation", nullptr) != Verdict::Green) { fail("The disk for macOS couldn't be prepared."); return false; }

    // Resolve the verified target: a mounted, writable volume (never a bare directory on the
    // read-only Recovery root, which is what made the old script fail with //Install.XXXX).
    if (!guest_shell(pick_target)) { fail("WSM couldn't check the prepared disk. Save a diagnostic report."); return false; }
    if (verdict(60, "disk selection", nullptr) != Verdict::Green) { fail("The prepared disk wasn't available to the installer."); return false; }

    set(ProvState::CopyingInstaller, 50, "Copying the installer", "This takes a few minutes");
    auto stage_script = read_all(root_ + "\\src\\wsm-guest\\provision\\wsm-stage-installer.sh");
    stage_script.erase(std::remove(stage_script.begin(), stage_script.end(), '\r'), stage_script.end());
    if (stage_script.empty()) { fail("The installer preparation script is missing. Repair the WSM installation."); return false; }
    if (!guest_shell("(\n" + pick_target + " &&\n" + recovery_script_transfer(stage_script, "/tmp/wsm-stage-installer.sh") +
                " &&\nsh /tmp/wsm-stage-installer.sh \"$V\"\n) > /tmp/wsm-copy.log 2>&1",
                "/tmp/wsm-copy.log")) {
        fail("WSM couldn't send the installer copy command. Save a diagnostic report."); return false;
    }
    if (verdict(1800, "installer copy", [this](int t) {
            std::lock_guard<std::mutex> l(mu_); snap_.percent = 50 + std::min(8.0, t / 60.0); }) != Verdict::Green) {
        fail("The macOS installer couldn't be copied to the disk."); return false;
    }

    // License acceptance was given explicitly by the user in the setup wizard (recorded in
    // runtime\config\license-acceptance.json) before begin() could be called.
    set(ProvState::Installing, 58, "Installing macOS", "Your PC can be used normally meanwhile");
    if (!guest_shell(pick_target + " && A=$(ls -d \"$V\"/Applications/Install\\ macOS*.app | head -1) && "
                "\"$A/Contents/Resources/startosinstall\" --agreetolicense --volume \"$V\" > /tmp/wsm-install.log 2>&1",
                "/tmp/wsm-install.log")) {
        fail("WSM couldn't start the macOS installation command. Save a diagnostic report."); return false;
    }
    std::ofstream(vm_dir_ + "\\wsm-installing", std::ios::binary) << "startosinstall launched\n";
    return true;
}

bool Provisioner::step_wait_first_boot() {
    // startosinstall prepares, then restarts into the installer, which restarts several more
    // times. Progress is tracked by the disk's growth; completion is the first macOS boot that
    // stays up with the disk quiet.
    // On a resumed install the disk may already hold most or all of macOS (> 20 GiB). Anchor
    // growth to at most the ~20 GiB post-copy baseline so progress does not stay pinned at 58%.
    constexpr uint64_t kPostCopyBaseline = 20ull * 1024 * 1024 * 1024;
    const uint64_t start_raw = disk_bytes();
    const uint64_t start = std::min(start_raw, kPostCopyBaseline);
    const auto began = std::chrono::steady_clock::now();
    int last_detail_minute = -1;
    int last_heartbeat_minute = -2;
    int last_wake = -60;
    struct IoSample {
        int t = 0;
        uint64_t disk_size = 0;
        uint64_t qmp_rd = 0;
        uint64_t qmp_wr = 0;
        bool qmp_ok = false;
    };
    std::deque<IoSample> io_history;
    if (start_raw > 0) {
        uint64_t init_rd = 0, init_wr = 0;
        const bool init_qmp = query_block_io_bytes(init_rd, init_wr);
        io_history.push_back({0, start_raw, init_rd, init_wr, init_qmp});
    }
    SetupCard previous_card{};
    int card_since = -1;
    int black_since = -1;
    int black_recoveries = 0;
    for (int t = 0; t < 4 * 3600;) {
        const int interval = t < 180 ? 5 : 20;
        Sleep(interval * 1000);
        t = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - began).count());
        if (t / 60 != last_detail_minute) {
            last_detail_minute = t / 60;
            std::lock_guard<std::mutex> l(mu_);
            snap_.detail = "macOS is installing and may restart several times. Waiting for initial setup; " +
                           std::to_string(t / 60) + " min elapsed.";
        }
        std::string qmp_raw;
        const auto qstate = vm_qmp_state(&qmp_raw);
        if (qstate == GuestQmpState::Unreachable) {  // the guest powered off rather than restarting: start it again
            log("runtime stopped during install; starting it again");
            reims("start wsm-default");
            io_history.clear();
            black_since = -1;
            continue;
        }
        if (qstate == GuestQmpState::PausedOrFaulted) {
            Sleep(2000);
            if (vm_qmp_state(&qmp_raw) == GuestQmpState::PausedOrFaulted) {
                log("runtime paused or faulted during guest reboot (" + qmp_raw + "); cold-restarting runtime");
                restart_vm();
                io_history.clear();
                previous_card = {};
                card_since = -1;
                black_since = -1;
                continue;
            }
        }
        // Recognize a stable first-boot Setup Assistant screen before the Recovery error-color
        // heuristic. Country/Welcome screens can contain enough red pixels to look like the
        // synthetic failure verdict; a confirmed known setup screen is stronger evidence.
        std::vector<uint8_t> frame; int frame_w = 0, frame_h = 0;
        const bool captured = screen_dump(frame, frame_w, frame_h);
        const auto setup_screen = captured ? recognize_setup_assistant(frame.data(), frame_w, frame_h) : SetupAssistantAction{};
        if (captured && setup_screen.step != SetupAssistantStep::Unknown) {
            Sleep(2000);
            std::vector<uint8_t> confirmation; int cw = 0, ch = 0;
            if (screen_dump(confirmation, cw, ch) &&
                recognize_setup_assistant(confirmation.data(), cw, ch).step == setup_screen.step) {
                log("macOS initial setup detected; starting WSM account setup");
                std::error_code ec;
                fs::remove(vm_dir_ + "\\wsm-installing", ec);
                return true;
            }
        }
        // Recovery paints a red verdict when startosinstall fails. A lit red screen is not a
        // successful first boot; keep the screen for diagnostics and stop instead of claiming 95%.
        const auto screen_verdict = captured ? read_verdict(frame, frame_w, frame_h) : Verdict::None;
        if (captured && screen_verdict == Verdict::None) {
            std::error_code ec;
            fs::create_directories(root_ + "\\logs", ec);
            fs::copy_file(root_ + "\\cache\\tmp\\prov_screen.ppm", root_ + "\\logs\\last-installer-screen.ppm",
                          fs::copy_options::overwrite_existing, ec);
        }
        if (captured && screen_verdict == Verdict::Red) {
            std::error_code ec;
            fs::remove(vm_dir_ + "\\wsm-installing", ec);
            fs::create_directories(root_ + "\\logs", ec);
            fs::copy_file(root_ + "\\cache\\tmp\\prov_screen.ppm", root_ + "\\logs\\installer-error-screen.ppm",
                          fs::copy_options::overwrite_existing, ec);
            fail("The macOS installer reported an error before first boot. Save a diagnostic report.");
            return false;
        }
        const bool terminal_up = captured && frame_has_terminal(frame, frame_w, frame_h);
        const SetupCard card = captured ? detect_setup_card(frame.data(), frame_w, frame_h) : SetupCard{};
        if (captured && !terminal_up && card.width == 0 &&
            detect_installer_error_dialog(frame.data(), frame_w, frame_h)) {
            Sleep(3000);
            std::vector<uint8_t> confirmation; int cw = 0, ch = 0;
            if (screen_dump(confirmation, cw, ch) &&
                recognize_setup_assistant(confirmation.data(), cw, ch).step == SetupAssistantStep::Unknown &&
                detect_setup_card(confirmation.data(), cw, ch).width == 0 &&
                detect_installer_error_dialog(confirmation.data(), cw, ch)) {
                std::error_code ec;
                fs::remove(vm_dir_ + "\\wsm-installing", ec);
                fs::create_directories(root_ + "\\logs", ec);
                fs::copy_file(root_ + "\\cache\\tmp\\prov_screen.ppm", root_ + "\\logs\\installer-error-screen.ppm",
                              fs::copy_options::overwrite_existing, ec);
                fail("The macOS installer reported a disk or update error before first boot. Save a diagnostic report.");
                return false;
            }
        }
        const uint64_t now = disk_bytes();
        const uint64_t grown_bytes = now > start ? now - start : 0;
        const int write_age_s = disk_write_age_seconds();
        uint64_t qmp_rd = 0, qmp_wr = 0;
        const bool qmp_ok = query_block_io_bytes(qmp_rd, qmp_wr);
        if (now == 0) {
            io_history.clear();
        } else {
            if (!io_history.empty() && qmp_ok && io_history.back().qmp_ok &&
                (qmp_rd < io_history.back().qmp_rd || qmp_wr < io_history.back().qmp_wr)) {
                // QEMU restarted and reset its block counters; restart the quiet-disk window.
                io_history.clear();
            }
            io_history.push_back({t, now, qmp_rd, qmp_wr, qmp_ok});
            while (io_history.size() >= 2 && (t - io_history[1].t) >= 300) {
                io_history.pop_front();
            }
        }
        const int recent_window_s = io_history.size() >= 2 ? (t - io_history.front().t) : 0;
        const uint64_t recent_growth_bytes = (io_history.size() >= 2 && now >= io_history.front().disk_size)
            ? (now - io_history.front().disk_size) : 0;
        const bool qmp_window_valid = io_history.size() >= 2 && qmp_ok && io_history.front().qmp_ok &&
            qmp_rd >= io_history.front().qmp_rd && qmp_wr >= io_history.front().qmp_wr;
        const uint64_t recent_qmp_rd = qmp_window_valid ? (qmp_rd - io_history.front().qmp_rd) : 0;
        const uint64_t recent_qmp_wr = qmp_window_valid ? (qmp_wr - io_history.front().qmp_wr) : 0;
        const uint64_t effective_recent_writes = std::max(recent_growth_bytes, recent_qmp_wr);

        if (card.width > 0 && same_setup_card(card, previous_card)) {
            if (card_since < 0) card_since = t;
        } else {
            card_since = card.width > 0 ? t : -1;
        }
        const int stable_seconds = card_since < 0 ? 0 : t - card_since;
        if (captured && setup_card_means_finished(card, previous_card, frame_w, frame_h, terminal_up,
                                                  now, grown_bytes, effective_recent_writes, recent_window_s,
                                                  stable_seconds)) {
            Sleep(2000);
            std::vector<uint8_t> confirmation; int cw = 0, ch = 0;
            if (screen_dump(confirmation, cw, ch) &&
                same_setup_card(card, detect_setup_card(confirmation.data(), cw, ch)) &&
                !frame_has_terminal(confirmation, cw, ch)) {
                log("macOS initial setup card detected; starting WSM account setup");
                std::error_code ec;
                fs::remove(vm_dir_ + "\\wsm-installing", ec);
                return true;
            }
        }
        previous_card = card;

        const double lit = captured ? frame_fraction_nonblack(frame, frame_w, frame_h) : -1.0;
        const bool pure_black = captured && frame_is_pure_black(frame.data(), frame_w, frame_h);
        if (pure_black) {
            if (black_since < 0) black_since = t;
        } else {
            black_since = -1;
        }
        const int black_seconds = black_since < 0 ? 0 : t - black_since;
        const DiskActivityWindow io_win{
            now, grown_bytes, recent_growth_bytes, recent_qmp_rd, recent_qmp_wr,
            qmp_window_valid, recent_window_s, write_age_s
        };
        if (black_screen_recovery_due(io_win, pure_black, black_seconds, black_recoveries)) {
            ++black_recoveries;
            black_since = -1;
            io_history.clear();
            previous_card = {};
            card_since = -1;
            log("post-install display stayed pure-black on an idle disk; cold-restarting runtime to clear vGPU stall (attempt " +
                std::to_string(black_recoveries) + ")");
            restart_vm();
            continue;
        }

        double grown = static_cast<double>(grown_bytes) / (14.0 * 1024 * 1024 * 1024);
        {
            std::lock_guard<std::mutex> l(mu_);
            snap_.percent = std::max(snap_.percent, std::min(92.0, 58 + grown * 34));
        }
        if (t / 60 >= last_heartbeat_minute + 2) {
            last_heartbeat_minute = t / 60;
            log("install heartbeat: " + std::to_string(t / 60) + "m, disk=" + std::to_string(now >> 20) +
                " MiB (+" + std::to_string(recent_growth_bytes >> 10) + " KiB/" + std::to_string(recent_window_s) +
                "s, wr=+" + std::to_string(recent_qmp_wr >> 10) + " KiB, rd=+" + std::to_string(recent_qmp_rd >> 10) +
                " KiB, mtime=" + std::to_string(write_age_s) + "s), lit=" +
                std::to_string(lit < 0 ? -1 : static_cast<int>(lit * 100)) +
                "%, pure_black=" + std::to_string(pure_black ? 1 : 0) +
                ", card=" + std::to_string(card.width) + "x" + std::to_string(card.height));
        }
        // A quiet qcow2 may still be actively written within already allocated blocks. Recovery
        // Terminal remaining on screen means startosinstall has not reached first boot yet.
        // File size and a lit screen do not prove installation has completed. Wake a sleeping
        // display and wait for a positively recognised initial setup screen instead.
        if (captured && t - last_wake >= 60 && lit <= 0.05) {
            last_wake = t;
            // Some Tahoe screens ignore Shift alone while asleep. Move the pointer without
            // clicking anything, then wake the keyboard, as confirmed in issue #42.
            wsm::core::QmpUnixClient q(vm_dir_ + "\\qmp.sock");
            std::string response;
            q.execute("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":["
                      "{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":16000}},"
                      "{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":16000}}]}}", response);
            q.send_key_qcode("shift");
        }
    }
    fail("Installing macOS took longer than 4 hours and was stopped.");
    return false;
}

// ---------------------------------------------------------------- first-boot setup
//
// After the install, macOS would stop at Setup Assistant with no account WSM can use. The
// fix runs offline, from the installed disk's own Recovery (no installer image needed, so it
// also works after the installer was cleaned up):
//   payload folder on Windows -> QEMU virtual FAT USB stick "WSMPAYLOAD"
//   reboot holding Cmd+R (tapped: OpenCore's KeySupport forgets keys that don't repeat)
//   Terminal via Shift+Cmd+T -> sh wsm-offline-setup.sh -> green/red verdict
//   normal boot -> auto-login -> SSH with the new key proves it.

namespace {

int run_capture(const std::string& cmdline, DWORD timeout_ms, std::string& out) {
    out.clear();
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOA si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = nul;
    PROCESS_INFORMATION pi{};
    std::string cl = cmdline;
    BOOL started = CreateProcessA(nullptr, cl.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    CloseHandle(wr);
    if (!started) {
        CloseHandle(rd);
        return -1;
    }
    std::string acc;
    char buf[1024];
    DWORD n = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        DWORD avail = 0;
        if (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            if (ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n > 0) {
                acc.append(buf, n);
                if (acc.size() > 8192) acc.erase(0, acc.size() - 8192);
                continue;
            }
        }
        if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) break;
        if (std::chrono::steady_clock::now() >= deadline) {
            TerminateProcess(pi.hProcess, 255);
            break;
        }
    }
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) break;
        if (!ReadFile(rd, buf, sizeof(buf), &n, nullptr) || n == 0) break;
        acc.append(buf, n);
        if (acc.size() > 8192) acc.erase(0, acc.size() - 8192);
    }
    CloseHandle(rd);
    DWORD code = 255;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    out = acc;
    return static_cast<int>(code);
}

int run_quiet(const std::string& cmdline, DWORD timeout_ms) {
    STARTUPINFOA si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::string cl = cmdline;
    if (!CreateProcessA(nullptr, cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return -1;
    if (WaitForSingleObject(pi.hProcess, timeout_ms) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 255);
    DWORD code = 255;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

std::string read_all(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// /etc/kcpassword: the auto-login password, NUL-terminated, padded to 12 bytes, XORed with
// Apple's fixed key.
std::string kcpassword(const std::string& pw) {
    static const unsigned char key[] = {0x7D, 0x89, 0x52, 0x23, 0xD2, 0xBC, 0xDD, 0xEA, 0xA3, 0xB9, 0x1F};
    std::string b = pw + '\0';
    while (b.size() % 12) b.push_back('\0');
    for (size_t i = 0; i < b.size(); ++i) b[i] = static_cast<char>(static_cast<unsigned char>(b[i]) ^ key[i % sizeof(key)]);
    return b;
}

} // namespace

bool Provisioner::make_payload(std::string& dir, std::string& err) {
    const std::string guest = root_ + "\\runtime\\config\\guest";
    const std::string key = guest + "\\id_ed25519", pwfile = guest + "\\password";
    std::error_code ec;
    fs::create_directories(guest, ec);
    // The runtime's SSH key: made once, on this PC, never shipped.
    if (!fs::exists(key, ec)) {
        int rc = run_quiet("\"C:\\Windows\\System32\\OpenSSH\\ssh-keygen.exe\" -q -t ed25519 -N \"\" -C wsm-runtime -f \"" + key + "\"", 60000);
        if (rc != 0 || !fs::exists(key + ".pub", ec)) { err = "Windows' OpenSSH client (ssh-keygen) isn't available."; return false; }
    }
    // OpenSSH refuses a private key other accounts can read.
    if (ssh_private_key_path(root_).empty()) { err = "WSM couldn't protect its private SSH key."; return false; }
    // The runtime account's password (only for auto-login; WSM itself logs in with the key).
    std::string pw = read_all(pwfile);
    while (!pw.empty() && (pw.back() == '\n' || pw.back() == '\r' || pw.back() == ' ')) pw.pop_back();
    if (pw.empty()) {
        static const char cs[] = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnpqrstuvwxyz23456789";
        std::random_device rd;   // MSVC: rand_s, a CSPRNG
        for (int i = 0; i < 20; ++i) pw.push_back(cs[rd() % (sizeof(cs) - 1)]);
        std::ofstream(pwfile, std::ios::binary | std::ios::trunc) << pw;
    }
    dir = root_ + "\\cache\\tmp\\wsm-payload";
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    std::ofstream(dir + "\\authorized_keys", std::ios::binary) << read_all(key + ".pub");
    std::ofstream(dir + "\\password", std::ios::binary) << pw;
    std::string kc = kcpassword(pw);
    std::ofstream(dir + "\\kcpassword", std::ios::binary).write(kc.data(), static_cast<std::streamsize>(kc.size()));
    fs::copy_file(root_ + "\\src\\wsm-guest\\provision\\wsm-offline-setup.sh", dir + "\\wsm-offline-setup.sh",
                  fs::copy_options::overwrite_existing, ec);
    if (ec) { err = "WSM's setup files are missing. Reinstall WSM."; return false; }
    return true;
}

// While setup drives the runtime, nothing else may start it (RuntimeHost checks this file).
Provisioner::SetupLock::SetupLock(const std::string& root) : path_(root + "\\runtime\\config\\setup-running") {
    std::error_code ec;
    fs::create_directories(fs::path(path_).parent_path(), ec);
    std::ofstream(path_) << "setup\n";
}
Provisioner::SetupLock::~SetupLock() { std::error_code ec; fs::remove(path_, ec); }

// Power off cleanly so QEMU flushes its qcow2 metadata caches before exiting (force-killing QEMU
// drops in-memory qcow2 L2/refcount tables and corrupts APFS with error -69716), wait until QEMU
// is really gone, then start; a start that fails is retried.
bool Provisioner::restart_vm() {
    {
        wsm::core::QmpUnixClient q(vm_dir_ + "\\qmp.sock");
        std::string r;
        if (q.execute("{\"execute\":\"query-status\"}", r, 1500)) {
            q.execute("{\"execute\":\"stop\"}", r, 15000);
            q.execute("{\"execute\":\"quit\"}", r, 15000);
            for (int i = 0; i < 20 && vm_running(); ++i) Sleep(500);
        }
    }
    reims("stop " + vm_ + " --force");
    for (int i = 0; i < 30 && vm_running(); ++i) Sleep(1000);
    Sleep(3000);
    for (int t = 0; t < 4; ++t) {
        if (reims("start " + vm_) == 0) return true;
        log("start failed, retrying");
        reims("stop " + vm_ + " --force");
        Sleep(5000);
    }
    return false;
}

bool Provisioner::boot_into_recovery() {
    wsm::core::QmpUnixClient q(vm_dir_ + "\\qmp.sock");
    auto key_events = [&](bool down, std::initializer_list<const char*> keys) {
        std::string ev;
        for (const char* k : keys)
            ev += std::string(ev.empty() ? "" : ",") + "{\"type\":\"key\",\"data\":{\"down\":" + (down ? "true" : "false") +
                  ",\"key\":{\"type\":\"qcode\",\"data\":\"" + k + "\"}}}";
        std::string r;
        q.execute("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[" + ev + "]}}", r, 1000);
    };
    auto dump = [this](std::vector<uint8_t>& p, int& w, int& h) { return screen_dump(p, w, h); };
    for (int attempt = 0; attempt < 4; ++attempt) {   // the Cmd+R tap misses about half the time
        if (!restart_vm()) return false;
        // QEMU's socket is up within a second; tap Cmd+R through OpenCore's start (25 s).
        for (int i = 0; i < 50; ++i) { std::string r; if (q.execute("{\"execute\":\"query-status\"}", r, 500)) break; Sleep(200); }
        auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(25)) {
            key_events(true, {"meta_l", "r"});
            Sleep(40);
            key_events(false, {"r"});
            Sleep(40);
        }
        key_events(false, {"meta_l"});
        // Recovery takes ~60-100 s. Wait until the screen is lit and has stopped changing (the
        // boot progress bar moves; Recovery's options window sits still), then open Terminal by
        // its shortcut. Nothing is typed until a window has visibly appeared, so keystrokes can
        // never land in Recovery's options window (Enter there would start a restore flow).
        auto signature = [&](uint64_t& sig) {
            std::vector<uint8_t> px; int w = 0, h = 0;
            if (!screen_dump(px, w, h)) return false;
            uint64_t s = 1469598103934665603ull; size_t lit = 0, n = 0;
            std::vector<bool> seen(4096, false);
            int colours = 0;
            for (int y = 0; y < h; y += 8)
                for (int x = 0; x < w; x += 8, ++n) {
                    const uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 3];
                    s = (s ^ (p[0] >> 3) ^ ((p[1] >> 3) << 5) ^ ((p[2] >> 3) << 10)) * 1099511628211ull;
                    if (p[0] + p[1] + p[2] > 60) ++lit;
                    int q = (p[0] >> 4) << 8 | (p[1] >> 4) << 4 | (p[2] >> 4);
                    if (!seen[q]) { seen[q] = true; ++colours; }
                }
            // 0 = not a UI yet: mostly black (Apple logo), or a plain screen (the firmware's grey
            // one right after the Cmd+R start). Recovery has a gradient, a window and icons.
            sig = (n && lit * 20 > n && colours >= 24) ? s : 0;
            return true;
        };
        uint64_t prev = 0;
        int settled = 0;
        bool opened = false;
        for (int t = 0; t < 300 && !opened; t += 5) {
            Sleep(5000);
            uint64_t sig = 0;
            bool got = signature(sig);
            log("recovery wait " + std::to_string(t) + " s: " + (!got ? "no screen" : sig == 0 ? "not a UI yet" : "UI") +
                ", still " + std::to_string(sig != 0 && sig == prev ? settled + 1 : 0));
            if (!got || sig == 0) { settled = 0; prev = 0; continue; }
            settled = (sig == prev) ? settled + 1 : 0;
            prev = sig;
            if (settled < 3) continue;                           // unchanged for 15 s
            for (int tries = 0; tries < 3 && !opened; ++tries) {
                uint64_t before = sig, after = 0;
                q.send_key_qcode("esc");
                Sleep(800);
                if (!q.send_key_combo({"shift", "meta_l", "t"}, 100)) log("couldn't send Recovery Terminal shortcut");
                Sleep(6000);
                signature(after);
                bool term = terminal_visible();
                log(std::string("terminal shortcut: screen ") + (after != before ? "changed" : "unchanged") + ", terminal " + (term ? "seen" : "not seen"));
                if (after != 0 && after != before && term) opened = true;
            }
            if (!opened) { settled = 0; prev = 0; }
        }
        if (opened) {
            Sleep(3000);   // let Terminal finish opening before typing
            // Only Recovery has the payload stick next to a writable Data volume; normal macOS
            // has no root Terminal here at all, so this can't succeed by accident.
            guest_shell("ls /Volumes/*/wsm-offline-setup.sh >/dev/null");
            if (wait_verdict(this, dump, 60, nullptr) == Verdict::Green) return true;
        }
        log("Recovery Terminal not confirmed (attempt " + std::to_string(attempt + 1) + ")");
    }
    return false;
}

bool Provisioner::request_guest_restart() const {
    const std::string key = ssh_private_key_path(root_);
    if (key.empty()) return false;
    const std::string cmd = "\"C:\\Windows\\System32\\OpenSSH\\ssh.exe\" -i \"" + key + "\"" +
        " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR"
        " -o ConnectTimeout=8 -p " + std::to_string(ssh_port_) +
        " wsm@127.0.0.1 \"sudo -n /sbin/shutdown -r now\"";
    return run_quiet(cmd, 15000) == 0;
}

bool Provisioner::ssh_ok(uint32_t timeout_ms, bool require_desktop) const {
    const std::string key = ssh_private_key_path(root_);
    if (key.empty()) return false;
    std::string cmd = "\"C:\\Windows\\System32\\OpenSSH\\ssh.exe\" -i \"" + key + "\"" +
                      " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR"
                      " -o ConnectTimeout=8 -p " + std::to_string(ssh_port_) +
                      // sshd answers before anyone is signed in: ready means WSM's account owns the
                      // desktop (auto-login got past any first-run screen) and sudo needs no password.
                      " wsm@127.0.0.1 \"sudo -n true";
    if (require_desktop) cmd += " && [ \\\"$(stat -f %Su /dev/console)\\\" = wsm ] && "
                               "pgrep -x Finder >/dev/null && ! pgrep -x 'Setup Assistant' >/dev/null && "
                               "! pgrep -x SetupAssistantSpringboard >/dev/null";
    cmd += "\"";
    return run_quiet(cmd, timeout_ms) == 0;
}

SignInBlocker Provisioner::probe_sign_in(std::string& detail) const {
    detail.clear();
    const std::string key = ssh_private_key_path(root_);
    if (key.empty()) return SignInBlocker::MissingKey;
    const std::string ssh_exe = "C:\\Windows\\System32\\OpenSSH\\ssh.exe";
    std::error_code ec;
    if (!fs::exists(ssh_exe, ec)) return SignInBlocker::MissingSshClient;
    const std::string base = "\"" + ssh_exe + "\" -i \"" + key + "\"" +
                             " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL"
                             " -o ConnectTimeout=8 -p " + std::to_string(ssh_port_) + " wsm@127.0.0.1 ";
    std::string out;
    int rc = run_capture(base + "\"true\"", 10000, out);
    if (rc != 0) {
        detail = out;
        return classify_ssh_failure(rc, out);
    }
    rc = run_capture(base + "\"sudo -n true\"", 10000, out);
    if (rc != 0) {
        detail = out;
        return SignInBlocker::SudoRejected;
    }
    rc = run_capture(base + "\"[ \\\"$(stat -f %Su /dev/console)\\\" = wsm ] && pgrep -x Finder >/dev/null && "
                            "! pgrep -x 'Setup Assistant' >/dev/null && ! pgrep -x SetupAssistantSpringboard >/dev/null\"",
                     10000, out);
    if (rc == 0) return SignInBlocker::Ready;
    run_capture(base + "\"printf 'console=%s;procs=' \\\"$(stat -f %Su /dev/console 2>/dev/null)\\\"; "
                       "(pgrep -xl 'Finder|Setup Assistant|SetupAssistantSpringboard' 2>/dev/null | tr '\\n' ',')\"",
                10000, detail);
    return SignInBlocker::DesktopNotReady;
}

// Only act on an exactly recognised setup screen, never an arbitrary blue button.
bool Provisioner::click_blue_button() {
    std::vector<uint8_t> px; int w = 0, h = 0;
    if (!screen_dump(px, w, h)) return false;
    const auto first = recognize_setup_assistant(px.data(), w, h);
    if (!setup_action_clickable(first.step)) return false;
    Sleep(500);
    if (!screen_dump(px, w, h)) return false;
    const auto second = recognize_setup_assistant(px.data(), w, h);
    if (second.step != first.step || second.x != first.x || second.y != first.y) return false;
    log("handling a recognised first-sign-in setup screen (step " + std::to_string(static_cast<int>(first.step)) + ")");
    return wsm::core::QmpUnixClient(vm_dir_ + "\\qmp.sock").send_mouse_click(first.x, first.y);
}

bool Provisioner::step_first_boot_setup() {
    set(ProvState::FirstBoot, 93, "Setting up macOS for WSM", "Creating the runtime's account");
    if (ssh_ok(30000)) { log("first-boot setup: already reachable"); return true; }
    if (ssh_ok(10000, false)) {
        log("first-boot setup: account and key already work; resuming desktop setup without Recovery");
        return wait_for_first_sign_in();
    }
    std::string dir, err;
    if (!make_payload(dir, err)) { fail(err); return false; }

    // The payload as a read-only FAT stick, only for this boot.
    reims("stop " + vm_);
    if (reims("set " + vm_ + " --extra-args \"" + payload_extra_args(dir) + "\"") != 0) {
        fail("WSM couldn't attach its setup files to Recovery. Save a diagnostic report.");
        return false;
    }
    bool ok = boot_into_recovery();
    if (ok) {
        set(ProvState::FirstBoot, 95, "Setting up macOS for WSM", "Account, sign-in and remote access");
        auto dump = [this](std::vector<uint8_t>& p, int& w, int& h) {
            if (!screen_dump(p, w, h)) return false;
            if (read_verdict(p, w, h) == Verdict::None) {
                std::error_code ec;
                fs::create_directories(root_ + "\\logs", ec);
                fs::copy_file(root_ + "\\cache\\tmp\\prov_screen.ppm", root_ + "\\logs\\last-account-screen.ppm",
                              fs::copy_options::overwrite_existing, ec);
            }
            return true;
        };
        ok = guest_shell("P=$(dirname \"$(ls /Volumes/*/wsm-offline-setup.sh | head -1)\") && "
                         "{ sh \"$P/wsm-offline-setup.sh\" \"$P\" > /tmp/wsm-offline.log 2>&1 || "
                         "{ tail -n 16 /tmp/wsm-offline.log; sleep 15; false; }; }") &&
             wait_verdict(this, dump, 300, nullptr) == Verdict::Green;
        if (!ok) err = "macOS couldn't be set up for WSM.";
    } else {
        err = "WSM couldn't start macOS's recovery system to finish the setup.";
    }
    // Shut Recovery down from the inside, so what the script wrote is on the disk (a forced
    // power-off right after it lost the new key and auto-login), then a normal start without
    // the stick (RuntimeHost adds WSM's own options later).
    if (ok) {
        // macOS's sync only queues the writes; give them time, then let QEMU flush its image
        // (stop) and exit cleanly (quit). Killing QEMU loses the qcow2 index entries it still
        // holds in memory, and with them everything the script wrote.
        guest_shell("sync; sync");
        Sleep(10000);
        wsm::core::QmpUnixClient q(vm_dir_ + "\\qmp.sock");
        std::string r;
        q.execute("{\"execute\":\"stop\"}", r, 30000);
        q.execute("{\"execute\":\"quit\"}", r, 30000);
        for (int i = 0; i < 60 && vm_running(); ++i) Sleep(1000);
    }
    reims("stop " + vm_ + " --force");   // only if it's somehow still there
    reims("set " + vm_ + " --extra-args \"\"");
    std::error_code ec;
    fs::remove_all(dir, ec);   // holds the password in clear text
    if (!ok) { fail(err); return false; }

    set(ProvState::FirstBoot, 96, "Starting macOS", "First sign-in");
    // The SSH forward is present only when networking is enabled at the next boot.
    if (reims("set " + vm_ + " --network true") != 0) {
        fail("WSM couldn't enable the macOS runtime's network for first sign-in.");
        return false;
    }
    if (reims("set " + vm_ + " --audio true") != 0) {
        fail("WSM couldn't enable audio for the macOS runtime.");
        return false;
    }
    if (!restart_vm()) { fail("macOS didn't start after setup."); return false; }
    return wait_for_first_sign_in();
}

bool Provisioner::wait_for_first_sign_in() {
    set(ProvState::FirstBoot, 96, "Starting macOS", "Finishing first sign-in");
    if (ssh_private_key_path(root_).empty()) {
        fail(sign_in_blocker_message(SignInBlocker::MissingKey));
        return false;
    }
    std::error_code ssh_ec;
    if (!fs::exists("C:\\Windows\\System32\\OpenSSH\\ssh.exe", ssh_ec)) {
        fail(sign_in_blocker_message(SignInBlocker::MissingSshClient));
        return false;
    }
    // Signed in when WSM's key works (and sudo needs no password). Apple's first-run screen may
    // still want one "Get Started" click; press it when it shows.
    const auto start = std::chrono::steady_clock::now();
    int last_click = 0;
    int last_diag_frame = -30;
    int last_probe_log = -120;
    int last_account_check = -15;
    int welcome_since = -1;
    int account_ready_since = -1;
    const bool new_install = !fs::exists(root_ + "\\runtime\\config\\runtime-ready.json");
    const auto restart_marker = vm_dir_ + "\\wsm-welcome-restart";
    bool restart_attempted = fs::exists(restart_marker);
    auto save_signin_screen = [&]() {
        std::vector<uint8_t> snap; int sw = 0, sh = 0;
        if (!screen_dump(snap, sw, sh)) return;
        std::error_code ec;
        fs::create_directories(root_ + "\\logs", ec);
        fs::copy_file(root_ + "\\cache\\tmp\\prov_screen.ppm", root_ + "\\logs\\last-signin-screen.ppm",
                      fs::copy_options::overwrite_existing, ec);
    };
    auto check_vm_paused_or_stopped = [&]() {
        std::string resp;
        const bool ok = wsm::core::QmpUnixClient(vm_dir_ + "\\qmp.sock").execute("{\"execute\":\"query-status\"}", resp, 1500);
        const bool paused = ok && (resp.find("\"running\":false") != std::string::npos ||
                                   resp.find("\"running\": false") != std::string::npos);
        if (ok && !paused) return;
        Sleep(2000);
        resp.clear();
        const bool ok2 = wsm::core::QmpUnixClient(vm_dir_ + "\\qmp.sock").execute("{\"execute\":\"query-status\"}", resp, 1500);
        const bool paused2 = ok2 && (resp.find("\"running\":false") != std::string::npos ||
                                     resp.find("\"running\": false") != std::string::npos);
        if (!ok2 || paused2) {
            log("runtime stopped or paused during first sign-in; cold-restarting");
            restart_vm();
            welcome_since = -1;
            account_ready_since = -1;
        }
    };
    for (;;) {
        const int elapsed = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count());
        if (elapsed >= 20 * 60) break;
        check_vm_paused_or_stopped();
        if (ssh_ok(8000)) { log("first-boot setup: runtime reachable after " + std::to_string(elapsed) + " s"); return true; }
        {
            std::lock_guard<std::mutex> l(mu_);
            snap_.detail = "Waiting for the macOS desktop; " + std::to_string(elapsed / 60) + " min elapsed.";
        }
        if (elapsed - last_diag_frame >= 30) {
            save_signin_screen();
            last_diag_frame = elapsed;
        }
        bool account_ready = false;
        if (elapsed - last_account_check >= 15) {
            last_account_check = elapsed;
            account_ready = ssh_ok(8000, false);
            if (account_ready) {
                if (account_ready_since < 0) account_ready_since = elapsed;
            } else {
                account_ready_since = -1;
            }
        }
        if (elapsed - last_probe_log >= 120) {
            last_probe_log = elapsed;
            std::string probe_detail;
            const auto blocker = probe_sign_in(probe_detail);
            if (blocker == SignInBlocker::Ready) return true;
            log(std::string("first sign-in probe: ") + sign_in_blocker_name(blocker) +
                (probe_detail.empty() ? "" : " (" + probe_detail + ")"));
        }
        if (new_install && !restart_attempted) {
            std::vector<uint8_t> pixels; int w = 0, h = 0;
            const bool pending = screen_dump(pixels, w, h) &&
                recognize_setup_assistant(pixels.data(), w, h).step == SetupAssistantStep::WelcomePending;
            if (!pending) welcome_since = -1;
            else if (welcome_since < 0) welcome_since = elapsed;
            const bool welcome_due = pending && welcome_restart_due(new_install, restart_attempted, elapsed - welcome_since);
            const bool desktop_due = account_ready_since >= 0 &&
                signin_desktop_restart_due(new_install, restart_attempted, elapsed - account_ready_since);
            if ((welcome_due || desktop_due) && (account_ready || ssh_ok(10000, false))) {
                // Cold-restart from the host instead of a guest warm reboot so WHPX does not
                // trip on processor reset while Setup Assistant or the Welcome animation hangs.
                std::ofstream marker(restart_marker, std::ios::binary);
                marker << "one cold first-signin restart\n"; marker.close();
                if (!marker) { fail("WSM couldn't save its setup recovery state. Save a diagnostic report."); return false; }
                restart_attempted = true;
                log(welcome_due
                    ? "final Welcome animation stalled for 120 s; cold-restarting runtime"
                    : "macOS SSH ready for 150 s while Setup Assistant stayed up; marking SetupDone and cold-restarting runtime");
                const std::string key = ssh_private_key_path(root_);
                if (!key.empty()) {
                    const std::string cleanup_cmd = "\"C:\\Windows\\System32\\OpenSSH\\ssh.exe\" -i \"" + key + "\"" +
                        " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR"
                        " -o ConnectTimeout=8 -p " + std::to_string(ssh_port_) +
                        " wsm@127.0.0.1 \"sudo -n touch /private/var/db/.AppleSetupDone /private/var/db/.AppleDiagnosticsSetupDone && "
                        "sudo -n rm -f /private/var/db/.AppleSetupTermsOfService /private/var/db/.AppleSetupResume && sync; sync\"";
                    run_quiet(cleanup_cmd, 15000);
                }
                if (!restart_vm()) log("cold restart during first sign-in returned an error; continuing to wait");
                welcome_since = -1;
                account_ready_since = -1;
                Sleep(5000);
                continue;
            }
        }
        if (elapsed >= 60 && elapsed - last_click >= 15) {
            click_blue_button(); last_click = elapsed;
        }
        Sleep(5000);
    }
    save_signin_screen();
    std::string final_detail;
    const auto blocker = probe_sign_in(final_detail);
    if (blocker == SignInBlocker::Ready) return true;
    fail(sign_in_blocker_message(blocker, final_detail));
    return false;
}

bool Provisioner::repair_first_boot(const std::string& vm, int ssh_port, std::string& err) {
    if (running_.exchange(true)) { err = "Setup is already running."; return false; }
    vm_ = vm;
    ssh_port_ = ssh_port;
    vm_dir_ = root_ + "\\runtime\\reims-ctl\\vms\\" + vm;
    { std::lock_guard<std::mutex> l(mu_); snap_ = {}; }
    if (worker_.joinable()) worker_.join();
    worker_ = std::thread([this] {
        SetupLock lock(root_);
        if (step_first_boot_setup()) {
            // The main runtime, not yet marked ready (a reset or a just-installed macOS): finish
            // exactly like setup does.
            if (vm_ == "wsm-default" && !fs::exists(root_ + "\\runtime\\config\\runtime-ready.json")) step_finish();
            else set(ProvState::Ready, 100, "macOS is set up for WSM");
        }
        vm_ = "wsm-default";
        ssh_port_ = 2222;
        vm_dir_ = root_ + "\\runtime\\reims-ctl\\vms\\wsm-default";
        running_ = false;
    });
    return true;
}

bool Provisioner::step_finish() {
    set(ProvState::Finishing, 94, "Finishing up");
    reims("eject wsm-default");
    reims("set wsm-default --network true");
    // The install ran with macOS's screen in a window (REIMS_VGPU_WINDOW=1). From now on macOS is
    // never shown: no window at all, so no Apple logo or progress bar at boot.
    reims("set wsm-default --env REIMS_VGPU_WINDOW=0");
    fs::create_directories(root_ + "\\runtime\\config");
    std::ofstream(root_ + "\\runtime\\config\\runtime-ready.json") << "{\"runtime\":\"full\",\"vm\":\"wsm-default\"}\n";
    std::error_code ec;
    fs::remove(vm_dir_ + "\\wsm-installing", ec);
    set(ProvState::Ready, 100, "macOS is ready");
    return true;
}

// ---------------------------------------------------------------- driver

bool Provisioner::begin(bool license_accepted, std::string& err) {
    if (!license_accepted) { err = "Apple's license must be accepted before macOS can be installed."; return false; }
    if (running_.exchange(true)) { err = "Setup is already running."; return false; }
    fs::create_directories(root_ + "\\runtime\\config");
    SYSTEMTIME st; GetLocalTime(&st);
    char ts[40]; snprintf(ts, sizeof(ts), "%04d-%02d-%02dT%02d:%02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::ofstream(root_ + "\\runtime\\config\\license-acceptance.json")
        << "{\"license\":\"Apple macOS Software License Agreement\",\"accepted\":true,\"accepted_at\":\"" << ts
        << "\",\"accepted_via\":\"Install in WSM setup, with the license notice and link shown above it\"}\n";
    { std::lock_guard<std::mutex> l(mu_); snap_ = {}; }
    if (worker_.joinable()) worker_.join();
    worker_ = std::thread([this] { SetupLock lock(root_); run(); running_ = false; });
    return true;
}

void Provisioner::run() {
    set(ProvState::Preparing, 1, "Checking this PC");
    if (!fs::exists(reims_ctl_)) { fail("WSM's runtime components are missing. Reinstall WSM."); return; }
    const auto whpx = wsm::core::probe_whpx(true);
    if (!whpx.hypervisor_present || !whpx.partition_create_verified) {
        log("WHPX preflight failed: " + whpx.error_detail);
        fail("Windows Hypervisor Platform is not available. Turn it on in Windows Features and restart Windows. If the problem remains, check that hardware virtualization is enabled in BIOS/UEFI and the Windows hypervisor can start.");
        return;
    }
    MEMORYSTATUSEX memory{}; memory.dwLength = sizeof(memory);
    if (!vm_running() && GlobalMemoryStatusEx(&memory)) {
        const auto required = setup_memory_mib(memory.ullTotalPhys / (1024 * 1024), read_all(vm_dir_ + "\\vm.toml"));
        if (!setup_commit_available(memory.ullAvailPageFile, required)) {
            fail("Windows does not have enough available committed memory to start macOS (" +
                 std::to_string(required) + " MiB needed, plus overhead). Close other apps or enable a system-managed Windows paging file, then try again. Downloaded installer files are kept.");
            return;
        }
    }
    if (!fs::exists(vm_dir_ + "\\vm.toml")) {
        const auto storage = plan();
        if (storage.free_bytes < storage.disk_needed_bytes) {
            fail("Not enough free space at the selected runtime location. Choose another drive before starting the download.");
            return;
        }
    }
    if (!step_create_runtime()) return;
    if (!fs::exists(vm_dir_ + "\\wsm-installing") &&
        !fs::exists(root_ + "\\runtime\\config\\runtime-ready.json") &&
        legacy_install_needs_resume(read_all(root_ + "\\logs\\provision.log"))) {
        std::ofstream marker(vm_dir_ + "\\wsm-installing", std::ios::binary);
        marker << "resuming installer launched by an older WSM build\n"; marker.close();
        if (!marker) { fail("WSM couldn't save the existing installation's recovery state."); return; }
        log("retry: recovered an older installation checkpoint; preserving the existing disk instead of opening Recovery again");
    }
    if (fs::exists(vm_dir_ + "\\wsm-installing") && !vm_running()) {
        log("retry: continuing the installation already launched on the existing disk");
        if (reims("start wsm-default") != 0) { fail("The existing macOS installation couldn't be resumed. Save a diagnostic report."); return; }
    }
    if (vm_running() && ssh_ok(10000, false)) {
        log("retry: existing macOS account is reachable; continuing first sign-in without reinstalling");
        if (wait_for_first_sign_in()) step_finish();
        return;
    }
    // A retry may find an already installed OS waiting at its initial setup screen. Never
    // run disk preparation again in that case; proceed using the existing installed disk.
    std::vector<uint8_t> initial; int iw = 0, ih = 0;
    if (vm_running() && screen_dump(initial, iw, ih)) {
        const auto screen = recognize_setup_assistant(initial.data(), iw, ih).step;
        if (screen != SetupAssistantStep::Unknown) {
            log("retry: installed macOS setup detected; preserving disk and continuing first sign-in");
            if (step_first_boot_setup()) step_finish();
            return;
        }
    }
    if (fs::exists(vm_dir_ + "\\wsm-installing")) {
        set(ProvState::Installing, 58, "Continuing macOS installation", "Using the installation already on this disk");
    } else {
        bool already_at_setup = false;
        if (!step_boot_recovery(&already_at_setup)) return;
        if (already_at_setup) {
            if (step_first_boot_setup()) step_finish();
            return;
        }
        if (!step_install()) return;
    }
    if (!step_wait_first_boot()) return;
    if (!step_first_boot_setup()) return;
    step_finish();
}

} // namespace wsm::runtime
