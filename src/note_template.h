#pragma once

#include <string>
#include <vector>

// Reusable bodies of text the user can drop into a hub item's note (see
// project_note.h): a standing checklist, a handover format, whatever shape
// they keep retyping. Offered by the "Template" button on the note popover,
// and managed from tray > "Note Templates..." (see note_template_editor.h).
//
// Persisted in note_templates.ini next to config.ini, one escaped
// `name=body` line each (the same line format as notes.ini, see
// text_util.h), in the order they appear in the file -- which is the order
// they are listed in, so a template added later stays at the end rather
// than jumping around a sorted list.
struct NoteTemplate {
    std::wstring name; // what the picker and the editor's list show; unique, trimmed, never empty
    std::wstring body; // the text put into the note
};

// Every stored template, in file order. Lines without a name or a body are
// skipped, so a hand-edited file can't produce a nameless entry.
std::vector<NoteTemplate> LoadNoteTemplates();

// Replaces the stored set with `templates`, in this order. Entries with an
// empty name (after trimming) or an empty body are dropped, and if two share
// a name the later one wins, so what comes back from LoadNoteTemplates is
// always a usable set. Written via a temp file and a replacing rename, so an
// interrupted save can't truncate the templates that were already there.
// Returns false (and logs) if the write failed.
bool SaveNoteTemplates(const std::vector<NoteTemplate>& templates);

// The body stored under `name`, or an empty string if there is no such
// template. Names match case-insensitively, as the editor treats them.
std::wstring NoteTemplateBody(const std::wstring& name);
