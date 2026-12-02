#pragma once

#include <string>
#include <vector>

// Folders this app itself has opened, persisted in recents.ini next to
// config.ini -- the counterpart to the folders VS Code records for itself
// (see worktree_resolver.h's RecentFolders), which the HUD's "Recent"
// submenu merges with this list.
//
// Why a store of its own: VS Code only records a folder once a VS Code
// *window* has it open, so a folder the hub opened an AI CLI session in
// (see ai_cli.h's OpenAiCliSession) left no trace anywhere and could never
// appear in Recent. Every launch the app makes is recorded here instead,
// whichever of the two it was, so both count the same.

// Which of the app's two ways of opening a project a launch was.
enum class LaunchKind {
    VSCodeWindow,  // vscode_cli.h's OpenNewVSCodeWindow
    AiCliSession,  // ai_cli.h's OpenAiCliSession
};

// One recorded launch.
struct RecentLaunch {
    std::wstring path;         // absolute folder path, as it was launched
    unsigned long long time = 0; // when, as FILETIME ticks (UTC) -- comparable with the
                                 // file times RecentFolders ranks VS Code's own records by
    std::wstring profile;        // the account it was launched as (see assistant_profile.h), empty when
                                 // it was launched without one
    LaunchKind kind = LaunchKind::VSCodeWindow; // how it was opened -- what an entry from an older
                                                // file, which recorded only window launches, also means
};

// The floor on how many launches the file keeps: enough that the last few
// launches of each path's worth of history survives a menu's worth of other
// folders, while the file stays small and is rewritten whole on every launch.
// A larger `recent_folder_count` (see config.h) raises it to that, so the
// menu is never short of folders the store could have supplied.
const size_t kMaxRecentLaunches = 20;

// The persisted launches, newest first. Folders that no longer exist are
// left in (the caller filters), so a folder that comes back -- a worktree
// re-created at the same path -- keeps its place.
std::vector<RecentLaunch> LoadRecentLaunches();

// Records `folder` as launched now, as account `profile` and in the way
// `kind` says, and persists immediately -- moving it to the front if it was
// already there and dropping the oldest entries past that limit. No-op
// for an empty `folder` (an empty VS Code window or a CLI session with no
// working directory opens no project).
void RecordRecentLaunch(const std::wstring& folder, const std::wstring& profile = L"",
                        LaunchKind kind = LaunchKind::VSCodeWindow);

// The last launch this app made in `folder` -- its account and whether it
// was a window or a CLI session -- into `out`, false when it has never
// launched that folder. This is what the HUD's "as Last" item is built from:
// it is the only record of a project that has only ever had an AI CLI
// session in it (VS Code records which profile a folder is associated with,
// but only once a VS Code *window* has opened it -- see
// assistant_profile.h's LastProfileForFolder), and the only record of which
// of the two ways to reopen it with at all, since VS Code's association says
// nothing about a CLI session. It covers only launches the app itself made,
// so a folder the user then opened by hand -- from VS Code's own Recent, or
// a shortcut -- is not in it; that is why a window launch still asks VS
// Code's association for the account first, which a launch from anywhere
// updates.
bool LastLaunchForFolder(const std::wstring& folder, RecentLaunch& out);

// The folders the HUD's "Recent" submenu offers, newest first: VS Code's own
// records (worktree_resolver.h's RecentFolders) and the launches above,
// merged. Both sides carry a FILETIME for when the folder was last used, so
// they sort against each other directly; where a folder is in both -- the
// usual case for a window launch, which the app records and VS Code then
// records too -- the newer entry takes the slot and the other is dropped as
// a duplicate (case-insensitively). Folders that no longer exist are left
// out of the result, though the store keeps them, so a worktree re-created
// at the same path returns to its place. At most `max` paths.
std::vector<std::wstring> RecentProjectFolders(size_t max);
