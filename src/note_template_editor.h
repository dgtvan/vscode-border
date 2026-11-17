#pragma once

#include <windows.h>

// The window behind tray > "Note Templates...": manages the reusable note
// bodies in note_template.h -- a list of the stored templates, a name box
// and a body box for the selected one, and New / Delete / Save.
//
// Unlike the note popover itself (see project_list_hud.h), edits here are
// not saved as you type: a template is shared by every project, and its name
// is its identity, so a half-typed rename shouldn't become the stored state.
// Save commits; switching template or closing with unsaved edits asks first,
// so nothing is lost without being offered.

// Opens the editor, or brings the already-open one to the front. Only one
// exists at a time. `owner` is used for the message boxes it may show.
void ShowNoteTemplateEditor(HINSTANCE hInstance, HWND owner);

// Closes it if it's open -- called when the app shuts down, so its window
// goes away with everything else.
void CloseNoteTemplateEditor();

// Give every message from the app's own loop to this before dispatching it.
// True means the editor's dialog manager consumed it -- which is what makes
// Tab move between its controls, the arrow keys work in its list, Enter
// save and Escape close. The app has no dialog of its own, so without this
// hook the editor's keyboard handling would be dead. False for anything that
// isn't the editor's.
bool NoteTemplateEditorHandlesMessage(MSG* msg);
