#pragma once

#include <windows.h>

#include <string>

// Resolves hwnd's owning process's image file name (e.g. "Code.exe").
bool GetProcessImageName(HWND hwnd, std::wstring& outName);

bool IsVSCodeExe(const std::wstring& name);

// What kind of window this app might track, as far as the cheap,
// in-process filters can tell: a VS Code window (a Chrome_WidgetWin_1,
// still to be confirmed by its process image name) or a terminal window,
// which is a candidate only because an AI CLI session the hub launched may
// be running in it -- see ai_terminal.h, which is what decides that.
enum class CandidateWindowKind { None, VSCode, Terminal };

// Visible, unowned, non-tool top-level window with a non-empty title and a
// class this app tracks -- the cheap, in-process filters applied before
// paying for a process query.
CandidateWindowKind CandidateWindowKindOf(HWND hwnd);

// Convenience: CandidateWindowKindOf(hwnd) != None.
bool IsCandidateTopLevelWindow(HWND hwnd);

// True visible bounds of hwnd (DWM extended frame bounds, falling back to
// GetWindowRect).
bool GetVisibleWindowRect(HWND hwnd, RECT& out);

