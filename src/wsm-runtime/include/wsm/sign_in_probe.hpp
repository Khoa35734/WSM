#pragma once
#include <algorithm>
#include <string>

namespace wsm::runtime {

enum class SignInBlocker {
    Ready,
    MissingKey,
    MissingSshClient,
    PortUnreachable,
    AuthRejected,
    SudoRejected,
    DesktopNotReady,
};

inline const char* sign_in_blocker_name(SignInBlocker blocker) {
    switch (blocker) {
        case SignInBlocker::Ready: return "ready";
        case SignInBlocker::MissingKey: return "missing_key";
        case SignInBlocker::MissingSshClient: return "missing_ssh_client";
        case SignInBlocker::PortUnreachable: return "port_unreachable";
        case SignInBlocker::AuthRejected: return "auth_rejected";
        case SignInBlocker::SudoRejected: return "sudo_rejected";
        case SignInBlocker::DesktopNotReady: return "desktop_not_ready";
    }
    return "unknown";
}

inline SignInBlocker classify_ssh_failure(int exit_code, const std::string& output) {
    if (output.find("Connection refused") != std::string::npos ||
        output.find("Connection timed out") != std::string::npos ||
        output.find("Operation timed out") != std::string::npos ||
        output.find("Connection reset") != std::string::npos ||
        output.find("kex_exchange_identification") != std::string::npos) {
        return SignInBlocker::PortUnreachable;
    }
    if (output.find("Permission denied") != std::string::npos ||
        output.find("Authentication failed") != std::string::npos ||
        output.find("publickey") != std::string::npos) {
        return SignInBlocker::AuthRejected;
    }
    if (exit_code == 255) return SignInBlocker::PortUnreachable;
    return SignInBlocker::AuthRejected;
}

inline std::string sign_in_blocker_message(SignInBlocker blocker, const std::string& detail = {}) {
    std::string suffix;
    if (!detail.empty()) {
        std::string clean = detail;
        for (char& c : clean) {
            if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        }
        if (clean.size() > 160) clean.resize(160);
        suffix = " (" + clean + ")";
    }
    switch (blocker) {
        case SignInBlocker::Ready:
            return "macOS signed in successfully.";
        case SignInBlocker::MissingKey:
            return "WSM's runtime SSH key is missing or could not be protected. Save a diagnostic report and retry setup.";
        case SignInBlocker::MissingSshClient:
            return "Windows' OpenSSH Client (ssh.exe) is missing. Enable OpenSSH Client in Windows Optional Features and retry.";
        case SignInBlocker::PortUnreachable:
            return "macOS started, but its SSH port did not answer on 127.0.0.1" + suffix + ". Save a diagnostic report and retry.";
        case SignInBlocker::AuthRejected:
            return "macOS started, but rejected WSM's SSH key (offline account setup did not complete)" + suffix + ". Save a diagnostic report and retry.";
        case SignInBlocker::SudoRejected:
            return "macOS signed in over SSH, but passwordless sudo failed for user wsm" + suffix + ". Save a diagnostic report and retry.";
        case SignInBlocker::DesktopNotReady:
            return "macOS started and SSH works, but Setup Assistant did not reach the desktop" + suffix + ". Save a diagnostic report and retry.";
    }
    return "macOS started, but WSM couldn't sign in to it.";
}

inline bool signin_desktop_restart_due(bool new_install, bool already_attempted, int account_ready_seconds) {
    return new_install && !already_attempted && account_ready_seconds >= 150;
}

} // namespace wsm::runtime
