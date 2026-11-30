#pragma once

#include <windows.h>

#include <string>

// Hub-launched AI CLI terminals, as tracked windows.
//
// An AI CLI launch (see ai_cli.h) starts a terminal this app knows
// everything about -- which account it runs as and which folder it runs in
// -- but the window it ends up in is not this app's child: `wt.exe` is a
// stub that hands the request to an already-running Windows Terminal, which
// spawns the shell itself, and even under the console host the window
// belongs to conhost rather than to the shell. So the launch records what it
// started here, and tracking.cpp asks this module whether a newly-appeared
// terminal window is one of those launches.
//
// Only terminals this app launched are ever adopted. A terminal the user
// started themselves is left alone: its account and working folder would be
// guesses, which is exactly what the profile badge, the border color and the
// folder-matched AI status must not be.

// One launched session, as the launch recorded it.
struct AiTerminalSession {
    std::wstring profile; // assistant account id, empty for an account-less launch
    std::wstring folder;  // absolute working directory the CLI was started in
    std::wstring title;   // window title the launch set, i.e. what to recognize it by
};

// Records a launch that has just been started, so the window it opens can
// be matched to it. `launchPid` is the process this app actually created
// (the `wt.exe` stub or `cmd.exe`), used as a second way to recognize the
// window when its title has already been changed by the CLI running in it.
void NoteAiTerminalLaunch(const std::wstring& profile, const std::wstring& folder, const std::wstring& title,
                          DWORD launchPid);

// Whether `hwnd` is the window of a launch recorded above, filling `out`
// with what that launch was. Consumes the record, so one launch adopts one
// window. Call only for a terminal-class candidate window (see
// window_discovery.h's CandidateWindowKind::Terminal) that isn't tracked
// yet. Records older than the matching window are dropped (the launch
// failed, or opened as a tab in a window that already existed), so a stale
// one can never adopt an unrelated terminal opened much later.
bool MatchAiTerminalWindow(HWND hwnd, AiTerminalSession& out);

// Whether any launch is still waiting for its window -- the cheap guard
// callers use before paying for ClaimAiTerminalWindow on desktop-wide
// events.
bool AiTerminalLaunchPending();

// Claims `hwnd` for a pending launch *before* it is trackable, i.e. while
// it is still hidden. Offered to every untracked window that creates,
// shows or retitles while a launch is pending, and silently ignores the
// ones that aren't terminals.
//
// This exists because the title a launch sets is only a reliable
// identifier while the CLI hasn't replaced it, and a window can spend that
// whole time hidden: with Windows Terminal as the system's default
// terminal app, a console launch gets a window that is created, titled by
// cmd, retitled by the CLI and only then shown -- by which point the title
// is the CLI's own and the window belongs to a Windows Terminal process
// that was already running, so neither match in MatchAiTerminalWindow can
// still recognize it. Claiming it while hidden keeps the launch and the
// window together until the window is finally shown and tracked.
void ClaimAiTerminalWindow(HWND hwnd);
