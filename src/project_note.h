#pragma once

#include <string>

// Free-text notes the user keeps per hub item, edited in the note popover
// the item's context menu opens (see project_list_hud.cpp's
// ShowNoteEditor).
//
// A note is keyed by the same *alias key* as the item's alias and its drag
// order slot (see label_alias.h): normally the window's raw label, so a
// note follows the folder/repo across window and app restarts. Two tracked
// windows that produce the identical label therefore share one note, just
// as they share one alias.
//
// A window with no folder open has only a session key (SessionAliasKey),
// which means something different on every run -- a note under one is kept
// in memory for as long as that window is tracked and never written to
// notes.ini, since on the next run the same key would belong to an
// unrelated window and its note would show up on the wrong project.

// The note stored for `key`, or an empty string if there is none.
std::wstring LoadProjectNote(const std::wstring& key);

// Whether `key` has a non-empty note.
bool HasProjectNote(const std::wstring& key);

// Stores `note` for `key`, replacing whatever was there; an empty (or
// whitespace-only) `note` removes it. A non-session key is persisted
// immediately to notes.ini next to config.ini, written via a temp file and
// a replacing rename so an interrupted save can't truncate the notes that
// were already there. Returns false if that write failed, so the caller can
// warn rather than let the user believe their text is safe.
bool SaveProjectNote(const std::wstring& key, const std::wstring& note);

// Drops any session note for `key` -- called when its window is untracked.
void ForgetSessionNote(const std::wstring& key);

// The size (whole window, not client area) the user last left the note
// popover at, so it reopens the way they sized it. One size for every
// project, not per note. `found` is false until a size has been saved.
struct NotePopoverSize {
    bool found = false;
    int width = 0;
    int height = 0;
};
NotePopoverSize LoadNotePopoverSize();

// Persists the popover's size to note_popover.ini next to config.ini.
// Ignores a nonsensical size rather than storing one the popover would then
// have to reject on the way back in.
void SaveNotePopoverSize(int width, int height);
