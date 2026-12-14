#include "note_template.h"

#include "file_util.h"
#include "logger.h"
#include "text_util.h"

#include <windows.h>

namespace {

std::wstring GetTemplateFilePath() {
    return GetDataDir() + L"\\note_templates.ini";
}

std::wstring Trim(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return L"";
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

} // namespace

std::vector<NoteTemplate> LoadNoteTemplates() {
    std::vector<NoteTemplate> result;
    std::string content = ReadFileBytes(GetTemplateFilePath());

    size_t pos = 0;
    while (pos <= content.size()) {
        size_t eol = content.find('\n', pos);
        std::string line = content.substr(pos, (eol == std::string::npos ? content.size() : eol) - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (eol == std::string::npos) pos = content.size() + 1;
        else pos = eol + 1;
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;

        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        NoteTemplate t;
        t.name = Trim(UnescapeTextLine(line.substr(0, eq)));
        t.body = UnescapeTextLine(line.substr(eq + 1));
        if (t.name.empty() || t.body.empty()) continue;
        result.push_back(t);
    }
    return result;
}

bool SaveNoteTemplates(const std::vector<NoteTemplate>& templates) {
    // Keep file order, but let a later entry replace an earlier one of the
    // same name in place rather than writing both -- otherwise a rename
    // collision in the editor would persist two templates the picker can't
    // tell apart.
    std::vector<NoteTemplate> keep;
    for (const NoteTemplate& t : templates) {
        NoteTemplate clean;
        clean.name = Trim(t.name);
        clean.body = t.body;
        if (clean.name.empty() || clean.body.empty()) continue;
        bool replaced = false;
        for (NoteTemplate& existing : keep) {
            if (_wcsicmp(existing.name.c_str(), clean.name.c_str()) == 0) {
                existing = clean;
                replaced = true;
                break;
            }
        }
        if (!replaced) keep.push_back(clean);
    }

    std::string out;
    for (const NoteTemplate& t : keep) {
        out += EscapeTextLine(t.name) + "=" + EscapeTextLine(t.body) + "\n";
    }
    if (WriteFileBytesAtomic(GetTemplateFilePath(), out)) return true;
    LogWarn(L"note templates: couldn't write %ls", GetTemplateFilePath().c_str());
    return false;
}

std::wstring NoteTemplateBody(const std::wstring& name) {
    for (const NoteTemplate& t : LoadNoteTemplates()) {
        if (_wcsicmp(t.name.c_str(), name.c_str()) == 0) return t.body;
    }
    return std::wstring();
}
