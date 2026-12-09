#pragma once

#include <windows.h>

#include <string>
#include <utility>
#include <vector>

enum class ProfileType { None, Claude, Codex };

// Which terminal an AI CLI launch opens in (see ai_cli.h). Auto prefers
// Windows Terminal and falls back to a plain console window.
enum class AiCliTerminal { Auto, WindowsTerminal, Cmd };

// One account folder. Empty type/path is never an implicit account.
struct Profile {
    ProfileType type = ProfileType::None;
    std::wstring name, path, configDir, icon;
    // What other programs call this account by, and what they are told it
    // is for -- all three are read only by the CLI (see cli_profiles.h) and
    // change nothing about how the app behaves.
    //
    // `key` is the account's public handle: a short slug the user chooses
    // (`work`, `personal`). It exists because the internal ID is
    // provider-plus-account-folder, so using that as a CLI argument would
    // put a local path in another program's configuration and break the
    // moment the folder moved. Empty falls back to `slot:<n>` (see
    // cli_profiles.h's ProfileHandle).
    std::wstring key;
    // One line of prose for a human or an agent choosing between accounts
    // ("work repos, company org access"), and machine-matchable labels
    // (`work`, `personal`, `writing`). Both are free text: the app never
    // interprets them, it only reports them.
    std::wstring purpose;
    std::vector<std::wstring> tags;
    std::wstring vscodeProfile; // VS Code's own profile to open this account's windows with
                                // (code --profile), empty for none -- see vscode_profiles.h
    bool hasColor = false;
    COLORREF color = RGB(0, 0, 0);
    bool enabled = true;    // false: configured but switched off -- the account is not offered for a
                            // launch and nothing of it is polled, while a window already open on it is
                            // still recognized as its (see README "Turning an account off")
    bool ringBadge = true;
    bool usageEnabled = true;
    bool isDefault = false; // standard provider folder: no fallback icon
    int slot = 0;
};
const int kMaxProfiles = 10;

struct Config {
    int thickness = 4;
    int opacity = 255;
    int rescanIntervalMs = 1500;
    bool showLabel = true;
    int labelHeight = 22;
    int labelFontSize = 13;
    bool labelTextColorAuto = false; // true = auto black/white contrast against the border color
    COLORREF labelTextColor = RGB(0, 0, 0); // used when labelTextColorAuto is false
    std::wstring labelAliasFormat = L"<Alias> - <Branch>"; // border label text for an aliased window --
                                                            // <Alias>/<Branch> tokens (see tracking.cpp's BorderLabel)
    bool showProjectList = true;
    bool projectListFixedMatchTaskbar = true; // paint the hub's reserved band to look like the taskbar
    int projectListOpacityNormal = 255;
    int projectListOpacityHover = 255;
    bool projectListActivateOnHover = false;
    // How many folders the "+" button's "Recent" submenu lists (see
    // recents.h's RecentProjectFolders). Folders that no longer exist are
    // filtered out first, so this is the most it can show, not a guarantee.
    int recentFolderCount = 10;
    bool verboseLogging = false; // logs every WinEvent + overlay sync decision for tracked windows
    std::vector<COLORREF> palette;

    std::vector<Profile> profiles; // slot order; configured account folders only

    // The account a VS Code window falls back to when nothing identifies it
    // -- no launch record of this app's, no live Claude IDE lock, and a
    // folder VS Code associates with no configured account (never opened,
    // or opened on VS Code's own default profile). Held as the selector the
    // user wrote (`default_profile`), in the form `--profile` takes: a
    // `key`, a `name`, or `slot:<n>` (see cli_profiles.h's
    // ResolveProfileSelector), resolved on use so it follows a config
    // reload. Empty -- the default -- leaves such a window unidentified, as
    // it was before the key existed.
    std::wstring defaultProfile;

    // AI status indicator (see ai_provider.h) -- "claude" and "codex" are
    // implemented; other tokens (e.g. a future "copilot") are accepted but
    // produce no indicator until that integration exists.
    bool aiIndicatorEnabled = true;
    std::vector<std::string> aiIndicatorProviders = {"claude", "codex"};
    COLORREF aiIndicatorColorWorking = RGB(255, 159, 10);
    COLORREF aiIndicatorColorAttention = RGB(220, 38, 38);
    COLORREF aiIndicatorColorWaiting = RGB(52, 199, 89);
    bool aiIndicatorBorderColorAuto = true; // true = auto black/white contrast against the item's own color
    COLORREF aiIndicatorBorderColor = RGB(255, 255, 255); // used when aiIndicatorBorderColorAuto is false

    // Terminal an AI CLI launch opens in -- see ai_cli.h.
    AiCliTerminal aiCliTerminal = AiCliTerminal::Auto;
    // Whether a terminal the hub launched is tracked like a VS Code window
    // -- its own border and hub item (see ai_terminal.h). Off leaves a
    // launch as a launch and nothing more; terminals already tracked are
    // dropped on the next rescan.
    bool aiCliTrackTerminals = true;

    // Usage rings on the hub, one pair per enabled assistant profile.
    bool usageMeterEnabled = true;
    int usageMeterRefreshMinutes = 5;
};

// Global, live config -- reloadable at runtime via the tray menu.
extern Config g_config;

std::wstring GetConfigPath();
Config LoadConfig(const std::wstring& path);
