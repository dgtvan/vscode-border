#include "recents.h"

#include "config.h"
#include "file_util.h"
#include "logger.h"
#include "text_util.h"
#include "worktree_resolver.h"

#include <windows.h>

#include <algorithm>
#include <cwctype>

namespace {

std::wstring GetRecentsFilePath() {
    return GetDataDir() + L"\\recents.ini";
}

std::wstring ToLowerCopy(const std::wstring& s) {
    std::wstring out = s;
    std::transform(out.begin(), out.end(), out.begin(), ::towlower);
    return out;
}

// How an AI CLI session is spelt in the file. A window launch writes no kind
// at all, so a file written before CLI launches were recorded reads back as
// what it is, and one written now is still read by an older build.
const char* const kAiCliKindText = "cli";

unsigned long long NowFileTime() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

// "<path>=<decimal FILETIME>", optionally followed by a tab and the account
// it was launched as, and another tab and how it was launched ("cli" for an
// AI CLI session; nothing, as an older file has, for a VS Code window), per
// line, newest first. Otherwise the same escaped line-based format as
// favourites.ini, split on the first "=" (see text_util.h); a tab cannot
// occur in a path or an account id. A line without a usable time, or a
// duplicate path, is dropped; the next save writes the file back clean.
std::vector<RecentLaunch> LoadAll() {
    std::vector<RecentLaunch> result;
    std::string content = ReadFileBytes(GetRecentsFilePath());
    StripUtf8Bom(content); // an editor may have added one (see text_util.h)

    size_t pos = 0;
    while (pos <= content.size()) {
        size_t eol = content.find('\n', pos);
        std::string line = content.substr(pos, (eol == std::string::npos ? content.size() : eol) - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (eol == std::string::npos) pos = content.size() + 1;
        else pos = eol + 1;
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;

        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::wstring path = UnescapeTextLine(line.substr(0, eq));
        std::string timeText = line.substr(eq + 1);
        std::wstring profile;
        LaunchKind kind = LaunchKind::VSCodeWindow;
        size_t tab = timeText.find('\t');
        if (tab != std::string::npos) {
            std::string tail = timeText.substr(tab + 1);
            timeText.erase(tab);
            size_t second = tail.find('\t');
            if (second != std::string::npos) {
                if (tail.substr(second + 1) == kAiCliKindText) kind = LaunchKind::AiCliSession;
                tail.erase(second);
            }
            profile = UnescapeTextLine(tail);
        }
        if (path.empty() || timeText.empty()) continue;
        if (timeText.find_first_not_of("0123456789") != std::string::npos) continue;
        unsigned long long time = 0;
        try {
            time = std::stoull(timeText);
        } catch (...) {
            continue; // longer than a FILETIME: not a time this app wrote
        }
        if (time == 0) continue;

        std::wstring key = ToLowerCopy(path);
        if (std::any_of(result.begin(), result.end(),
                        [&](const RecentLaunch& r) { return ToLowerCopy(r.path) == key; })) {
            continue;
        }
        result.push_back({path, time, profile, kind});
        if (result.size() >= kMaxRecentLaunches) break;
    }
    return result;
}

void SaveAll(const std::vector<RecentLaunch>& all) {
    std::string out;
    for (const RecentLaunch& r : all) {
        out += EscapeTextLine(r.path) + "=" + std::to_string(r.time);
        if (r.kind == LaunchKind::AiCliSession) {
            // The account's field has to be there, empty or not, for the
            // kind to be the second one.
            out += "\t" + EscapeTextLine(r.profile) + "\t" + kAiCliKindText;
        } else if (!r.profile.empty()) {
            out += "\t" + EscapeTextLine(r.profile);
        }
        out += "\n";
    }
    WriteFileBytes(GetRecentsFilePath(), out);
}

std::vector<RecentLaunch> g_recents;
bool g_loaded = false;

void EnsureLoaded() {
    if (!g_loaded) {
        g_recents = LoadAll();
        g_loaded = true;
    }
}

} // namespace

std::vector<RecentLaunch> LoadRecentLaunches() {
    EnsureLoaded();
    return g_recents;
}

void RecordRecentLaunch(const std::wstring& folder, const std::wstring& profile, LaunchKind kind) {
    if (folder.empty()) return;
    EnsureLoaded();

    std::wstring path = folder;
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
    std::wstring key = ToLowerCopy(path);
    auto it = std::remove_if(g_recents.begin(), g_recents.end(),
                             [&](const RecentLaunch& r) { return ToLowerCopy(r.path) == key; });
    g_recents.erase(it, g_recents.end());
    g_recents.insert(g_recents.begin(), {path, NowFileTime(), profile, kind});
    // The menu can be configured to show more folders than the store's own
    // floor keeps, so keep at least that many (see config.h's
    // recentFolderCount).
    size_t cap = std::max(kMaxRecentLaunches, (size_t)std::max(0, g_config.recentFolderCount));
    if (g_recents.size() > cap) g_recents.resize(cap);
    SaveAll(g_recents);
    LogDiag(L"recents: recorded [%ls] as %ls (%zu kept)", path.c_str(),
            kind == LaunchKind::AiCliSession ? L"an AI CLI session" : L"a window", g_recents.size());
}

bool LastLaunchForFolder(const std::wstring& folder, RecentLaunch& out) {
    if (folder.empty()) return false;
    EnsureLoaded();
    std::wstring key = ToLowerCopy(folder);
    while (key.size() > 3 && (key.back() == L'\\' || key.back() == L'/')) key.pop_back();
    for (const RecentLaunch& r : g_recents) {
        if (ToLowerCopy(r.path) == key) {
            out = r;
            return true;
        }
    }
    return false;
}

std::vector<std::wstring> RecentProjectFolders(size_t max) {
    std::vector<RecentFolder> merged = RecentFolders(max);
    for (const RecentLaunch& launch : LoadRecentLaunches()) merged.push_back({launch.path, launch.time});
    std::stable_sort(merged.begin(), merged.end(),
                     [](const RecentFolder& a, const RecentFolder& b) { return a.time > b.time; });

    std::vector<std::wstring> result;
    for (const RecentFolder& folder : merged) {
        if (result.size() >= max) break;
        if (std::any_of(result.begin(), result.end(),
                        [&](const std::wstring& kept) { return _wcsicmp(kept.c_str(), folder.path.c_str()) == 0; })) {
            continue;
        }
        DWORD attrs = GetFileAttributesW(folder.path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) continue;
        result.push_back(folder.path);
    }
    return result;
}
