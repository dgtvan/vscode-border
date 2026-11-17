#include "back_seat.h"

#include "claude_hook_install.h"
#include "config.h"
#include "file_util.h"
#include "json_scan.h"
#include "logger.h"
#include "text_util.h"

#include <windows.h>

#include <algorithm>

namespace {

// The bridge is deployed next to the exe by build.ps1, so every path below is
// exe-relative -- the same arrangement as config.ini and claude_status_hook.ps1.
// It also puts config.json (which holds the bot token) inside bin\, which the
// repo ignores wholesale.
std::wstring RootDir() {
    return GetExeDir() + L"\\back-seat";
}
std::wstring BridgeEntry() {
    return RootDir() + L"\\bridge\\src\\index.js";
}
std::wstring ConfigPath() {
    return RootDir() + L"\\config.json";
}
std::wstring HeartbeatPath() {
    return RootDir() + L"\\state\\bridge.json";
}
std::wstring LogPath() {
    return RootDir() + L"\\state\\bridge.log";
}

// What back-seat needs installed in every Claude profile.
//
// Unlike the status indicator's hooks, these have timeouts that matter.
// PermissionRequest blocks while a prompt waits for an answer from Telegram, so
// its 600s has to stay above the bridge's own permissionTimeoutMs (540s by
// default) -- otherwise Claude Code kills the hook before the bridge's fallback
// can hand the prompt back to the editor. The rest only need long enough to
// reach a process on localhost.
ClaudeHookSpec HookSpec() {
    ClaudeHookSpec spec;
    spec.logTag = "back_seat";
    spec.scriptPath = RootDir() + L"\\hooks\\back-seat-hook.ps1";
    spec.manifestPath = GetExeDir() + L"\\back_seat_hooks_installed.ini";
    spec.events = {
        {L"SessionStart", 15},    {L"SessionEnd", 15},        {L"Notification", 15},
        {L"UserPromptSubmit", 15}, {L"Stop", 30},             {L"PermissionRequest", 600},
    };
    return spec;
}

// Minimum gap between launch attempts. A bridge that exits immediately (bad
// config, a port held by something else) must not be respawned in a tight loop.
const DWORD kRelaunchBackoffMs = 15000;

// How stale the heartbeat may be before the bridge counts as not really there.
// It rewrites the file every 10s.
const DWORD kHeartbeatMaxAgeMs = 60000;

// How often the deployed bridge sources are checked for a newer build. Cheap
// either way, but there is no reason to stat a handful of files every rescan.
const DWORD kSourceCheckIntervalMs = 10000;

struct Supervisor {
    bool enabled = false;
    HANDLE job = nullptr;
    HANDLE process = nullptr;
    DWORD pid = 0;
    ULONGLONG lastLaunchMs = 0;
    int launches = 0;
    std::wstring lastError;
    ULONGLONG sourceStamp = 0;      // newest write time among the bridge's sources at launch
    ULONGLONG lastSourceCheckMs = 0;
};

Supervisor g_sup;

bool FileExists(const std::wstring& path) {
    DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

// node.exe, from PATH. Resolved per launch rather than cached: a Node installed
// or upgraded while the app runs should just start working.
std::wstring FindNode() {
    wchar_t found[MAX_PATH] = {};
    if (SearchPathW(nullptr, L"node.exe", nullptr, MAX_PATH, found, nullptr) > 0) return found;
    return L"";
}

bool IsProcessAlive(HANDLE process) {
    if (!process) return false;
    return WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
}

void CloseChild() {
    if (g_sup.process) {
        CloseHandle(g_sup.process);
        g_sup.process = nullptr;
    }
    g_sup.pid = 0;
}

// A job object with kill-on-close, so the bridge cannot outlive the app even if
// the app is terminated rather than exiting cleanly. Without it, an orphaned
// bridge would keep polling Telegram and hold the port against the next one.
bool EnsureJob() {
    if (g_sup.job) return true;
    g_sup.job = CreateJobObjectW(nullptr, nullptr);
    if (!g_sup.job) {
        LogWarn(L"back_seat: CreateJobObject failed (%lu)", GetLastError());
        return false;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info = {};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(g_sup.job, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
        LogWarn(L"back_seat: SetInformationJobObject failed (%lu)", GetLastError());
        CloseHandle(g_sup.job);
        g_sup.job = nullptr;
        return false;
    }
    return true;
}

// Newest write time among the bridge's own sources.
//
// Node reads a module once and caches it, so a bridge left running after a
// build keeps executing the code it started with -- which looks exactly like a
// fix that didn't work. Comparing this against the stamp taken at launch lets
// the supervisor restart the bridge when build.ps1 has redeployed it.
ULONGLONG NewestBridgeSourceStamp() {
    ULONGLONG newest = 0;
    const std::wstring dirs[] = {RootDir() + L"\\bridge\\src", RootDir() + L"\\bridge"};
    for (const std::wstring& dir : dirs) {
        WIN32_FIND_DATAW fd = {};
        HANDLE h = FindFirstFileW((dir + L"\\*.js").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            ULARGE_INTEGER t;
            t.LowPart = fd.ftLastWriteTime.dwLowDateTime;
            t.HighPart = fd.ftLastWriteTime.dwHighDateTime;
            if (t.QuadPart > newest) newest = t.QuadPart;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return newest;
}

void StopBridge() {
    if (g_sup.process) {
        Log(L"back_seat: stopping bridge (pid %lu)", g_sup.pid);
        TerminateProcess(g_sup.process, 0);
        WaitForSingleObject(g_sup.process, 2000);
        CloseChild();
    }
    if (g_sup.job) {
        CloseHandle(g_sup.job); // kills anything left in it
        g_sup.job = nullptr;
    }
}

// Launches the bridge, with stdout and stderr appended to its own log so a
// crash leaves a trace rather than vanishing.
bool StartBridge() {
    g_sup.lastLaunchMs = GetTickCount64();
    g_sup.launches++;

    if (!FileExists(BridgeEntry())) {
        g_sup.lastError = L"bridge not found at " + BridgeEntry() + L" -- run build.ps1";
        LogWarn(L"back_seat: %ls", g_sup.lastError.c_str());
        return false;
    }
    if (!FileExists(ConfigPath())) {
        g_sup.lastError = L"no config.json in " + RootDir() + L" -- see back-seat\\README.md";
        LogWarn(L"back_seat: %ls", g_sup.lastError.c_str());
        return false;
    }
    std::wstring node = FindNode();
    if (node.empty()) {
        g_sup.lastError = L"node.exe not found on PATH -- the bridge needs Node 20 or newer";
        LogWarn(L"back_seat: %ls", g_sup.lastError.c_str());
        return false;
    }
    if (!EnsureJob()) {
        g_sup.lastError = L"could not create the job object that keeps the bridge tied to this app";
        return false;
    }

    CreateDirectoryW((RootDir() + L"\\state").c_str(), nullptr);

    SECURITY_ATTRIBUTES sa = {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE logFile = CreateFileW(LogPath().c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                 OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (logFile == INVALID_HANDLE_VALUE) logFile = nullptr;

    std::wstring cmd = L"\"" + node + L"\" \"" + BridgeEntry() + L"\"";
    std::vector<wchar_t> mutableCmd(cmd.begin(), cmd.end());
    mutableCmd.push_back(L'\0');

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    if (logFile) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = logFile;
        si.hStdError = logFile;
        si.hStdInput = nullptr;
    }
    PROCESS_INFORMATION pi = {};
    // CREATE_SUSPENDED so it joins the job before it can spawn anything of its
    // own; CREATE_NO_WINDOW so a long-running Node process never flashes or
    // leaves a console on screen.
    BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, logFile != nullptr,
                             CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, RootDir().c_str(), &si, &pi);
    if (logFile) CloseHandle(logFile);
    if (!ok) {
        g_sup.lastError = L"could not start node (error " + std::to_wstring(GetLastError()) + L")";
        LogWarn(L"back_seat: %ls", g_sup.lastError.c_str());
        return false;
    }

    if (!AssignProcessToJobObject(g_sup.job, pi.hProcess)) {
        LogWarn(L"back_seat: AssignProcessToJobObject failed (%lu) -- the bridge may outlive the app",
                GetLastError());
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    g_sup.process = pi.hProcess;
    g_sup.pid = pi.dwProcessId;
    g_sup.lastError.clear();
    g_sup.sourceStamp = NewestBridgeSourceStamp();
    g_sup.lastSourceCheckMs = GetTickCount64();
    Log(L"back_seat: started bridge (pid %lu) from %ls", g_sup.pid, BridgeEntry().c_str());
    return true;
}

// The heartbeat the bridge rewrites every 10s. Read rather than asked over
// HTTP: a status read happens on every hub sync and must not block on a socket.
struct Heartbeat {
    bool found = false;
    ULONGLONG ageMs = 0;
    bool telegramPolled = false;
    bool telegramOk = false;
    std::wstring telegramError;
    int sessions = 0;
};

Heartbeat ReadHeartbeat() {
    Heartbeat hb;
    std::string content = ReadFileBytes(HeartbeatPath());
    if (content.empty()) return hb;

    JsonScan::Span root = JsonScan::EnsureRootObject(content);
    auto number = [&](const char* key, long long fallback) -> long long {
        JsonScan::KeyEntry e = JsonScan::FindKeyInObject(content, root.start, root.end, key);
        if (!e.found) return fallback;
        std::string raw = content.substr(e.valueStart, e.valueEnd - e.valueStart);
        try {
            return std::stoll(raw);
        } catch (...) {
            return fallback;
        }
    };
    auto boolean = [&](const char* key) {
        JsonScan::KeyEntry e = JsonScan::FindKeyInObject(content, root.start, root.end, key);
        if (!e.found) return false;
        return content.compare(e.valueStart, 4, "true") == 0;
    };
    auto text = [&](const char* key) {
        JsonScan::KeyEntry e = JsonScan::FindKeyInObject(content, root.start, root.end, key);
        if (!e.found || e.valueStart >= content.size() || content[e.valueStart] != '"') return std::wstring();
        std::string raw = content.substr(e.valueStart + 1, (e.valueEnd - 1) - (e.valueStart + 1));
        return Utf8ToWide(raw);
    };

    long long at = number("at", 0);
    if (at <= 0) return hb;
    hb.found = true;
    // Both sides use the same clock, so comparing to now is enough.
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER now100ns;
    now100ns.LowPart = ft.dwLowDateTime;
    now100ns.HighPart = ft.dwHighDateTime;
    const ULONGLONG kUnixEpochIn100ns = 116444736000000000ULL;
    ULONGLONG nowMs = (now100ns.QuadPart - kUnixEpochIn100ns) / 10000ULL;
    hb.ageMs = nowMs > (ULONGLONG)at ? nowMs - (ULONGLONG)at : 0;
    hb.telegramPolled = boolean("telegramPolled");
    hb.telegramOk = boolean("telegramOk");
    hb.telegramError = text("telegramError");
    hb.sessions = (int)number("sessions", 0);
    return hb;
}

} // namespace

void SyncBackSeat(bool enabled) {
    g_sup.enabled = enabled;
    SyncClaudeHooks(HookSpec(), enabled);

    if (!enabled) {
        StopBridge();
        g_sup.launches = 0;
        g_sup.lastError.clear();
        return;
    }
    if (!IsProcessAlive(g_sup.process)) {
        CloseChild();
        StartBridge();
    }
}

void TickBackSeat() {
    if (!g_sup.enabled) return;

    if (IsProcessAlive(g_sup.process)) {
        // A build that redeployed the bridge leaves the running one on the old
        // code, since Node caches what it loaded. Restart it rather than let it
        // keep serving a version that no longer exists on disk.
        ULONGLONG nowMs = GetTickCount64();
        if (nowMs - g_sup.lastSourceCheckMs < kSourceCheckIntervalMs) return;
        g_sup.lastSourceCheckMs = nowMs;
        ULONGLONG stamp = NewestBridgeSourceStamp();
        if (stamp == 0 || stamp == g_sup.sourceStamp) return;
        Log(L"back_seat: the bridge's sources changed on disk -- restarting it onto the new build");
        StopBridge();
        StartBridge();
        return;
    }

    if (g_sup.process) {
        DWORD code = 0;
        GetExitCodeProcess(g_sup.process, &code);
        // Exit code 0 is the bridge standing down because another one already
        // holds the port, which is not a failure and not worth relaunching
        // loudly over.
        Log(L"back_seat: bridge (pid %lu) exited with code %lu", g_sup.pid, code);
        CloseChild();
    }
    if (GetTickCount64() - g_sup.lastLaunchMs < kRelaunchBackoffMs) return;
    StartBridge();
}

void ShutdownBackSeat() {
    StopBridge();
}

BackSeatStatus GetBackSeatStatus() {
    // The hub asks on every sync, which is often, and every answer costs a
    // small file read. The heartbeat only changes every 10s, so a one-second
    // cache keeps this free without the indicator ever looking stale.
    static ULONGLONG cachedAtMs = 0;
    static BackSeatStatus cached;
    ULONGLONG nowMs = GetTickCount64();
    if (cachedAtMs != 0 && nowMs - cachedAtMs < 1000) return cached;

    auto compute = []() -> BackSeatStatus {
    BackSeatStatus status;
    if (!g_sup.enabled) {
        status.state = BackSeatState::Disabled;
        return status;
    }
    if (!IsProcessAlive(g_sup.process)) {
        status.state = BackSeatState::Down;
        status.detail = g_sup.lastError.empty() ? L"the bridge is not running" : g_sup.lastError;
        return status;
    }

    Heartbeat hb = ReadHeartbeat();
    if (!hb.found || hb.ageMs > kHeartbeatMaxAgeMs) {
        // Running but not reporting: either still starting up, or wedged.
        status.state = BackSeatState::Starting;
        status.detail = hb.found ? L"the bridge has stopped reporting" : L"the bridge is starting";
        return status;
    }
    status.sessions = hb.sessions;
    if (!hb.telegramPolled) {
        // The first long-poll can take as long as the bridge's pollTimeoutSeconds,
        // and "no word about Telegram yet" is still starting up, not cut off.
        status.state = BackSeatState::Starting;
        status.detail = L"waiting for the first Telegram poll";
        return status;
    }
    if (!hb.telegramOk) {
        status.state = BackSeatState::Degraded;
        status.detail = hb.telegramError.empty() ? L"not reaching Telegram" : L"Telegram: " + hb.telegramError;
        return status;
    }
    status.state = BackSeatState::Running;
    status.detail = L"driving " + std::to_wstring(hb.sessions) + L" session(s) from Telegram";
    return status;
    };

    cached = compute();
    cachedAtMs = nowMs;
    return cached;
}
