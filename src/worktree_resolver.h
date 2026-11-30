#pragma once

#include <string>
#include <vector>

// Given a git repo name as shown by VS Code's ${activeRepositoryName} (which,
// inside a git worktree checkout, is actually the *worktree's* folder name,
// not the main repo's), tries to resolve the real main repo name.
//
// Relies on the common ".worktrees" convention: worktrees living at
// "<mainRepoName>.worktrees\<worktreeName>". The mapping is discovered by
// scanning VS Code's own recently-opened-folder records
// (workspaceStorage\*\workspace.json) once and caching the result in
// memory, since scanning is comparatively slow and the result is the same
// on every repaint.
//
// Returns an empty string if no worktree mapping is found for `repoName`
// (caller should keep showing `repoName` unchanged in that case).
std::wstring ResolveMainRepoName(const std::wstring& repoName);

// Given the leaf name of the folder a window has open (its title's
// ${folderName}), looks up the real absolute path VS Code has it open at,
// via the same workspaceStorage scan ResolveMainRepoName uses -- for every
// entry, not just worktree ones. When several recorded folders share that
// leaf name, `repoName` (the title's raw ${activeRepositoryName}, empty
// outside a git repo) and how recently VS Code used each one pick between
// them -- see the ranking in the definition. Returns an empty string if no
// matching entry is found (e.g. a plain non-git folder VS Code has never
// recorded, or a multi-root workspace, which workspace.json doesn't expose
// as a single folder path).
std::wstring ResolveFolderPath(const std::wstring& name, const std::wstring& repoName);

// One folder VS Code has recorded, and when it last used it.
struct RecentFolder {
    std::wstring path;
    unsigned long long time = 0; // FILETIME ticks, as LastUsedTime in the definition reads them --
                                 // comparable with the launch times in recents.h, so the HUD can
                                 // merge the two lists into one Recent submenu
};

// Up to `max` folders VS Code has recorded in workspaceStorage that still
// exist, most recently used first (by when VS Code last wrote each one's
// storage -- see LastUsedTime in the definition), one per folder across
// stable and Insiders. Scans from disk on every call, so it's current
// whenever a menu asks. Covers only folders a VS Code *window* has had
// open; folders this app opened are recents.h's job.
std::vector<RecentFolder> RecentFolders(size_t max);

// The alias key a window with `folder` open would get (see tracking.cpp's
// ApplyLabelForTitle), worked out without a window: "<repo> - <branch>" from
// the git checkout `folder` is in (its root's name, worktree-substituted as
// ResolveMainRepoName does, and the branch in its HEAD -- the first 8
// characters of the commit when detached), else `folder`'s own name.
std::wstring FolderAliasKey(const std::wstring& folder);

// Rescans from disk right away. Wired up to the tray's "Reload Config"
// action so newly created worktrees can be picked up without restarting
// the app.
void RefreshWorktreeCache();

// Marks the cache stale so the next ResolveMainRepoName/ResolveFolderPath
// call rescans -- for when a window opens a different folder, which may be
// one VS Code recorded after the last scan under a leaf name the cache
// already holds for some other folder (so no lookup would ever miss and
// trigger a rescan by itself).
void InvalidateWorktreeCache();
