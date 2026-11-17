#pragma once

#include <windows.h>

#include <string>

// Directory containing the running exe (no trailing slash) -- where
// config.ini, the log file, and other app-local files live.
std::wstring GetExeDir();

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
