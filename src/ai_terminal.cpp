#include "ai_terminal.h"

#include "logger.h"

#include <tlhelp32.h>

#include <unordered_map>
#include <vector>

namespace {

// How long a launch stays open to being matched. Generous on purpose: the
// first Windows Terminal of a session can take a few seconds to appear, and
// a launch that is never matched costs nothing but this record. Short enough
// that a launch which produced no window of its own (it opened as a tab in
// an existing Windows Terminal, say) can't adopt some unrelated terminal the
// user opens minutes later.
const ULONGLONG kMatchWindowMs = 60000;

// How far up the process tree a window's process may sit from the process
// this app started. Console host: window -> conhost, whose parent is the
// shell this app created (1 level). Windows Terminal started by our own
// `wt.exe`: the window belongs to WindowsTerminal.exe, a child or
// grandchild of that stub. A few levels of slack rather than an exact
// depth, since which process hosts the window is the terminal's business.
const int kMaxAncestorDepth = 4;

// How long a window claimed while still hidden (see ClaimAiTerminalWindow)
// is held for. Longer than kMatchWindowMs: the claim has already proven
// which launch the window belongs to, and all that is left is for the
// window to be shown.
const ULONGLONG kClaimWindowMs = 300000;

struct PendingLaunch {
    AiTerminalSession session;
    DWORD launchPid = 0;
    ULONGLONG tick = 0;
};

std::vector<PendingLaunch>& Pending() {
    static std::vector<PendingLaunch> pending;
    return pending;
}

struct ClaimedWindow {
    AiTerminalSession session;
    ULONGLONG tick = 0;
};

// Windows matched to their launch before they were trackable, waiting to
// be shown -- see ClaimAiTerminalWindow.
std::unordered_map<HWND, ClaimedWindow>& Claimed() {
    static std::unordered_map<HWND, ClaimedWindow> claimed;
    return claimed;
}

void DropExpiredClaims() {
    std::unordered_map<HWND, ClaimedWindow>& claimed = Claimed();
    ULONGLONG now = GetTickCount64();
    for (auto it = claimed.begin(); it != claimed.end();) {
        bool gone = !IsWindow(it->first);
        if (!gone && now - it->second.tick < kClaimWindowMs) {
            ++it;
            continue;
        }
        Log(L"ai terminal: giving up on claimed hwnd=%p for the launch in [%ls] -- %ls", it->first,
            it->second.session.folder.c_str(),
            gone ? L"the window is gone, so the launch goes back to waiting for one"
                 : L"it never became trackable");
        // A claimed window that disappears without ever being shown was the
        // wrong window (a terminal's hidden helper, say). Put its launch
        // back in the queue rather than losing it: the real window may
        // still be on its way.
        if (gone) {
            PendingLaunch p;
            p.session = it->second.session;
            p.tick = GetTickCount64();
            Pending().push_back(p);
        }
        it = claimed.erase(it);
    }
}

// Whether `hwnd` is one of the window classes a terminal uses. Deliberately
// duplicated from window_discovery's candidate check rather than shared
// with it: this one asks about a window that is still hidden, which that
// check rejects by design.
bool IsTerminalClass(HWND hwnd) {
    wchar_t cls[256] = {};
    GetClassNameW(hwnd, cls, 256);
    return wcscmp(cls, L"CASCADIA_HOSTING_WINDOW_CLASS") == 0 || wcscmp(cls, L"ConsoleWindowClass") == 0;
}

void DropExpired() {
    std::vector<PendingLaunch>& pending = Pending();
    ULONGLONG now = GetTickCount64();
    for (size_t i = pending.size(); i > 0; i--) {
        PendingLaunch& p = pending[i - 1];
        if (now - p.tick < kMatchWindowMs) continue;
        Log(L"ai terminal: no window appeared for the launch titled [%ls] in [%ls] within %llu ms -- it probably "
            L"opened as a tab in a terminal that was already open, so it gets no border or hub item",
            p.session.title.c_str(), p.session.folder.c_str(), (unsigned long long)kMatchWindowMs);
        pending.erase(pending.begin() + (ptrdiff_t)(i - 1));
    }
}

// `pid`'s parent, or 0 when it can't be determined. Each call takes its own
// snapshot: this runs once per candidate terminal window, which is rare
// (only while a launch is pending), and a cached map would go stale against
// the very processes it is asked about.
DWORD ParentPid(DWORD pid) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W entry = {};
    entry.dwSize = sizeof(entry);
    DWORD parent = 0;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ProcessID == pid) {
                parent = entry.th32ParentProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return parent;
}

// Whether `pid` is `ancestor` or descends from it within
// kMaxAncestorDepth. Parent pids can be stale (Windows reuses pids once the
// parent has exited), which is why this is only ever a second opinion after
// the title match below.
bool DescendsFrom(DWORD pid, DWORD ancestor) {
    if (pid == 0 || ancestor == 0) return false;
    for (int depth = 0; depth <= kMaxAncestorDepth && pid != 0; depth++) {
        if (pid == ancestor) return true;
        pid = ParentPid(pid);
    }
    return false;
}

} // namespace

void NoteAiTerminalLaunch(const std::wstring& profile, const std::wstring& folder, const std::wstring& title,
                          DWORD launchPid) {
    DropExpired();
    PendingLaunch p;
    p.session.profile = profile;
    p.session.folder = folder;
    p.session.title = title;
    p.launchPid = launchPid;
    p.tick = GetTickCount64();
    Pending().push_back(p);
    LogDiag(L"ai terminal: waiting for the window of the launch titled [%ls] in [%ls] (pid=%lu)", title.c_str(),
            folder.c_str(), launchPid);
}

namespace {

// The match itself, shared by both entry points below: `hwnd` against every
// launch still waiting, consuming the one it belongs to.
bool TakePendingFor(HWND hwnd, AiTerminalSession& out) {
    std::vector<PendingLaunch>& pending = Pending();
    if (pending.empty()) return false;

    wchar_t title[512] = {};
    GetWindowTextW(hwnd, title, 512);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);

    for (size_t i = 0; i < pending.size(); i++) {
        const PendingLaunch& p = pending[i];
        // The title first: the launch sets it (`wt --title`, which also
        // stops the CLI changing it, or cmd's own `title` command), so it
        // identifies the window exactly. The process tree is the fallback
        // for the window appearing before the title has been applied, which
        // under the console host is a real race -- the CLI running there
        // overwrites the title with whatever it is doing.
        bool byTitle = p.session.title == title;
        bool byProcess = !byTitle && DescendsFrom(pid, p.launchPid);
        if (!byTitle && !byProcess) continue;
        Log(L"ai terminal: hwnd=%p (pid=%lu, title=[%ls]) is the launch in [%ls] as profile [%ls], matched by %ls",
            hwnd, pid, title, p.session.folder.c_str(), p.session.profile.c_str(), byTitle ? L"title" : L"process");
        out = p.session;
        pending.erase(pending.begin() + (ptrdiff_t)i);
        return true;
    }
    return false;
}

} // namespace

bool AiTerminalLaunchPending() {
    return !Pending().empty();
}

void ClaimAiTerminalWindow(HWND hwnd) {
    if (Pending().empty() || !hwnd) return;
    if (Claimed().count(hwnd) || !IsTerminalClass(hwnd)) return;
    AiTerminalSession session;
    if (!TakePendingFor(hwnd, session)) return;
    ClaimedWindow claim;
    claim.session = session;
    claim.tick = GetTickCount64();
    Claimed()[hwnd] = claim;
    Log(L"ai terminal: claimed hwnd=%p for the launch in [%ls] before it was trackable -- it will get its border "
        L"and hub item once it is shown",
        hwnd, session.folder.c_str());
}

bool MatchAiTerminalWindow(HWND hwnd, AiTerminalSession& out) {
    DropExpired();
    DropExpiredClaims();
    auto claimed = Claimed().find(hwnd);
    if (claimed != Claimed().end()) {
        out = claimed->second.session;
        Claimed().erase(claimed);
        Log(L"ai terminal: hwnd=%p is the launch in [%ls] as profile [%ls], claimed earlier while it was hidden",
            hwnd, out.folder.c_str(), out.profile.c_str());
        return true;
    }
    return TakePendingFor(hwnd, out);
}
