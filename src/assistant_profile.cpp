#include "assistant_profile.h"

#include "config.h"
#include "file_util.h"
#include "json_scan.h"
#include "layered_rendering.h"
#include "logger.h"
#include "text_util.h"
#include "profile_icon.h"
#include "profile_config.h"
#include "codex_usage.h"
#include "vscode_profiles.h"
#include "vscode_settings.h"
#include "cli_profiles.h"
#include "cli_protocol.h"

#include <algorithm>
#include <cwctype>
#include <map>
#include <vector>

namespace {

std::wstring TrimTrailingSeparators(std::wstring path) {
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
    return path;
}

bool SamePathText(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), (int)a.size(), b.c_str(), (int)b.size(), TRUE) == CSTR_EQUAL;
}

std::wstring EnvVar(const wchar_t* name) {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(name, buf, MAX_PATH);
    return n > 0 && n < MAX_PATH ? buf : L"";
}

std::wstring LeafName(const std::wstring& path) {
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

ULONGLONG FileTimeValue(const FILETIME& ft) {
    return ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

// A JSON string token (quotes included) as text: undoes \", \\, \/, \n,
// \t, \r, \b, \f and \uXXXX (surrogate pairs too).
std::wstring DecodeJsonString(const std::string& raw) {
    if (raw.size() < 2 || raw.front() != '"' || raw.back() != '"') return L"";
    std::wstring out;
    std::string run;
    auto flush = [&]() {
        out += Utf8ToWide(run);
        run.clear();
    };
    for (size_t i = 1; i + 1 < raw.size(); i++) {
        if (raw[i] != '\\' || i + 2 >= raw.size()) {
            run += raw[i];
            continue;
        }
        char c = raw[++i];
        if (c == 'u' && i + 4 < raw.size()) {
            flush();
            out += (wchar_t)strtoul(raw.substr(i + 1, 4).c_str(), nullptr, 16);
            i += 4;
            continue;
        }
        run += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'b' ? '\b' : c == 'f' ? '\f' : c;
    }
    flush();
    return out;
}

// ---- Who's signed in ----

// Where Claude Code keeps profile `id`'s global state (.claude.json, with
// the signed-in account) when CLAUDE_CONFIG_DIR names its folder -- as it
// always does for a window this app opens: inside that folder.
std::wstring GlobalStatePath(const std::wstring& id) {
    return ProfileConfigDir(id) + L"\\.claude.json";
}

// ---- Icons ----

std::wstring ConfiguredIconSource(const std::wstring& id) {
    const Profile* p = FindProfile(id);
    return p ? ResolveProfileIconSource(p->icon) : L"";
}

// ---- Which profile a window runs ----

// One ide\*.lock file Claude Code's VS Code extension writes when it starts
// in a window: {"pid":<VS Code's main process>,"workspaceFolders":[...],...}.
// Not always removed when the window closes, and every window of a VS Code
// shares the pid, so a lock can be left from a window closed since.
struct IdeLock {
    ULONGLONG written = 0; // the file's last write time, as parsed
    DWORD pid = 0;
    std::vector<std::wstring> folders;
};

// Every lock file seen, by full path, re-parsed only when rewritten.
std::map<std::wstring, IdeLock> g_lockFiles;

// A live window's lock: its profile, and its folders.
struct LiveLock {
    std::wstring profile;
    ULONGLONG written = 0;
    std::vector<std::wstring> folders;
};
std::vector<LiveLock> g_liveLocks;
ULONGLONG g_lockScanTick = 0;
std::wstring g_lockScanDirs; // the config folders the last scan covered, to rescan right after a reload

const ULONGLONG kLockRescanMs = 2000;

IdeLock ParseLockFile(const std::wstring& path, ULONGLONG written) {
    IdeLock lock;
    lock.written = written;
    std::string content = ReadFileBytes(path);
    if (JsonScan::FindRootObjectOpenBrace(content) == std::string::npos) return lock;
    JsonScan::Span root = JsonScan::EnsureRootObject(content);
    JsonScan::KeyEntry pid = JsonScan::FindKeyInObject(content, root.start, root.end, "pid");
    if (pid.found) lock.pid = (DWORD)strtoul(content.c_str() + pid.valueStart, nullptr, 10);
    JsonScan::KeyEntry folders = JsonScan::FindKeyInObject(content, root.start, root.end, "workspaceFolders");
    if (folders.found && folders.valueStart < content.size() && content[folders.valueStart] == '[') {
        for (const JsonScan::Span& e : JsonScan::FindArrayElements(content, folders.valueStart + 1, folders.valueEnd - 1)) {
            std::wstring folder = DecodeJsonString(content.substr(e.start, e.end - e.start));
            if (!folder.empty()) lock.folders.push_back(TrimTrailingSeparators(folder));
        }
    }
    return lock;
}

// Whether `pid` is still the VS Code that a lock written at `written`
// names: a running Code.exe started before then -- not one that has reused
// the pid of a VS Code that's gone.
bool IsLockOwnerAlive(DWORD pid, ULONGLONG written) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    wchar_t path[MAX_PATH] = {};
    DWORD size = MAX_PATH;
    FILETIME created, exited, kernel, user;
    DWORD exitCode = 0;
    bool alive = QueryFullProcessImageNameW(process, 0, path, &size) &&
                 GetProcessTimes(process, &created, &exited, &kernel, &user) &&
                 GetExitCodeProcess(process, &exitCode) && exitCode == STILL_ACTIVE && FileTimeValue(created) <= written;
    CloseHandle(process);
    std::wstring name = LeafName(path);
    return alive && (_wcsicmp(name.c_str(), L"Code.exe") == 0 || _wcsicmp(name.c_str(), L"Code - Insiders.exe") == 0);
}

// The configured account whose windows open with VS Code profile `name`
// (profile_<n>_vscode_profile), or null -- including for the default
// profile and for a VS Code profile no account claims.
const Profile* ProfileForVSCodeProfile(const std::wstring& name) {
    if (name.empty()) return nullptr;
    for (const Profile& p : g_config.profiles)
        if (!p.vscodeProfile.empty() && _wcsicmp(p.vscodeProfile.c_str(), name.c_str()) == 0) return &p;
    return nullptr;
}

// Says so once when a folder's VS Code profile names a different account
// than the window is running: the window is right (this app set its
// environment when it launched it, or its live IDE lock says so), but the
// folder is pinned elsewhere, so that profile's extensions and terminal
// environment -- what `claude` in the window's terminal picks up -- are the
// other account's. Flipping it back is one "Reopen As".
void WarnIfVSCodeProfileDisagrees(const std::wstring& folder, const std::wstring& running) {
    static std::map<std::wstring, std::wstring> warned; // folder -> the pairing already reported
    const Profile* associated = ProfileForVSCodeProfile(VSCodeProfileForFolder(folder));
    if (folder.empty() || !associated) return;
    std::wstring associatedId = ProfileId(*associated);
    if (SameProfile(associatedId, running)) return;
    std::wstring pairing = running + L"|" + associatedId;
    auto it = warned.find(folder);
    if (it != warned.end() && it->second == pairing) return;
    warned[folder] = pairing;
    LogWarn(L"claude_profile: [%ls] runs account [%ls], but VS Code has the folder on profile [%ls], which is "
            L"[%ls]'s -- that profile's extensions and terminal environment follow it, and a window VS Code opens "
            L"for the folder by itself inherits it; reopen it as [%ls] to pin the folder back",
            folder.c_str(), ProfileName(running).c_str(), associated->vscodeProfile.c_str(),
            ProfileName(associatedId).c_str(), ProfileName(running).c_str());
}

void RescanLocksIfDue() {
    std::wstring dirs;
    for (const Profile& p : g_config.profiles) if (p.type == ProfileType::Claude) dirs += p.configDir + L"|";
    ULONGLONG now = GetTickCount64();
    if (dirs == g_lockScanDirs && now - g_lockScanTick < kLockRescanMs) return;
    g_lockScanDirs = dirs;
    g_lockScanTick = now;

    g_liveLocks.clear();
    std::map<std::wstring, IdeLock> seen;
    for (const Profile& p : g_config.profiles) {
        if (p.type != ProfileType::Claude) continue;
        std::wstring ideDir = p.configDir + L"\\ide\\";
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((ideDir + L"*.lock").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            std::wstring path = ideDir + fd.cFileName;
            ULONGLONG written = FileTimeValue(fd.ftLastWriteTime);
            auto it = g_lockFiles.find(path);
            IdeLock lock = it != g_lockFiles.end() && it->second.written == written ? it->second
                                                                                    : ParseLockFile(path, written);
            seen[path] = lock;
            if (lock.pid == 0 || !IsLockOwnerAlive(lock.pid, written)) continue;
            g_liveLocks.push_back({ProfileId(p), written, lock.folders});
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    g_lockFiles.swap(seen);
}

} // namespace

std::wstring ProfileForVSCodeProfileName(const std::wstring& name) {
    const Profile* p = ProfileForVSCodeProfile(name);
    return p ? ProfileId(*p) : std::wstring();
}

std::wstring LastProfileForFolder(const std::wstring& folder) {
    if (folder.empty()) return L"";
    std::wstring id = ProfileForVSCodeProfileName(VSCodeProfileForFolder(TrimTrailingSeparators(folder)));
    return ProfileEnabled(id) ? id : std::wstring();
}

std::vector<std::wstring> ConfiguredProfileIds() {
    std::vector<std::wstring> out;
    for (const Profile& p : g_config.profiles) {
        if (!p.enabled) continue;
        out.push_back(ProfileId(p));
    }
    return out;
}

bool ProfileEnabled(const std::wstring& id) {
    const Profile* p = FindProfile(id);
    return !p || p->enabled;
}

const Profile* FindProfile(const std::wstring& id) {
    if (id.empty()) return nullptr;
    for (const Profile& p : g_config.profiles) if (SameProfile(ProfileId(p), id)) return &p;
    return nullptr;
}

bool SameProfile(const std::wstring& a, const std::wstring& b) { return SamePathText(a, b); }

std::wstring ProfileConfigDir(const std::wstring& id) {
    const Profile* p = FindProfile(id);
    return p ? p->configDir : L"";
}

std::wstring ProfileEmail(const std::wstring& id) {
    const Profile* profile = FindProfile(id);
    if (!profile) return L"";
    if (profile->type == ProfileType::Codex) {
        for (const auto& s : GetCodexUsageSnapshots()) if (SameProfile(s.profile, id)) return s.email;
        return L"";
    }
    // Per file, with the write time it was read at: .claude.json is large
    // and rewritten often, but its email only changes on a new sign-in.
    struct Cached {
        ULONGLONG written = 0;
        std::wstring email;
    };
    static std::map<std::wstring, Cached> cache;
    std::wstring path = GlobalStatePath(id);
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return L"";
    ULONGLONG written = FileTimeValue(data.ftLastWriteTime);
    Cached& c = cache[path];
    if (c.written == written) return c.email;
    c.written = written;
    c.email.clear();
    std::string content = ReadFileBytes(path);
    if (JsonScan::FindRootObjectOpenBrace(content) == std::string::npos) return L"";
    JsonScan::Span root = JsonScan::EnsureRootObject(content);
    JsonScan::KeyEntry account = JsonScan::FindKeyInObject(content, root.start, root.end, "oauthAccount");
    if (!account.found || account.valueStart >= content.size() || content[account.valueStart] != '{') return L"";
    JsonScan::KeyEntry email =
        JsonScan::FindKeyInObject(content, account.valueStart + 1, account.valueEnd - 1, "emailAddress");
    if (email.found) c.email = DecodeJsonString(content.substr(email.valueStart, email.valueEnd - email.valueStart));
    return c.email;
}

std::wstring ProfileName(const std::wstring& id) {
    const Profile* p = FindProfile(id);
    if (!p) return id.empty() ? L"None" : L"Unavailable profile";
    if (!p->name.empty()) return p->name;
    std::wstring email = ProfileEmail(id);
    if (!email.empty()) return email;
    return LeafName(p->configDir);
}

std::wstring ProfileMenuText(const std::wstring& id) {
    std::wstring out;
    for (wchar_t c : ProfileName(id)) {
        if (c == L'&') out += L'&';
        out += c;
    }
    return out;
}

bool ShowsProfileIcon(const std::wstring& id) {
    const Profile* p = FindProfile(id);
    return p && (!p->isDefault || !p->icon.empty());
}

void BlendProfileIcon(const std::wstring& id, UINT32* pixels, int surfaceWidth, int surfaceHeight, int left,
                            int top, const RECT& clip) {
    // Per profile, with the icon source and name it was rendered from, so a
    // changed _icon or _name takes effect on Reload Config.
    struct CachedIcon {
        std::wstring source, name;
        std::vector<UINT32> pixels;
    };
    static std::map<std::wstring, CachedIcon> cache;
    std::wstring source = ConfiguredIconSource(id), name = ProfileName(id);
    auto it = cache.find(id);
    if (it == cache.end() || it->second.source != source || it->second.name != name) {
        Log(L"claude_profile: icon for [%ls] from %ls", name.c_str(), DescribeProfileIconSource(source).c_str());
        it = cache.insert_or_assign(id, CachedIcon{source, name, RenderProfileIcon(name, source, kProfileIconSize)})
                 .first;
    }
    if (it->second.pixels.empty()) return;
    BlendPremultipliedIcon(it->second.pixels.data(), kProfileIconSize, pixels, surfaceWidth, surfaceHeight, left, top,
                           clip);
}

HBITMAP GetProfileMenuBitmap(const std::wstring& id) {
    if (!ShowsProfileIcon(id)) return nullptr;
    // Keyed like BlendProfileIcon's cache; a bitmap replaced by a
    // changed icon is kept rather than freed, since a menu may still be
    // showing it.
    static std::map<std::wstring, HBITMAP> cache;
    std::wstring source = ConfiguredIconSource(id), name = ProfileName(id);
    std::wstring key = id + L"|" + name + L"|" + source;
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;

    int size = GetSystemMetrics(SM_CXSMICON);
    std::vector<UINT32> icon = RenderProfileIcon(name, source, size);
    HBITMAP bmp = nullptr;
    if (!icon.empty()) {
        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = size;
        bmi.bmiHeader.biHeight = -size; // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        bmp = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bmp && bits) memcpy(bits, icon.data(), icon.size() * sizeof(UINT32));
    }
    cache[key] = bmp;
    return bmp;
}

std::wstring ProfileFromExternalEvidence(const std::wstring& lockProfile, const std::wstring& vscodeProfileName) {
    const Profile* associated = ProfileForVSCodeProfile(vscodeProfileName);
    // A live lock is Claude Code's own record of which account folder it is
    // running out of in that window, written by the extension from the
    // environment the extension host actually has. The folder's VS Code
    // profile only says which profile the folder was last opened with: that
    // decides the window's enabled extensions and its terminal environment,
    // but a window VS Code opened itself keeps the VS Code process's
    // CLAUDE_CONFIG_DIR, which can be another account than the profile's.
    // So where both speak, the lock is what the window is really on.
    //
    // Except when the folder is associated with a Codex account: the lock is
    // then written by a Claude extension that is not supposed to be live in
    // that window at all, under whichever account folder the environment
    // happened to name (see
    // bugs/2026-11-04-window-opened-by-vscode-runs-another-account.md), so
    // the association is the better evidence. Configuration holds no None
    // accounts, so an association is always Claude or Codex.
    if (!lockProfile.empty() && (!associated || associated->type == ProfileType::Claude)) return lockProfile;
    if (associated) return ProfileId(*associated);
    return L"";
}

std::wstring DefaultWindowProfile() {
    if (g_config.defaultProfile.empty()) return L"";
    std::wstring id, error;
    if (ResolveProfileSelector(g_config.defaultProfile, id, error) == kCliOk) return id;
    static std::wstring reported; // one line per selector, not per window per sync
    if (reported != g_config.defaultProfile) {
        reported = g_config.defaultProfile;
        LogWarn(L"config: default_profile=[%ls] names no account to fall back to -- %ls; windows nothing else "
                L"identifies stay on no account",
                g_config.defaultProfile.c_str(), error.c_str());
    }
    return L"";
}

void SyncDefaultProfileToVSCode() {
    const Profile* p = FindProfile(DefaultWindowProfile());
    std::wstring name = p ? p->vscodeProfile : L"";
    // A name VS Code doesn't have would make it create an empty profile the
    // first time a window needed one -- the same reason a launch drops it
    // (see ProfileWindowArguments).
    if (!name.empty() && !VSCodeProfileExists(name)) {
        static std::wstring reported;
        if (reported != name) {
            reported = name;
            LogWarn(L"claude_profile: default_profile names [%ls], whose profile_%d_vscode_profile [%ls] VS Code "
                    L"doesn't have -- leaving window.newWindowProfile alone",
                    ProfileName(ProfileId(*p)).c_str(), p->slot, name.c_str());
        }
        name.clear();
    }
    SyncNewWindowProfileSetting(name);
}

bool ProfileOfWindow(HWND target, const std::wstring& path, const std::wstring& folderName, std::wstring& profile) {
    std::wstring folder = TrimTrailingSeparators(path);
    if (ResolveLaunchedWindowProfile(target, path, folderName, profile)) {
        WarnIfVSCodeProfileDisagrees(folder, profile);
        return true;
    }
    // A window VS Code opened itself has no launch record here, so the two
    // kinds of evidence left are its folder's live Claude IDE lock and the
    // VS Code profile the folder is associated with (see
    // ProfileFromExternalEvidence).
    RescanLocksIfDue();
    profile.clear();
    // By path; without one, by folder name. Either way the newest lock wins.
    const LiveLock* best = nullptr;
    for (const LiveLock& lock : g_liveLocks) {
        for (const std::wstring& f : lock.folders) {
            bool match = !folder.empty() ? SamePathText(f, folder)
                                         : !folderName.empty() && _wcsicmp(LeafName(f).c_str(), folderName.c_str()) == 0;
            if (match && (!best || lock.written > best->written)) best = &lock;
        }
    }
    std::wstring chosen =
        ProfileFromExternalEvidence(best ? best->profile : L"", VSCodeProfileForFolder(folder));
    if (!chosen.empty()) {
        profile = chosen;
        WarnIfVSCodeProfileDisagrees(folder, profile);
        return true;
    }
    if (folder.empty() && folderName.empty()) {
        // A window with no folder open: its lock lists none, so nothing
        // says which of them it is -- unless every such window runs the
        // same profile. Where they disagree the window falls through to
        // the configured default below, same as one nothing speaks for.
        const std::wstring* bare = nullptr;
        bool agree = true;
        for (const LiveLock& lock : g_liveLocks) {
            if (!lock.folders.empty()) continue;
            if (bare && !SamePathText(*bare, lock.profile)) { agree = false; break; }
            bare = &lock.profile;
        }
        if (bare && agree) {
            profile = *bare;
            return true;
        }
    }
    // Nothing identifies the window. `default_profile` names the account to
    // read it as anyway, so every VS Code window matches a configured
    // account rather than showing none -- which is also what VS Code itself
    // does once `window.newWindowProfile` names the matching VS Code
    // profile: a folder it has no association for opens on that profile.
    // Evidence always wins over this, so a window that later proves to be
    // another account is corrected (and logged) then.
    std::wstring fallback = DefaultWindowProfile();
    if (fallback.empty()) return false;
    profile = fallback;
    return true;
}

const wchar_t* ProviderEnvVar(ProfileType type) {
    return type == ProfileType::Claude ? L"CLAUDE_CONFIG_DIR" : type == ProfileType::Codex ? L"CODEX_HOME" : L"";
}

std::wstring ProfileEnvironmentAssignment(const std::wstring& id) {
    const Profile* profile = FindProfile(id);
    if (!profile) return L"";
    const wchar_t* var = ProviderEnvVar(profile->type);
    if (!*var) return L"";
    return std::wstring(var) + L"=" + profile->configDir;
}

std::wstring ProfileEnvironment(const std::wstring& id) {
    const Profile* profile = FindProfile(id);
    std::vector<std::wstring> vars;
    if (wchar_t* block = GetEnvironmentStringsW()) {
        for (const wchar_t* p = block; *p; p += wcslen(p) + 1) {
            if (_wcsnicmp(p, L"CLAUDE_CONFIG_DIR=", 18) != 0 && _wcsnicmp(p, L"CODEX_HOME=", 11) != 0) vars.push_back(p);
        }
        FreeEnvironmentStringsW(block);
    }
    // Explicit empty values also override VS Code's initial process env.
    vars.push_back(std::wstring(ProviderEnvVar(ProfileType::Claude)) + L"=" +
                   (profile && profile->type == ProfileType::Claude ? profile->configDir : L""));
    vars.push_back(std::wstring(ProviderEnvVar(ProfileType::Codex)) + L"=" +
                   (profile && profile->type == ProfileType::Codex ? profile->configDir : L""));
    std::sort(vars.begin(), vars.end(), [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    std::wstring out;
    for (const auto& v : vars) out += v + L'\0';
    out += L'\0';
    return out;
}

std::wstring ProfileWindowArguments(const std::wstring& id) {
    const Profile* p = FindProfile(id);
    if (!p || p->vscodeProfile.empty()) return L"";
    if (!VSCodeProfileExists(p->vscodeProfile)) {
        static std::map<std::wstring, bool> warned; // one line per name, not per launch
        if (!warned[p->vscodeProfile]) {
            warned[p->vscodeProfile] = true;
            LogWarn(L"claude_profile: VS Code has no profile called [%ls] (profile_%d_vscode_profile) -- opening "
                    L"with it would create an empty one, so windows for [%ls] are opened without it",
                    p->vscodeProfile.c_str(), p->slot, ProfileName(id).c_str());
        }
        return L"";
    }
    return L" --profile \"" + p->vscodeProfile + L"\"";
}

void CheckClaudeProfileFolders() {
    const Profile* p = nullptr;
    for (const auto& candidate : g_config.profiles)
        if (candidate.type == ProfileType::Claude && candidate.isDefault) p = &candidate;
    std::wstring home = EnvVar(L"USERPROFILE");
    if (!p || !SamePathText(p->configDir, home + L"\\.claude")) return;
    std::wstring inside = p->configDir + L"\\.claude.json", outside = home + L"\\.claude.json";
    if (GetFileAttributesW(inside.c_str()) != INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(outside.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return;
    }
    LogWarn(L"claude_profile: the default Claude profile's state is in %ls, but windows are opened with "
            L"CLAUDE_CONFIG_DIR=%ls, where Claude Code looks for %ls -- copy the file there (and set "
            L"CLAUDE_CONFIG_DIR for your user account too, so Claude Code run from a terminal agrees), or Claude "
            L"Code in those windows starts the profile over",
            outside.c_str(), p->configDir.c_str(), inside.c_str());
}
