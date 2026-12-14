#pragma once

#include <windows.h>

#include <string>

// Directory containing the running exe (no trailing slash) -- where the
// files shipped with the build live (claude_status_hook.ps1, the default
// config.ini). Nothing is ever written there: the next install replaces it.
std::wstring GetExeDir();

// Records the data folder for this run, from --data-dir (see the App
// deployment standard, section 4.1). Called once, before anything reads a
// path, and never again.
void SetDataDir(const std::wstring& dir);

// The data folder (no trailing slash) -- where config.ini, the logs and
// every other file the app writes live. The app sets it from --data-dir and
// refuses to start without one; the fallback to the exe's own folder exists
// only for the test binaries, which are their own data folder.
std::wstring GetDataDir();

// Reads the full contents of `path` into a string. Returns an empty string
// if the file doesn't exist or is empty -- callers can't distinguish
// "missing" from "empty" from the return value alone.
std::string ReadFileBytes(const std::wstring& path);

// Overwrites `path` with `content`. Returns false (and logs) on failure.
// The file is truncated before the new content is written, so a failure
// part-way through leaves it short -- see WriteFileBytesAtomic for data the
// user would not want to lose that way.
bool WriteFileBytes(const std::wstring& path, const std::string& content);

// Overwrites `path` with `content` via "<path>.tmp" and a replacing rename,
// so the file is either its old content or all of the new one -- never a
// truncated mix, however the write or the process ends. Use it for files
// that hold something the user typed and can't reproduce (notes, note
// templates) rather than data the app can rebuild. Returns false (and logs)
// on failure, leaving whatever was already at `path` untouched.
bool WriteFileBytesAtomic(const std::wstring& path, const std::string& content);
