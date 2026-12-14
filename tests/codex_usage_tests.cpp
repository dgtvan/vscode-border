#include "codex_usage.h"
#include "assistant_profile.h"
#include "cli_profiles.h"
#include "cli_protocol.h"
#include "label_alias.h"
#include "note_editing.h"
#include "note_template.h"
#include "project_note.h"
#include "hub_items.h"
#include "recents.h"
#include "profile_config.h"
#include "usage_rings.h"
#include "vscode_cli.h"
#include "codex_usage_client.h"
#include "codex_usage_protocol.h"
#include "codex_provider.h"
#include "vscode_profiles.h"
#include "worktree_resolver.h"
#include "json_scan.h"
#include "file_util.h"
#include "profile_icon.h"
#include "text_util.h"

#include <algorithm>
#include <iostream>
#include <thread>

namespace {
int failures = 0, checks = 0;
void Check(bool pass, const char* label) {
    ++checks;
    if (!pass) { ++failures; std::cerr << "FAIL: " << label << '\n'; }
}

std::wstring Env(const wchar_t* name) {
    wchar_t out[32768] = {};
    GetEnvironmentVariableW(name, out, 32768);
    return out;
}

std::string Limits(int percent = 23) {
    return "{\"rateLimits\":{\"limitId\":\"codex\",\"primary\":{\"usedPercent\":" + std::to_string(percent) +
           ",\"windowDurationMins\":300,\"resetsAt\":1900000000},\"secondary\":{\"usedPercent\":61,"
           "\"windowDurationMins\":10080,\"resetsAt\":1900500000}}}";
}

// A deterministic stand-in for codex app-server. The production pipe/job
// code is exercised without credentials, network access, or model calls.
int FixtureServer() {
    using namespace CodexJson;
    auto mode = Env(L"VSCODE_BORDER_USAGE_TEST_MODE");
    bool initialized = false;
    std::string line;
    while (std::getline(std::cin, line)) {
        auto root = Root(line);
        auto method = String(Raw(line, root, "method"));
        std::string id = Raw(line, root, "id");
        if (method == L"initialized") { initialized = true; continue; }
        if (mode == L"hang") { Sleep(120000); continue; }
        if (mode == L"exit") return 0;
        if (mode == L"oversize") { std::cout << std::string(1024 * 1024 + 8192, 'x') << std::flush; continue; }
        if (mode == L"malformed") { std::cout << "not json\n" << std::flush; continue; }
        std::string result = "{}";
        if (method != L"initialize" && !initialized) return 2;
        if (method == L"account/read") {
            if (mode == L"apikey") result = "{\"account\":{\"type\":\"apiKey\"}}";
            else if (mode == L"nologin") result = "{\"account\":null}";
            else result = "{\"account\":{\"type\":\"chatgpt\",\"email\":\"example@example.com\"}}";
        } else if (method == L"account/rateLimits/read") {
            if (mode == L"error" || mode == L"autherror" || mode == L"unsupported") {
                std::string code = mode == L"unsupported" ? "-32601" : "-32000";
                std::string message = mode == L"autherror" ? "401 unauthorized private-secret-marker"
                                    : mode == L"unsupported" ? "Method not found" : "network failed private-secret-marker";
                std::cout << "{\"id\":" << id << ",\"error\":{\"code\":" << code
                          << ",\"message\":\"" << message << "\"}}\n" << std::flush;
                continue;
            }
            int pct = Env(L"CODEX_HOME").find(L"profile-b") == std::wstring::npos ? 23 : 73;
            result = Limits(pct);
        } else if (method != L"initialize") return 3; // never start a model turn
        // Exercise unrelated notifications and a response split across reads.
        std::cout << "{\"method\":\"account/updated\",\"params\":{}}\n{\"id\":" << id << std::flush;
        Sleep(10);
        std::cout << ",\"result\":" << result << "}\n" << std::flush;
    }
    return 0;
}

void ProtocolTests() {
    CodexUsageSnapshot s;
    std::wstring error;
    Check(ParseCodexRateLimits(Limits(), s, error) && s.primary.percent == 23 && s.secondary.percent == 61 &&
          s.primary.windowMinutes == 300 && s.secondary.windowMinutes == 10080 && s.primary.resetsAt == 1900000000,
          "read both windows and reset times");
    auto map = R"({"rateLimitsByLimitId":{"codex_other":{"primary":{"usedPercent":99}},"codex":{"primary":{"usedPercent":12,"windowDurationMins":15},"secondary":null}},"rateLimits":{"primary":{"usedPercent":88}}})";
    Check(ParseCodexRateLimits(map, s, error) && s.primary.percent == 12 && s.primary.windowMinutes == 15 &&
          s.secondary.percent == -1, "prefer codex bucket and preserve unknown secondary");
    Check(ParseCodexRateLimits(R"({"rateLimits":{"primary":null,"secondary":{"usedPercent":42}}})", s, error) &&
          s.primary.percent == -1 && s.secondary.percent == 42, "secondary-only and older single-bucket response");
    for (const auto& json : {"", "null", "[]", "{", "{}", "{\"rateLimits\":null}",
          "{\"rateLimits\":{\"primary\":null,\"secondary\":null}}",
          "{\"rateLimits\":{\"limitId\":\"codex_other\",\"primary\":{\"usedPercent\":1}}}"}) {
        Check(!ParseCodexRateLimits(json, s, error) && !error.empty(), "missing limits stay unavailable");
    }
    for (const auto& percent : {"null", "true", "\"12\"", "-1", "101", "1e999", "0junk", "NaN"}) {
        Check(!ParseCodexRateLimits("{\"rateLimits\":{\"primary\":{\"usedPercent\":" + std::string(percent) + "}}}",
                                    s, error), "invalid percentage cannot become zero");
    }
    for (const auto& fields : {"\"resetsAt\":-1", "\"resetsAt\":1.5", "\"resetsAt\":1e99",
                               "\"windowDurationMins\":0", "\"windowDurationMins\":-300",
                               "\"windowDurationMins\":1.5"}) {
        Check(!ParseCodexRateLimits("{\"rateLimits\":{\"primary\":{\"usedPercent\":2," +
                                    std::string(fields) + "}}}", s, error), "invalid window metadata is rejected");
    }
    Check(ParseCodexRateLimits(R"({"rateLimits":{"primary":{"usedPercent":0,"resetsAt":null,"windowDurationMins":null},"secondary":{"usedPercent":100}}})",
                               s, error) && s.primary.percent == 0 && s.secondary.percent == 100, "zero and full usage");
    for (const auto& json : {R"({"rateLimits":{"primary":{"usedPercent":0}})",
                            R"({"rateLimits":{"primary":{"usedPercent":0}},})",
                            R"({"rateLimits":{"primary":{"usedPercent":01}}})",
                            R"({"rateLimits":{"primary":{"usedPercent":0.}}})",
                            R"({"rateLimits":{"primary":{"usedPercent":0}},"extra":[1,]})"}) {
        Check(!ParseCodexRateLimits(json, s, error), "malformed JSON cannot be displayed as zero usage");
    }
    Check(CodexJson::String(R"("a\u0040b\n\"c")") == L"a@b\n\"c", "decode account name escapes");
    Check(CurrentCodexUsagePercent({72, 1, 300}) == 0 && CurrentCodexUsagePercent({-1, 1, 300}) == -1,
          "expired limits reset while unknown limits remain unknown");
}

void ConfigTests(const std::wstring& dir) {
    std::wstring path = dir + L"\\config-test.ini";
    SetEnvironmentVariableW(L"VSCODE_BORDER_USAGE_TEST_ROOT", dir.c_str());
    WriteFileBytes(path, "");
    Check(LoadConfig(path).profiles.empty(), "missing profile configuration means no assistant");
    WriteFileBytes(path, "recent_folder_count=999\n");
    Check(LoadConfig(path).recentFolderCount == 50, "recent_folder_count is capped at fifty");
    WriteFileBytes(path, "recent_folder_count=0\n");
    Check(LoadConfig(path).recentFolderCount == 1, "recent_folder_count never drops below one");
    WriteFileBytes(path,
        "usage_meter_refresh_minutes=99\nprofile_1_type=cOdEx\nprofile_1_name=First\n"
        "profile_1_profile_path=%VSCODE_BORDER_USAGE_TEST_ROOT%/profile-a/\n"
        "profile_1_color=123ABC\nprofile_1_icon=icons/test.png\nprofile_1_ring_badge=false\n"
        "profile_2_type=Claude\nprofile_2_profile_path=%VSCODE_BORDER_USAGE_TEST_ROOT%/profile-a\n"
        "profile_3_type=Codex\nprofile_3_profile_path=%VSCODE_BORDER_USAGE_TEST_ROOT%/PROFILE-A/\n"
        "profile_4_type=Claude\nprofile_4_profile_path=\n"
        "profile_5_type=None\nprofile_5_profile_path=C:/should-not-be-used\n"
        "profile_6_type=Invalid\nprofile_6_profile_path=C:/invalid-provider\n"
        "profile_7_type=Codex\nprofile_7_profile_path=relative/path\n"
        "profile_8_type=\nprofile_8_profile_path=C:/ignored\n"
        "profile_10_type=Codex\nprofile_10_profile_path=%VSCODE_BORDER_USAGE_TEST_ROOT%/profile-b\n"
        "profile_10_usage_enabled=false\n");
    auto cfg = LoadConfig(path);
    Check(cfg.profiles.size() == 3 && cfg.usageMeterRefreshMinutes == 60, "only explicit valid account slots are active");
    Check(cfg.recentFolderCount == 10, "the Recent submenu lists ten folders when the key is absent");
    Check(cfg.defaultProfile.empty(), "no fallback account when default_profile is absent");
    WriteFileBytes(path, "default_profile = slot:2 \n");
    Check(LoadConfig(path).defaultProfile == L"slot:2", "default_profile is kept as written, resolved on use");
    const auto& p = cfg.profiles[0];
    Check(p.type == ProfileType::Codex && p.name == L"First" && p.configDir == dir + L"\\profile-a" &&
          p.hasColor && p.color == RGB(0x12, 0x3A, 0xBC) && p.icon == L"icons/test.png" && !p.ringBadge,
          "shared appearance fields and normalized path");
    Check(cfg.profiles[1].type == ProfileType::Claude && cfg.profiles[1].slot == 2 && cfg.profiles[2].slot == 10 &&
          !cfg.profiles[2].usageEnabled, "provider-scoped deduplication, ten slots, and per-profile usage");
    auto identity = ProfileId(p);
    Profile moved = p;
    moved.slot = 9; moved.name = L"Renamed";
    Check(ProfileId(moved) == identity && ProfileId(cfg.profiles[1]) != identity, "stable identity includes provider, not slot or name");
    Check(NormalizeProfilePath(L"C:\\sample\\..\\account\\") == L"C:\\account" &&
          NormalizeProfilePath(L"\\\\server\\share\\codex\\") == L"\\\\server\\share\\codex" &&
          NormalizeProfilePath(L"%UNKNOWN_BORDER_TEST_VARIABLE%\\account").empty(), "dot segments, UNC and unresolved variables");
    g_config = cfg;
    auto environmentValue = [](const std::wstring& block, const wchar_t* key) {
        std::wstring prefix = std::wstring(key) + L"=";
        for (const wchar_t* v = block.c_str(); *v; v += wcslen(v) + 1)
            if (_wcsnicmp(v, prefix.c_str(), prefix.size()) == 0) return std::wstring(v + prefix.size());
        return std::wstring(L"<missing>");
    };
    std::wstring oldClaude = Env(L"CLAUDE_CONFIG_DIR"), oldCodex = Env(L"CODEX_HOME");
    SetEnvironmentVariableW(L"CLAUDE_CONFIG_DIR", L"C:\\wrong-claude");
    SetEnvironmentVariableW(L"CODEX_HOME", L"C:\\wrong-codex");
    auto none = ProfileEnvironment(L"");
    auto codex = ProfileEnvironment(ProfileId(cfg.profiles[0]));
    auto claude = ProfileEnvironment(ProfileId(cfg.profiles[1]));
    Check(environmentValue(none, L"CLAUDE_CONFIG_DIR").empty() && environmentValue(none, L"CODEX_HOME").empty(),
          "None overrides both inherited provider variables");
    Check(environmentValue(codex, L"CODEX_HOME") == cfg.profiles[0].configDir &&
          environmentValue(codex, L"CLAUDE_CONFIG_DIR").empty(), "Codex sets only its selected account folder");
    Check(environmentValue(claude, L"CLAUDE_CONFIG_DIR") == cfg.profiles[1].configDir &&
          environmentValue(claude, L"CODEX_HOME").empty(), "Claude sets only its selected account folder");
    Check(ProfileWindowArguments(ProfileId(cfg.profiles[0])).find(L"--disable-extension") == std::wstring::npos &&
              ProfileWindowArguments(ProfileId(cfg.profiles[1])).find(L"--disable-extension") == std::wstring::npos &&
              ProfileWindowArguments(L"").find(L"--disable-extension") == std::wstring::npos,
          "a launch disables no extension, so none can leak onto the VS Code process");
    Check(!RunVSCodeCli(L"nonexistent.cmd", L"-n", L"codex:C:\\removed-account"), "removed profile cannot fall back to another account");
    SetEnvironmentVariableW(L"CLAUDE_CONFIG_DIR", oldClaude.empty() ? nullptr : oldClaude.c_str());
    SetEnvironmentVariableW(L"CODEX_HOME", oldCodex.empty() ? nullptr : oldCodex.c_str());
    DeleteFileW(path.c_str());
}

void MigrationTests(const std::wstring& dir) {
    std::string original = "thickness=7\r\n; keep this comment\r\nclaude_profile_1_name=Claude One\r\n"
        "claude_profile_1_profile_path=\r\nclaude_profile_2_name=Claude Two\r\n"
        "claude_profile_2_profile_path=C:/accounts/claude-two\r\nclaude_profile_2_icon=base64-image\r\n"
        "claude_profile_2_ring_badge=false\r\ncodex_usage_meter_enabled=true\r\n"
        "codex_profile_1_name=Codex One\r\ncodex_profile_1_profile_path=\r\ncodex_profile_1_color=172B36\r\n";
    std::string converted;
    Check(MigrateLegacyProfiles(original, converted), "legacy config migration detected");
    Config cfg;
    ReadProfileConfig(converted, cfg);
    Check(cfg.profiles.size() == 3 && cfg.profiles[0].type == ProfileType::Claude &&
          cfg.profiles[1].icon == L"base64-image" && !cfg.profiles[1].ringBadge &&
          cfg.profiles[2].type == ProfileType::Codex && cfg.profiles[2].color == RGB(0x17, 0x2B, 0x36),
          "migration preserves accounts, icons, colors and badge visibility");
    Check(!cfg.profiles[0].path.empty() && !cfg.profiles[2].path.empty() && converted.find("thickness=7\r\n") == 0 &&
          converted.find("; keep this comment") != std::string::npos, "implicit legacy defaults become explicit and unrelated settings survive");
    std::string again;
    Check(!MigrateLegacyProfiles(converted, again) && again == converted, "migration is idempotent");
    Check(!MigrateLegacyProfiles("profile_1_type=\n" + original, again), "new empty type cannot reactivate legacy accounts");
    std::string allAccounts;
    for (int i = 1; i <= 5; ++i) {
        allAccounts += "claude_profile_" + std::to_string(i) + "_profile_path=C:/accounts/claude-" + std::to_string(i) + "\n";
        allAccounts += "codex_profile_" + std::to_string(i) + "_profile_path=C:/accounts/codex-" + std::to_string(i) + "\n";
    }
    Check(MigrateLegacyProfiles(allAccounts, again), "all legacy slots convert");
    Config ten;
    ReadProfileConfig(again, ten);
    Check(ten.profiles.size() == 10 && ten.profiles.back().slot == 10, "all ten existing accounts fit without loss");
    // profile_<n>_enabled: an account can be switched off without taking its
    // lines out of config.ini (see assistant_profile.h). Empty means on,
    // like the other account toggles.
    Config switching;
    ReadProfileConfig("profile_1_type=Claude\nprofile_1_profile_path=C:/accounts/on\n"
                      "profile_2_type=Codex\nprofile_2_profile_path=C:/accounts/off\nprofile_2_enabled=false\n"
                      "profile_3_type=Codex\nprofile_3_profile_path=C:/accounts/blank\nprofile_3_enabled=\n",
                      switching);
    Check(switching.profiles.size() == 3, "a switched-off account is still configured");
    Check(switching.profiles.size() == 3 && switching.profiles[0].enabled && !switching.profiles[1].enabled,
          "profile_<n>_enabled=false switches that account off");
    Check(switching.profiles.size() == 3 && switching.profiles[2].enabled,
          "an empty profile_<n>_enabled leaves the account on");
    Config bom;
    ReadProfileConfig("\xEF\xBB\xBFprofile_1_type=Codex\nprofile_1_profile_path=C:/accounts/bom\n", bom);
    Check(bom.profiles.size() == 1, "UTF-8 BOM does not disable the first profile");
    Check(MigrateLegacyProfiles("\xEF\xBB\xBF" + original.substr(original.find("claude_profile_")), again) &&
          again.rfind("\xEF\xBB\xBF", 0) == 0 &&
          again.find("claude_profile_") == std::string::npos, "legacy migration preserves BOM and removes old keys");
    Check(MigrateLegacyProfiles("claude_profile_2_profile_path=C:/accounts/two\n", again), "legacy implicit primary account migration");
    Config implicit;
    ReadProfileConfig(again, implicit);
    Check(implicit.profiles.size() == 2 && implicit.profiles[0].configDir == DefaultProviderPath(ProfileType::Claude),
          "legacy primary account retained even when its keys were omitted");
    Check(MigrateLegacyProfiles("codex_profile_1_profile_path=C:/accounts/codex\ncodex_usage_meter_enabled=false\n", again),
          "disabled Codex account still migrates");
    Config disabled;
    ReadProfileConfig(again, disabled);
    Check(disabled.profiles.size() == 2 && disabled.profiles[0].type == ProfileType::Claude &&
          !disabled.profiles[1].usageEnabled, "old implicit Claude and disabled Codex visibility both survive migration");
    Check(MigrateLegacyProfiles("codex_usage_meter_enabled=true\n", again), "legacy enablement-only file is recognized");
    Config defaults;
    ReadProfileConfig(again, defaults);
    Check(defaults.profiles.size() == 2 && defaults.profiles[0].type == ProfileType::Claude &&
          defaults.profiles[1].type == ProfileType::Codex, "legacy enablement-only file preserves both old default accounts");
    std::wstring file = dir + L"\\migration-test.ini";
    WriteFileBytes(file, original);
    auto loaded = LoadConfig(file);
    Check(loaded.profiles.size() == 3 && ReadFileBytes(file) == converted, "migration persists new config atomically");
    WIN32_FIND_DATAW found;
    HANDLE files = FindFirstFileW((file + L".pre-unified-profiles.*.bak").c_str(), &found);
    bool backedUp = false;
    if (files != INVALID_HANDLE_VALUE) {
        do {
            auto backup = dir + L"\\" + found.cFileName;
            backedUp = backedUp || ReadFileBytes(backup) == original;
            DeleteFileW(backup.c_str());
        } while (FindNextFileW(files, &found));
        FindClose(files);
    }
    Check(backedUp, "migration saves exact original bytes");
    DeleteFileW(file.c_str());
}

void WindowProfileTests(const std::wstring& dir) {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"BorderProfileUnitTestWindow";
    RegisterClassW(&wc);
    auto create = [&]() { return CreateWindowExW(0, wc.lpszClassName, L"profile-test", WS_OVERLAPPED, 0, 0, 1, 1,
                                               nullptr, nullptr, wc.hInstance, nullptr); };
    HWND oldWindow = create();
    auto request = NoteProfileLaunch(dir + L"\\account-project", L"codex:test-account");
    std::wstring id;
    Check(!ResolveLaunchedWindowProfile(oldWindow, dir + L"\\account-project", L"account-project", id),
          "reactivating an old window cannot change its profile");
    HWND newWindow = create();
    Check(ResolveLaunchedWindowProfile(newWindow, dir + L"\\account-project", L"account-project", id) && id == L"codex:test-account",
          "new project window gets requested profile");
    Check(ResolveLaunchedWindowProfile(newWindow, dir + L"\\another-folder", L"another-folder", id) && id == L"codex:test-account",
          "opening a different folder keeps the window's environment selection");
    Check(!ReadFileBytes(dir + L"\\window_profiles.ini").empty(), "window selection saved for app restart");
    std::wstring childCommand = L"\"" + dir + L"\\codex_usage_tests.exe\" --check-assignment " +
                                std::to_wstring((uintptr_t)newWindow) + L" \"codex:test-account\"";
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child = {};
    bool childStarted = CreateProcessW(nullptr, &childCommand[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                       nullptr, dir.c_str(), &startup, &child) != FALSE;
    DWORD childExit = 1;
    if (childStarted) {
        if (WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0) GetExitCodeProcess(child.hProcess, &childExit);
        else TerminateProcess(child.hProcess, 1);
        CloseHandle(child.hThread); CloseHandle(child.hProcess);
    }
    Check(childStarted && childExit == 0, "a fresh process restores the window assignment from disk");
    CancelProfileLaunch(request);
    ForgetWindowProfile(newWindow);
    DestroyWindow(newWindow);
    auto noneRequest = NoteProfileLaunch(L"", L"");
    HWND empty = create();
    Check(ResolveLaunchedWindowProfile(empty, L"", L"", id) && id.empty(), "new empty window can explicitly select None");
    ForgetWindowProfile(empty); DestroyWindow(empty);
    auto cancelled = NoteProfileLaunch(L"", L"codex:cancelled");
    CancelProfileLaunch(cancelled);
    HWND cancelledWindow = create();
    Check(!ResolveLaunchedWindowProfile(cancelledWindow, L"", L"", id), "failed launch cannot label a later window");
    CancelProfileLaunch(noneRequest);
    DestroyWindow(cancelledWindow); DestroyWindow(oldWindow);
    DeleteFileW((dir + L"\\window_profiles.ini").c_str());
}

void ClientTests(const std::wstring& dir, const std::wstring& exe) {
    std::wstring a = dir + L"\\profile-a", b = dir + L"\\profile-b";
    CreateDirectoryW(a.c_str(), nullptr);
    CreateDirectoryW(b.c_str(), nullptr);
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    auto fetch = [&](const wchar_t* mode, const std::wstring& home, CodexUsageSnapshot& snapshot,
                     std::wstring& error, bool& transient) {
        SetEnvironmentVariableW(L"VSCODE_BORDER_USAGE_TEST_MODE", mode);
        return FetchCodexUsage(stop, exe, home, CodexUsageEnvironment(home), snapshot, error, transient);
    };
    CodexUsageSnapshot s;
    std::wstring error;
    bool transient = false;
    Check(fetch(L"success", a, s, error, transient) && s.primary.percent == 23 && s.email == L"example@example.com",
          "app-server handshake, notifications, fragmented responses, and account name");
    Check(fetch(L"success", b, s, error, transient) && s.primary.percent == 73, "each subprocess receives its own Codex home");
    for (const wchar_t* mode : {L"apikey", L"nologin", L"malformed", L"oversize", L"exit"}) {
        Check(!fetch(mode, a, s, error, transient) && !error.empty(), "unavailable states report an error");
    }
    Check(!fetch(L"error", a, s, error, transient) && transient && error.find(L"private-secret-marker") == std::wstring::npos,
          "network failures classified without exposing raw response");
    Check(!fetch(L"autherror", a, s, error, transient) && !transient &&
          error.find(L"sign in") != std::wstring::npos && error.find(L"private-secret-marker") == std::wstring::npos,
          "authentication failures are actionable and redact raw response");
    Check(!fetch(L"unsupported", a, s, error, transient) && !transient && error.find(L"update Codex") != std::wstring::npos,
          "older protocol versions have an update hint");
    Check(!fetch(L"success", a + L"\\missing", s, error, transient), "missing folder does not start Codex");
    DWORD before = 0, after = 0;
    GetProcessHandleCount(GetCurrentProcess(), &before);
    for (int i = 0; i < 3; i++) Check(fetch(L"success", a, s, error, transient), "repeated fetch");
    GetProcessHandleCount(GetCurrentProcess(), &after);
    Check(after <= before + 1, "subprocess and pipe handles are released");
    auto started = GetTickCount64();
    std::thread cancel([&]() { Sleep(200); SetEvent(stop); });
    Check(!fetch(L"hang", a, s, error, transient), "hung server cancelled");
    cancel.join();
    Check(GetTickCount64() - started < 2500, "cancellation does not wait for network deadline");
    CloseHandle(stop);

    // The fixture named codex.exe is found by production CLI discovery.
    // No account or native user install is touched by these worker tests.
    std::wstring fixture = dir + L"\\codex.exe";
    CopyFileW(exe.c_str(), fixture.c_str(), FALSE);
    std::wstring oldPath = Env(L"PATH");
    SetEnvironmentVariableW(L"PATH", (dir + L";" + oldPath).c_str());
    SetEnvironmentVariableW(L"VSCODE_BORDER_USAGE_TEST_MODE", L"success");
    g_config = Config();
    Profile first, second, claude;
    first.type = second.type = ProfileType::Codex;
    claude.type = ProfileType::Claude;
    first.name = L"First"; first.configDir = a; first.slot = 1;
    second.name = L"Second"; second.configDir = b; second.slot = 3;
    claude.name = L"Claude"; claude.configDir = a; claude.slot = 2;
    Profile disabled = second;
    disabled.configDir += L"-disabled";
    disabled.usageEnabled = false;
    Profile none;
    g_config.profiles = {first, claude, second, disabled, none};
    SyncCodexUsageMonitor(nullptr, WM_APP + 17);
    std::vector<CodexUsageSnapshot> snapshots;
    started = GetTickCount64();
    do {
        snapshots = GetCodexUsageSnapshots();
        if (snapshots.size() == 2 && snapshots[0].haveData && snapshots[1].haveData) break;
        Sleep(25);
    } while (GetTickCount64() - started < 7000);
    Check(snapshots.size() == 2 && snapshots[0].haveData && snapshots[0].primary.percent == 23 &&
          snapshots[1].haveData && snapshots[1].primary.percent == 73, "concurrent profile workers stay isolated");
    auto rings = BuildProfileUsageRings();
    Check(rings.size() == 3 && rings[0].profile == ProfileId(first) && rings[1].profile == ProfileId(claude) &&
          rings[2].profile == ProfileId(second), "rings interleave providers in slot order");
    if (snapshots.size() == 2) {
        Check(!IsCodexUsageUnavailable(snapshots[0]) && !IsCodexUsageStale(snapshots[0]), "fresh worker result is current");
        Check(DescribeCodexUsage(snapshots[0]).find(L"Session:") != std::wstring::npos &&
              DescribeCodexUsage(snapshots[0]).find(L"Weekly:") != std::wstring::npos, "standard Codex limits use Claude-style Session and Weekly labels");
        g_config.profiles[0].name = L"Renamed";
        SyncCodexUsageMonitor(nullptr, WM_APP + 17);
        Check(CodexUsageProfileName(snapshots[0]) == L"Renamed" && GetCodexUsageSnapshots()[0].haveData,
              "appearance reload keeps usage data");
        g_config.usageMeterRefreshMinutes = 1;
        SyncCodexUsageMonitor(nullptr, WM_APP + 17);
        Check(GetCodexUsageSnapshots()[0].haveData, "interval reload preserves previous readings");
    }
    g_config.usageMeterEnabled = false;
    SyncCodexUsageMonitor(nullptr, WM_APP + 17);
    Check(GetCodexUsageSnapshots().empty(), "master usage switch stops all Codex workers");
    Check(BuildProfileUsageRings().empty(), "master usage switch clears the shared ring list");
    StopCodexUsageMonitor();
    SetEnvironmentVariableW(L"PATH", oldPath.c_str());
    DeleteFileW(fixture.c_str());
    RemoveDirectoryW(a.c_str());
    RemoveDirectoryW(b.c_str());
}

// --- Codex AI status indicator (src/codex_provider.*) ---

void SetLastWriteMinutesAgo(const std::wstring& path, int minutes) {
    HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER t;
    t.LowPart = now.dwLowDateTime;
    t.HighPart = now.dwHighDateTime;
    t.QuadPart -= (ULONGLONG)minutes * 60ULL * 10000000ULL;
    FILETIME then;
    then.dwLowDateTime = t.LowPart;
    then.dwHighDateTime = t.HighPart;
    SetFileTime(h, nullptr, nullptr, &then);
    CloseHandle(h);
}

// An ISO-8601 UTC timestamp in Codex's own format, `minutes` in the past.
std::string UtcStampMinutesAgo(int minutes) {
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER t;
    t.LowPart = now.dwLowDateTime;
    t.HighPart = now.dwHighDateTime;
    t.QuadPart -= (ULONGLONG)minutes * 60ULL * 10000000ULL;
    FILETIME then;
    then.dwLowDateTime = t.LowPart;
    then.dwHighDateTime = t.HighPart;
    SYSTEMTIME st;
    FileTimeToSystemTime(&then, &st);
    char out[64];
    sprintf(out, "%04u-%02u-%02uT%02u:%02u:%02u.000Z", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return out;
}

std::string EventLineAt(const std::string& type, const std::string& timestamp) {
    return "{\"timestamp\":\"" + timestamp + "\",\"type\":\"event_msg\",\"payload\":{\"type\":\"" + type +
           "\",\"turn_id\":\"01a1a41e-4d50-77e1-8772-98eebf9a6573\"}}\n";
}

// A session_meta line in the shape real rollouts use: a Windows cwd with
// escaped backslashes, and the system prompt that makes the line long.
std::string MetaLine(const std::string& id, const std::string& cwd, const std::string& source) {
    return "{\"timestamp\":\"2026-11-04T01:13:32.221Z\",\"ordinal\":0,\"type\":\"session_meta\",\"payload\":{"
           "\"session_id\":\"" + id + "\",\"cwd\":\"" + cwd + "\",\"source\":" + source +
           ",\"base_instructions\":{\"text\":\"a long system prompt\"}}}\n";
}

std::string EventLine(const std::string& type) { return EventLineAt(type, UtcStampMinutesAgo(0)); }

void CodexStatusTests(const std::wstring& root) {
    CodexRolloutMeta meta = ParseCodexRolloutMeta(MetaLine("abc", "D:\\\\Work\\\\example-service", "\"vscode\""));
    Check(meta.found && meta.sessionId == L"abc" && meta.cwd == L"D:\\Work\\example-service" && !meta.subagent,
          "rollout session_meta gives the session's id and folder");
    Check(ParseCodexRolloutMeta(MetaLine("abc", "D:\\\\Work", "\"subagent\"")).subagent &&
              ParseCodexRolloutMeta(MetaLine("abc", "D:\\\\Work", "{\"subagent\":{\"other\":\"guardian\"}}")).subagent,
          "both subagent session shapes are recognized");
    Check(!ParseCodexRolloutMeta("{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_started\"}}\n").found &&
              !ParseCodexRolloutMeta(MetaLine("abc", "D:\\\\Work", "\"vscode\"").substr(0, 40)).found,
          "a rollout with no complete session_meta line reports nothing");

    std::string response = "{\"type\":\"response_item\",\"payload\":{\"type\":\"task_started\"}}\n";
    Check(ParseCodexRolloutStatus(EventLine("task_started"), false) == L"working" &&
              ParseCodexRolloutStatus(EventLine("task_started") + EventLine("task_complete"), false) == L"waiting" &&
              ParseCodexRolloutStatus(EventLine("task_started") + EventLine("turn_aborted"), false) == L"waiting" &&
              ParseCodexRolloutStatus(EventLine("task_started") + EventLine("exec_approval_request"), false) ==
                  L"attention",
          "the newest turn boundary decides the status");
    Check(ParseCodexRolloutStatus(EventLine("task_complete") + response, false) == L"waiting" &&
              ParseCodexRolloutStatus(response, false).empty() && ParseCodexRolloutStatus("", false).empty(),
          "lines that are not turn boundaries are skipped");
    // A tail read starts mid-line, and that half line still holds whole
    // nested objects -- which must not read as an event of their own.
    std::string partial = "\"payload\":{\"type\":\"task_started\"}}\n";
    Check(ParseCodexRolloutStatus(partial + EventLine("task_complete"), true) == L"waiting" &&
              ParseCodexRolloutStatus(partial, true).empty() &&
              ParseCodexRolloutStatus("\"payload\":{\"type\":\"task_started\"}}", true).empty(),
          "a partial first line is never read as an event");

    std::wstring home = root + L"\\codex-home";
    std::wstring sessions = home + L"\\sessions";
    std::wstring locks = home + L"\\thread-writer-locks";
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t part[8];
    std::wstring dir = sessions;
    CreateDirectoryW(home.c_str(), nullptr);
    CreateDirectoryW(locks.c_str(), nullptr);
    CreateDirectoryW(sessions.c_str(), nullptr);
    swprintf(part, 8, L"\\%04u", now.wYear);
    dir += part;
    CreateDirectoryW(dir.c_str(), nullptr);
    swprintf(part, 8, L"\\%02u", now.wMonth);
    dir += part;
    CreateDirectoryW(dir.c_str(), nullptr);
    swprintf(part, 8, L"\\%02u", now.wDay);
    dir += part;
    CreateDirectoryW(dir.c_str(), nullptr);

    const std::string live = "01a1a41e-297a-79e3-8e5d-bd96629a822f";
    const std::string closed = "01a1a440-0dae-7712-9a18-14c7c55bab0e";
    const std::string subagent = "01a1a49c-6776-7c03-a255-5d18225e9600";
    std::wstring livePath = dir + L"\\rollout-2026-11-04T08-13-22-" + Utf8ToWide(live) + L".jsonl";
    std::wstring closedPath = dir + L"\\rollout-2026-11-04T08-50-24-" + Utf8ToWide(closed) + L".jsonl";
    std::wstring subagentPath = dir + L"\\rollout-2026-11-04T10-31-16-" + Utf8ToWide(subagent) + L".jsonl";
    std::wstring liveLock = locks + L"\\" + Utf8ToWide(live) + L".lock";
    std::wstring subagentLock = locks + L"\\" + Utf8ToWide(subagent) + L".lock";
    WriteFileBytes(livePath, MetaLine(live, "D:\\\\Work\\\\example-service", "\"vscode\"") +
                                 EventLine("task_started") + EventLine("task_complete"));
    WriteFileBytes(closedPath, MetaLine(closed, "D:\\\\Work\\\\other-service", "\"vscode\"") +
                                   EventLine("task_started") + EventLine("task_complete"));
    WriteFileBytes(subagentPath, MetaLine(subagent, "D:\\\\Work\\\\example-service",
                                          "{\"subagent\":{\"other\":\"guardian\"}}") + EventLine("task_started"));
    WriteFileBytes(liveLock, "");
    WriteFileBytes(subagentLock, "");
    WriteFileBytes(locks + L"\\.coordination.lock", "");

    std::vector<Profile> saved = g_config.profiles;
    Profile profile;
    profile.type = ProfileType::Codex;
    profile.name = L"Codex";
    profile.configDir = home;
    profile.slot = 1;
    g_config.profiles = {profile};

    CodexProvider provider;
    std::vector<AiSessionStatus> statuses = provider.LoadStatuses();
    Check(statuses.size() == 1 && statuses[0].status == L"waiting" &&
              statuses[0].cwd == L"D:\\Work\\example-service",
          "only live, non-subagent sessions are reported");

    // Appending a new turn is picked up from the bytes added since the last
    // scan, without re-reading the file from the start.
    WriteFileBytes(livePath, ReadFileBytes(livePath) + EventLine("task_started"));
    statuses = provider.LoadStatuses();
    Check(statuses.size() == 1 && statuses[0].status == L"working", "a new turn in a live session reads as working");

    // Windows does not maintain a file's last-write time while a handle
    // keeps appending to it, and Codex holds its rollout open: a live
    // rollout's recorded time can be over an hour behind its contents. So
    // an unfinished turn counts as silent by its own newest event's
    // timestamp, and a fresh event keeps it working however old the file
    // looks.
    SetLastWriteMinutesAgo(livePath, 90);
    statuses = provider.LoadStatuses();
    Check(statuses.size() == 1 && statuses[0].status == L"working",
          "a running turn stays working when only the file's recorded time is stale");

    WriteFileBytes(livePath, MetaLine(live, "D:\\\\Work\\\\example-service", "\"vscode\"") +
                                 EventLineAt("task_started", UtcStampMinutesAgo(30)));
    statuses = provider.LoadStatuses();
    Check(statuses.size() == 1 && statuses[0].status == L"waiting",
          "a turn whose newest event is long past is no longer working");

    Check(!IsCodexTimestampStale(UtcStampMinutesAgo(2), 10) &&
              IsCodexTimestampStale(UtcStampMinutesAgo(45), 10) &&
              !IsCodexTimestampStale("", 10) && !IsCodexTimestampStale("not-a-timestamp", 10) &&
              !IsCodexTimestampStale(UtcStampMinutesAgo(-5), 10),
          "staleness reads the event timestamp, and an unreadable one is never stale");
    Check(ParseCodexRolloutActivity(EventLineAt("task_started", "2026-11-04T01:02:03.000Z") +
                                        EventLineAt("token_count", "2026-11-04T01:02:09.500Z"),
                                    false) == "2026-11-04T01:02:09.500Z" &&
              ParseCodexRolloutActivity("{\"timestamp\":\"2026-11-04T01:02:09.500Z\"", false).empty() &&
              ParseCodexRolloutActivity(EventLineAt("task_started", "2026-11-04T01:02:03.000Z"), true).empty(),
          "the newest complete line's timestamp is how fresh a rollout is");

    DeleteFileW(liveLock.c_str());
    Check(provider.LoadStatuses().empty(), "a closed thread's last status is not left on the window");

    WriteFileBytes(liveLock, "");
    g_config.profiles[0].type = ProfileType::Claude;
    Check(provider.LoadStatuses().empty(), "a Claude profile folder is never scanned for Codex sessions");
    g_config.profiles = saved;

    DeleteFileW(livePath.c_str());
    DeleteFileW(closedPath.c_str());
    DeleteFileW(subagentPath.c_str());
    DeleteFileW(liveLock.c_str());
    DeleteFileW(subagentLock.c_str());
    DeleteFileW((locks + L"\\.coordination.lock").c_str());
    for (int depth = 0; depth < 3; depth++) {
        RemoveDirectoryW(dir.c_str());
        dir = dir.substr(0, dir.find_last_of(L'\\'));
    }
    RemoveDirectoryW(sessions.c_str());
    RemoveDirectoryW(locks.c_str());
    RemoveDirectoryW(home.c_str());
}

// --- VS Code's own window profiles (src/vscode_profiles.*) ---

// storage.json as VS Code writes it: the profiles it knows by location id,
// and which one each folder was last opened with. Folder keys are file URIs
// with the drive colon percent-encoded.
const char* kStorage = R"({
  "windowsState": {"openedWindows": []},
  "userDataProfiles": [
    {"location": "3140f0a2", "name": "Codex"},
    {"location": "builtin/agents", "name": "Agents", "useDefaultFlags": {"extensions": true}}
  ],
  "profileAssociations": {
    "workspaces": {
      "file:///d%3A/Work/example-service": "3140f0a2",
      "file:///d%3A/Work/other-service": "__default__profile__",
      "file:///d%3A/Work/example-service.worktrees/TICKET-1234-example-feature": "builtin/agents"
    },
    "emptyWindows": {"1793761108469": "3140f0a2"}
  }
})";

void VSCodeProfileTests() {
    Check(FileUriToPath("file:///d%3A/Work/example-service") == L"d:\\Work\\example-service" &&
              FileUriToPath("file:///c%3A/Users/a%20b/x") == L"c:\\Users\\a b\\x" &&
              FileUriToPath("vscode-remote://wsl+ubuntu/home/x").empty(),
          "a recorded folder URI decodes to its Windows path");

    Check(ParseVSCodeProfileForFolder(kStorage, L"d:\\Work\\example-service") == L"Codex" &&
              ParseVSCodeProfileForFolder(kStorage, L"D:\\WORK\\EXAMPLE-SERVICE\\") == L"Codex" &&
              ParseVSCodeProfileForFolder(kStorage,
                                          L"d:\\Work\\example-service.worktrees\\TICKET-1234-example-feature") ==
                  L"Agents",
          "a folder resolves to the VS Code profile it is associated with");
    Check(ParseVSCodeProfileForFolder(kStorage, L"d:\\Work\\other-service").empty() &&
              ParseVSCodeProfileForFolder(kStorage, L"d:\\Work\\never-opened").empty() &&
              ParseVSCodeProfileForFolder(kStorage, L"").empty(),
          "the default profile and an unknown folder resolve to nothing");
    std::vector<std::wstring> names = ParseVSCodeProfileNames(kStorage);
    Check(names.size() == 2 && std::find(names.begin(), names.end(), L"Codex") != names.end() &&
              std::find(names.begin(), names.end(), L"Agents") != names.end(),
          "the profiles VS Code knows are listed by name");
    Check(ParseVSCodeProfileForFolder("", L"d:\\Work\\example-service").empty() &&
              ParseVSCodeProfileForFolder("{\"profileAssociations\":{}}", L"d:\\Work\\example-service").empty() &&
              ParseVSCodeProfileForFolder("{\"userDataProfiles\":[{\"location\":\"x\"}],\"profileAssociations\":"
                                          "{\"workspaces\":{\"file:///d%3A/Work/example-service\":\"x\"}}}",
                                          L"d:\\Work\\example-service")
                  .empty(),
          "missing, empty or nameless VS Code state reports no profile");

    // A folder's own association must be read from the workspaces object
    // itself, not from a same-named key nested somewhere else in the file.
    const char* nested = R"({
      "userDataProfiles": [{"location": "p1", "name": "Codex"}],
      "backupWorkspaces": {"workspaces": {"file:///d%3A/Work/decoy": "p1"}},
      "profileAssociations": {"workspaces": {"file:///d%3A/Work/real": "p1"}}
    })";
    Check(ParseVSCodeProfileForFolder(nested, L"d:\\Work\\real") == L"Codex" &&
              ParseVSCodeProfileForFolder(nested, L"d:\\Work\\decoy").empty(),
          "only profileAssociations decides a folder's profile");

    std::string members = R"({"a": {"nested": 1}, "b": [1, 2], "c": "x"})";
    std::vector<JsonScan::KeyEntry> found = JsonScan::FindObjectMembers(members, 1, members.size() - 1);
    Check(found.size() == 3 && JsonScan::KeyName(members, found[0]) == "a" &&
              JsonScan::KeyName(members, found[1]) == "b" && JsonScan::KeyName(members, found[2]) == "c",
          "object members are enumerated without descending into them");

    std::vector<Profile> saved = g_config.profiles;
    Profile profile;
    profile.type = ProfileType::Codex;
    profile.name = L"Codex";
    profile.configDir = L"C:\\accounts\\codex";
    profile.slot = 3;
    profile.vscodeProfile = L"no-such-vscode-profile-border-test";
    g_config.profiles = {profile};
    Check(ProfileWindowArguments(ProfileId(profile)).empty(),
          "a VS Code profile name VS Code doesn't have is never passed to --profile");
    g_config.profiles[0].vscodeProfile.clear();
    Check(ProfileWindowArguments(ProfileId(g_config.profiles[0])).empty(),
          "an account with no VS Code profile launches without --profile");
    g_config.profiles = saved;
}

// Which evidence decides an externally-opened window's account (see
// ProfileFromExternalEvidence and
// bugs/2026-11-15-folder-vscode-profile-outranked-the-live-lock.md).
void ExternalEvidenceTests() {
    std::vector<Profile> saved = g_config.profiles;
    Profile first;
    first.type = ProfileType::Claude;
    first.name = L"first";
    first.configDir = L"C:\\accounts\\claude-one";
    first.vscodeProfile = L"vs-one";
    first.slot = 1;
    Profile second = first;
    second.name = L"second";
    second.configDir = L"C:\\accounts\\claude-two";
    second.vscodeProfile = L"vs-two";
    second.slot = 2;
    Profile codex;
    codex.type = ProfileType::Codex;
    codex.name = L"codex";
    codex.configDir = L"C:\\accounts\\codex";
    codex.vscodeProfile = L"vs-codex";
    codex.slot = 3;
    g_config.profiles = {first, second, codex};
    std::wstring firstId = ProfileId(first), secondId = ProfileId(second), codexId = ProfileId(codex);

    // Which account "Open in New Window as Last" opens as, and whose icon it
    // carries: the folder's VS Code profile mapped back to a configured
    // account (see LastProfileForFolder, which reads the association itself).
    Check(ProfileForVSCodeProfileName(L"vs-two") == secondId &&
              ProfileForVSCodeProfileName(L"VS-CODEX") == codexId,
          "a VS Code profile name maps back to the account that opens with it");
    Check(ProfileForVSCodeProfileName(L"").empty() && ProfileForVSCodeProfileName(L"vs-unclaimed").empty(),
          "no account, and so no 'as Last' item, for a VS Code profile none claims");

    Check(ProfileFromExternalEvidence(secondId, L"vs-one") == secondId,
          "a live Claude lock outranks the folder's VS Code profile when both name Claude accounts");
    Check(ProfileFromExternalEvidence(secondId, L"") == secondId,
          "a live lock decides when the folder has no VS Code profile");
    Check(ProfileFromExternalEvidence(secondId, L"vs-unclaimed") == secondId,
          "a VS Code profile no account claims leaves the lock deciding");
    Check(ProfileFromExternalEvidence(L"", L"vs-one") == firstId,
          "the folder's VS Code profile decides when no lock names the folder");
    Check(ProfileFromExternalEvidence(firstId, L"vs-codex") == codexId,
          "a Codex folder keeps its account even though the Claude extension left a lock");
    Check(ProfileFromExternalEvidence(L"", L"vs-codex") == codexId, "a Codex folder resolves from its profile alone");
    Check(ProfileFromExternalEvidence(L"", L"").empty(), "no evidence leaves the account unknown");

    // An account switched off (profile_<n>_enabled=false) is offered
    // nowhere, while a window already open on it is still recognized as
    // its -- so nothing on screen changes when it is switched off.
    std::vector<Profile> switchedOff = g_config.profiles;
    switchedOff[1].enabled = false;
    g_config.profiles = switchedOff;
    std::vector<std::wstring> offered = ConfiguredProfileIds();
    Check(offered.size() == 2, "a switched-off account is not offered");
    Check(std::none_of(offered.begin(), offered.end(),
                       [&](const std::wstring& id) { return SameProfile(id, secondId); }),
          "it is the switched-off account that is missing");
    Check(offered.size() == 2 && SameProfile(offered[0], firstId) && SameProfile(offered[1], codexId),
          "the accounts left keep their slot order");
    Check(!ProfileEnabled(secondId) && ProfileEnabled(firstId), "an account knows whether it is switched on");
    Check(ProfileEnabled(L"C:\accounts\nobody"), "an account nothing knows about counts as switched on");
    Check(FindProfile(secondId) != nullptr && ProfileName(secondId) == L"second",
          "a switched-off account is still found by id, so its windows keep their name");
    Check(ProfileForVSCodeProfileName(L"vs-two") == secondId,
          "a window on a switched-off account is still recognized from its VS Code profile");
    Check(ProfileFromExternalEvidence(secondId, L"") == secondId,
          "a live lock still identifies a switched-off account's window");
    g_config.profiles = saved;
}

// The account an unidentified VS Code window is read as (`default_profile`,
// see config.h) -- the selector is the one `--profile` takes, so this is
// mostly about which selectors are accepted and which are refused.
void DefaultWindowProfileTests() {
    std::vector<Profile> savedProfiles = g_config.profiles;
    std::wstring savedDefault = g_config.defaultProfile;
    Profile personal;
    personal.type = ProfileType::Claude;
    personal.name = L"van1";
    personal.key = L"personal";
    personal.configDir = L"C:\\accounts\\claude-one";
    personal.slot = 1;
    Profile work = personal;
    work.name = L"van2";
    work.key = L"work";
    work.configDir = L"C:\\accounts\\claude-two";
    work.slot = 2;
    g_config.profiles = {personal, work};
    std::wstring personalId = ProfileId(personal), workId = ProfileId(work);

    g_config.defaultProfile.clear();
    Check(DefaultWindowProfile().empty(), "no fallback account until default_profile names one");
    g_config.defaultProfile = L"personal";
    Check(DefaultWindowProfile() == personalId, "default_profile takes an account's key");
    g_config.defaultProfile = L"VAN2";
    Check(DefaultWindowProfile() == workId, "default_profile takes an account's name, case ignored");
    g_config.defaultProfile = L"slot:1";
    Check(DefaultWindowProfile() == personalId, "default_profile takes slot:<n>");
    g_config.defaultProfile = L"none";
    Check(DefaultWindowProfile().empty(), "default_profile=none is the same as leaving it unset");
    g_config.defaultProfile = L"nobody";
    Check(DefaultWindowProfile().empty(), "an unknown default_profile falls back to no account");

    // Switched off is refused here for the same reason it is refused a
    // launch: nothing else offers that account either.
    g_config.profiles[0].enabled = false;
    g_config.defaultProfile = L"personal";
    Check(DefaultWindowProfile().empty(), "a switched-off account is not used as the fallback");

    g_config.profiles = savedProfiles;
    g_config.defaultProfile = savedDefault;
}
// Hub item notes (see project_note.h). GetExeDir() is this test exe's own
// throwaway directory, so notes.ini / note_popover.ini here are the test's
// files, not the app's.
// --- CLI (docs/CLI.md) ---------------------------------------------------
//
// The console client and the app share one wire format and one set of
// payload builders, so both sides are covered by exercising those here --
// no pipe, no desktop and no VS Code install needed. What is deliberately
// NOT covered: the pipe transport itself and the launches it ends in, which
// need the running app (see docs/CLI.md's "What the tests cover").

void CliProtocolTests() {
    CliRequest request;
    request.verb = L"open";
    // A value holding the delimiters the format itself uses, plus a path
    // and non-ASCII text: all of it has to survive the round trip, since a
    // folder name or a purpose string can contain any of it.
    request.Set(L"folder", L"D:\\Src\\caf\xE9 \"x\"");
    request.Set(L"purpose", L"line one\nline two\\ttail\r");
    request.Set(L"mode", L"cli");
    CliRequest decoded;
    Check(DecodeCliRequest(EncodeCliRequest(request), decoded), "a request survives encoding");
    Check(decoded.verb == L"open" && decoded.Get(L"folder") == request.Get(L"folder") &&
          decoded.Get(L"purpose") == request.Get(L"purpose") && decoded.Get(L"mode") == L"cli",
          "every request field survives encoding, delimiters included");
    Check(decoded.args.size() == 3, "an escaped newline in a value doesn't forge extra fields");
    Check(decoded.Flag(L"mode") && !decoded.Flag(L"missing"), "a flag is present-and-not-false");
    Check(!DecodeCliRequest("verb=ping\n", decoded), "a request with no version is refused");
    Check(!DecodeCliRequest("version=0\nverb=ping\n", decoded), "a request from another protocol version is refused");
    Check(!DecodeCliRequest("version=1\n", decoded), "a request with no verb is refused");

    CliResponse response;
    response.json = "{\"a\": 1}";
    // Braces, blank lines and a trailing newline in the text part: the
    // length prefix is what keeps them out of the JSON's way.
    response.text = "line\n\n{not json}\n";
    CliResponse back;
    Check(DecodeCliResponse(EncodeCliResponse(response), back) && back.code == kCliOk &&
          back.json == response.json && back.text == response.text,
          "an ok reply keeps its JSON and its text apart");
    response.code = kCliNoProfile;
    response.message = L"no such account \"x\"\nsecond line";
    Check(DecodeCliResponse(EncodeCliResponse(response), back) && back.code == kCliNoProfile &&
          back.message == response.message, "an error reply carries its code and its whole message");
    Check(!DecodeCliResponse("ok\n", back), "a reply cut off before its body is refused");
    Check(!DecodeCliResponse("ok\n9999\n{}", back), "a reply claiming more JSON than it sent is refused");
    Check(!DecodeCliResponse("something else\n0\n", back), "a reply with an unknown status line is refused");

    Check(JsonString(L"a\"b\\c") == "\"a\\\"b\\\\c\"", "JSON quotes quotes and backslashes");
    Check(JsonString(L"a\tb\nc") == "\"a\\tb\\nc\"", "JSON escapes tabs and newlines");
    Check(JsonString(std::wstring(L"a") + wchar_t(1)) == "\"a\\u0001\"", "JSON escapes control characters");
    Check(JsonString(L"caf\xE9") == "\"caf\xC3\xA9\"", "JSON strings go out as UTF-8");
    Check(JsonObject({JsonField(L"a", L"1"), JsonRaw(L"b", "2")}) == "{\"a\": \"1\", \"b\": 2}",
          "an object separates its members without a trailing comma");
    Check(JsonObject({}) == "{}" && JsonArray({}) == "[]", "an empty object and array are still valid JSON");
    Check(CliPipeName().rfind(L"\\\\.\\pipe\\vscode_border.cli.", 0) == 0, "the pipe name is per-user");

    // A folder argument is resolved in the *caller's* working directory.
    // The app's own directory is wherever it was started from, so leaving
    // a relative path for it to resolve would land somewhere else entirely.
    wchar_t here[MAX_PATH] = {};
    GetCurrentDirectoryW(MAX_PATH, here);
    Check(CliAbsolutePath(L".") == here, "a relative folder resolves against the caller's directory");
    Check(CliAbsolutePath(L"").empty(), "no folder stays no folder");
    Check(CliAbsolutePath(L"C:\\Temp\\") == L"C:\\Temp" &&
          CliAbsolutePath(L"C:/Temp") == L"C:\\Temp",
          "a folder is normalised: forward slashes and a trailing separator");
    Check(CliAbsolutePath(L"C:\\") == L"C:\\", "a drive root keeps its separator");
}

void CliConfigTests(const std::wstring& dir) {
    Check(NormalizeProfileKey(L"  Work_1-a  ", 1) == L"work_1-a", "a key is trimmed and lowercased");
    Check(NormalizeProfileKey(L"", 1).empty(), "no key configured means no key");
    Check(NormalizeProfileKey(L"has space", 1).empty() && NormalizeProfileKey(L"slot:2", 1).empty() &&
          NormalizeProfileKey(L"D:\\path", 1).empty() && NormalizeProfileKey(L"caf\xE9", 1).empty(),
          "a key that could be read as something else is refused");
    Check(NormalizeProfileKey(std::wstring(33, L'a'), 1).empty() &&
          NormalizeProfileKey(std::wstring(32, L'a'), 1).size() == 32, "a key is at most 32 characters");

    std::vector<std::wstring> tags = SplitProfileTags(L" Work , private,, work , ");
    Check(tags.size() == 2 && tags[0] == L"work" && tags[1] == L"private",
          "tags are split, lowercased, and stripped of blanks and duplicates");
    Check(SplitProfileTags(L"").empty(), "no tags configured means no tags");

    std::wstring path = dir + L"\\cli-config-test.ini";
    SetEnvironmentVariableW(L"VSCODE_BORDER_USAGE_TEST_ROOT", dir.c_str());
    WriteFileBytes(path,
        "profile_1_type=Claude\nprofile_1_name=Work\nprofile_1_key=Work\n"
        "profile_1_profile_path=%VSCODE_BORDER_USAGE_TEST_ROOT%/cli-a\n"
        "profile_1_purpose=Work repos\nprofile_1_tags=work, Private\n"
        "profile_2_type=Codex\nprofile_2_key=work\n"
        "profile_2_profile_path=%VSCODE_BORDER_USAGE_TEST_ROOT%/cli-b\n"
        "profile_3_type=Claude\nprofile_3_key=bad key\nprofile_3_enabled=false\n"
        "profile_3_profile_path=%VSCODE_BORDER_USAGE_TEST_ROOT%/cli-c\n");
    Config cfg = LoadConfig(path);
    Check(cfg.profiles.size() == 3, "the three test accounts loaded");
    Check(cfg.profiles[0].key == L"work" && cfg.profiles[0].purpose == L"Work repos" &&
          cfg.profiles[0].tags.size() == 2 && cfg.profiles[0].tags[1] == L"private",
          "key, purpose and tags are read from config.ini");
    Check(cfg.profiles[1].key.empty(), "a key another slot already took is dropped, not shared");
    Check(cfg.profiles[2].key.empty(), "an invalid key leaves the account with none");
    Check(ProfileHandle(cfg.profiles[0]) == L"work" && ProfileHandle(cfg.profiles[1]) == L"slot:2",
          "an account with no key answers to its slot");
}

void CliSelectorTests() {
    std::vector<Profile> saved = g_config.profiles;
    Profile work, personal, off, twin;
    work.type = ProfileType::Claude; work.configDir = L"C:\\cli-work"; work.slot = 1;
    work.key = L"work"; work.name = L"Shared"; work.purpose = L"Work repos"; work.tags = {L"work"};
    personal.type = ProfileType::Codex; personal.configDir = L"C:\\cli-personal"; personal.slot = 2;
    personal.name = L"Personal";
    off = work; off.configDir = L"C:\\cli-off"; off.slot = 3; off.key = L"paused"; off.name = L"Paused";
    off.enabled = false;
    twin = personal; twin.configDir = L"C:\\cli-twin"; twin.slot = 4; twin.name = L"Shared";
    g_config.profiles = {work, personal, off, twin};

    std::wstring id, error;
    Check(ResolveProfileSelector(L"", id, error) == kCliOk && id.empty(), "no account named means None");
    Check(ResolveProfileSelector(L"NONE", id, error) == kCliOk && id.empty(), "\"none\" means None");
    Check(ResolveProfileSelector(L" work ", id, error) == kCliOk && id == ProfileId(work), "a key names its account");
    Check(ResolveProfileSelector(L"WORK", id, error) == kCliOk && id == ProfileId(work), "a key ignores case");
    Check(ResolveProfileSelector(L"slot:2", id, error) == kCliOk && id == ProfileId(personal),
          "slot:<n> names the account in that slot");
    Check(ResolveProfileSelector(L"personal", id, error) == kCliOk && id == ProfileId(personal),
          "a configured name names its account");
    Check(ResolveProfileSelector(ProfileId(personal), id, error) == kCliOk && id == ProfileId(personal),
          "the internal id still names its account");
    // "Shared" is both work's name and twin's; work's *key* is what makes
    // it reachable, so a bare "Shared" must resolve to neither.
    Check(ResolveProfileSelector(L"Shared", id, error) == kCliNoProfile && id.empty() &&
          error.find(L"more than one") != std::wstring::npos, "a name two accounts share resolves to neither");
    Check(ResolveProfileSelector(L"paused", id, error) == kCliNoProfile && id.empty() &&
          error.find(L"switched off") != std::wstring::npos, "a switched-off account is refused, not used");
    Check(ResolveProfileSelector(L"nosuch", id, error) == kCliNoProfile && id.empty() && !error.empty(),
          "an unknown account is refused with a reason");
    g_config.profiles = saved;
}

void CliPayloadTests() {
    std::vector<Profile> saved = g_config.profiles;
    Profile work, off;
    work.type = ProfileType::Claude; work.configDir = L"C:\\cli-json-work"; work.slot = 1;
    work.key = L"work"; work.name = L"Work"; work.purpose = L"Work repos \"and\" more";
    work.tags = {L"work", L"private"};
    off = work; off.configDir = L"C:\\cli-json-off"; off.slot = 2; off.key = L"paused"; off.name = L"Paused";
    off.purpose = L""; off.tags = {}; off.enabled = false;
    g_config.profiles = {work, off};

    std::string json = CliProfilesJson(false, false);
    Check(json.find("\"handle\": \"work\"") != std::string::npos &&
          json.find("\"purpose\": \"Work repos \\\"and\\\" more\"") != std::string::npos &&
          json.find("\"tags\": [\"work\", \"private\"]") != std::string::npos,
          "the account listing reports the handle, purpose and tags");
    Check(json.find("\"type\": \"Claude\"") != std::string::npos &&
          json.find("\"enabled\": false") != std::string::npos &&
          json.find("\"has_cli\": true") != std::string::npos,
          "the account listing reports type, enablement and CLI support");
    Check(json.find("cli-json-work") == std::string::npos && json.find("\"account_folder\"") == std::string::npos,
          "no account folder is reported unless it was asked for");
    Check(CliProfilesJson(false, true).find("\"account_folder\": \"C:\\\\cli-json-work\"") != std::string::npos,
          "--include-paths reports the account folder");
    Check(CliProfilesJson(true, false).find("paused") == std::string::npos,
          "--enabled-only leaves out switched-off accounts");
    Check(CliDescribeJson(false).find("\"commands\"") != std::string::npos &&
          CliDescribeJson(false).find("\"fields\"") != std::string::npos &&
          CliDescribeJson(false).find("\"handle\": \"work\"") != std::string::npos,
          "describe carries the commands, the fields and the accounts in one answer");

    // Every command's usage line has to appear whole: it is the syntax a
    // reader is there for, and it was once padded into a fixed column wide
    // enough to truncate the longest two.
    std::wstring described = CliDescribeText();
    Check(described.find(L"vscb profiles list [--json] [--enabled-only] [--include-paths]") != std::wstring::npos &&
          described.find(L"vscb open <folder> [--profile <selector>] [--mode window|cli|both] [--alias <alias>]") !=
              std::wstring::npos &&
          described.find(L"vscb alias set <folder> <alias> [--json]") != std::wstring::npos,
          "describe spells out every command's usage without truncating it");
    Check(CliDescribeJson(false).find("\"alias_key\"") != std::string::npos &&
          CliDescribeJson(false).find("\"previous\"") != std::string::npos &&
          CliDescribeJson(false).find("alias set") != std::string::npos,
          "describe documents the alias commands and the fields they report");

    std::wstring text = CliProfilesText(false);
    Check(text.find(L"HANDLE") != std::wstring::npos && text.find(L"work") != std::wstring::npos &&
          text.find(L"(switched off)") != std::wstring::npos,
          "the human listing shows every account and marks the switched-off ones");
    Check(CliProfileText(off).find(L"(none set)") != std::wstring::npos,
          "an account with no purpose says so rather than showing a blank");
    g_config.profiles.clear();
    Check(CliProfilesText(false).find(L"no assistant accounts are configured") != std::wstring::npos,
          "an empty configuration explains itself instead of printing an empty table");
    Check(CliProfilesJson(false, false) == "{\"profiles\": []}", "an empty configuration is still valid JSON");
    g_config.profiles = saved;
}

// What `vscb alias set` is allowed to be given, and the two pieces of the
// app it leans on: the key a folder's project is filed under (which the
// server works out with FolderAliasKey, exactly as a hub-launched terminal
// does), and the alias store's own listing. The verbs themselves need the
// running app's window state, so they are exercised over the real pipe
// instead -- see docs/CLI.md's Part 5.
void CliAliasTests(const std::wstring& dir) {
    std::wstring alias, error;
    Check(NormalizeCliAlias(L"  Task 42  ", alias, error) && alias == L"Task 42" && error.empty(),
          "an alias is trimmed and otherwise left as the caller wrote it");
    Check(NormalizeCliAlias(L"caf\xE9 \x2014 r\xE9""dige", alias, error) && alias == L"caf\xE9 \x2014 r\xE9""dige",
          "an alias keeps spaces and non-ASCII text, like one typed into the hub");
    Check(!NormalizeCliAlias(L"", alias, error) && alias.empty() && error.find(L"alias clear") != std::wstring::npos,
          "an empty alias is refused and points at the command that removes one");
    Check(!NormalizeCliAlias(L"   \t ", alias, error) && alias.empty(),
          "whitespace alone is as empty as nothing at all");
    Check(!NormalizeCliAlias(L"two\nlines", alias, error) && !NormalizeCliAlias(L"a\tb", alias, error) &&
          error.find(L"control characters") != std::wstring::npos,
          "a newline or tab is refused: the label chip and the alias file are both one line");
    Check(NormalizeCliAlias(std::wstring(kCliAliasMaxChars, L'a'), alias, error) &&
          alias.size() == kCliAliasMaxChars &&
          !NormalizeCliAlias(std::wstring(kCliAliasMaxChars + 1, L'a'), alias, error),
          "an alias is at most kCliAliasMaxChars characters");

    // The key `alias set` files under, for a folder that is not in a git
    // checkout: its own leaf name, which is the label a window on it would
    // carry (see worktree_resolver.h's FolderAliasKey). Built under the
    // system temp folder, not the test directory -- that one sits inside
    // this repo's own checkout, which is the next case.
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    std::wstring folder = std::wstring(temp) + L"alias-folder-test";
    CreateDirectoryW(folder.c_str(), nullptr);
    std::wstring key = FolderAliasKey(folder);
    Check(key == L"alias-folder-test", "a plain folder's project is keyed by the folder's own name");

    // A folder inside a git checkout is keyed by the checkout, not by
    // itself: "<repo> - <branch>". So aliasing a subfolder of a repo names
    // the whole project, which is what the hub shows for it anyway.
    std::wstring insideRepo = FolderAliasKey(dir);
    Check(insideRepo.find(L" - ") != std::wstring::npos && insideRepo != dir.substr(dir.rfind(L'\\') + 1),
          "a folder inside a git checkout is keyed by the repo and branch, not the folder");

    // A git worktree's key names the *main* repo, not the worktree folder:
    // "<main repo> - <branch>", the same label a window on it carries. The
    // main repo's own folder is named in the worktree's ".git" file, so this
    // holds for a worktree VS Code has never opened -- which is exactly what
    // `vscb open --alias` files an alias for, before the window exists.
    std::wstring repoRoot = std::wstring(temp) + L"alias-main-repo";
    std::wstring worktreeParent = std::wstring(temp) + L"alias-main-repo.worktrees";
    std::wstring worktree = worktreeParent + L"\\wt1";
    for (const std::wstring& made : {repoRoot, repoRoot + L"\\.git", repoRoot + L"\\.git\\worktrees",
                                     repoRoot + L"\\.git\\worktrees\\wt1", worktreeParent, worktree}) {
        CreateDirectoryW(made.c_str(), nullptr);
    }
    WriteFileBytes(repoRoot + L"\\.git\\worktrees\\wt1\\HEAD", "ref: refs/heads/TICKET-1234-example\n");
    WriteFileBytes(worktree + L"\\.git", WideToUtf8(L"gitdir: " + repoRoot + L"\\.git\\worktrees\\wt1\n"));
    Check(FolderAliasKey(worktree) == L"alias-main-repo - TICKET-1234-example",
          "a worktree is keyed by the main repo it belongs to, not by its own folder name");

    Check(ResolveAlias(key, L"fallback") == L"fallback", "a project with no alias reads back its raw label");
    SetAlias(key, L"Task 42");
    Check(ResolveAlias(key, L"fallback") == L"Task 42", "an alias set for that key is what the label resolves to");

    SetAlias(L"other-project - main", L"Something Else");
    SetAlias(SessionAliasKey(99), L"Scratch Window");
    std::vector<std::pair<std::wstring, std::wstring>> all = AllPersistedAliases();
    Check(all.size() == 2 && all[0].first == L"alias-folder-test" && all[0].second == L"Task 42" &&
          all[1].first == L"other-project - main",
          "the listing reports every saved alias in key order");
    Check(std::none_of(all.begin(), all.end(),
                       [](const std::pair<std::wstring, std::wstring>& e) { return e.second == L"Scratch Window"; }),
          "a session alias is left out: nothing outside the app can name its window");

    SetAlias(key, L"");
    SetAlias(L"other-project - main", L"");
    ForgetSessionAlias(SessionAliasKey(99));
    Check(AllPersistedAliases().empty() && ResolveAlias(key, L"fallback") == L"fallback",
          "clearing an alias removes it from the store and from the label");
    RemoveDirectoryW(folder.c_str());
    DeleteFileW((worktree + L"\\.git").c_str());
    DeleteFileW((repoRoot + L"\\.git\\worktrees\\wt1\\HEAD").c_str());
    for (const std::wstring& made : {worktree, worktreeParent, repoRoot + L"\\.git\\worktrees\\wt1",
                                     repoRoot + L"\\.git\\worktrees", repoRoot + L"\\.git", repoRoot}) {
        RemoveDirectoryW(made.c_str());
    }
}

void ProjectNoteTests() {
    const std::wstring key = L"[project-a] - D:\\Work\\example-service";
    const std::wstring other = L"[project-b]";

    Check(LoadProjectNote(key).empty(), "a project with no note reads back empty");
    Check(!HasProjectNote(key), "a project with no note has no note");

    // The on-disk format is one line per project, so a note's own newlines
    // have to survive a round trip through it.
    const std::wstring multiline = L"line one\nline two\n\n  indented, with = and a backslash \\ in it";
    Check(SaveProjectNote(key, multiline), "a multiline note saves");
    Check(HasProjectNote(key), "a saved note is reported present");
    Check(LoadProjectNote(key) == multiline, "a multiline note round-trips through notes.ini");

    // Reading comes from the file via a fresh process in real use; here the
    // in-memory cache answers, so check the file really holds it too.
    Check(ReadFileBytes(GetExeDir() + L"\\notes.ini").find("line one") != std::string::npos,
          "the note reaches notes.ini itself");

    Check(SaveProjectNote(other, L"second project"), "a second project's note saves");
    Check(LoadProjectNote(key) == multiline, "saving one project's note leaves another's alone");

    Check(SaveProjectNote(key, L"   \r\n  "), "a whitespace-only note saves");
    Check(LoadProjectNote(key).empty(), "a whitespace-only note clears the note");
    Check(LoadProjectNote(other) == L"second project", "clearing one note leaves another's alone");

    Check(SaveProjectNote(key, L"  trailing and leading  "), "an untrimmed note saves");
    Check(LoadProjectNote(key) == L"trailing and leading", "a note is stored trimmed");

    // A window with no folder open has only a session key, which means a
    // different project on the next run -- its note must stay in memory.
    const std::wstring sessionKey = SessionAliasKey(7);
    Check(SaveProjectNote(sessionKey, L"scratch"), "a no-folder window's note saves");
    Check(LoadProjectNote(sessionKey) == L"scratch", "a no-folder window's note reads back");
    Check(ReadFileBytes(GetExeDir() + L"\\notes.ini").find("scratch") == std::string::npos,
          "a no-folder window's note is never written to notes.ini");
    ForgetSessionNote(sessionKey);
    Check(LoadProjectNote(sessionKey).empty(), "a no-folder window's note is dropped when it is untracked");

    Check(!SaveProjectNote(L"", L"anything"), "a note with no key is refused");

    Check(!LoadNotePopoverSize().found, "the popover size is unset until it is saved");
    SaveNotePopoverSize(640, 420);
    NotePopoverSize size = LoadNotePopoverSize();
    Check(size.found && size.width == 640 && size.height == 420, "the popover size round-trips");
    SaveNotePopoverSize(10, 10);
    size = LoadNotePopoverSize();
    Check(size.width == 640 && size.height == 420, "an unusably small popover size is ignored");
}
// Checklist markers inside a note (see note_editing.h): what the note
// popover reads to decide whether a click landed on a checkbox, and whether
// a line is a list item the keyboard shortcuts continue.
void NoteChecklistTests() {
    Check(!NoteChecklistMarkerAt(L"", 0).found, "an empty line has no checkbox");
    Check(!NoteChecklistMarkerAt(L"plain text", 3).found, "ordinary text has no checkbox");
    Check(!NoteChecklistMarkerAt(L"[ ", 0).found, "a line too short to hold a marker has none");
    Check(!NoteChecklistMarkerAt(L"[ ] here", -1).found, "a negative column finds nothing");

    NoteChecklistMarker open = NoteChecklistMarkerAt(L"[ ] call the vendor back", 0);
    Check(open.found && !open.checked && open.offset == 0, "\"[ ]\" is an unticked item");
    NoteChecklistMarker done = NoteChecklistMarkerAt(L"[x] send the invoice", 0);
    Check(done.found && done.checked && done.offset == 0, "\"[x]\" is a ticked item");
    Check(NoteChecklistMarkerAt(L"[X] shouting", 1).checked, "an upper-case X is ticked too");
    Check(NoteChecklistMarkerAt(L"[ ]", 2).found, "a marker with nothing after it is still an item");

    // A click lands on any of the three characters, and on none of the
    // others: the marker is the whole hit area and nothing beyond it is.
    Check(NoteChecklistMarkerAt(L"[ ] item", 0).found, "a click on '[' finds the marker");
    Check(NoteChecklistMarkerAt(L"[ ] item", 1).found, "a click between the brackets finds the marker");
    Check(NoteChecklistMarkerAt(L"[ ] item", 2).found, "a click on ']' finds the marker");
    Check(!NoteChecklistMarkerAt(L"[ ] item", 3).found, "a click on the space after the marker finds nothing");
    Check(!NoteChecklistMarkerAt(L"[ ] item", 6).found, "a click on the item's text finds nothing");

    // A marker doesn't have to lead the line: it can sit at the end of one,
    // or several can share a line, with any amount of whitespace around.
    NoteChecklistMarker trailing = NoteChecklistMarkerAt(L"ring the vendor back  [ ]", 23);
    Check(trailing.found && !trailing.checked && trailing.offset == 22, "a marker at the end of a line is a checkbox");
    Check(NoteChecklistMarkerAt(L"\tdone?\t[x]\t", 8).found, "tabs around a marker are fine");
    Check(NoteChecklistMarkerAt(L"[x] one [ ] two", 1).checked, "the first of two markers on a line");
    Check(!NoteChecklistMarkerAt(L"[x] one [ ] two", 9).checked, "the second of two markers on a line");
    NoteChecklistMarker second = NoteChecklistMarkerAt(L"[x] one [ ] two", 10);
    Check(second.found && second.offset == 8, "each marker on a line is found at its own offset");

    // The leading marker is what Enter and Ctrl+L work from, so a trailing
    // one must not read as a list item.
    NoteChecklistMarker nested = LeadingNoteChecklistMarker(L"\t  [ ] nested");
    Check(nested.found && nested.offset == 3, "leading whitespace is counted, not stripped");
    Check(LeadingNoteChecklistMarker(L"[x] leads").found, "a marker at the start leads its line");
    Check(!LeadingNoteChecklistMarker(L"ring them back [ ]").found, "a trailing marker does not lead its line");
    Check(!LeadingNoteChecklistMarker(L"   ").found, "a blank line has no leading marker");

    // Anything else between the brackets is text the user wrote, not a
    // checkbox the app should start toggling -- and brackets inside a word
    // aren't one either, whichever character they hold.
    Check(!NoteChecklistMarkerAt(L"[1] see below", 1).found, "a bracketed number is not a checkbox");
    Check(!NoteChecklistMarkerAt(L"[-] maybe", 1).found, "a bracketed dash is not a checkbox");
    Check(!NoteChecklistMarkerAt(L"[xx] twice", 1).found, "two characters between the brackets is not a checkbox");
    Check(!NoteChecklistMarkerAt(L"array[x] = 1", 6).found, "brackets inside a word are not a checkbox");
    Check(NoteChecklistMarkerAt(L"[x]done", 1).found, "text straight after a marker still leaves a checkbox");
    Check(kNoteChecklistMarkerWidth == 3, "the marker is three characters wide");
}
// Note templates (see note_template.h). Same throwaway directory as
// ProjectNoteTests, so note_templates.ini here is the test's own file.
void NoteTemplateTests() {
    Check(LoadNoteTemplates().empty(), "no templates are stored to begin with");
    Check(NoteTemplateBody(L"anything").empty(), "an unknown template has no body");

    std::vector<NoteTemplate> templates;
    templates.push_back({L"Handover", L"## Where I got to\n\n- \n\n## Next\n"});
    templates.push_back({L"Bug", L"Steps:\n1. \nExpected:\nActual:\n"});
    Check(SaveNoteTemplates(templates), "templates save");

    std::vector<NoteTemplate> back = LoadNoteTemplates();
    Check(back.size() == 2, "both templates come back");
    // File order, not sorted: a template added later stays at the end.
    Check(back.size() == 2 && back[0].name == L"Handover" && back[1].name == L"Bug",
          "templates keep the order they were saved in");
    Check(back.size() == 2 && back[0].body == templates[0].body,
          "a multiline template body round-trips through note_templates.ini");
    Check(NoteTemplateBody(L"Bug") == templates[1].body, "a template body is found by name");
    Check(NoteTemplateBody(L"bUg") == templates[1].body, "a template name matches case-insensitively");

    // An entry with nothing usable in it must not become a stored template
    // the picker would show as a blank line.
    std::vector<NoteTemplate> messy = back;
    messy.push_back({L"   ", L"body with no name"});
    messy.push_back({L"Name with no body", L""});
    messy.push_back({L"  Padded  ", L"kept"});
    Check(SaveNoteTemplates(messy), "a set with unusable entries still saves");
    back = LoadNoteTemplates();
    Check(back.size() == 3, "nameless and bodyless entries are dropped");
    Check(NoteTemplateBody(L"Padded") == L"kept", "a template name is stored trimmed");

    // The editor allows a rename onto an existing name; the store has to end
    // up with one template under that name, not two the picker can't tell
    // apart.
    std::vector<NoteTemplate> clashing = back;
    clashing.push_back({L"HANDOVER", L"the later one wins"});
    Check(SaveNoteTemplates(clashing), "a set with a duplicate name saves");
    back = LoadNoteTemplates();
    int handovers = 0;
    for (const NoteTemplate& t : back) {
        if (_wcsicmp(t.name.c_str(), L"Handover") == 0) handovers++;
    }
    Check(handovers == 1, "a duplicate name leaves exactly one template");
    Check(NoteTemplateBody(L"Handover") == L"the later one wins", "the later duplicate replaces the earlier");
    Check(back.size() == 3 && _wcsicmp(back[0].name.c_str(), L"Handover") == 0,
          "a replaced duplicate keeps the original's position rather than moving to the end");
    // The replacement's own spelling wins: retyping a name in a different
    // case is a rename, not a collision to be ignored.
    Check(back.size() == 3 && back[0].name == L"HANDOVER", "a replaced duplicate takes the new name's casing");

    Check(SaveNoteTemplates({}), "clearing every template saves");
    Check(LoadNoteTemplates().empty(), "an empty set reads back empty");
}
// Launched-folder recents (see recents.h). Same throwaway directory as
// ProjectNoteTests, so recents.ini here is the test's own file. The store
// reads the file once, on its first call, so the hand-written file below has
// to be in place before anything else here touches it.
void RecentLaunchTests() {
    // What a file written by hand, or by another version, must survive: a
    // comment, a line with no time, a time that isn't one, a zero time, and
    // one too long to be a FILETIME -- behind the byte-order mark an editor
    // adds, which must not end up part of the first line's path. Paths are in the app's own escaped form
    // (see text_util.h's EscapeTextLine). The two lines with a tail are also
    // the only place the account and kind fields are ever parsed: the store
    // reads the file once and answers from memory afterwards.
    Check(WriteFileBytes(GetExeDir() + L"\\recents.ini",
                         "\xEF\xBB\xBF; a comment\n"
                         "D:\\\\Work\\\\kept=132000000000000000\n"
                         "D:\\\\Work\\\\cli-by-hand=132000000000000001\tcodex:C:\\\\accounts\\\\van3\tcli\n"
                         "D:\\\\Work\\\\window-by-hand=132000000000000002\tclaude:C:\\\\accounts\\\\van1\n"
                         "no-time-here\n"
                         "D:\\\\Work\\\\bad=later\n"
                         "D:\\\\Work\\\\zero=0\n"
                         "D:\\\\Work\\\\huge=99999999999999999999999\n"),
          "a recents.ini can be put in place by hand, byte-order mark and all");

    std::vector<RecentLaunch> back = LoadRecentLaunches();
    Check(back.size() == 3, "only the usable lines are read back");
    Check(back.size() == 3 && back[0].path == L"D:\\Work\\kept", "a recorded launch reads back its path");
    Check(back.size() == 3 && back[0].time == 132000000000000000ULL,
          "a recorded launch carries the time it happened");
    Check(back.size() == 3 && back[0].profile.empty() && back[0].kind == LaunchKind::VSCodeWindow,
          "a line with no tail is a window launch on no account, as every line of an older file is");
    Check(back.size() == 3 && back[1].profile == L"codex:C:\\accounts\\van3" &&
              back[1].kind == LaunchKind::AiCliSession,
          "a line whose second field is cli is a CLI session, account and all");
    Check(back.size() == 3 && back[2].profile == L"claude:C:\\accounts\\van1" &&
              back[2].kind == LaunchKind::VSCodeWindow,
          "a line with an account but no kind is a window launch");

    RecordRecentLaunch(L"");
    Check(LoadRecentLaunches().size() == 3, "a launch with no folder records nothing");

    RecordRecentLaunch(L"D:\\Work\\example-service");
    back = LoadRecentLaunches();
    Check(back.size() == 4 && back[0].path == L"D:\\Work\\example-service",
          "a launched folder is recorded, newest first");
    Check(back.size() == 4 && back[1].path == L"D:\\Work\\kept",
          "an entry already in the file keeps its place behind a new launch");
    Check(back.size() == 4 && back[0].time > back[1].time, "entries are ordered by their times");
    Check(ReadFileBytes(GetExeDir() + L"\\recents.ini").find("example-service") != std::string::npos,
          "the launch reaches recents.ini itself");

    // The menu takes the list in order, so the newest launch has to be first
    // whether or not it was seen before.
    RecordRecentLaunch(L"D:\\Work\\example-web");
    RecordRecentLaunch(L"D:\\Work\\example-service");
    back = LoadRecentLaunches();
    Check(back.size() == 5, "relaunching a recorded folder does not add a second entry");
    Check(back.size() == 5 && back[0].path == L"D:\\Work\\example-service",
          "relaunching a recorded folder moves it back to the front");

    RecordRecentLaunch(L"d:\\work\\EXAMPLE-SERVICE\\");
    back = LoadRecentLaunches();
    Check(back.size() == 5, "the same folder in different case and with a trailing slash is one entry");
    Check(back.size() == 5 && back[0].path == L"d:\\work\\EXAMPLE-SERVICE",
          "a relaunch takes the spelling it was launched with, trailing separator trimmed");

    // A path with a "=" in it must not be cut at the delimiter.
    const std::wstring awkward = L"D:\\Work\\a=b\\c  d";
    RecordRecentLaunch(awkward);
    back = LoadRecentLaunches();
    Check(back.size() == 6 && back[0].path == awkward, "a path containing '=' round-trips through recents.ini");

    // The account a launch ran as, and which of the app's two ways opened
    // it: together they are what the HUD's "as Last" item puts a project
    // back as (see recents.h).
    RecentLaunch last;
    Check(LastLaunchForFolder(L"D:\\Work\\example-service", last) && last.profile.empty() &&
              last.kind == LaunchKind::VSCodeWindow,
          "a launch recorded with neither an account nor a kind is a window launch on no account");
    RecordRecentLaunch(L"D:\\Work\\example-service", L"claude:C:\\accounts\\van1");
    Check(LastLaunchForFolder(L"D:\\Work\\example-service", last) && last.profile == L"claude:C:\\accounts\\van1",
          "the account a folder was launched as reads back");
    Check(LastLaunchForFolder(L"d:\\work\\EXAMPLE-SERVICE\\", last) && last.profile == L"claude:C:\\accounts\\van1",
          "the account is found whatever the case and trailing separator");
    Check(!LastLaunchForFolder(L"D:\\Work\never-launched", last), "a folder never launched remembers nothing");
    Check(ReadFileBytes(GetExeDir() + L"\\recents.ini").find("\tclaude") != std::string::npos,
          "the account reaches recents.ini after a tab");

    // A CLI session has to read back as one: this store is the only record
    // that a project was ever opened that way, so losing the kind would turn
    // every reopen into a window.
    RecordRecentLaunch(L"D:\\Work\\example-service", L"codex:C:\\accounts\\van3", LaunchKind::AiCliSession);
    Check(LastLaunchForFolder(L"D:\\Work\\example-service", last) && last.kind == LaunchKind::AiCliSession &&
              last.profile == L"codex:C:\\accounts\\van3",
          "a CLI session reads back as a CLI session, on the account it ran as");
    Check(ReadFileBytes(GetExeDir() + L"\\recents.ini").find("\tcli\n") != std::string::npos,
          "the kind reaches recents.ini after the account's own tab");
    RecordRecentLaunch(L"D:\\Work\\example-service");
    Check(LastLaunchForFolder(L"D:\\Work\\example-service", last) && last.kind == LaunchKind::VSCodeWindow &&
              last.profile.empty(),
          "opening that folder as a window again clears both the account and the CLI kind");
    // A CLI session started on no account at all still has to read back as a
    // CLI session: the empty account field must not swallow the kind.
    RecordRecentLaunch(L"D:\\Work\\example-web", L"", LaunchKind::AiCliSession);
    Check(LastLaunchForFolder(L"D:\\Work\\example-web", last) && last.kind == LaunchKind::AiCliSession &&
              last.profile.empty(),
          "a CLI session with no account keeps its kind");

    // A Recent submenu configured larger than the store's floor must not be
    // served a store that keeps fewer folders than it asks for.
    Config wide;
    wide.recentFolderCount = 35;
    Config restore = g_config;
    g_config = wide;
    for (int i = 0; i < 40; i++) RecordRecentLaunch(L"D:\\Work\\wide-" + std::to_wstring(i));
    Check(LoadRecentLaunches().size() == 35, "a larger recent_folder_count raises what the store keeps");
    g_config = restore;

    for (int i = 0; i < (int)kMaxRecentLaunches; i++) {
        RecordRecentLaunch(L"D:\\Work\\filler-" + std::to_wstring(i));
    }
    back = LoadRecentLaunches();
    Check(back.size() == kMaxRecentLaunches, "the store keeps at most kMaxRecentLaunches entries");
    Check(back.size() == kMaxRecentLaunches &&
              back[0].path == L"D:\\Work\\filler-" + std::to_wstring(kMaxRecentLaunches - 1),
          "the newest launch is kept and the oldest entries are the ones dropped");
    Check(std::none_of(back.begin(), back.end(),
                       [](const RecentLaunch& r) { return r.path == L"D:\\Work\\kept"; }),
          "a folder pushed out of the store is gone from it");
}

// The merged list the Recent submenu takes (see recents.h's
// RecentProjectFolders). What it reads of VS Code's own records depends on
// the machine, so what is checked here is what has to hold whatever they
// say.
void RecentProjectFolderTests() {
    // A folder launched just now is newer than anything VS Code recorded
    // before, so it has to come first -- which is the whole point of the
    // store: a folder VS Code has never opened still reaches the menu.
    const std::wstring here = GetExeDir();
    RecordRecentLaunch(here);
    std::vector<std::wstring> merged = RecentProjectFolders(10);
    Check(!merged.empty() && _wcsicmp(merged[0].c_str(), here.c_str()) == 0,
          "the folder launched most recently heads the merged list");
    Check(merged.size() <= 10, "the merged list is capped at the count asked for");
    Check(RecentProjectFolders(1).size() == 1, "a cap of one returns one folder");

    for (const std::wstring& path : merged) {
        DWORD attrs = GetFileAttributesW(path.c_str());
        Check(attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY),
              "every folder in the merged list still exists");
        int seen = 0;
        for (const std::wstring& other : merged) {
            if (_wcsicmp(path.c_str(), other.c_str()) == 0) seen++;
        }
        Check(seen == 1, "no folder appears in the merged list twice");
    }

    // A folder the store has but that is gone from disk must not reach the
    // menu, while staying in the store itself.
    const std::wstring gone = here + L"\\no-such-folder";
    RecordRecentLaunch(gone);
    merged = RecentProjectFolders(10);
    Check(std::none_of(merged.begin(), merged.end(),
                       [&](const std::wstring& p) { return _wcsicmp(p.c_str(), gone.c_str()) == 0; }),
          "a recorded folder that no longer exists is left out of the merged list");
    std::vector<RecentLaunch> stored = LoadRecentLaunches();
    Check(!stored.empty() && stored[0].path == gone, "a folder that no longer exists stays in the store");
}

// What the hub remembers across restarts (see hub_items.h): item order and
// each project's palette colour. Same throwaway directory as
// ProjectNoteTests, so hub_items.ini here is the test's own file, and the
// store reads it once, on its first call -- so the hand-written file below
// has to come first.
void HubItemTests() {
    // Behind a byte-order mark, as an editor would leave it: it must not
    // become part of the first line's key.
    Check(WriteFileBytes(GetExeDir() + L"\\hub_items.ini",
                         "\xEF\xBB\xBF; a comment\n"
                         "[project-a] - main=2\n"
                         "[project-b]=\n"
                         "no-equals-sign\n"
                         "[project-c] - dev=not-a-number\n"
                         "[project-d]=4\n"),
          "a hub_items.ini can be put in place by hand, byte-order mark and all");

    std::vector<std::wstring> order = SavedHubItemOrder();
    Check(order.size() == 4, "a line with no usable colour still keeps its place in the order");
    Check(order.size() == 4 && order[0] == L"[project-a] - main" && order[3] == L"[project-d]",
          "the order is the order of the lines");
    Check(SavedHubItemColor(L"[project-a] - main") == 2, "a remembered colour reads back");
    Check(SavedHubItemColor(L"[project-b]") == -1, "a line with no colour remembers none");
    Check(SavedHubItemColor(L"[project-c] - dev") == -1, "a colour that isn't a number is ignored");
    Check(SavedHubItemColor(L"[project-x]") == -1, "a project the file doesn't mention remembers nothing");
    Check(SavedHubItemColor(L"[PROJECT-A] - MAIN") == 2, "a project is matched case-insensitively");
    Check(HubItemColorClaimed(2) && HubItemColorClaimed(4), "the colours in the file are claimed");
    Check(!HubItemColorClaimed(3) && !HubItemColorClaimed(-1), "a colour no project is on is not claimed");

    // A window with no folder open has only a per-run session key, which
    // would match nothing on the next run.
    const std::wstring session = SessionAliasKey(3);
    SaveHubItemColor(session, 1);
    Check(SavedHubItemColor(session) == -1, "a session key is not remembered");
    Check(SavedHubItemOrder().size() == 4, "a session key does not reach the order either");
    SaveHubItemColor(L"", 1);
    Check(SavedHubItemOrder().size() == 4, "an empty key is not remembered");

    SaveHubItemColor(L"[project-b]", 5);
    Check(SavedHubItemColor(L"[project-b]") == 5, "a colour can be filled in for a project that had none");
    Check(SavedHubItemOrder().size() == 4 && SavedHubItemOrder()[1] == L"[project-b]",
          "filling in a colour leaves the project where it was");
    SaveHubItemColor(L"[project-e]", 7);
    order = SavedHubItemOrder();
    Check(order.size() == 5 && order[4] == L"[project-e]", "a project seen for the first time goes on the end");
    Check(ReadFileBytes(GetExeDir() + L"\\hub_items.ini").find("[project-e]=7") != std::string::npos,
          "the remembered colour reaches hub_items.ini itself");

    // A window still loading has no settled key yet, so the hub can't list
    // every open project: the projects the order doesn't mention keep their
    // slots, each closed one after the project it used to follow, which is
    // what restores last run's arrangement as windows settle one by one.
    SaveHubItemOrder({L"[project-d]", L"[project-a] - main", session, L""}, false);
    order = SavedHubItemOrder();
    Check(order.size() == 5, "the projects that aren't listed are kept");
    Check(std::find(order.begin(), order.end(), std::wstring(L"[project-d]")) <
              std::find(order.begin(), order.end(), std::wstring(L"[project-a] - main")),
          "the open projects take the order they were given");
    Check(order.size() == 5 && order[0] == L"[project-d]", "the first open project heads the order");
    // [project-b] and [project-c] followed [project-a] in the file and are
    // not listed, so they stay behind it rather than taking its new slot.
    Check(std::find(order.begin(), order.end(), std::wstring(L"[project-a] - main")) <
              std::find(order.begin(), order.end(), std::wstring(L"[project-b]")),
          "while a window is loading an unlisted project stays after the project it followed");
    Check(SavedHubItemColor(L"[project-d]") == 4 && SavedHubItemColor(L"[project-e]") == 7,
          "reordering keeps every project's colour");

    // With every open project listed, the rest are closed: they go behind
    // the open ones, so opening one again appends its item to the end of
    // the hub instead of dropping it back into the middle of the list.
    SaveHubItemOrder({L"[project-d]", L"[project-a] - main"}, true);
    order = SavedHubItemOrder();
    Check(order.size() == 5 && order[0] == L"[project-d]" && order[1] == L"[project-a] - main",
          "the open projects head the order");
    Check(std::find(order.begin(), order.end(), std::wstring(L"[project-b]")) > order.begin() + 1,
          "a closed project goes behind every open one");
    Check(SavedHubItemColor(L"[project-b]") == 5 && SavedHubItemColor(L"[project-e]") == 7,
          "a closed project keeps its colour");
    // Opening one of them again: it is listed last, as the hub appends it,
    // and the ones still closed fall behind it.
    std::vector<std::wstring> closedTail(order.begin() + 2, order.end());
    SaveHubItemOrder({L"[project-d]", L"[project-a] - main", closedTail[0]}, true);
    order = SavedHubItemOrder();
    Check(order.size() == 5 && order[2] == closedTail[0], "a reopened project keeps the place it was appended to");
    Check(order[3] == closedTail[1] && order[4] == closedTail[2],
          "the projects still closed stay behind it, in their own order");

    // Two windows on one project (a VS Code window and the CLI terminal in
    // its folder) share one key and must not become two entries.
    SaveHubItemOrder({L"[project-d]", L"[project-d]", L"[project-a] - main"}, true);
    order = SavedHubItemOrder();
    Check(std::count(order.begin(), order.end(), std::wstring(L"[project-d]")) == 1,
          "a project listed twice is stored once");

    // The app restarting with windows already open. Each of those windows is
    // adopted separately, so the hub saves the order several times while it
    // can still see only some of them. Those partial saves must leave the
    // stored arrangement exactly as it was -- the hub rebuilds the order it
    // was left in, not the order the windows happened to be adopted in.
    std::vector<std::wstring> base = SavedHubItemOrder();
    Check(base.size() == 5, "the stored arrangement to restore has five projects");
    for (size_t adopted = 1; adopted <= base.size(); adopted++) {
        // What the hub shows at that point: the projects reached so far, in
        // the stored order (ApplyManualOrder puts them there).
        std::vector<std::wstring> shown(base.begin(), base.begin() + (ptrdiff_t)adopted);
        SaveHubItemOrder(shown, false);
    }
    Check(SavedHubItemOrder() == base, "adopting the windows one by one restores the order untouched");
    SaveHubItemOrder(base, true); // the first scan is done and every project is open
    Check(SavedHubItemOrder() == base, "the first honest save after startup changes nothing either");

    // Why that flag has to be honest: claiming the full list while only one
    // project has been reached is what used to rebuild the hub in adoption
    // order -- every project not yet adopted counts as closed and is demoted
    // behind the one that was.
    SaveHubItemOrder({base[4]}, true);
    std::vector<std::wstring> demoted = SavedHubItemOrder();
    Check(demoted.size() == 5 && demoted[0] == base[4] && demoted[1] == base[0],
          "a project left out of a full listing is demoted behind the ones in it");
    SaveHubItemOrder(base, true);
    Check(SavedHubItemOrder() == base, "and the arrangement is restored for the checks below");

    for (int i = 0; i < (int)kMaxHubItems + 10; i++) {
        SaveHubItemColor(L"[filler-" + std::to_wstring(i) + L"]", i % 6);
    }
    Check(SavedHubItemOrder().size() == kMaxHubItems, "the file keeps at most kMaxHubItems projects");
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && std::wstring(argv[1]) == L"app-server") return FixtureServer();
    if (argc == 4 && std::wstring(argv[1]) == L"--check-assignment") {
        HWND window = (HWND)(uintptr_t)wcstoull(argv[2], nullptr, 10);
        std::wstring id;
        return ResolveLaunchedWindowProfile(window, L"", L"", id) && id == argv[3] ? 0 : 1;
    }
    // The test exe is its own data folder: it runs in a fresh temporary
    // directory (see run.ps1), so every path the app resolves under
    // --data-dir lands beside it and is thrown away with it.
    std::wstring dir = GetExeDir();
    SetDataDir(dir);
    ProtocolTests();
    ConfigTests(dir);
    MigrationTests(dir);
    WindowProfileTests(dir);
    ClientTests(dir, dir + L"\\codex_usage_tests.exe");
    CodexStatusTests(dir);
    VSCodeProfileTests();
    ExternalEvidenceTests();
    DefaultWindowProfileTests();
    CliProtocolTests();
    CliConfigTests(dir);
    CliSelectorTests();
    CliPayloadTests();
    CliAliasTests(dir);
    ProjectNoteTests();
    NoteChecklistTests();
    NoteTemplateTests();
    RecentLaunchTests();
    RecentProjectFolderTests();
    HubItemTests();
    auto icon = RenderProfileIcon(L"Example", L"", kProfileIconSize);
    Check(icon.size() == kProfileIconSize * kProfileIconSize &&
          std::any_of(icon.begin(), icon.end(), [](UINT32 pixel) { return pixel != 0; }), "shared profile badge rendering");
    std::cout << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
