#pragma once
#include "config.h"
#include "profile_icon.h"

// Empty ID is None. IDs include provider and normalized folder, independent of slot/name.
// Only the accounts that are switched on (profile_<n>_enabled, default
// true): this is what every menu that offers an account to launch as is
// built from, so a disabled account can't be picked. Recognizing a window
// already open on one still works -- FindProfile and the name/icon lookups
// below don't filter -- so nothing already on screen changes when an
// account is switched off.
std::vector<std::wstring> ConfiguredProfileIds();

// Whether account `id` is switched on (see ConfiguredProfileIds). True for
// an unknown id, so a caller that only wants to leave out a disabled
// account doesn't have to tell the two cases apart.
bool ProfileEnabled(const std::wstring& id);
const Profile* FindProfile(const std::wstring& id);
bool SameProfile(const std::wstring& a, const std::wstring& b);
std::wstring ProfileConfigDir(const std::wstring& id);
std::wstring ProfileEmail(const std::wstring& id);
std::wstring ProfileName(const std::wstring& id);
std::wstring ProfileMenuText(const std::wstring& id);
bool ShowsProfileIcon(const std::wstring& id);
void BlendProfileIcon(const std::wstring& id, UINT32* pixels, int width, int height, int left, int top, const RECT& clip);
HBITMAP GetProfileMenuBitmap(const std::wstring& id);

// App assignments win; external Claude windows can be inferred from live IDE locks.
// External Codex windows with an unknown account remain unknown -- unless
// `default_profile` names the account to read an unidentified window as
// (see DefaultWindowProfile), which is the last thing tried.
bool ProfileOfWindow(HWND target, const std::wstring& path, const std::wstring& folderName, std::wstring& profile);

// The configured account `folder` was last opened as, from VS Code's own
// record of which profile the folder is associated with (see
// vscode_profiles.h). That record is the only lasting one there is -- this
// app's own launch records live only as long as the window does (see
// NoteProfileLaunch) -- and it covers folders opened before the app ran, or
// by VS Code itself. Empty when VS Code has no association for the folder
// (never opened, or last opened on the default profile), or when the
// profile it names belongs to no configured account or to one that is
// switched off -- this answers a menu item that launches, so it offers only
// an account a launch may use.
std::wstring LastProfileForFolder(const std::wstring& folder);

// The configured account whose windows open with VS Code profile `name`
// (profile_<n>_vscode_profile), empty for none -- including for a VS Code
// profile no account claims. Exposed for tests; LastProfileForFolder is what
// reads the association.
std::wstring ProfileForVSCodeProfileName(const std::wstring& name);

// Which account a window this app did not launch runs, from the only two
// kinds of evidence there are about it: `lockProfile`, the account whose
// live Claude IDE lock names the window's folder (the newest one, empty when
// none does), and `vscodeProfileName`, the VS Code profile the folder is
// associated with (see vscode_profiles.h). Empty when neither says anything.
// Exposed for tests; ProfileOfWindow is what gathers the evidence.
std::wstring ProfileFromExternalEvidence(const std::wstring& lockProfile, const std::wstring& vscodeProfileName);

// The account `default_profile` names (see config.h), as an internal profile
// ID -- the one a VS Code window is read as when nothing else identifies it.
// Empty when the key is unset, and when it names an account that is missing
// or switched off, which is logged once.
std::wstring DefaultWindowProfile();

// Writes the fallback account's VS Code profile into VS Code's own
// `window.newWindowProfile` (see vscode_settings.h), so a folder VS Code
// has no association for opens on that account instead of inheriting the
// last active window's profile -- the same decision, on VS Code's side.
// Call on every config load, startup and Reload Config; clearing
// `default_profile` restores what the setting was before. Does nothing when
// the account names no VS Code profile, or one VS Code doesn't have.
void SyncDefaultProfileToVSCode();
std::wstring ProfileEnvironment(const std::wstring& id);

// `<VAR>=<account folder>` for the one environment variable that points this
// account's provider at its account folder (CLAUDE_CONFIG_DIR for Claude,
// CODEX_HOME for Codex) -- the same variable ProfileEnvironment sets, for
// callers that have to pass it through a command line rather than a process
// environment block (see ai_cli.cpp). Empty for None, for an account that is
// no longer configured, and for a provider with no such variable.
std::wstring ProfileEnvironmentAssignment(const std::wstring& id);


// ` --profile "<name>"` for the VS Code profile this account's windows are
// opened with (profile_<n>_vscode_profile), which is what keeps the window's
// assistant in place once VS Code reloads it or opens another window from it
// -- see vscode_profiles.h. Empty when the account configures none, or when
// VS Code has no profile by that name (opening with an unknown one would
// silently create an empty profile).
std::wstring ProfileWindowArguments(const std::wstring& id);
void CheckClaudeProfileFolders();

// Capture existing windows before launch; never relabel a window merely reactivated by the CLI.
ULONGLONG NoteProfileLaunch(const std::wstring& folder, const std::wstring& id);
void CancelProfileLaunch(ULONGLONG request);
bool ResolveLaunchedWindowProfile(HWND target, const std::wstring& path, const std::wstring& folderName,
                                  std::wstring& profile);
void ForgetWindowProfile(HWND target);
