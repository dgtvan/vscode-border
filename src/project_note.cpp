#include "project_note.h"

#include "file_util.h"
#include "label_alias.h"
#include "logger.h"
#include "text_util.h"

#include <windows.h>

#include <cstdlib>
#include <map>

namespace {

std::wstring GetNoteFilePath() {
    return GetExeDir() + L"\\notes.ini";
}

std::wstring GetPopoverSizeFilePath() {
    return GetExeDir() + L"\\note_popover.ini";
}

// Smallest size worth storing/restoring -- below this the text box and the
// Close button have nowhere to go.
const int kMinPopoverWidth = 240, kMinPopoverHeight = 160;

std::map<std::wstring, std::wstring> LoadAll() {
    std::map<std::wstring, std::wstring> result;
    std::string content = ReadFileBytes(GetNoteFilePath());

    size_t pos = 0;
    while (pos <= content.size()) {
        size_t eol = content.find('\n', pos);
        std::string line = content.substr(pos, (eol == std::string::npos ? content.size() : eol) - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (eol == std::string::npos) pos = content.size() + 1;
        else pos = eol + 1;
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;

        // One key=note per line, split on the *first* "=" only, both halves
        // escaped (the note's own newlines are "\n" on disk) -- same
        // format as label_aliases.ini, see text_util.h.
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::wstring key = UnescapeTextLine(line.substr(0, eq));
        std::wstring note = UnescapeTextLine(line.substr(eq + 1));
        if (!key.empty() && !note.empty()) result[key] = note;
    }
    return result;
}

// Writes the whole file to "notes.ini.tmp" and renames it over notes.ini.
// A plain in-place rewrite truncates first, so a failure (or the app being
// killed) part-way through would take every other note with it; the rename
// either lands whole or leaves the previous file untouched.
bool SaveAll(const std::map<std::wstring, std::wstring>& all) {
    std::string out;
    for (const auto& entry : all) {
        out += EscapeTextLine(entry.first) + "=" + EscapeTextLine(entry.second) + "\n";
    }
    std::wstring path = GetNoteFilePath();
    std::wstring temp = path + L".tmp";
    if (!WriteFileBytes(temp, out)) return false;
    if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        LogWarn(L"notes: couldn't replace %ls, lastError=%lu", path.c_str(), GetLastError());
        DeleteFileW(temp.c_str());
        return false;
    }
    return true;
}

std::wstring Trim(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return L"";
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::map<std::wstring, std::wstring> g_notes;        // persisted (notes.ini)
std::map<std::wstring, std::wstring> g_sessionNotes; // in-memory only -- see project_note.h
bool g_loaded = false;

void EnsureLoaded() {
    if (!g_loaded) {
        g_notes = LoadAll();
        g_loaded = true;
    }
}

} // namespace

std::wstring LoadProjectNote(const std::wstring& key) {
    EnsureLoaded();
    const auto& notes = IsSessionAliasKey(key) ? g_sessionNotes : g_notes;
    auto it = notes.find(key);
    return it != notes.end() ? it->second : std::wstring();
}

bool HasProjectNote(const std::wstring& key) {
    return !LoadProjectNote(key).empty();
}

bool SaveProjectNote(const std::wstring& key, const std::wstring& note) {
    if (key.empty()) return false;
    EnsureLoaded();
    bool session = IsSessionAliasKey(key);
    auto& notes = session ? g_sessionNotes : g_notes;
    std::wstring trimmed = Trim(note);
    if (trimmed.empty()) notes.erase(key);
    else notes[key] = trimmed;
    return session ? true : SaveAll(g_notes);
}

void ForgetSessionNote(const std::wstring& key) {
    g_sessionNotes.erase(key);
}

NotePopoverSize LoadNotePopoverSize() {
    NotePopoverSize size;
    std::string content = ReadFileBytes(GetPopoverSizeFilePath());
    size_t pos = 0;
    while (pos <= content.size()) {
        size_t eol = content.find('\n', pos);
        std::string line = content.substr(pos, (eol == std::string::npos ? content.size() : eol) - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (eol == std::string::npos) pos = content.size() + 1;
        else pos = eol + 1;
        size_t eq = line.find('=');
        if (line.empty() || line[0] == ';' || line[0] == '#' || eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        int value = atoi(line.substr(eq + 1).c_str());
        if (key == "width") size.width = value;
        else if (key == "height") size.height = value;
    }
    size.found = size.width >= kMinPopoverWidth && size.height >= kMinPopoverHeight;
    return size;
}

void SaveNotePopoverSize(int width, int height) {
    if (width < kMinPopoverWidth || height < kMinPopoverHeight) return;
    NotePopoverSize current = LoadNotePopoverSize();
    if (current.found && current.width == width && current.height == height) return;
    std::string out = "width=" + std::to_string(width) + "\nheight=" + std::to_string(height) + "\n";
    WriteFileBytes(GetPopoverSizeFilePath(), out);
}
