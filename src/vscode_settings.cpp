#include "vscode_settings.h"
#include "file_util.h"
#include "logger.h"
#include "text_util.h"

#include <windows.h>

#include <algorithm>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace {

// The exact value this app sets/looks for. If this ever changes, README.md
// and window_title.cpp's ParseVSCodeTitle (which is tuned to this exact
// format, and strips the trailing ${appName}) need matching updates.
const char* kDesiredValueJson =
    "\"${activeRepositoryName} - ${activeRepositoryBranchName} - ${folderName} - ${appName}\"";
// What this app used to set, before ${appName} was added: still treated as
// its own value, so an install that set it keeps its ownership (and the
// original it would restore) and just moves on to kDesiredValueJson.
const char* kLegacyValueJson = "\"${activeRepositoryName} - ${activeRepositoryBranchName} - ${folderName}\"";
const char* kWindowTitleKey = "window.title";
// VS Code's own answer to "which profile does a window with no folder
// association open on": without it a new window inherits the last active
// window's profile, which is how a folder ends up pinned to an account it
// was never deliberately opened as. Kept in step with `default_profile`
// (see config.h) so both sides name the same account.
const char* kNewWindowProfileKey = "window.newWindowProfile";

// `text` as a JSON string literal, quotes included.
std::string JsonStringLiteral(const std::wstring& text) {
    std::string utf8 = WideToUtf8(text), out = "\"";
    for (char c : utf8) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if ((unsigned char)c < 0x20) {
            char buf[8];
            sprintf_s(buf, "\\u%04x", (unsigned char)c);
            out += buf;
        } else out += c;
    }
    return out + "\"";
}

struct TargetState {
    bool managed = false;      // true if this app currently owns the key
    bool hadKey = false;       // only meaningful when managed: did a value exist before we set ours?
    std::string originalValueRaw; // raw JSON text (incl. quotes if a string) to restore, if hadKey
    std::string writtenValueRaw;  // what this app last wrote there, so a value of its own that has
                                  // since changed (the fallback account was switched) is still
                                  // recognized as its own and doesn't overwrite originalValueRaw
};

// One VS Code setting this app manages, for one VS Code variant.
struct ManagedSetting {
    std::string stateKey;      // section in the state file
    const char* jsonKey;
    std::string desiredJson;   // what to write when enabling; valid JSON text
    std::vector<std::string> ownValuesJson; // older values this app wrote, still counted as its own
    const wchar_t* what;       // what the setting does, for the log
};

// ---------------------------------------------------------------------------
// Raw file IO
// ---------------------------------------------------------------------------

std::wstring GetStateFilePath() {
    return GetDataDir() + L"\\window_title_state.ini";
}

bool DirectoryExists(const std::wstring& path) {
    DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

// ---------------------------------------------------------------------------
// State file (window_title_state.ini) -- remembers, per VS Code variant,
// whether this app owns window.title and what to restore it to.
// original_value is stored with \\, \n, \r escaped so the file stays
// strictly line-based even though it holds a JSON fragment.
// ---------------------------------------------------------------------------

std::string EscapeForStateLine(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out += c;
    }
    return out;
}

std::string UnescapeStateLine(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char n = s[i + 1];
            if (n == 'n') { out += '\n'; i++; continue; }
            if (n == 'r') { out += '\r'; i++; continue; }
            if (n == '\\') { out += '\\'; i++; continue; }
        }
        out += s[i];
    }
    return out;
}

std::map<std::string, TargetState> LoadState() {
    std::map<std::string, TargetState> states;
    std::string content = ReadFileBytes(GetStateFilePath());
    std::string currentSection;

    size_t pos = 0;
    while (pos <= content.size()) {
        size_t eol = content.find('\n', pos);
        std::string line = content.substr(pos, (eol == std::string::npos ? content.size() : eol) - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (eol == std::string::npos) pos = content.size() + 1;
        else pos = eol + 1;

        if (line.size() >= 2 && line.front() == '[' && line.back() == ']') {
            currentSection = line.substr(1, line.size() - 2);
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos || currentSection.empty()) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        TargetState& st = states[currentSection];
        if (key == "managed") st.managed = (val == "1");
        else if (key == "had_key") st.hadKey = (val == "1");
        else if (key == "original_value") st.originalValueRaw = UnescapeStateLine(val);
        else if (key == "written_value") st.writtenValueRaw = UnescapeStateLine(val);
    }
    return states;
}

void SaveState(const std::map<std::string, TargetState>& states) {
    std::string out;
    for (const auto& entry : states) {
        out += "[" + entry.first + "]\n";
        out += std::string("managed=") + (entry.second.managed ? "1" : "0") + "\n";
        out += std::string("had_key=") + (entry.second.hadKey ? "1" : "0") + "\n";
        out += "original_value=" + EscapeForStateLine(entry.second.originalValueRaw) + "\n";
        out += "written_value=" + EscapeForStateLine(entry.second.writtenValueRaw) + "\n";
    }
    WriteFileBytes(GetStateFilePath(), out);
}

// ---------------------------------------------------------------------------
// Minimal JSONC scanner -- just enough to find/replace/insert/remove one
// top-level key's value in a VS Code settings.json, without disturbing
// anything else (comments, formatting, other keys) in the file.
// ---------------------------------------------------------------------------

struct JsonEntry {
    bool found = false;
    size_t keyStart = 0;   // position of the key's opening quote
    size_t valueStart = 0; // start of the value (whitespace/comments already skipped)
    size_t valueEnd = 0;   // one past the last non-whitespace char of the value
};

size_t SkipWhitespaceAndComments(const std::string& s, size_t i) {
    size_t n = s.size();
    while (i < n) {
        char c = s[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { i++; continue; }
        if (c == '/' && i + 1 < n && s[i + 1] == '/') {
            i += 2;
            while (i < n && s[i] != '\n') i++;
            continue;
        }
        if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
            i = (i + 1 < n) ? i + 2 : n;
            continue;
        }
        break;
    }
    return i;
}

// Scans a JSON value starting at `start` (whitespace/comments already
// skipped by the caller). Returns the trimmed exclusive end of the value --
// stops at a comma or closing bracket that belongs to the *containing*
// structure, without consuming it.
size_t FindValueEnd(const std::string& s, size_t start) {
    size_t n = s.size();
    size_t i = start;
    int depth = 0;
    size_t lastNonWs = start;
    while (i < n) {
        char c = s[i];
        if (c == '/' && i + 1 < n && s[i + 1] == '/') {
            i += 2;
            while (i < n && s[i] != '\n') i++;
            continue;
        }
        if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
            i = (i + 1 < n) ? i + 2 : n;
            continue;
        }
        if (c == '"') {
            i++;
            while (i < n) {
                if (s[i] == '\\') { i += 2; continue; }
                if (s[i] == '"') { i++; break; }
                i++;
            }
            lastNonWs = i;
            continue;
        }
        if (c == '{' || c == '[') { depth++; i++; lastNonWs = i; continue; }
        if (c == '}' || c == ']') {
            if (depth == 0) break;
            depth--; i++; lastNonWs = i; continue;
        }
        if (c == ',' && depth == 0) break;
        if (!(c == ' ' || c == '\t' || c == '\r' || c == '\n')) lastNonWs = i + 1;
        i++;
    }
    return lastNonWs;
}

// Finds the first `{` not inside a string/comment -- the root object's open
// brace. Returns std::string::npos if none exists (empty/missing file).
size_t FindRootObjectOpenBrace(const std::string& s) {
    size_t i = 0, n = s.size();
    while (i < n) {
        char c = s[i];
        if (c == '/' && i + 1 < n && s[i + 1] == '/') {
            i += 2;
            while (i < n && s[i] != '\n') i++;
            continue;
        }
        if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
            i = (i + 1 < n) ? i + 2 : n;
            continue;
        }
        if (c == '{') return i;
        i++;
    }
    return std::string::npos;
}

// Finds `"key": <value>` directly inside the root object (depth 1) --
// ignores matches inside comments, strings, or nested objects/arrays.
JsonEntry FindTopLevelKey(const std::string& content, const std::string& key) {
    JsonEntry result;
    int depth = 0;
    size_t i = 0, n = content.size();
    std::string quotedKey = "\"" + key + "\"";

    while (i < n) {
        char c = content[i];
        if (c == '/' && i + 1 < n && content[i + 1] == '/') {
            i += 2;
            while (i < n && content[i] != '\n') i++;
            continue;
        }
        if (c == '/' && i + 1 < n && content[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(content[i] == '*' && content[i + 1] == '/')) i++;
            i = (i + 1 < n) ? i + 2 : n;
            continue;
        }
        if (c == '"') {
            size_t stringStart = i;
            i++;
            while (i < n) {
                if (content[i] == '\\') { i += 2; continue; }
                if (content[i] == '"') { i++; break; }
                i++;
            }
            if (depth == 1 && content.compare(stringStart, i - stringStart, quotedKey) == 0) {
                size_t j = SkipWhitespaceAndComments(content, i);
                if (j < n && content[j] == ':') {
                    j = SkipWhitespaceAndComments(content, j + 1);
                    result.found = true;
                    result.keyStart = stringStart;
                    result.valueStart = j;
                    result.valueEnd = FindValueEnd(content, j);
                    return result;
                }
            }
            continue;
        }
        if (c == '{' || c == '[') { depth++; i++; continue; }
        if (c == '}' || c == ']') { depth--; i++; continue; }
        i++;
    }
    return result;
}

// Removes a top-level `"key": <value>` span, plus whichever adjacent comma
// keeps the object valid, plus the indentation/newline the entry occupied
// -- so the result looks like the entry was never there, not like a blank
// line was left behind.
std::string RemoveTopLevelKey(const std::string& content, const JsonEntry& entry) {
    size_t removeStart = entry.keyStart;
    size_t removeEnd = entry.valueEnd;

    size_t j = SkipWhitespaceAndComments(content, removeEnd);
    bool ateTrailingComma = false;
    if (j < content.size() && content[j] == ',') {
        removeEnd = j + 1;
        ateTrailingComma = true;
    }

    while (removeStart > 0 && (content[removeStart - 1] == ' ' || content[removeStart - 1] == '\t')) removeStart--;

    if (ateTrailingComma) {
        // Eat the newline that started this entry's own line too, so the
        // following entry's newline becomes the sole separator instead of
        // leaving a blank line behind.
        if (removeStart > 0 && content[removeStart - 1] == '\n') {
            removeStart--;
            if (removeStart > 0 && content[removeStart - 1] == '\r') removeStart--;
        }
    } else {
        // Last entry in the object -- eat a preceding comma (if any),
        // through the whitespace that separated it from this entry, so the
        // new last entry doesn't end with a dangling comma.
        size_t k = removeStart;
        while (k > 0 && (content[k - 1] == ' ' || content[k - 1] == '\t' ||
                         content[k - 1] == '\r' || content[k - 1] == '\n')) {
            k--;
        }
        if (k > 0 && content[k - 1] == ',') removeStart = k - 1;
    }
    return content.substr(0, removeStart) + content.substr(removeEnd);
}

std::string InsertTopLevelKey(std::string content, const std::string& key, const std::string& valueJson) {
    size_t brace = FindRootObjectOpenBrace(content);
    if (brace == std::string::npos) {
        content = "{\n}\n";
        brace = 0;
    }

    size_t afterBrace = SkipWhitespaceAndComments(content, brace + 1);
    bool emptyObject = afterBrace < content.size() && content[afterBrace] == '}';
    // No trailing newline in the insertion itself -- whatever already
    // follows the opening brace (another entry's own leading newline, or
    // the closing brace) provides it, keeping existing formatting intact.
    std::string insertion = "\n    \"" + key + "\": " + valueJson + (emptyObject ? "" : ",");
    content.insert(brace + 1, insertion);
    return content;
}

// ---------------------------------------------------------------------------
// Per-target apply
// ---------------------------------------------------------------------------

// Applies `enable` to one settings.json's text (`content`, BOM and all) and
// to its entry in `states`. True if `content` changed and needs writing back.
bool ApplyToContent(std::map<std::string, TargetState>& states, const ManagedSetting& setting, bool enable,
                    std::string& content) {
    bool hadBom = content.size() >= 3 && (unsigned char)content[0] == 0xEF &&
                  (unsigned char)content[1] == 0xBB && (unsigned char)content[2] == 0xBF;
    std::string bom = hadBom ? content.substr(0, 3) : "";
    std::string body = hadBom ? content.substr(3) : content;

    JsonEntry entry = FindTopLevelKey(body, setting.jsonKey);
    std::string currentRaw = entry.found ? body.substr(entry.valueStart, entry.valueEnd - entry.valueStart) : "";

    TargetState& st = states[setting.stateKey];
    // Whether what the file holds now is this app's own writing: the value
    // it last wrote, or one of the values it used to write.
    bool ours = st.managed && entry.found &&
                (currentRaw == st.writtenValueRaw || currentRaw == setting.desiredJson ||
                 std::find(setting.ownValuesJson.begin(), setting.ownValuesJson.end(), currentRaw) !=
                     setting.ownValuesJson.end());
    bool changed = false;

    if (enable) {
        if (entry.found && currentRaw == setting.desiredJson) {
            // Already exactly what we want -- ours, or coincidentally the
            // user's own. Either way there is nothing to write.
            if (st.managed) st.writtenValueRaw = currentRaw;
            return false;
        }
        if (ours) {
            // Ours from before: keep the original it would restore.
            Log(L"vscode_settings: [%hs] updating %hs from this app's older value", setting.stateKey.c_str(),
                setting.jsonKey);
        } else {
            st.managed = true;
            st.hadKey = entry.found;
            st.originalValueRaw = currentRaw;
            Log(L"vscode_settings: [%hs] %ls -- set %hs (previously %ls)", setting.stateKey.c_str(), setting.what,
                setting.jsonKey, entry.found ? L"had a value" : L"was unset");
        }
        st.writtenValueRaw = setting.desiredJson;
        body = entry.found
            ? body.substr(0, entry.valueStart) + setting.desiredJson + body.substr(entry.valueEnd)
            : InsertTopLevelKey(body, setting.jsonKey, setting.desiredJson);
        changed = true;
    } else {
        if (!st.managed) return false; // this app never took ownership here -- nothing to restore
        if (!ours) {
            Log(L"vscode_settings: [%hs] %hs changed externally since we set it -- leaving as-is, "
                L"dropping ownership",
                setting.stateKey.c_str(), setting.jsonKey);
        } else if (st.hadKey) {
            body = body.substr(0, entry.valueStart) + st.originalValueRaw + body.substr(entry.valueEnd);
            changed = true;
            Log(L"vscode_settings: [%hs] no longer %ls -- restored the original %hs", setting.stateKey.c_str(),
                setting.what, setting.jsonKey);
        } else {
            body = RemoveTopLevelKey(body, entry);
            changed = true;
            Log(L"vscode_settings: [%hs] no longer %ls -- removed %hs (didn't exist before)",
                setting.stateKey.c_str(), setting.what, setting.jsonKey);
        }
        st.managed = false;
        st.hadKey = false;
        st.originalValueRaw.clear();
        st.writtenValueRaw.clear();
    }

    if (changed) content = bom + body;
    return changed;
}

// `userDir` is a VS Code "User" settings folder on Windows; does nothing if
// it doesn't exist (that VS Code variant isn't installed).
void ApplyToWindowsDir(std::map<std::string, TargetState>& states, const std::wstring& userDir,
                       const ManagedSetting& setting, bool enable) {
    if (!DirectoryExists(userDir)) return;
    std::wstring settingsPath = userDir + L"\\settings.json";
    std::string content = ReadFileBytes(settingsPath);
    if (ApplyToContent(states, setting, enable, content)) WriteFileBytes(settingsPath, content);
}

// Both VS Code variants' User folders, by the state-file section each is
// recorded under. Insiders keeps its own settings.json and its own state.
std::vector<std::pair<std::string, std::wstring>> UserDirs() {
    wchar_t appDataBuf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"APPDATA", appDataBuf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        Log(L"vscode_settings: %%APPDATA%% not available");
        return {};
    }
    std::wstring appData(appDataBuf);
    return {{"Code", appData + L"\\Code\\User"}, {"CodeInsiders", appData + L"\\Code - Insiders\\User"}};
}

} // namespace

void SyncWindowTitleSetting(bool enableLabel) {
    std::map<std::string, TargetState> states = LoadState();
    for (const auto& dir : UserDirs()) {
        ManagedSetting setting;
        setting.stateKey = dir.first;
        setting.jsonKey = kWindowTitleKey;
        setting.desiredJson = kDesiredValueJson;
        setting.ownValuesJson = {kLegacyValueJson};
        setting.what = L"showing the repo/branch label";
        ApplyToWindowsDir(states, dir.second, setting, enableLabel);
    }
    SaveState(states);
}

void SyncNewWindowProfileSetting(const std::wstring& vscodeProfileName) {
    std::map<std::string, TargetState> states = LoadState();
    for (const auto& dir : UserDirs()) {
        ManagedSetting setting;
        // A section of its own per variant, so this key's ownership is
        // tracked apart from window.title's in the same state file.
        setting.stateKey = dir.first + ":" + kNewWindowProfileKey;
        setting.jsonKey = kNewWindowProfileKey;
        setting.desiredJson = JsonStringLiteral(vscodeProfileName);
        setting.what = L"pinning new windows to the fallback account's VS Code profile";
        ApplyToWindowsDir(states, dir.second, setting, !vscodeProfileName.empty());
    }
    SaveState(states);
}
