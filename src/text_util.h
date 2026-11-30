#pragma once

#include <string>

std::string WideToUtf8(const std::wstring& w);
std::wstring Utf8ToWide(const std::string& s);

// Escapes backslash/newline/carriage-return so `w` can be embedded as one
// line of a line-based text file (label_aliases.ini, favourites.ini,
// ...) without corrupting the format. Does not escape "=" or other
// delimiters -- callers that use "=" as a field separator split on the
// first occurrence only (see label_alias.cpp), matching config.cpp's own
// key=value parsing. Operates on UTF-8 bytes, so it's safe for non-ASCII
// text (folder/repo/branch names).
std::string EscapeTextLine(const std::wstring& w);
std::wstring UnescapeTextLine(const std::string& s);

// Drops a leading UTF-8 byte-order mark from `content`, if it has one. The
// app never writes one, but an editor does: saving one of these files from
// Notepad adds a BOM, which would otherwise become part of the first line's
// key and make that entry match nothing.
void StripUtf8Bom(std::string& content);

// Converts a "file:///d%3A/Src/foo" URI -- how VS Code records folders in
// its own state (workspace.json, storage.json) -- into a native Windows
// path ("d:\Src\foo"), percent-escapes decoded. Empty for anything that
// isn't a local-file URI.
std::wstring FileUriToPath(const std::string& uri);
