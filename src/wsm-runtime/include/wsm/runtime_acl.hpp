#pragma once
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <shellapi.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace wsm::runtime {

// Retrieves the logged-in user's SID from the current process token (`TokenUser`), which remains
// the user's own SID even when running elevated under UAC.
inline bool current_user_sid(std::vector<unsigned char>& storage, PSID& out_sid) {
    out_sid = nullptr;
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (!size) {
        CloseHandle(token);
        return false;
    }
    storage.assign(size, 0);
    const bool ok = GetTokenInformation(token, TokenUser, storage.data(), size, &size) != FALSE;
    CloseHandle(token);
    if (!ok) return false;
    out_sid = reinterpret_cast<TOKEN_USER*>(storage.data())->User.Sid;
    return out_sid != nullptr;
}

inline std::wstring current_user_sid_string() {
    std::vector<unsigned char> storage;
    PSID sid = nullptr;
    if (!current_user_sid(storage, sid)) return {};
    LPWSTR raw = nullptr;
    if (!ConvertSidToStringSidW(sid, &raw) || !raw) return {};
    std::wstring out(raw);
    LocalFree(raw);
    if (out.empty()) return {};
    for (wchar_t c : out) {
        if (c != L'S' && c != L's' && c != L'-' && (c < L'0' || c > L'9')) return {};
    }
    return out;
}

inline bool has_current_user_full_control_ace(const std::filesystem::path& path, bool directory = true) {
    std::vector<unsigned char> storage;
    PSID sid = nullptr;
    if (!current_user_sid(storage, sid)) return false;

    std::wstring name = path.wstring();
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD rc = GetNamedSecurityInfoW(
        name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, &dacl, nullptr, &sd);
    if (rc != ERROR_SUCCESS || !dacl) {
        if (sd) LocalFree(sd);
        return false;
    }

    ACL_SIZE_INFORMATION info{};
    bool found = false;
    if (GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) {
        constexpr DWORD kRequiredMask = DELETE | FILE_GENERIC_READ | FILE_GENERIC_WRITE;
        for (DWORD i = 0; i < info.AceCount; ++i) {
            void* item = nullptr;
            if (!GetAce(dacl, i, &item) || !item) continue;
            const auto* hdr = static_cast<const ACE_HEADER*>(item);
            if (hdr->AceType != ACCESS_ALLOWED_ACE_TYPE) continue;
            if (hdr->AceFlags & INHERIT_ONLY_ACE) continue;
            const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(item);
            if (!EqualSid(sid, const_cast<DWORD*>(&ace->SidStart))) continue;
            if ((ace->Mask & kRequiredMask) != kRequiredMask) continue;
            if (directory &&
                (hdr->AceFlags & (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE)) !=
                    (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE)) {
                continue;
            }
            found = true;
            break;
        }
    }
    LocalFree(sd);
    return found;
}

inline bool grant_current_user_full_control(const std::filesystem::path& path, bool directory = true) {
    if (has_current_user_full_control_ace(path, directory)) return true;

    std::vector<unsigned char> storage;
    PSID sid = nullptr;
    if (!current_user_sid(storage, sid)) return false;

    std::wstring name = path.wstring();
    PACL old_dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    DWORD rc = GetNamedSecurityInfoW(
        name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, &old_dacl, nullptr, &sd);
    if (rc != ERROR_SUCCESS) {
        if (sd) LocalFree(sd);
        return false;
    }

    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = FILE_ALL_ACCESS;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = directory ? SUB_CONTAINERS_AND_OBJECTS_INHERIT : NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid);

    PACL new_dacl = nullptr;
    rc = SetEntriesInAclW(1, &ea, old_dacl, &new_dacl);
    if (rc == ERROR_SUCCESS && new_dacl) {
        rc = SetNamedSecurityInfoW(
            name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
            nullptr, nullptr, new_dacl, nullptr);
    }
    if (new_dacl) LocalFree(new_dacl);
    if (sd) LocalFree(sd);
    return rc == ERROR_SUCCESS;
}

inline bool runtime_dir_has_access_denied(const std::filesystem::path& vm_dir) {
    static constexpr const wchar_t* kRuntimeFiles[] = {
        L"qemu.pid",
        L"vm.toml",
        L"wsm-profile",
        L"qmp.sock",
        L"wsm-in.sock",
        L"wsm-cap.sock",
        L"OVMF_VARS.fd",
        L"disk.qcow2",
    };
    for (const wchar_t* name : kRuntimeFiles) {
        const std::filesystem::path p = vm_dir / name;
        const DWORD attrs = GetFileAttributesW(p.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) continue;
        // FILE_FLAG_OPEN_REPARSE_POINT is required for Windows AF_UNIX socket files.
        HANDLE h = CreateFileW(
            p.c_str(), DELETE | READ_CONTROL,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        } else if (GetLastError() == ERROR_ACCESS_DENIED) {
            return true;
        }
    }
    return false;
}

inline bool repair_directory_acl_elevated(const std::filesystem::path& dir) {
    const std::wstring sid = current_user_sid_string();
    if (sid.empty()) return false;
    if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    const std::wstring dir_w = dir.wstring();
    if (dir_w.empty() || dir_w.find(L'"') != std::wstring::npos) return false;

    const std::wstring params = L"\"" + dir_w + L"\" /grant *" + sid + L":(OI)(CI)F /T /C /Q";
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = L"C:\\Windows\\System32\\icacls.exe";
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) return false;

    WaitForSingleObject(sei.hProcess, 60000);
    DWORD exit_code = 1;
    GetExitCodeProcess(sei.hProcess, &exit_code);
    CloseHandle(sei.hProcess);
    return exit_code == 0;
}

inline bool preserve_stale_pid_file(const std::filesystem::path& pid_file,
                                    const std::filesystem::path& stale_file,
                                    DWORD& out_last_error) {
    out_last_error = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (MoveFileExW(pid_file.c_str(), stale_file.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            return true;
        }
        out_last_error = GetLastError();
        if (out_last_error == ERROR_FILE_NOT_FOUND) {
            out_last_error = ERROR_SUCCESS;
            return true;
        }
        if (out_last_error != ERROR_SHARING_VIOLATION && out_last_error != ERROR_LOCK_VIOLATION) {
            break;
        }
        Sleep(50);
    }

    if (CopyFileW(pid_file.c_str(), stale_file.c_str(), FALSE)) {
        HANDLE h = CreateFileW(
            pid_file.c_str(), GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            DeleteFileW(pid_file.c_str());
            out_last_error = ERROR_SUCCESS;
            return true;
        }
        out_last_error = GetLastError();
    }
    return false;
}

} // namespace wsm::runtime
