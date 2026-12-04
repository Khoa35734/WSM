#pragma once
#include <cstdint>

namespace wsm::runtime {
enum class SetupAssistantStep { Unknown, Country, Update, Account, AccountMenu, AccountConfirm, AgeRange, AppleAccount, FileVault, FileVaultConfirm, Welcome, WelcomePending, Analytics };
struct SetupAssistantAction { SetupAssistantStep step = SetupAssistantStep::Unknown; int x = 0, y = 0; };
// Only recognize known setup screens; unknown screens must never cause an automatic click.
SetupAssistantAction recognize_setup_assistant(const uint8_t* rgb, int width, int height);
// Read-only states have no safe button and must never result in a mouse click.
inline bool setup_action_clickable(SetupAssistantStep step) {
    return step != SetupAssistantStep::Unknown && step != SetupAssistantStep::Country && step != SetupAssistantStep::WelcomePending;
}
inline bool welcome_restart_due(bool new_install, bool already_attempted, int stable_seconds) {
    return new_install && !already_attempted && stable_seconds >= 120;
}

// Centered Setup Assistant card geometry (language- and minor-build-independent).
// width == 0 means no card was detected.
struct SetupCard { int x = 0, y = 0, width = 0, height = 0; };
SetupCard detect_setup_card(const uint8_t* rgb, int width, int height);
bool same_setup_card(const SetupCard& a, const SetupCard& b);
bool setup_card_means_finished(const SetupCard& now, const SetupCard& previous,
                               int screen_width, int screen_height,
                               bool terminal_on_screen,
                               uint64_t total_disk_bytes, uint64_t grown_bytes,
                               uint64_t recent_growth_bytes, int recent_window_s,
                               int stable_seconds);
}
