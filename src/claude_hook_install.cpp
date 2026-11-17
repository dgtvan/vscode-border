#include "claude_hook_install.h"

#include "config.h"
#include "file_util.h"
#include "json_scan.h"
#include "logger.h"
#include "text_util.h"

#include <windows.h>

#include <algorithm>

namespace {

std::wstring Tag(const ClaudeHookSpec& spec) {
    return Utf8ToWide(std::string(spec.logTag));
}

// A Claude profile's settings file, where its hooks are configured.
std::wstring SettingsPathOf(const std::wstring& configDir) {
    return configDir + L"\\settings.json";
}

// The exact command string registered for every event. Forward slashes are
// load-bearing, not cosmetic: Claude Code runs hook commands through Git Bash
// when it's installed, which silently eats unquoted backslashes (see
// README.md), so a backslash path here would "install" successfully but never
// actually fire. Quoted only when it has a space, so an existing install's
// command stays the same string.
std::string BuildExpectedCommand(const ClaudeHookSpec& spec) {
    std::wstring script = spec.scriptPath;
    std::replace(script.begin(), script.end(), L'\\', L'/');
    if (script.find(L' ') != std::wstring::npos) script = L"\"" + script + L"\"";
    return WideToUtf8(L"powershell -NoProfile -File " + script);
}

// The script's own file name, with the separator, as it appears at the end of
// one of our command strings: "/claude_status_hook.ps1".
std::string ScriptSuffix(const ClaudeHookSpec& spec) {
    std::wstring path = spec.scriptPath;
    std::replace(path.begin(), path.end(), L'\\', L'/');
    size_t slash = path.rfind(L'/');
    std::wstring name = (slash == std::wstring::npos) ? path : path.substr(slash);
    if (!name.empty() && name.front() != L'/') name = L"/" + name;
    return WideToUtf8(name);
}

// Whether `command` is one this app installed for `spec`, wherever the script
// was at the time: a relocated install, or a profile folder copied from another
// Windows account, whose entries point at a script that isn't this one.
bool IsOwnHookCommand(const ClaudeHookSpec& spec, const std::string& command) {
    const std::string prefix = "powershell -NoProfile -File ";
    if (command.compare(0, prefix.size(), prefix) != 0) return false;
    std::string script = command.substr(prefix.size());
    if (script.size() >= 2 && script.front() == '"' && script.back() == '"')
        script = script.substr(1, script.size() - 2);
    const std::string name = ScriptSuffix(spec);
    return script.size() > name.size() &&
           script.compare(script.size() - name.size(), name.size(), name) == 0;
}

std::vector<std::wstring> LoadManifest(const ClaudeHookSpec& spec) {
    std::vector<std::wstring> result;
    std::string content = ReadFileBytes(spec.manifestPath);
    size_t pos = 0;
    while (pos < content.size()) {
        size_t eol = content.find('\n', pos);
        std::string line = content.substr(pos, (eol == std::string::npos ? content.size() : eol) - pos);
        pos = (eol == std::string::npos) ? content.size() : eol + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        result.push_back(UnescapeTextLine(line));
    }
    return result;
}

void SaveManifest(const ClaudeHookSpec& spec, const std::vector<std::wstring>& settingsPaths) {
    std::string out;
    for (const std::wstring& p : settingsPaths) out += EscapeTextLine(p) + "\n";
    WriteFileBytes(spec.manifestPath, out);
}

// Drills into one hooks-array element (`{"matcher":"","hooks":[{"type":
// "command","command":"..."}]}`) to extract its command string, or "" if the
// element doesn't have this exact shape (e.g. a "type":"http" hook, or anything
// not authored by this app).
std::string ExtractElementCommand(const std::string& content, const JsonScan::Span& element) {
    if (element.end <= element.start || content[element.start] != '{') return "";
    JsonScan::Span elemObj = {true, element.start + 1, element.end - 1};
    JsonScan::KeyEntry hooksKey = JsonScan::FindKeyInObject(content, elemObj.start, elemObj.end, "hooks");
    if (!hooksKey.found || hooksKey.valueStart >= content.size() || content[hooksKey.valueStart] != '[')
        return "";
    JsonScan::Span innerArr = {true, hooksKey.valueStart + 1, hooksKey.valueEnd - 1};
    std::vector<JsonScan::Span> innerElems = JsonScan::FindArrayElements(content, innerArr.start, innerArr.end);
    if (innerElems.empty() || content[innerElems[0].start] != '{') return "";
    JsonScan::Span firstObj = {true, innerElems[0].start + 1, innerElems[0].end - 1};
    JsonScan::KeyEntry cmdKey = JsonScan::FindKeyInObject(content, firstObj.start, firstObj.end, "command");
    if (!cmdKey.found || cmdKey.valueStart >= content.size() || content[cmdKey.valueStart] != '"') return "";
    std::string raw = content.substr(cmdKey.valueStart, cmdKey.valueEnd - cmdKey.valueStart);
    // Our own command strings are a forward-slash path + fixed flags, whose
    // only character that needs JSON escaping is the quote around a path with a
    // space, so undoing \" (and \\) is enough -- this never has to decode an
    // arbitrary JSON string, only recognize its own previously-written one.
    std::string cmd;
    for (size_t i = 1; i + 1 < raw.size(); i++) {
        if (raw[i] == '\\' && i + 2 < raw.size() && (raw[i + 1] == '"' || raw[i + 1] == '\\')) i++;
        cmd += raw[i];
    }
    return cmd;
}

std::string BuildElementJson(const std::string& command, int timeoutSeconds) {
    std::string escaped;
    for (char c : command) {
        if (c == '"' || c == '\\') escaped += '\\';
        escaped += c;
    }
    std::string hook = "{\"type\": \"command\", \"command\": \"" + escaped + "\"";
    if (timeoutSeconds > 0) hook += ", \"timeout\": " + std::to_string(timeoutSeconds);
    hook += "}";
    return "{\"matcher\": \"\", \"hooks\": [" + hook + "]}";
}

struct HooksLocation {
    bool ok = false;
    JsonScan::Span root;
    JsonScan::KeyEntry hooksEntry;
    JsonScan::Span hooksSpan; // content span between "hooks"'s braces
};

// Re-locates the root object and "hooks" key/span after any mutation
// (insert/remove shifts every position after the edit point) -- called after
// every content-changing step below instead of trying to track offset deltas by
// hand.
HooksLocation LocateHooks(const ClaudeHookSpec& spec, std::string& content, const std::wstring& settingsPath) {
    HooksLocation loc;
    loc.root = JsonScan::EnsureRootObject(content);
    loc.hooksEntry = JsonScan::FindKeyInObject(content, loc.root.start, loc.root.end, "hooks");
    if (!loc.hooksEntry.found) return loc; // caller inserts "hooks" itself when needed
    if (loc.hooksEntry.valueStart >= content.size() || content[loc.hooksEntry.valueStart] != '{') {
        LogWarn(L"%ls: %ls's \"hooks\" value isn't an object -- skipping sync", Tag(spec).c_str(),
                settingsPath.c_str());
        return loc;
    }
    loc.hooksSpan = {true, loc.hooksEntry.valueStart + 1, loc.hooksEntry.valueEnd - 1};
    loc.ok = true;
    return loc;
}

// Installs (or removes) one spec's hooks in one profile's settings file.
void SyncSettingsFile(const ClaudeHookSpec& spec, const std::wstring& settingsPath, bool enabled) {
    std::string expectedCommand = BuildExpectedCommand(spec);
    std::string content = ReadFileBytes(settingsPath);
    bool hadBom = content.size() >= 3 && (unsigned char)content[0] == 0xEF &&
                  (unsigned char)content[1] == 0xBB && (unsigned char)content[2] == 0xBF;
    std::string bom = hadBom ? content.substr(0, 3) : "";
    if (hadBom) content.erase(0, 3);

    // A file that exists and is non-empty but has no recognizable JSON object
    // anywhere (hand-edit gone badly wrong, truncated write, etc.) must never
    // be treated as "start fresh" -- EnsureRootObject's synthesize-if-missing
    // fallback would silently discard it on write.
    if (!content.empty() && JsonScan::FindRootObjectOpenBrace(content) == std::string::npos) {
        LogWarn(L"%ls: %ls exists but has no recognizable JSON object -- skipping sync rather than risk "
                L"overwriting it",
                Tag(spec).c_str(), settingsPath.c_str());
        return;
    }

    std::string original = content;

    HooksLocation loc = LocateHooks(spec, content, settingsPath);
    if (!loc.ok && loc.hooksEntry.found) return; // found but malformed -- LocateHooks already warned
    if (!loc.hooksEntry.found) {
        if (!enabled) return; // nothing to install, no "hooks" key to remove from either
        content = JsonScan::InsertIntoObject(content, loc.root.start, loc.root.end, "hooks", "{\n    }");
        loc = LocateHooks(spec, content, settingsPath);
        if (!loc.ok) return;
    }

    for (const ClaudeHookEvent& event : spec.events) {
        std::string eventName = WideToUtf8(event.name);

        JsonScan::KeyEntry eventEntry =
            JsonScan::FindKeyInObject(content, loc.hooksSpan.start, loc.hooksSpan.end, eventName);
        if (!eventEntry.found) {
            if (!enabled) continue;
            content = JsonScan::InsertIntoObject(content, loc.hooksSpan.start, loc.hooksSpan.end, eventName,
                                                 "[\n    ]");
            loc = LocateHooks(spec, content, settingsPath);
            if (!loc.ok) return;
            eventEntry = JsonScan::FindKeyInObject(content, loc.hooksSpan.start, loc.hooksSpan.end, eventName);
        }
        if (eventEntry.valueStart >= content.size() || content[eventEntry.valueStart] != '[') {
            LogWarn(L"%ls: %ls's \"hooks.%ls\" value isn't an array -- skipping this event", Tag(spec).c_str(),
                    settingsPath.c_str(), event.name);
            continue;
        }

        JsonScan::Span arrSpan = {true, eventEntry.valueStart + 1, eventEntry.valueEnd - 1};
        std::vector<JsonScan::Span> elements = JsonScan::FindArrayElements(content, arrSpan.start, arrSpan.end);

        bool alreadyHasExpected = false;
        std::vector<JsonScan::Span> toRemove;
        for (const JsonScan::Span& elem : elements) {
            std::string cmd = ExtractElementCommand(content, elem);
            if (cmd.empty()) continue; // not one of our entries -- e.g. a hook the user added themselves
            if (cmd == expectedCommand) {
                alreadyHasExpected = true;
                if (!enabled) toRemove.push_back(elem);
            } else if (IsOwnHookCommand(spec, cmd)) {
                // A stale entry (see IsOwnHookCommand) -- always replace it,
                // whether installing or uninstalling, since only one (the
                // current) entry should ever be present.
                toRemove.push_back(elem);
            }
        }
        for (auto it = toRemove.rbegin(); it != toRemove.rend(); ++it) {
            content = JsonScan::RemoveArrayElement(content, *it);
        }
        if (!toRemove.empty()) {
            loc = LocateHooks(spec, content, settingsPath);
            if (!loc.ok) return;
        }

        if (enabled && !alreadyHasExpected) {
            eventEntry = JsonScan::FindKeyInObject(content, loc.hooksSpan.start, loc.hooksSpan.end, eventName);
            arrSpan = {true, eventEntry.valueStart + 1, eventEntry.valueEnd - 1};
            content = JsonScan::InsertIntoArray(content, arrSpan.start, arrSpan.end,
                                                BuildElementJson(expectedCommand, event.timeoutSeconds));
            loc = LocateHooks(spec, content, settingsPath);
            if (!loc.ok) return;
        }
    }

    if (content != original) {
        if (!WriteFileBytes(settingsPath, bom + content)) {
            LogWarn(L"%ls: failed to write %ls", Tag(spec).c_str(), settingsPath.c_str());
            return;
        }
        Log(L"%ls: %ls hooks in %ls", Tag(spec).c_str(), enabled ? L"installed/refreshed" : L"removed",
            settingsPath.c_str());
    }
}

} // namespace

void SyncClaudeHooks(const ClaudeHookSpec& spec, bool enabled) {
    // Every profile's settings file while enabled; when disabled, or for a
    // profile since dropped from config.ini, the hooks come out again.
    std::vector<std::wstring> wanted;
    for (const Profile& p : g_config.profiles) {
        if (p.type != ProfileType::Claude) continue;
        DWORD attrs = GetFileAttributesW(p.configDir.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            Log(L"%ls: Claude profile folder %ls doesn't exist (yet) -- no hooks to sync there",
                Tag(spec).c_str(), p.configDir.c_str());
            continue;
        }
        wanted.push_back(SettingsPathOf(p.configDir));
    }
    auto contains = [](const std::vector<std::wstring>& list, const std::wstring& path) {
        return std::any_of(list.begin(), list.end(), [&](const std::wstring& p) {
            return CompareStringOrdinal(p.c_str(), -1, path.c_str(), -1, TRUE) == CSTR_EQUAL;
        });
    };
    std::vector<std::wstring> all = wanted;
    for (const std::wstring& p : LoadManifest(spec)) {
        if (!contains(all, p)) all.push_back(p);
    }
    for (const std::wstring& p : all) SyncSettingsFile(spec, p, enabled && contains(wanted, p));
    SaveManifest(spec, enabled ? wanted : std::vector<std::wstring>());
}
