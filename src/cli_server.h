#pragma once

#include <windows.h>

// The app's side of the CLI (see docs/CLI.md): a named-pipe server that
// lets another program ask this app what assistant accounts it has and to
// open a folder as one of them.
//
// Why the launch goes through the running app at all, rather than the
// console client just running `code` itself: a launch is only a *tracked*
// launch because of state that lives in this process. NoteProfileLaunch
// (assistant_profile.h) pairs the folder with the account for the window
// about to appear, and that record exists only here and only as long as the
// window; the hub item, the border, the focus-trace record, AI-CLI terminal
// adoption (ai_terminal.h) and the recents.ini write are all in-process
// too, and two processes writing that file would race. So the client is a
// front end and nothing more: every request ends in the same call the tray
// or hub menu would have made.
//
// Requests are served on a worker thread but *executed* on the UI thread,
// because everything they call into (tracking, overlays, launches) is
// single-threaded by design. A request that the UI thread can't get to in
// time -- it is showing a modal, say -- is refused rather than left hanging,
// so a caller's script never wedges.

// Starts the server. `owner` is the app's message-only window and `message`
// the WM_APP id it will receive one post per request on, each of which must
// be handed to CliServerHandleRequest. Logs and gives up quietly if the
// pipe can't be created (another instance mid-shutdown still holding it,
// say) -- the app's own work is unaffected, and the client reports the
// absence as "not running".
void CliServerStart(HWND owner, UINT message);

// Stops serving and waits briefly for the worker to finish. Safe to call
// without a successful start.
void CliServerStop();

// Runs one request on the UI thread and releases the worker waiting for it.
// Takes the `lParam` of the posted message; `wParam` is unused.
void CliServerHandleRequest(LPARAM lParam);
