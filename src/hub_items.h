#pragma once

#include <string>
#include <vector>

// What the hub remembers about each project across app restarts, in
// hub_items.ini next to config.ini: the order its items sit in and the
// palette colour each one took.
//
// Why it is persisted: a hub item's position used to come from the order its
// window happened to be tracked in, and its colour from a free slot in the
// palette starting at a per-run random offset -- so restarting the app
// reshuffled the whole hub and recoloured every project, even though the
// same VS Code windows were still open. Both are keyed by the project's
// alias key (see label_alias.h), the same key its alias and its drag
// position already use, so a project keeps its place and its colour as long
// as it opens to the same label. A window with no folder open gets a
// session key, which matches nothing after a restart and is never stored.
//
// The file is one line per project, "<alias key>=<palette index>", in
// display order -- so the order is the lines' order, and the colour is each
// line's value.

// How many projects the file keeps. Entries past this are dropped from the
// end of the display order, which is the part of the list the user is least
// likely to have arranged on purpose.
const size_t kMaxHubItems = 100;

// The remembered display order (alias keys, left to right). Projects not in
// it are appended in track order by the hub itself.
std::vector<std::wstring> SavedHubItemOrder();

// The palette index remembered for `key`, or -1 if none is. The caller
// checks it against the palette it actually has (see tracking.cpp): a
// shorter palette, or an index another window already took, makes a
// remembered colour unusable.
int SavedHubItemColor(const std::wstring& key);

// Whether some remembered project is on palette index `colorIndex`. A
// project with no colour of its own is better off allocated one nothing is
// claiming, so the projects that do have one still find theirs free when
// their window turns up (see tracking.cpp's AllocateColorIndexFor).
bool HubItemColorClaimed(int colorIndex);

// Remembers `colorIndex` for `key`, appending it to the end of the order if
// it is new. Persists immediately. No-op for an empty or session key, or
// when nothing changes.
void SaveHubItemColor(const std::wstring& key, int colorIndex);

// Stores `keys` as the display order, keeping each project's remembered
// colour.
//
// `allOpenProjectsListed` says whether `keys` is every project open right
// now. When it is, a project in the file that `keys` doesn't mention is
// closed: it keeps its colour but goes behind every open project, so
// opening it again puts its item at the end of the hub rather than back in
// the middle of the list. When it isn't -- some window is still loading, so
// its project has no settled key yet (see ProjectListHudEntry::loading), or
// the app is still finding the windows that were already open when it
// started (see project_list_hud.h's UpdateProjectListHud) --
// the stored slots are left as they are, which is what lets the projects
// that were open last run restore into their remembered places as their
// windows settle one by one.
//
// Persists immediately, and does nothing when the result is what the file
// already says. Empty and session keys are ignored.
void SaveHubItemOrder(const std::vector<std::wstring>& keys, bool allOpenProjectsListed);
