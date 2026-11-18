#pragma once

#include <string>

#include <windows.h>

// Checklist items inside a hub item's note (see project_note.h): a line
// whose first non-blank characters are "[ ]" or "[x]" is one, and clicking
// that three-character marker ticks or unticks it.
//
// The marker is stored as those literal characters, so notes.ini stays
// plain text, a note template can carry a ready-made checklist, and the
// note reads the same wherever it is pasted.
//
// This module knows about the note's text box and nothing else -- not the
// popover around it, not the hub, not which project the note belongs to.
// The popover hands it the messages it hasn't dealt with itself and acts on
// what comes back (see HandleNoteChecklistMessage).

const int kNoteChecklistMarkerWidth = 3; // "[ ]"

struct NoteChecklistMarker {
    bool found = false;
    int indent = 0; // characters of leading whitespace before '['
    bool checked = false;
};

// Reads `line` (one line of a note, without its break) for a checklist
// marker. Leading spaces/tabs are allowed and reported in `indent`, so a
// continued list can stay indented; anything between the brackets other
// than a space or an x isn't a checkbox, which leaves text like
// "[1] see below" alone.
NoteChecklistMarker FindNoteChecklistMarker(const std::wstring& line);

// The note's text box: a Rich Edit when Msftedit.dll loaded and a plain
// EDIT otherwise. The two take opposite arguments for some of the messages
// used here, so which one it is travels with the handle.
struct NoteChecklistBox {
    HWND edit = nullptr;
    bool rich = false;
    HFONT font = nullptr; // what the box draws in, for measuring a marker's cell
};

struct NoteChecklistHandled {
    bool handled = false; // the message was consumed: return `result` and don't pass it on
    LRESULT result = 0;
    bool saveNow = false; // the text changed by a deliberate act -- write the note at once
};

// Offers `msg` to the checklist behaviour: a left-click on a marker, the
// hand cursor over one, Enter continuing a list, Ctrl+L turning a line into
// an item. Anything else comes back unhandled and is the control's own
// business, so this is called from the box's subclass before the original
// window procedure.
//
// Text goes in through the control rather than being rewritten wholesale,
// so the EN_CHANGE each edit raises reaches the popover and records the step
// for its Undo exactly like typing does.
NoteChecklistHandled HandleNoteChecklistMessage(const NoteChecklistBox& box, UINT msg, WPARAM wParam, LPARAM lParam);
