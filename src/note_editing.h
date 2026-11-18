#pragma once

#include <string>

#include <windows.h>

// The editing behaviour the note popover adds to its text box, on top of
// what a Rich Edit (or the plain EDIT it falls back to) does by itself:
//
//  - Checklist items. "[ ]" or "[x]" anywhere in a line is a checkbox, and
//    clicking that three-character marker ticks or unticks it. A marker is
//    stored as those literal characters, so notes.ini stays plain text, a
//    note template can carry a ready-made checklist, and the note reads the
//    same wherever it is pasted.
//  - Enter after a checklist item that *leads* its line starts the next
//    item, and Ctrl+L makes a line into an item or takes the marker off it.
//  - Tab indents, Shift+Tab outdents -- neither control does this on its
//    own here, since the popover is a plain window rather than a dialog --
//    against tab stops half the width the controls use by default (see
//    ApplyNoteTabStops).
//
// This module knows about the text box and nothing else -- not the popover
// around it, not the hub, not which project the note belongs to. The
// popover hands it the messages it hasn't dealt with itself and acts on what
// comes back (see HandleNoteEditMessage).

const int kNoteChecklistMarkerWidth = 3; // "[ ]"
const int kNoteIndentWidth = 4;          // spaces Shift+Tab takes off a space-indented line
// A quarter inch, half of the half-inch tab stop both controls default to.
// A note is an outline of short lines, where the default jump pushes the
// text most of the way across a narrow popover for one level of nesting.
const int kNoteTabWidthTwips = 360;

struct NoteChecklistMarker {
    bool found = false;
    int offset = 0; // characters from the start of the line to the '['
    bool checked = false;
};

// The marker covering `column` in `line` (one line of a note, without its
// break), if there is one -- which is what a click is resolved through, so
// it finds a marker wherever it sits: leading the line, at the end of one,
// or several on the same line.
//
// A marker has to start the line or follow whitespace, so the brackets in
// something like "array[x] = 1" aren't a checkbox; what comes after it is
// not restricted. Anything other than a space or an x between the brackets
// isn't one either, which leaves text like "[1] see below" alone.
NoteChecklistMarker NoteChecklistMarkerAt(const std::wstring& line, int column);

// The marker leading `line`, i.e. the first non-blank thing on it, if it has
// one. This is what the keyboard shortcuts work from: a marker at the end of
// a line of prose is a checkbox to click, but the line isn't a list item to
// continue.
NoteChecklistMarker LeadingNoteChecklistMarker(const std::wstring& line);

// The note's text box: a Rich Edit when Msftedit.dll loaded and a plain
// EDIT otherwise. The two take opposite arguments for some of the messages
// used here, so which one it is travels with the handle.
struct NoteEditBox {
    HWND edit = nullptr;
    bool rich = false;
    HFONT font = nullptr; // what the box draws in, for measuring a marker's cell
};

// Puts `kNoteTabWidthTwips` tab stops on the box. Rich Edit keeps tab stops
// per paragraph, so this has to be applied to the whole text and applied
// again whenever the text is replaced wholesale (a template, an undo) --
// typing inherits the stops of the paragraph it continues, so ordinary
// editing needs nothing.
void ApplyNoteTabStops(const NoteEditBox& box);

struct NoteEditHandled {
    bool handled = false; // the message was consumed: return `result` and don't pass it on
    LRESULT result = 0;
    bool saveNow = false; // the text changed by a deliberate act -- write the note at once
};

// Offers `msg` to the behaviour above: a left-click on a marker, the hand
// cursor over one, Enter, Ctrl+L, Tab and Shift+Tab. Anything else comes
// back unhandled and is the control's own business, so this is called from
// the box's subclass before the original window procedure.
//
// Text goes in through the control rather than being rewritten wholesale,
// so the EN_CHANGE each edit raises reaches the popover and records the step
// for its Undo exactly like typing does.
NoteEditHandled HandleNoteEditMessage(const NoteEditBox& box, UINT msg, WPARAM wParam, LPARAM lParam);
