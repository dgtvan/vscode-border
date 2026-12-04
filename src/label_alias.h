#pragma once

#include <string>
#include <utility>
#include <vector>

// Aliases (and the project list HUD's drag order) are keyed by a
// window's *alias key*: normally its
// raw label text, so an alias follows the folder/repo across window
// restarts and app restarts. If two tracked windows ever produce the
// identical label, aliasing one aliases both.
//
// A window with no folder or repo open at all (raw label "(no folder)")
// has nothing stable to key on -- every such window shares that same
// label -- so it gets a session key from SessionAliasKey instead, unique
// to that one window for as long as it's tracked. Session-keyed aliases
// live in memory only: never written to label_aliases.ini, dropped by
// ForgetSessionAlias when the window
// closes, and untouched by ReloadAliases.

// The session key for the tracked window with this trackSeq (see
// tracking.cpp's TrackedWindow::trackSeq -- never reused within a run,
// unlike an HWND). Contains a ':', which can't appear in a Windows folder
// name or a git branch name, so it never collides with a real label.
std::wstring SessionAliasKey(long long trackSeq);

// Whether `key` came from SessionAliasKey (i.e. must not be persisted).
bool IsSessionAliasKey(const std::wstring& key);

// Applies any user-set alias for `key` (see SetAlias), or returns
// `fallback` (the raw label) unchanged if none is set.
std::wstring ResolveAlias(const std::wstring& key, const std::wstring& fallback);

// The persisted key whose alias is `alias`, or empty if none or more than
// one has it -- the reverse of ResolveAlias, for text recorded without its
// key (see favourites.h's FavouriteProject::aliasKey).
std::wstring FindAliasKey(const std::wstring& alias);

// Sets (or, if `alias` is empty after trimming, removes) the alias for
// `key`, and updates the in-memory cache so ResolveAlias reflects it right
// away. A non-session key is also persisted immediately to
// label_aliases.ini next to config.ini.
void SetAlias(const std::wstring& key, const std::wstring& alias);

// Every alias saved in label_aliases.ini, as (alias key, alias) pairs in
// alias-key order -- what the CLI's `alias list` reports (see
// cli_server.cpp). Session aliases are deliberately left out: one belongs
// to a single window with no folder open, so nothing outside this process
// can name it, and it is gone when that window closes.
std::vector<std::pair<std::wstring, std::wstring>> AllPersistedAliases();

// Drops any session alias for `key` -- called when its window is untracked.
void ForgetSessionAlias(const std::wstring& key);

// Re-reads label_aliases.ini from disk, discarding the in-memory cache of
// persisted aliases -- mirrors config.ini's "Reload Config" for manual
// edits to the alias file. Session aliases are kept.
void ReloadAliases();
