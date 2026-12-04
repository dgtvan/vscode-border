#include "cli_server.h"

#include "ai_cli.h"
#include "assistant_profile.h"
#include "cli_profiles.h"
#include "cli_protocol.h"
#include "favourites.h"
#include "focus_trace.h"
#include "label_alias.h"
#include "logger.h"
#include "profile_config.h"
#include "project_list_hud.h"
#include "recents.h"
#include "text_util.h"
#include "tracking.h"
#include "vscode_cli.h"
#include "worktree_resolver.h"

#include <sddl.h>

#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

// Long enough for the UI thread to finish an ordinary repaint or menu
// dismissal, short enough that a caller blocked behind a modal dialog gets
// a clear "busy" instead of appearing to hang. The client's own timeout is
// larger, so the refusal is what it sees rather than its own timeout.
const DWORD kUiWaitMs = 5000;

// One request in flight, shared between the worker that is waiting and the
// UI thread that is answering: the worker gives up after kUiWaitMs and
// stops caring, so the UI thread must still have something valid to write
// its answer into.
struct Pending {
    CliRequest request;
    CliResponse response;
    HANDLE done = nullptr;
    ~Pending() { if (done) CloseHandle(done); }
};

HWND g_owner = nullptr;
UINT g_message = 0;
HANDLE g_stop = nullptr;
std::thread g_worker;
ULONGLONG g_started = 0;

std::wstring ExePath() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return path;
}

std::string Integer(long long value) {
    char buffer[32] = {};
    snprintf(buffer, sizeof(buffer), "%lld", value);
    return buffer;
}

// An absolute, trailing-separator-free path, and whether it is a directory
// that exists. Empty input stays empty and counts as valid: an empty VS
// Code window, or a CLI session in the user's profile folder, is a real
// request.
bool ResolveFolderArgument(const std::wstring& folder, std::wstring& out) {
    out.clear();
    if (folder.empty()) return true;
    std::vector<wchar_t> full(MAX_PATH * 4, 0);
    DWORD written = GetFullPathNameW(folder.c_str(), (DWORD)full.size(), full.data(), nullptr);
    if (!written || written >= full.size()) return false;
    out = full.data();
    while (out.size() > 3 && (out.back() == L'\\' || out.back() == L'/')) out.pop_back();
    DWORD attributes = GetFileAttributesW(out.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

const wchar_t* AiStatusName(ClaudeStatus status) {
    return status == ClaudeStatus::Working     ? L"working"
           : status == ClaudeStatus::Attention ? L"attention"
           : status == ClaudeStatus::Waiting   ? L"waiting"
                                               : L"none";
}

// An account as a reply refers to it: enough for the caller to recognize
// which one acted, never its folder. "null" for None.
std::string AccountRefJson(const std::wstring& id) {
    const Profile* profile = id.empty() ? nullptr : FindProfile(id);
    if (!profile) return "null";
    return JsonObject({JsonField(L"handle", ProfileHandle(*profile)), JsonField(L"name", profile->name),
                       JsonField(L"type", ProfileTypeName(profile->type))});
}

std::wstring AccountRefText(const std::wstring& id) {
    const Profile* profile = id.empty() ? nullptr : FindProfile(id);
    if (!profile) return L"no assistant";
    std::wstring text = ProfileHandle(*profile);
    if (!profile->name.empty()) text += L" (" + profile->name + L")";
    return text;
}

// An error carries a JSON body too, so a caller running with --json gets a
// parseable answer whether the command worked or not.
CliResponse Error(int code, const std::wstring& message) {
    CliResponse response;
    response.code = code;
    response.message = message;
    response.json = JsonObject({JsonRaw(L"error", JsonObject({JsonRaw(L"code", Integer(code)),
                                                              JsonField(L"message", message)}))});
    response.text = WideToUtf8(message + L"\n");
    return response;
}

CliResponse Ok(const std::string& json, const std::wstring& text) {
    CliResponse response;
    response.json = json;
    response.text = WideToUtf8(text);
    return response;
}

CliResponse DoPing() {
    long long seconds = (long long)((GetTickCount64() - g_started) / 1000);
    std::wstring text = L"vscode_border.exe is running (pid " + std::to_wstring(GetCurrentProcessId()) + L", up " +
                        std::to_wstring(seconds / 3600) + L"h " + std::to_wstring((seconds / 60) % 60) + L"m), " +
                        std::to_wstring(TrackedWindowCount()) + L" tracked window(s), " +
                        std::to_wstring(g_config.profiles.size()) + L" account(s) configured.\n";
    return Ok(JsonObject({
                  JsonField(L"protocol_version", kCliProtocolVersion),
                  JsonRaw(L"pid", Integer(GetCurrentProcessId())),
                  JsonField(L"exe", ExePath()),
                  JsonRaw(L"uptime_seconds", Integer(seconds)),
                  JsonRaw(L"tracked_windows", Integer((long long)TrackedWindowCount())),
                  JsonRaw(L"profiles", Integer((long long)g_config.profiles.size())),
              }),
              text);
}

CliResponse DoProfilesGet(const CliRequest& request) {
    std::wstring selector = request.Get(L"profile"), id, error;
    int status = ResolveProfileSelector(selector, id, error);
    if (status != kCliOk) return Error(status, error);
    if (id.empty())
        return Error(kCliNoProfile, L"\"none\" isn't a configured account; it means a window with no assistant");
    const Profile* profile = FindProfile(id);
    if (!profile) return Error(kCliNoProfile, L"that account is no longer configured");
    return Ok(JsonObject({JsonRaw(L"profile", CliProfileJson(*profile, request.Flag(L"include_paths")))}),
              CliProfileText(*profile));
}

// Sets (or, with an empty `alias`, clears) the alias of the project at
// `folder`, exactly as the hub's own right-click > Set Alias does, and
// returns the key it was filed under -- empty only when no label can be
// worked out for `folder` at all.
//
// The key is the label a window on that folder would carry, worked out
// without a window by worktree_resolver's FolderAliasKey, which is what
// ApplyLabelForAiTerminal already uses for the same purpose. So an alias
// set here is the same alias the hub sets: it covers the VS Code window and
// the AI CLI terminal on that folder together, and it survives both of them
// closing.
//
// `outPrevious` is whatever alias was in place before, so a caller that
// renames someone else's project can put the user's own name back.
std::wstring ApplyCliAlias(const std::wstring& folder, const std::wstring& alias, std::wstring& outPrevious) {
    outPrevious.clear();
    std::wstring key = FolderAliasKey(folder);
    if (key.empty()) return L"";
    outPrevious = ResolveAlias(key, L"");
    SetAlias(key, alias);
    // A favourite's menu entry stores the label it had when the folder was
    // last seen open, so it has to be told too -- the same call the hub
    // makes when an alias is set from the favourites menu.
    if (IsFavourite(folder)) RefreshFavouriteLabel(folder, alias.empty() ? key : alias, key);
    // Re-derives every tracked window's label and repaints what changed, so
    // the border chip and the hub item show the new name now rather than at
    // the next safety-net rescan.
    RefreshAllLabels();
    Log(L"cli: alias for [%ls] set to [%ls]", key.c_str(), alias.c_str());
    return key;
}

CliResponse DoOpen(const CliRequest& request) {
    std::wstring mode = request.Get(L"mode", L"window");
    if (mode != L"window" && mode != L"cli" && mode != L"both")
        return Error(kCliUsage, L"--mode must be window, cli or both");

    std::wstring folder;
    if (!ResolveFolderArgument(request.Get(L"folder"), folder))
        return Error(kCliNoFolder, L"no such folder: " + request.Get(L"folder"));

    std::wstring id, error;
    int status = ResolveProfileSelector(request.Get(L"profile"), id, error);
    if (status != kCliOk) return Error(status, error);

    // The alias is checked (and set, below) before the launch, so the
    // window carries the name from the moment the app adopts it rather
    // than showing its raw label first and renaming itself a moment later.
    std::wstring alias;
    if (request.Has(L"alias")) {
        if (folder.empty())
            return Error(kCliUsage, L"--alias needs a folder: an empty window's alias belongs to that one "
                                    L"window and nothing outside the app can name it");
        if (!NormalizeCliAlias(request.Get(L"alias"), alias, error)) return Error(kCliUsage, error);
    }
    // Refused rather than silently downgraded: a caller that asked for a
    // terminal session as a particular account would otherwise get a
    // terminal running some other account's assistant.
    if (!id.empty() && mode != L"window" && !AiCliSupported(FindProfile(id)->type))
        return Error(kCliUsage, L"account \"" + request.Get(L"profile") +
                                    L"\" is on an assistant with no terminal CLI; use --mode window");

    // The shim is resolved from the install a VS Code window is actually
    // running, so Stable vs. Insiders follows what is on screen -- see
    // vscode_cli.h's ResolveVSCodeCliShim.
    std::vector<HWND> open = GetTrackedWindows();
    HWND reference = open.empty() ? nullptr : open.front();

    std::wstring aliasKey, previousAlias;
    if (!alias.empty()) {
        aliasKey = ApplyCliAlias(folder, alias, previousAlias);
        if (aliasKey.empty())
            return Error(kCliNoFolder, L"the app can't work out a label for " + folder + L", so it has nothing "
                                       L"to file an alias under");
    }

    bool wantWindow = mode != L"cli", wantCli = mode != L"window";
    bool window = wantWindow && OpenNewVSCodeWindow(reference, folder, L"cli", id);
    bool cli = wantCli && OpenAiCliSession(folder, L"cli", id);
    if ((wantWindow && !window) || (wantCli && !cli))
        return Error(kCliLaunchFailed,
                     L"the app couldn't start that; its log says why (tray menu > Open Log Folder)");

    Log(L"cli: opened [%ls] mode=%ls profile=[%ls]", folder.c_str(), mode.c_str(), id.c_str());
    std::wstring what = mode == L"window" ? L"a new VS Code window"
                        : mode == L"cli"  ? L"an AI CLI session"
                                          : L"a new VS Code window and an AI CLI session";
    std::wstring where = folder.empty() ? L"no folder" : folder;
    return Ok(JsonObject({
                  JsonRaw(L"accepted", JsonBool(true)),
                  JsonField(L"folder", folder),
                  JsonField(L"mode", mode),
                  JsonRaw(L"profile", AccountRefJson(id)),
                  JsonRaw(L"opened_window", JsonBool(window)),
                  JsonRaw(L"opened_cli", JsonBool(cli)),
                  JsonField(L"alias", alias),
                  JsonField(L"alias_key", aliasKey),
                  JsonField(L"previous", previousAlias),
                  JsonField(L"note", L"The window or terminal appears a moment later; `vscb windows list` shows it "
                                     L"once it is there."),
              }),
              L"Opening " + where + L" in " + what + L", as " + AccountRefText(id) + L".\n" +
                  (alias.empty() ? L"" : L"Named " + aliasKey + L" \"" + alias + L"\".\n"));
}

std::string WindowJson(const ProjectListHudEntry& entry) {
    return JsonObject({
        JsonField(L"label", entry.label),
        // `label` alone can't be told apart from a raw label, so both the
        // alias (empty when none is set) and the key it is filed under are
        // reported: a caller that set one needs to be able to read it back.
        JsonField(L"raw_label", entry.rawLabel),
        JsonField(L"alias", ResolveAlias(entry.aliasKey, L"")),
        JsonField(L"alias_key", entry.aliasKey),
        JsonField(L"folder", entry.path),
        JsonField(L"kind", entry.aiTerminal ? L"cli" : L"window"),
        JsonRaw(L"profile", entry.profileKnown ? AccountRefJson(entry.profile) : std::string("null")),
        JsonRaw(L"profile_known", JsonBool(entry.profileKnown)),
        JsonField(L"ai_status", AiStatusName(entry.claudeStatus)),
        JsonRaw(L"empty_window", JsonBool(entry.emptyWindow)),
        JsonRaw(L"loading", JsonBool(entry.loading)),
        JsonRaw(L"hwnd", Integer((long long)(uintptr_t)entry.target)),
    });
}

CliResponse DoWindowsList() {
    std::vector<ProjectListHudEntry> entries = GetTrackedWindowSummaries();
    std::vector<std::string> items;
    std::wstring text = CliColumn(L"LABEL", 24) + CliColumn(L"KIND", 8) + CliColumn(L"ACCOUNT", 16) +
                        CliColumn(L"AI", 11) + L"FOLDER\n";
    for (const ProjectListHudEntry& entry : entries) {
        items.push_back(WindowJson(entry));
        text += CliColumn(entry.label, 24) + CliColumn(entry.aiTerminal ? L"cli" : L"window", 8) +
                CliColumn(entry.profileKnown ? AccountRefText(entry.profile) : L"unknown", 16) +
                CliColumn(AiStatusName(entry.claudeStatus), 11) + (entry.path.empty() ? L"-" : entry.path) + L"\n";
    }
    if (entries.empty()) text += L"(nothing is open)\n";
    return Ok(JsonObject({JsonRaw(L"windows", JsonArray(items))}), text);
}

CliResponse DoFocus(const CliRequest& request) {
    std::wstring folder;
    if (!ResolveFolderArgument(request.Get(L"folder"), folder) || folder.empty())
        return Error(kCliNoFolder, L"no such folder: " + request.Get(L"folder"));

    // A VS Code window wins over a terminal on the same folder: the two
    // carry the same label, and "focus this project" means the editor.
    const ProjectListHudEntry* best = nullptr;
    std::vector<ProjectListHudEntry> entries = GetTrackedWindowSummaries();
    for (const ProjectListHudEntry& entry : entries) {
        if (entry.path.empty() || _wcsicmp(entry.path.c_str(), folder.c_str()) != 0) continue;
        if (!best || (best->aiTerminal && !entry.aiTerminal)) best = &entry;
    }
    if (!best)
        return Ok(JsonObject({JsonRaw(L"focused", JsonBool(false)), JsonField(L"folder", folder),
                              JsonField(L"reason", L"no tracked window has that folder open")}),
                  L"Nothing open on " + folder + L".\n");

    RequestForegroundRestoringIfMinimized(best->target, FocusTargetKind::ExternalWindow, L"cli-focus");
    return Ok(JsonObject({JsonRaw(L"focused", JsonBool(true)), JsonField(L"folder", folder),
                          JsonRaw(L"window", WindowJson(*best))}),
              L"Brought " + best->label + L" to the front.\n");
}

CliResponse DoRecentsList(const CliRequest& request) {
    long max = request.Has(L"max") ? wcstol(request.Get(L"max").c_str(), nullptr, 10) : 0;
    std::vector<std::string> items;
    std::wstring text = CliColumn(L"KIND", 8) + CliColumn(L"ACCOUNT", 16) + L"FOLDER\n";
    for (const RecentLaunch& launch : LoadRecentLaunches()) {
        if (max > 0 && (long)items.size() >= max) break;
        bool exists = GetFileAttributesW(launch.path.c_str()) != INVALID_FILE_ATTRIBUTES;
        const wchar_t* kind = launch.kind == LaunchKind::AiCliSession ? L"cli" : L"window";
        items.push_back(JsonObject({
            JsonField(L"folder", launch.path),
            JsonField(L"kind", kind),
            JsonRaw(L"profile", AccountRefJson(launch.profile)),
            JsonRaw(L"exists", JsonBool(exists)),
        }));
        text += CliColumn(kind, 8) + CliColumn(AccountRefText(launch.profile), 16) + launch.path +
                (exists ? L"" : L"  (gone)") + L"\n";
    }
    if (items.empty()) text += L"(this app hasn't opened anything yet)\n";
    return Ok(JsonObject({JsonRaw(L"recents", JsonArray(items))}), text);
}

CliResponse DoAliasSet(const CliRequest& request) {
    std::wstring folder;
    if (!ResolveFolderArgument(request.Get(L"folder"), folder) || folder.empty())
        return Error(kCliNoFolder, L"no such folder: " + request.Get(L"folder"));

    std::wstring alias, error;
    if (!NormalizeCliAlias(request.Get(L"alias"), alias, error)) return Error(kCliUsage, error);

    std::wstring previous;
    std::wstring key = ApplyCliAlias(folder, alias, previous);
    if (key.empty())
        return Error(kCliNoFolder,
                     L"the app can't work out a label for " + folder + L", so it has nothing to file an alias under");

    std::wstring text = L"Named " + key + L" \"" + alias + L"\".\n";
    if (!previous.empty() && previous != alias) text += L"It was \"" + previous + L"\" before.\n";
    return Ok(JsonObject({
                  JsonField(L"alias", alias),
                  JsonField(L"alias_key", key),
                  JsonField(L"folder", folder),
                  JsonField(L"previous", previous),
              }),
              text);
}

CliResponse DoAliasClear(const CliRequest& request) {
    std::wstring folder;
    if (!ResolveFolderArgument(request.Get(L"folder"), folder) || folder.empty())
        return Error(kCliNoFolder, L"no such folder: " + request.Get(L"folder"));

    std::wstring previous;
    std::wstring key = ApplyCliAlias(folder, L"", previous);
    if (key.empty())
        return Error(kCliNoFolder,
                     L"the app can't work out a label for " + folder + L", so it has no alias filed for it");

    // Exit 0 either way, like `focus`: "there was no alias" is an answer,
    // not a failure, and a caller clearing one it set cannot tell the two
    // apart usefully. `previous` says which happened.
    return Ok(JsonObject({
                  JsonField(L"alias", std::wstring()),
                  JsonField(L"alias_key", key),
                  JsonField(L"folder", folder),
                  JsonField(L"previous", previous),
              }),
              previous.empty() ? key + L" had no alias.\n"
                               : L"Cleared the alias on " + key + L" (it was \"" + previous + L"\").\n");
}

CliResponse DoAliasList() {
    std::vector<std::string> items;
    std::wstring text = CliColumn(L"ALIAS", 24) + L"PROJECT\n";
    for (const auto& entry : AllPersistedAliases()) {
        items.push_back(JsonObject({JsonField(L"alias", entry.second), JsonField(L"alias_key", entry.first)}));
        text += CliColumn(entry.second, 24) + entry.first + L"\n";
    }
    if (items.empty()) text += L"(no project has an alias)\n";
    return Ok(JsonObject({JsonRaw(L"aliases", JsonArray(items))}), text);
}

CliResponse Dispatch(const CliRequest& request) {
    const std::wstring& verb = request.verb;
    bool paths = request.Flag(L"include_paths");
    if (verb == L"ping") return DoPing();
    if (verb == L"describe") return Ok(CliDescribeJson(paths), CliDescribeText());
    if (verb == L"profiles.list") {
        bool enabledOnly = request.Flag(L"enabled_only");
        return Ok(CliProfilesJson(enabledOnly, paths), CliProfilesText(enabledOnly));
    }
    if (verb == L"profiles.get") return DoProfilesGet(request);
    if (verb == L"open") return DoOpen(request);
    if (verb == L"focus") return DoFocus(request);
    if (verb == L"windows.list") return DoWindowsList();
    if (verb == L"recents.list") return DoRecentsList(request);
    if (verb == L"alias.set") return DoAliasSet(request);
    if (verb == L"alias.clear") return DoAliasClear(request);
    if (verb == L"alias.list") return DoAliasList();
    return Error(kCliUsage, L"this app doesn't know the command \"" + verb + L"\"");
}

// Writes `response` and disconnects; the disconnect is what tells the
// client the reply is complete, so it never has to guess a length.
void Answer(HANDLE pipe, const CliResponse& response) {
    std::string text = EncodeCliResponse(response);
    DWORD written = 0;
    WriteFile(pipe, text.data(), (DWORD)text.size(), &written, nullptr);
    FlushFileBuffers(pipe);
    DisconnectNamedPipe(pipe);
}

void ServeOne(HANDLE pipe) {
    // A request is one write ending in a newline, so the read stops there
    // rather than waiting for the client to close -- the client is still
    // holding the connection open to read the reply on it. The size cap is
    // what stops a client that never sends that newline from growing this
    // buffer without limit.
    const size_t kMaxRequestBytes = 64 * 1024;
    std::string request;
    char buffer[4096];
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) || !read) break;
        request.append(buffer, read);
        if (request.back() == '\n' || request.size() > kMaxRequestBytes) break;
    }

    CliRequest decoded;
    if (!DecodeCliRequest(request, decoded)) {
        Answer(pipe, Error(kCliUnavailable,
                           L"this app speaks CLI protocol " + std::wstring(kCliProtocolVersion) +
                               L" and the vscb.exe that called it speaks another; rebuild or reinstall both"));
        return;
    }

    auto pending = std::make_shared<Pending>();
    pending->request = decoded;
    pending->done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!pending->done) {
        Answer(pipe, Error(kCliUnavailable, L"the app couldn't queue the request"));
        return;
    }
    // The UI thread owns this copy and releases it, so the shared state
    // outlives a worker that has stopped waiting for it.
    PostMessageW(g_owner, g_message, 0, (LPARAM)new std::shared_ptr<Pending>(pending));
    if (WaitForSingleObject(pending->done, kUiWaitMs) != WAIT_OBJECT_0) {
        LogWarn(L"cli: the app was too busy to answer \"%ls\" within %lums", decoded.verb.c_str(), kUiWaitMs);
        Answer(pipe, Error(kCliUnavailable, L"the app is busy (a dialog or menu is open); try again"));
        return;
    }
    Answer(pipe, pending->response);
}

// Only this user, plus SYSTEM. A request starts processes carrying this
// user's environment and account folders, so the pipe's default access
// rules -- which grant more than this on some machines -- are not enough.
bool PipeSecurity(SECURITY_ATTRIBUTES& attributes, PSECURITY_DESCRIPTOR& descriptor) {
    HANDLE token = nullptr;
    std::wstring user;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        DWORD size = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &size);
        std::vector<BYTE> buffer(size ? size : 1);
        if (size && GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
            LPWSTR text = nullptr;
            if (ConvertSidToStringSidW(((TOKEN_USER*)buffer.data())->User.Sid, &text)) {
                user = text;
                LocalFree(text);
            }
        }
        CloseHandle(token);
    }
    if (user.empty()) return false;
    std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;" + user + L")";
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
        return false;
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = descriptor;
    attributes.bInheritHandle = FALSE;
    return true;
}

void WorkerLoop() {
    std::wstring name = CliPipeName();
    SECURITY_ATTRIBUTES attributes = {};
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!PipeSecurity(attributes, descriptor)) {
        LogWarn(L"cli: couldn't build the pipe's access rules; the CLI is off for this run");
        return;
    }
    Log(L"cli: serving %ls", name.c_str());
    while (WaitForSingleObject(g_stop, 0) != WAIT_OBJECT_0) {
        HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX,
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, PIPE_UNLIMITED_INSTANCES,
                                       8192, 8192, 0, &attributes);
        if (pipe == INVALID_HANDLE_VALUE) {
            LogWarn(L"cli: couldn't create the pipe, lastError=%lu; the CLI is off for this run", GetLastError());
            break;
        }
        BOOL connected = ConnectNamedPipe(pipe, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
        if (WaitForSingleObject(g_stop, 0) == WAIT_OBJECT_0) { CloseHandle(pipe); break; }
        if (connected) ServeOne(pipe);
        CloseHandle(pipe);
    }
    LocalFree(descriptor);
    Log(L"cli: stopped serving");
}

}  // namespace

void CliServerStart(HWND owner, UINT message) {
    if (g_worker.joinable()) return;
    g_owner = owner;
    g_message = message;
    g_started = GetTickCount64();
    g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_stop) {
        LogWarn(L"cli: couldn't create the stop event; the CLI is off for this run");
        return;
    }
    g_worker = std::thread(WorkerLoop);
}

void CliServerStop() {
    if (!g_worker.joinable()) return;
    // Called on the UI thread, which is also the thread a request in flight
    // is waiting on -- so this join can be held up by one, but only until
    // that wait times out (kUiWaitMs) and the worker answers "busy" and
    // comes back round to the stop event. It cannot deadlock.
    SetEvent(g_stop);
    // The worker is blocked in ConnectNamedPipe; a connection of our own is
    // what wakes it, and it checks the stop event before serving anything.
    HANDLE wake = CreateFileW(CliPipeName().c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0,
                              nullptr);
    if (wake != INVALID_HANDLE_VALUE) CloseHandle(wake);
    g_worker.join();
    CloseHandle(g_stop);
    g_stop = nullptr;
}

void CliServerHandleRequest(LPARAM lParam) {
    std::unique_ptr<std::shared_ptr<Pending>> held((std::shared_ptr<Pending>*)lParam);
    if (!held || !*held) return;
    Pending& pending = **held;
    pending.response = Dispatch(pending.request);
    SetEvent(pending.done);
}
