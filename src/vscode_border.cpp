// vscode-border: draws a colored border overlay around each VS Code window.
//
// Each tracked VS Code top-level window gets its own lightweight,
// click-through, layered popup window painted as a hollow rectangle frame
// just outside the target window's bounds. The overlay follows its target's
// position/size/z-order/visibility via SetWinEventHook (mainly
// EVENT_OBJECT_LOCATIONCHANGE) -- no polling loop needed for normal
// tracking; a slow timer only exists as a safety net for missed events.
//
// Thickness / opacity / colors are read from config.ini in the data folder
// the app was started with (--data-dir; see the App deployment standard,
// section 4.1, and README.md's "Deployment").
// A tray icon is the only UI: right-click -> Close All Windows / Hide
// Borders and Hub / Reload Config / Exit.
//
// Implementation is split across:
//   file_util.*         - shared exe-relative path / file-read / file-write helpers
//   text_util.*         - shared UTF-8-safe line-escaping helpers for small *.ini state files
//   logger.*            - file logging
//   config.*            - config.ini loading
//   window_title.*      - VS Code window title -> folder/repo label parsing
//   window_discovery.*  - finding/filtering VS Code top-level windows
//   worktree_resolver.* - main-repo name lookup for git worktree checkouts
//   vscode_settings.*   - syncs VS Code's window.title setting
//   layered_rendering.* - shared per-pixel text-blend helpers for layered windows
//   overlay.*           - layered overlay window creation/painting
//   monitor_scenario.*  - identifies the active-monitor set, persists/recalls HUD placement per one
//   label_alias.*       - persists/recalls user-set label aliases (HUD right-click > Set Alias)
//   project_list_hud.*  - the draggable/resizable project-list HUD window
//   tray_icon.*         - tray icon warning-badge compositing
//   focus_trace.*       - traces every focus-moving call + detects activation storms
//   diagnostic_snapshot.* - tray > Capture Diagnostic Snapshot: screenshot + full geometry/DPI report
//   ai_provider.*        - abstract interface an AI coding assistant integration implements
//   claude_provider.*   - Claude Code's AiProvider implementation (hooks + status file reading)
//   tracking.*          - tracked-window bookkeeping, WinEvent hooks, sync
//   vscode_cli.*        - VS Code CLI shim lookup, opening/closing VS Code windows
//   favourites.*        - persisted favourite projects, open-all
//   claude_profile.*    - assistant profiles (Claude Code config folders): which a window runs, opening as one
//   claude_usage.*      - Claude session/weekly usage per assistant profile, for the hub's usage rings
//   codex_usage.*       - Codex account usage rings, queried through a short-lived app-server
//   vscode_installs.*   - VS Code's install, as last seen, for opening windows once none is open
//   cli_protocol.*      - the wire format shared with the console client (vscb.exe)
//   cli_profiles.*      - naming an assistant account from a command line; the accounts as JSON
//   cli_server.*        - the named-pipe server other programs drive this app through

#include <windows.h>
#include <shellapi.h>
#include <userenv.h>
#include <string>
#include <vector>
#include "resource.h"

#include "file_util.h"

#include "ai_provider.h"
#include "assistant_profile.h"
#include "claude_provider.h"
#include "claude_usage.h"
#include "cli_server.h"
#include "codex_usage.h"
#include "config.h"
#include "diagnostic_snapshot.h"
#include "focus_trace.h"
#include "label_alias.h"
#include "logger.h"
#include "note_template_editor.h"
#include "overlay.h"
#include "tracking.h"
#include "tray_icon.h"
#include "worktree_resolver.h"
#include "vscode_settings.h"
#include "vscode_cli.h"

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "userenv.lib")

static HINSTANCE g_hInstance = nullptr;

// ---------------------------------------------------------------------------
// Tray icon / app lifecycle
// ---------------------------------------------------------------------------

static const UINT WM_APP_TRAYICON = WM_APP + 1;
static const UINT WM_APP_CLAUDE_USAGE = WM_APP + 2; // a usage worker has a new result (see claude_usage.h)
static const UINT WM_APP_CODEX_USAGE = WM_APP + 3;
// One post per CLI request, from the pipe server's worker thread -- the
// request itself runs here, on the UI thread, because everything it calls
// into is single-threaded (see cli_server.h).
static const UINT WM_APP_CLI_REQUEST = WM_APP + 4;
// Posted by the close-request thread when an install signals the Exit event
// (standard section 4.4); answered on the UI thread, which is the only one
// that knows whether the app is busy.
static const UINT WM_APP_EXIT_REQUEST = WM_APP + 5;
static const UINT ID_TRAY_RELOAD = 1;
static const UINT ID_TRAY_OPEN_CONFIG = 2;
static const UINT ID_TRAY_OPEN_LOG_FOLDER = 3;
static const UINT ID_TRAY_EXIT = 4;
static const UINT ID_TRAY_TOGGLE_HIDDEN = 5;
static const UINT ID_TRAY_CLOSE_ALL = 6;
static const UINT ID_TRAY_CAPTURE_SNAPSHOT = 7;
static const UINT ID_TRAY_RESTART_ALL = 8;
static const UINT ID_TRAY_NOTE_TEMPLATES = 9;
static const UINT_PTR TIMER_RESCAN = 1;
// TIMER id 2 is kForegroundPollTimerId (tracking.cpp), started/stopped there.
static const UINT_PTR TIMER_CAPTURE_SNAPSHOT = 3;
// Long enough for the tray menu's fade-out to finish, so the menu itself
// isn't baked into the snapshot's screenshot over whatever it was covering.
static const UINT kSnapshotDelayMs = 400;
static const int kTrayIconSize = 32; // upscaled from 16 so the warning badge/asterisk stays legible

static NOTIFYICONDATAW g_nid = {};
static HICON g_hIconNormal = nullptr;
static HICON g_hIconWarning = nullptr; // lazily built the first time it's needed; cached after that
static bool g_trayShowingWarning = false;
// Folder of the last diagnostic snapshot while its "saved" balloon is up --
// clicking that balloon opens it. Cleared when the balloon goes away, so a
// click on any other balloon (e.g. the startup one) doesn't.
static std::wstring g_snapshotBalloonDir;
// Global (idProcess=0) hooks: only for the low-frequency events needed to
// *discover* brand-new VS Code windows we don't know the PID of yet, plus
// FOREGROUND (fires once per focus switch, desktop-wide either way, so a
// global hook costs nothing extra). LOCATIONCHANGE/DESTROY for
// already-tracked windows use per-process hooks instead (see tracking.cpp)
// since those events are far higher-frequency.
static HWINEVENTHOOK g_hookCreate = nullptr;
static HWINEVENTHOOK g_hookShow = nullptr;
static HWINEVENTHOOK g_hookNameChange = nullptr;
static HWINEVENTHOOK g_hookForeground = nullptr;

static HICON GetOrCreateWarningIcon() {
    if (!g_hIconWarning && g_hIconNormal) g_hIconWarning = CreateWarningBadgedIcon(g_hIconNormal, kTrayIconSize);
    return g_hIconWarning;
}

// Swaps the tray icon to/from the warning-badged variant when HasWarnings()
// changes, and updates the tooltip to match. The badge is the only
// indicator of unexpected-condition warnings (see logger.h's LogWarn) for
// the current run -- since the log starts fresh on every launch, so does
// HasWarnings(), so restarting the app is what clears the badge.
static void UpdateTrayIconWarningState() {
    bool warn = HasWarnings();
    if (warn == g_trayShowingWarning) return;

    HICON icon = warn ? GetOrCreateWarningIcon() : g_hIconNormal;
    if (!icon) return; // badge generation failed -- keep showing whatever's already set

    g_nid.hIcon = icon;
    wcscpy_s(g_nid.szTip, warn ? L"VS Code Window Borders -- warnings logged (tray menu > Open Log Folder)"
                                : L"VS Code Window Borders");
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    g_trayShowingWarning = warn;
}

static void AddTrayIcon(HWND hwnd) {
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_INFO;
    g_nid.uCallbackMessage = WM_APP_TRAYICON;

    g_hIconNormal = (HICON)LoadImageW(g_hInstance, MAKEINTRESOURCEW(IDI_TRAYICON), IMAGE_ICON, kTrayIconSize,
                                       kTrayIconSize, LR_DEFAULTCOLOR);
    if (!g_hIconNormal) g_hIconNormal = LoadIconW(nullptr, IDI_APPLICATION);
    g_nid.hIcon = g_hIconNormal;

    wcscpy_s(g_nid.szTip, L"VS Code Window Borders");
    g_nid.dwInfoFlags = NIIF_INFO;
    wcscpy_s(g_nid.szInfoTitle, L"VS Code Window Borders is running");
    wcscpy_s(g_nid.szInfo, L"Right-click this icon for options (Hide Borders and Hub / Reload Config / Exit).");

    BOOL ok = Shell_NotifyIconW(NIM_ADD, &g_nid);
    Log(L"Shell_NotifyIconW(NIM_ADD) -> %d (lastError=%lu)", ok, ok ? 0 : GetLastError());
}

static void RemoveTrayIcon() {
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
}

static void ShowTrayMenu(HWND hwnd) {
    POINT pt;
    GetCursorPos(&pt);
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | (TrackedWindowCount() == 0 ? MF_GRAYED : 0), ID_TRAY_CLOSE_ALL,
                L"Close All Windows");
    AppendMenuW(menu, MF_STRING | (TrackedWindowCount() == 0 ? MF_GRAYED : 0), ID_TRAY_RESTART_ALL,
                L"Restart All Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (AreOverlaysHidden() ? MF_CHECKED : MF_UNCHECKED), ID_TRAY_TOGGLE_HIDDEN,
                L"Hide Borders and Hub");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_TRAY_RELOAD, L"Reload Config");
    AppendMenuW(menu, MF_STRING, ID_TRAY_OPEN_CONFIG, L"Open Config");
    AppendMenuW(menu, MF_STRING, ID_TRAY_OPEN_LOG_FOLDER, L"Open Log Folder");
    // Temporarily hidden: the note feature is parked, so the template editor
    // isn't offered. The ID_TRAY_NOTE_TEMPLATES handler stays in place.
    // AppendMenuW(menu, MF_STRING, ID_TRAY_NOTE_TEMPLATES, L"Note Templates...");
    AppendMenuW(menu, MF_STRING, ID_TRAY_CAPTURE_SNAPSHOT, L"Capture Diagnostic Snapshot");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"Exit");
    RequestForeground(hwnd, FocusTargetKind::OwnUi,
                      L"tray-menu"); // required so the menu dismisses correctly
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
}

// Tray > Restart All Windows: closes every VS Code window and, once VS Code
// has exited, opens each folder again as the assistant profile it ran (see
// vscode_cli.h's CloseAndReopenVSCodeWindows) -- after an OK/Cancel
// confirmation, which also names any window that won't come back.
static void RestartAllVSCodeWindows(HWND owner) {
    std::vector<ReopenWindow> windows = GetReopenableWindows();
    if (windows.empty()) return;
    std::wstring prompt = L"Restart all " + std::to_wstring(windows.size()) +
                          L" VS Code window(s)?\n\nEach is closed and, once VS Code has exited, opened again with "
                          L"the same folder and assistant profile.";
    std::wstring lost;
    for (const ReopenWindow& w : windows) {
        if (!w.reopen) lost += L"\n    " + w.label;
    }
    if (!lost.empty()) prompt += L"\n\nThese won't be reopened (their folder or assistant profile isn't known):" + lost;
    int choice = MessageBoxW(owner, prompt.c_str(), L"VS Code Border",
                             MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_TOPMOST | MB_SETFOREGROUND);
    if (choice != IDOK) {
        Log(L"tray restart-all: cancelled");
        return;
    }
    CloseAndReopenVSCodeWindows(windows, true, L"tray-restart-all");
}

static void ReloadConfig() {
    g_config = LoadConfig(GetConfigPath());
    SyncWindowTitleSetting(g_config.showLabel);
    SyncDefaultProfileToVSCode();
    CheckClaudeProfileFolders();
    SyncAllAiProviders(g_config);
    SyncClaudeUsageMonitor(g_nid.hWnd, WM_APP_CLAUDE_USAGE);
    SyncCodexUsageMonitor(g_nid.hWnd, WM_APP_CODEX_USAGE);
    RefreshWorktreeCache();
    ReloadAliases();
    RefreshAllLabels();
    ForceRepaintAllTracked();
    KillTimer(g_nid.hWnd, TIMER_RESCAN);
    SetTimer(g_nid.hWnd, TIMER_RESCAN, g_config.rescanIntervalMs, nullptr);
    UpdateTrayIconWarningState();
}

static void OpenConfigInDefaultEditor() {
    std::wstring configPath = GetConfigPath();
    HINSTANCE result = ShellExecuteW(nullptr, L"open", configPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if ((INT_PTR)result <= 32) {
        Log(L"ShellExecuteW(open config) failed for %ls, code=%Id", configPath.c_str(), (INT_PTR)result);
    }
}

static void OpenLogFolderInExplorer() {
    std::wstring logPath = GetLogFilePath();
    // /select opens Explorer at the containing folder (same as
    // config.ini's) with vscode_border.log pre-highlighted, rather than
    // dropping the user into it with nothing pointed out.
    std::wstring params = L"/select,\"" + logPath + L"\"";
    HINSTANCE result = ShellExecuteW(nullptr, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
    if ((INT_PTR)result <= 32) {
        Log(L"ShellExecuteW(open log folder) failed for %ls, code=%Id", logPath.c_str(), (INT_PTR)result);
    }
}

static void OpenFolderInExplorer(const std::wstring& dir) {
    HINSTANCE result = ShellExecuteW(nullptr, L"open", L"explorer.exe", (L"\"" + dir + L"\"").c_str(), nullptr,
                                     SW_SHOWNORMAL);
    if ((INT_PTR)result <= 32) {
        Log(L"ShellExecuteW(open folder) failed for %ls, code=%Id", dir.c_str(), (INT_PTR)result);
    }
}

// See diagnostic_snapshot.h. Reports back with a balloon rather than by
// opening Explorer: the point is to grab the evidence and get back to
// work, not to be pulled into it -- the balloon is clickable for whoever
// does want to look right away.
static void CaptureSnapshotAndNotify() {
    std::wstring dir = CaptureDiagnosticSnapshot();
    UpdateTrayIconWarningState(); // a failed capture warns

    NOTIFYICONDATAW balloon = g_nid;
    balloon.uFlags = NIF_INFO;
    balloon.dwInfoFlags = dir.empty() ? NIIF_WARNING : NIIF_INFO;
    if (dir.empty()) {
        wcscpy_s(balloon.szInfoTitle, L"Diagnostic snapshot failed");
        wcscpy_s(balloon.szInfo, L"See the log (tray menu > Open Log Folder) for details.");
    } else {
        size_t slash = dir.find_last_of(L'\\');
        std::wstring name = slash == std::wstring::npos ? dir : dir.substr(slash + 1);
        wcscpy_s(balloon.szInfoTitle, L"Diagnostic snapshot saved");
        _snwprintf_s(balloon.szInfo, ARRAYSIZE(balloon.szInfo), _TRUNCATE,
                     L"logs\\snapshots\\%ls\nClick to open the folder.", name.c_str());
    }
    g_snapshotBalloonDir = dir;
    Shell_NotifyIconW(NIM_MODIFY, &balloon);
}

// ---------------------------------------------------------------------------
// Deployment contract (App deployment standard v2.4, sections 4.1-4.4)
// ---------------------------------------------------------------------------

static const wchar_t* kAppId = L"VSCodeBorder";
static const wchar_t* kAppName = L"VS Code Border";

static HANDLE g_exitRefusedEvent = nullptr;

// Everything this app writes lives under --data-dir, and the app folder is
// replaced on every install -- so the data folder and the subfolders written
// to by something other than this process (the Claude hook script) are
// created here, on every start, rather than by the install (section 3.6).
// config.ini is seeded from the copy shipped in the app folder the first time
// only; after that it is the user's file and is never touched again.
static void InitializeDataFolder() {
    const std::wstring data = GetDataDir();
    CreateDirectoryW(data.c_str(), nullptr);
    CreateDirectoryW((data + L"\\logs").c_str(), nullptr);
    CreateDirectoryW((data + L"\\claude_status").c_str(), nullptr);

    const std::wstring config = GetConfigPath();
    if (GetFileAttributesW(config.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    const std::wstring shipped = GetExeDir() + L"\\config.default.ini";
    if (!CopyFileW(shipped.c_str(), config.c_str(), TRUE)) {
        // Not fatal: LoadConfig falls back to built-in defaults, and the app
        // is more useful running on those than not running at all (4.2).
        LogWarn(L"couldn't seed %ls from %ls (error %lu) -- starting on built-in defaults", config.c_str(),
                shipped.c_str(), GetLastError());
        return;
    }
    Log(L"seeded %ls from the shipped default", config.c_str());
}

// What a close request from an install is refused for (4.4): a Restart All
// Windows batch that has closed VS Code windows and not opened them again
// yet. Exiting now would leave them closed with nothing left to reopen them.
static bool IsBusy() {
    return IsReopeningVSCodeWindows();
}

// Waits on the Exit event for the life of the process, handing each signal to
// the UI thread. A thread rather than a message-loop wait: the app spends its
// time in GetMessageW, which can't also wait on a handle.
static DWORD WINAPI ExitRequestThread(void* param) {
    HWND hwnd = (HWND)param;
    HANDLE exitEvent = CreateEventW(nullptr, FALSE, FALSE, (std::wstring(L"Local\\") + kAppId + L"-Exit").c_str());
    if (!exitEvent) return 0;
    for (;;) {
        if (WaitForSingleObject(exitEvent, INFINITE) != WAIT_OBJECT_0) break;
        if (!PostMessageW(hwnd, WM_APP_EXIT_REQUEST, 0, 0)) break;
    }
    CloseHandle(exitEvent);
    return 0;
}

static void StartCloseRequestListener(HWND hwnd) {
    g_exitRefusedEvent =
        CreateEventW(nullptr, FALSE, FALSE, (std::wstring(L"Local\\") + kAppId + L"-ExitRefused").c_str());
    if (!g_exitRefusedEvent) LogWarn(L"couldn't create the ExitRefused event (error %lu)", GetLastError());
    HANDLE thread = CreateThread(nullptr, 0, ExitRequestThread, hwnd, 0, nullptr);
    if (thread) {
        CloseHandle(thread);
    } else {
        LogWarn(L"couldn't start the close-request thread (error %lu) -- an install will report no answer",
                GetLastError());
    }
}

// The --data-dir value, or an empty string when the argument is missing or
// has no value after it.
static std::wstring ParseDataDirArgument() {
    int count = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!argv) return std::wstring();
    std::wstring value;
    for (int i = 1; i + 1 < count; i++) {
        if (_wcsicmp(argv[i], L"--data-dir") == 0) {
            value = argv[i + 1];
            break;
        }
    }
    LocalFree(argv);
    return value;
}

static void CleanupAndQuit(HWND hwnd) {
    CliServerStop();
    CloseNoteTemplateEditor();
    StopCodexUsageMonitor();
    StopClaudeUsageMonitor();
    CleanupAllTracked();

    if (g_hookCreate) UnhookWinEvent(g_hookCreate);
    if (g_hookShow) UnhookWinEvent(g_hookShow);
    if (g_hookNameChange) UnhookWinEvent(g_hookNameChange);
    if (g_hookForeground) UnhookWinEvent(g_hookForeground);

    if (g_exitRefusedEvent) {
        CloseHandle(g_exitRefusedEvent);
        g_exitRefusedEvent = nullptr;
    }

    FlushLogBuffer();
    RemoveTrayIcon();
    PostQuitMessage(0);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_APP_TRAYICON:
            if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
                ShowTrayMenu(hwnd);
            } else if (lParam == NIN_BALLOONUSERCLICK) {
                if (!g_snapshotBalloonDir.empty()) OpenFolderInExplorer(g_snapshotBalloonDir);
                g_snapshotBalloonDir.clear();
            } else if (lParam == NIN_BALLOONTIMEOUT || lParam == NIN_BALLOONHIDE) {
                g_snapshotBalloonDir.clear();
            }
            return 0;
        case WM_APP_CODEX_USAGE:
            ProcessCodexUsageResults();
            RefreshProjectListHud();
            UpdateTrayIconWarningState();
            return 0;
        case WM_APP_CLAUDE_USAGE:
            ProcessClaudeUsageResults();
            RefreshProjectListHud();
            UpdateTrayIconWarningState();
            return 0;
        case WM_APP_EXIT_REQUEST:
            if (IsBusy()) {
                Log(L"close request refused: VS Code windows are being restarted");
                if (g_exitRefusedEvent) SetEvent(g_exitRefusedEvent);
            } else {
                Log(L"close request accepted, exiting");
                CleanupAndQuit(hwnd);
            }
            return 0;
        case WM_APP_CLI_REQUEST:
            CliServerHandleRequest(lParam);
            UpdateTrayIconWarningState(); // a refused or failed request warns
            return 0;
        case WM_COMMAND:
            if (LOWORD(wParam) == ID_TRAY_EXIT) {
                CleanupAndQuit(hwnd);
            } else if (LOWORD(wParam) == ID_TRAY_RELOAD) {
                ReloadConfig();
            } else if (LOWORD(wParam) == ID_TRAY_OPEN_CONFIG) {
                OpenConfigInDefaultEditor();
            } else if (LOWORD(wParam) == ID_TRAY_NOTE_TEMPLATES) {
                ShowNoteTemplateEditor(g_hInstance, hwnd);
            } else if (LOWORD(wParam) == ID_TRAY_OPEN_LOG_FOLDER) {
                OpenLogFolderInExplorer();
            } else if (LOWORD(wParam) == ID_TRAY_TOGGLE_HIDDEN) {
                SetOverlaysHidden(!AreOverlaysHidden());
            } else if (LOWORD(wParam) == ID_TRAY_CAPTURE_SNAPSHOT) {
                SetTimer(hwnd, TIMER_CAPTURE_SNAPSHOT, kSnapshotDelayMs, nullptr);
            } else if (LOWORD(wParam) == ID_TRAY_RESTART_ALL) {
                RestartAllVSCodeWindows(hwnd);
            } else if (LOWORD(wParam) == ID_TRAY_CLOSE_ALL) {
                ConfirmAndCloseVSCodeWindows(hwnd, GetTrackedWindows(), L"tray");
            }
            return 0;
        case WM_TIMER:
            if (wParam == TIMER_RESCAN) {
                RescanAllWindows();
                FlushLogBuffer(); // periodic, off the hot event path -- see LogFast
            } else if (wParam == kForegroundPollTimerId) {
                PollForegroundChange();
            } else if (wParam == TIMER_CAPTURE_SNAPSHOT) {
                KillTimer(hwnd, TIMER_CAPTURE_SNAPSHOT); // one-shot
                CaptureSnapshotAndNotify();
            }
            UpdateTrayIconWarningState(); // cheap no-op unless HasWarnings() just changed
            return 0;
        case WM_DESTROY:
            CleanupAndQuit(hwnd);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

// Replaces this process's environment with the user's default one, the one
// a fresh logon (and so the Start menu) would give it. Every VS Code window
// opened from here inherits this app's environment, and whatever started the
// app may have left a very different one: started from Git Bash, PATH leads
// with Git's mingw64\bin and usr\bin instead of Git's cmd, and Claude Code in
// a window opened from here then reported Git Bash as not installed.
static void ResetToDefaultEnvironment() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &token)) {
        LogWarn(L"OpenProcessToken failed (error %lu), keeping the inherited environment", GetLastError());
        return;
    }
    void* block = nullptr;
    BOOL built = CreateEnvironmentBlock(&block, token, FALSE);
    DWORD err = GetLastError();
    CloseHandle(token);
    if (!built) {
        LogWarn(L"CreateEnvironmentBlock failed (error %lu), keeping the inherited environment", err);
        return;
    }

    // Names starting with '=' are the per-drive current directories, not
    // variables, and stay as they are.
    std::vector<std::wstring> inherited;
    if (LPWCH current = GetEnvironmentStringsW()) {
        for (const wchar_t* p = current; *p; p += wcslen(p) + 1) {
            const wchar_t* eq = wcschr(p + 1, L'=');
            if (p[0] != L'=' && eq) inherited.emplace_back(p, eq);
        }
        FreeEnvironmentStringsW(current);
    }
    wchar_t inheritedPath[32767] = {};
    GetEnvironmentVariableW(L"PATH", inheritedPath, 32767);
    for (const std::wstring& name : inherited) SetEnvironmentVariableW(name.c_str(), nullptr);

    for (const wchar_t* p = static_cast<const wchar_t*>(block); *p; p += wcslen(p) + 1) {
        const wchar_t* eq = wcschr(p + 1, L'=');
        if (p[0] == L'=' || !eq) continue;
        SetEnvironmentVariableW(std::wstring(p, eq).c_str(), eq + 1);
    }
    DestroyEnvironmentBlock(block);

    wchar_t defaultPath[32767] = {};
    GetEnvironmentVariableW(L"PATH", defaultPath, 32767);
    if (wcscmp(inheritedPath, defaultPath) != 0)
        Log(L"environment: inherited PATH differed from the user's default, replaced it: %ls", defaultPath);
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, LPWSTR, int) {
    // Before anything else, and before anything is written or shown: a
    // resident app's second launch exits silently (standard section 4.3).
    // Nothing is logged here either -- the log lives in the data folder, and
    // this process must leave it alone.
    HANDLE mutex = CreateMutexW(nullptr, TRUE, (std::wstring(L"Local\\") + kAppId + L"-SingleInstance").c_str());
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    // Then the data folder (4.1). There is no default: without it the app
    // can't know where its settings and logs belong, so it says so and ends.
    std::wstring dataDir = ParseDataDirArgument();
    if (dataDir.empty()) {
        std::wstring message = std::wstring(kAppName) +
                               L" was started without --data-dir.\n\nStart it from the Start Menu shortcut.";
        MessageBoxW(nullptr, message.c_str(), kAppName, MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
        if (mutex) CloseHandle(mutex);
        return 1;
    }
    SetDataDir(dataDir);
    InitializeDataFolder();

    ResetToDefaultEnvironment();
    g_hInstance = hInstance;
    g_config = LoadConfig(GetConfigPath());
    SyncWindowTitleSetting(g_config.showLabel);
    SyncDefaultProfileToVSCode();
    CheckClaudeProfileFolders();
    SyncAllAiProviders(g_config);

    const wchar_t* kClassName = L"VSCodeBorderAppWndClass";
    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kClassName;
    RegisterClassW(&wc);

    WNDCLASSW wcOverlay = {};
    wcOverlay.lpfnWndProc = OverlayWndProc;
    wcOverlay.hCursor = LoadCursorW(nullptr, IDC_ARROW); // over the label chip, while it's clickable
    wcOverlay.hInstance = hInstance;
    wcOverlay.lpszClassName = kOverlayClassName;
    RegisterClassW(&wcOverlay);

    HWND hwnd = CreateWindowExW(0, kClassName, L"VSCodeBorderApp", 0,
                                 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInstance, nullptr);
    if (!hwnd) {
        Log(L"CreateWindowExW failed, lastError=%lu", GetLastError());
        if (mutex) CloseHandle(mutex);
        return 1;
    }

    TrackingInit(hInstance, hwnd);
    SyncClaudeUsageMonitor(hwnd, WM_APP_CLAUDE_USAGE);
    SyncCodexUsageMonitor(hwnd, WM_APP_CODEX_USAGE);

    Log(L"=== startup ===");
    Log(L"app folder: %ls", GetExeDir().c_str());
    Log(L"data folder: %ls", GetDataDir().c_str());
    StartCloseRequestListener(hwnd);
    CliServerStart(hwnd, WM_APP_CLI_REQUEST);
    AddTrayIcon(hwnd);
    RescanAllWindows();
    Log(L"initial rescan complete, tracked=%zu", TrackedWindowCount());
    UpdateTrayIconWarningState(); // picks up any warnings from config load / rescan above

    g_hookCreate = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_CREATE,
                                    nullptr, WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT);
    g_hookShow = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW,
                                  nullptr, WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT);
    g_hookNameChange = SetWinEventHook(EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_NAMECHANGE,
                                        nullptr, WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT);
    g_hookForeground = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                                        nullptr, WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT);

    SetTimer(hwnd, TIMER_RESCAN, g_config.rescanIntervalMs, nullptr);
    // Foreground-poll timer (id kForegroundPollTimerId) is started by
    // TrackingInit/RescanAllWindows above, the moment a window is tracked.

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        // The note template editor is a plain window, not a dialog, so its
        // Tab/arrow/Enter/Escape handling only works if its messages go
        // through the dialog manager first (see note_template_editor.h).
        if (NoteTemplateEditorHandlesMessage(&msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (mutex) CloseHandle(mutex);
    return (int)msg.wParam;
}
