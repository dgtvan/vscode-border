// vscb.exe -- the console front end other programs drive vscode-border
// through. See docs/CLI.md for the commands and their output.
//
// Deliberately thin: it parses a command line into one request, sends it to
// the running app over a named pipe (cli_protocol.h), prints the reply and
// exits with the app's own status code. It makes no decisions of its own --
// not which account exists, not whether a folder can be opened -- because
// the app is the only process that can answer those, and duplicating the
// answers here is how the two would come to disagree.
//
// A console subsystem exe of its own, rather than a mode of the app:
// vscode_border.exe is built -mwindows, and a GUI-subsystem process cannot
// write to its caller's stdout in a way shells reliably capture or redirect
// (and cmd does not wait for one), which is the whole point of this.

#include "cli_protocol.h"
#include "text_util.h"

#include <windows.h>

#include <string>
#include <vector>

namespace {

const DWORD kDefaultTimeoutMs = 15000;

// stdout as whatever the destination actually is: UTF-16 through the
// console API when it is a console (the console's own code page would
// otherwise mangle non-ASCII folder names), raw UTF-8 bytes when it is a
// pipe or a file, so a caller redirecting the output gets UTF-8 and not the
// machine's ANSI code page.
void WriteStream(DWORD stream, const std::string& utf8) {
    if (utf8.empty()) return;
    HANDLE handle = GetStdHandle(stream);
    if (handle == INVALID_HANDLE_VALUE || !handle) return;
    DWORD mode = 0;
    if (GetConsoleMode(handle, &mode)) {
        std::wstring wide = Utf8ToWide(utf8);
        DWORD written = 0;
        WriteConsoleW(handle, wide.c_str(), (DWORD)wide.size(), &written, nullptr);
        return;
    }
    DWORD written = 0;
    WriteFile(handle, utf8.data(), (DWORD)utf8.size(), &written, nullptr);
}

void Out(const std::string& utf8) { WriteStream(STD_OUTPUT_HANDLE, utf8); }
void Out(const std::wstring& text) { WriteStream(STD_OUTPUT_HANDLE, WideToUtf8(text)); }
void Err(const std::wstring& text) { WriteStream(STD_ERROR_HANDLE, WideToUtf8(L"vscb: " + text + L"\n")); }

const wchar_t* kUsage =
    L"vscb -- drives the running vscode-border app.\n"
    L"\n"
    L"  vscb describe [--json]                      every command, field and account in one answer\n"
    L"  vscb profiles list [--json]                 the assistant accounts and what each is for\n"
    L"  vscb profiles get <account> [--json]        one account\n"
    L"  vscb open <folder> [--profile <account>]    open a working directory as that account\n"
    L"                     [--mode window|cli|both] [--alias <alias>]\n"
    L"  vscb focus <folder>                         bring the window already on that folder forward\n"
    L"  vscb alias set <folder> <alias>             name that folder's project, as the hub's menu does\n"
    L"  vscb alias clear <folder>                   drop its alias, back to \"repo - branch\"\n"
    L"  vscb alias list [--json]                    every alias the app has saved\n"
    L"  vscb windows list [--json]                  what is open now, and each assistant's status\n"
    L"  vscb recents list [--json] [--max <n>]      folders this app has opened, newest first\n"
    L"  vscb ping [--json]                          whether the app is running\n"
    L"\n"
    L"Options:\n"
    L"  --json             print the machine-readable answer instead of the human one\n"
    L"  --enabled-only     profiles list: leave out accounts that are switched off\n"
    L"  --include-paths    also report account folders, which are left out by default\n"
    L"  --alias <alias>    open, alias set: the name to show for that folder's project\n"
    L"  --timeout <secs>   how long to wait for the app (default 15)\n"
    L"\n"
    L"An account is named by its handle (`vscb profiles list` shows them), by its name, by\n"
    L"slot:<n>, or `none` for a window with no assistant.\n"
    L"\n"
    L"Exit codes: 0 ok, 2 bad command line, 3 app not running, 4 no such account,\n"
    L"5 no such folder, 6 launch failed, 7 app busy or version mismatch.\n";

struct Options {
    bool json = false;
    DWORD timeoutMs = kDefaultTimeoutMs;
};

bool IsFlag(const std::wstring& argument) { return argument.rfind(L"--", 0) == 0; }

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::vector<std::wstring> arguments(argv + 1, argv + argc);
    if (arguments.empty() || arguments[0] == L"--help" || arguments[0] == L"-h" || arguments[0] == L"help") {
        Out(std::wstring(kUsage));
        return arguments.empty() ? kCliUsage : kCliOk;
    }
    if (arguments[0] == L"--version") {
        Out(L"vscb, CLI protocol " + std::wstring(kCliProtocolVersion) + L"\n");
        return kCliOk;
    }

    Options options;
    CliRequest request;
    std::vector<std::wstring> words; // the non-flag arguments, in order
    for (size_t i = 0; i < arguments.size(); ++i) {
        const std::wstring& argument = arguments[i];
        if (!IsFlag(argument)) { words.push_back(argument); continue; }
        // The flags that take a value consume the next argument; a value
        // that looks like another flag is a typo, not a value.
        auto value = [&](const wchar_t* name, std::wstring& out) {
            if (i + 1 >= arguments.size() || IsFlag(arguments[i + 1])) {
                Err(std::wstring(name) + L" needs a value");
                return false;
            }
            out = arguments[++i];
            return true;
        };
        if (argument == L"--json") options.json = true;
        else if (argument == L"--enabled-only") request.Set(L"enabled_only", L"1");
        else if (argument == L"--include-paths") request.Set(L"include_paths", L"1");
        // The five that take a value all pass it straight through under
        // the flag's own name, which is the request field's name too.
        else if (argument == L"--profile" || argument == L"--mode" || argument == L"--max" ||
                 argument == L"--folder" || argument == L"--alias") {
            std::wstring given;
            if (!value(argument.c_str(), given)) return kCliUsage;
            // A folder is resolved here, not in the app: the app's working
            // directory is wherever it was started from, so a relative path
            // left for it to resolve would land somewhere the caller never
            // meant (see cli_protocol.h's CliAbsolutePath).
            request.Set(argument.substr(2), argument == L"--folder" ? CliAbsolutePath(given) : given);
        }
        else if (argument == L"--timeout") {
            std::wstring v;
            if (!value(L"--timeout", v)) return kCliUsage;
            long seconds = wcstol(v.c_str(), nullptr, 10);
            if (seconds < 1 || seconds > 600) { Err(L"--timeout must be between 1 and 600 seconds"); return kCliUsage; }
            options.timeoutMs = (DWORD)seconds * 1000;
        } else {
            Err(L"unknown option " + argument + L"; `vscb --help` lists them");
            return kCliUsage;
        }
    }

    // Verb, then whatever positional argument that verb takes. Two-word
    // verbs ("profiles list") are one request verb with a dot, so the app
    // dispatches on a single string.
    std::wstring first = words.empty() ? L"" : words[0];
    std::wstring second = words.size() > 1 ? words[1] : L"";
    auto positional = [&](size_t index) { return words.size() > index ? words[index] : std::wstring(); };
    if (first == L"ping" || first == L"describe") {
        request.verb = first;
    } else if (first == L"profiles" || first == L"windows" || first == L"recents" || first == L"alias") {
        if (second.empty()) { Err(first + L" needs a subcommand; `vscb --help` lists them"); return kCliUsage; }
        request.verb = first + L"." + second;
        if (request.verb == L"profiles.get" && !request.Has(L"profile")) {
            if (positional(2).empty()) {
                Err(L"profiles get needs an account; `vscb profiles list` shows them");
                return kCliUsage;
            }
            request.Set(L"profile", positional(2));
        }
        // `alias set <folder> <alias>` and `alias clear <folder>`: the
        // folder is resolved here like every other folder argument (see
        // CliAbsolutePath), and the alias goes through untouched for the
        // app to check, so one set of rules decides what an alias may be.
        if (request.verb == L"alias.set" || request.verb == L"alias.clear") {
            if (!request.Has(L"folder") && !positional(2).empty())
                request.Set(L"folder", CliAbsolutePath(positional(2)));
            if (!request.Has(L"folder")) {
                Err(L"alias " + second + L" needs a folder");
                return kCliUsage;
            }
            if (request.verb == L"alias.set" && !request.Has(L"alias")) {
                if (positional(3).empty()) {
                    Err(L"alias set needs the name to use, e.g. `vscb alias set D:\\Work\\thing \"Task 42\"`");
                    return kCliUsage;
                }
                request.Set(L"alias", positional(3));
            }
        }
    } else if (first == L"open" || first == L"focus") {
        request.verb = first;
        if (!request.Has(L"folder") && !positional(1).empty())
            request.Set(L"folder", CliAbsolutePath(positional(1)));
        if (first == L"focus" && !request.Has(L"folder")) { Err(L"focus needs a folder"); return kCliUsage; }
    } else {
        Err(L"unknown command " + first + L"; `vscb --help` lists them");
        return kCliUsage;
    }

    // Windows only lets the *foreground* process hand the foreground on.
    // The app is not foreground when it serves this request, so without
    // this its SetForegroundWindow would be refused and the window would
    // flash in the taskbar instead of coming forward. ASFW_ANY rather than
    // the app's pid because that pid isn't known yet, and this process is
    // about to exit either way, so the grant lasts no longer than the call.
    if (request.verb == L"focus") AllowSetForegroundWindow(ASFW_ANY);

    std::string reply;
    int code = kCliOk;
    std::wstring error;
    if (!CliSendRequest(EncodeCliRequest(request), options.timeoutMs, reply, code, error)) {
        if (options.json)
            Out(std::string("{\"error\": {\"code\": ") + (code == kCliNotRunning ? "3" : "7") + ", \"message\": " +
                JsonString(error) + "}}\n");
        else
            Err(error);
        return code;
    }

    CliResponse response;
    if (!DecodeCliResponse(reply, response)) {
        Err(L"vscode_border.exe sent an answer this vscb.exe can't read; rebuild or reinstall both");
        return kCliUnavailable;
    }
    if (options.json) {
        Out(response.json + "\n");
    } else if (response.code == kCliOk) {
        Out(response.text);
    } else {
        Err(response.message);
    }
    return response.code;
}
