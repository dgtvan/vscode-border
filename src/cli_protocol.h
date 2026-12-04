#pragma once

#include <windows.h>

#include <string>
#include <utility>
#include <vector>

// The wire format between the console client (vscb.exe, src/cli/main.cpp)
// and the server inside the running app (cli_server.h) -- see docs/CLI.md.
//
// Private on purpose: the stable, documented surface is the client's
// command line and its JSON output, not this. Both exes are built from this
// one file in the same build, so the two sides can never disagree about it,
// and a format change needs no compatibility shim -- only the protocol
// version below, so a client left behind by a half-finished install says so
// instead of misreading a reply.
//
// Deliberately not JSON in the request direction: the app would then need a
// JSON *parser*, where line-based "key=value" (the same shape as config.ini
// and the app's other state files) needs none. Replies are JSON, which only
// needs writing -- and the client passes them through untouched for --json,
// so the schema is written in exactly one place.

extern const wchar_t* const kCliProtocolVersion;

// `\.\pipe\vscode_border.cli.<user SID>`. Per-user: a request launches
// processes with this user's environment, so another user's session must
// not even be able to find the pipe, let alone connect to it (the server
// also sets an explicit DACL -- see cli_server.cpp). Falls back to the
// user name when the SID can't be read, and to a fixed suffix when neither
// can -- a name is still needed for the error the client prints.
std::wstring CliPipeName();

// What the client asks for: a verb plus named arguments, encoded as
// "verb=open\nfolder=D:\Src\x\n..." (values escaped, so a newline in a
// path or a purpose string can't forge a second field).
struct CliRequest {
    std::wstring verb;
    std::vector<std::pair<std::wstring, std::wstring>> args;

    void Set(const std::wstring& name, const std::wstring& value) { args.push_back({name, value}); }
    std::wstring Get(const std::wstring& name, const std::wstring& fallback = L"") const;
    bool Has(const std::wstring& name) const;
    bool Flag(const std::wstring& name) const; // present and not "0"/"false"
};

std::string EncodeCliRequest(const CliRequest& request);
bool DecodeCliRequest(const std::string& text, CliRequest& out);

// Exit codes. Also the `code` a reply carries, so the client's exit status
// is the server's verdict rather than a re-derivation of it.
enum CliStatus {
    kCliOk = 0,
    kCliUsage = 2,          // the command line itself is wrong
    kCliNotRunning = 3,     // no pipe: the app isn't running
    kCliNoProfile = 4,      // no such assistant account, or it is switched off
    kCliNoFolder = 5,       // the folder doesn't exist
    kCliLaunchFailed = 6,   // the app tried and couldn't (e.g. no VS Code CLI shim)
    kCliUnavailable = 7,    // timed out, app busy, or a protocol mismatch
};

// What the app answers. Two renderings of the same answer, both built by
// the app: `json` is the machine-readable one another program consumes, and
// `text` is what a person sees when they run the command themselves.
//
// Why both come from the app rather than the client formatting the JSON
// itself: the client would then need a JSON *parser* -- the one thing this
// protocol was shaped to avoid -- and the two sides could drift apart as
// fields were added. The formatting is a handful of lines per verb, and it
// sits next to the data it describes.
struct CliResponse {
    int code = kCliOk;
    std::wstring message;
    std::string json;
    std::string text;
};

std::string EncodeCliResponse(const CliResponse& response);
bool DecodeCliResponse(const std::string& text, CliResponse& out);

// Connects, writes `request`, reads the reply, closes. Blocks up to
// `timeoutMs` in total. False on any transport failure, with `outCode` set
// to kCliNotRunning when there is no pipe to connect to (the app isn't
// running) and kCliUnavailable otherwise, and `outError` to a line fit to
// print. Client-side only; the app never calls it.
bool CliSendRequest(const std::string& request, DWORD timeoutMs, std::string& outReply, int& outCode,
                    std::wstring& outError);

// One JSON string literal: quoted, with the escapes JSON requires, from
// UTF-16 to UTF-8. Control characters go out as \u00XX, so a stray one in a
// window title can't produce a reply the caller's JSON parser rejects.
std::string JsonString(const std::wstring& value);
std::string JsonBool(bool value);

// "name": <JSON value>, for assembling an object. `JsonField` quotes
// `value` as a string; `JsonRaw` takes an already-encoded value (a number,
// a bool, a nested object or array).
std::string JsonField(const wchar_t* name, const std::wstring& value);
std::string JsonRaw(const wchar_t* name, const std::string& encoded);

// Joins already-encoded members with ", " and wraps them, so the result has
// no trailing separator however many of them were conditional.
std::string JsonObject(const std::vector<std::string>& members);
std::string JsonArray(const std::vector<std::string>& items);

// `path` made absolute against the *calling* process's current directory,
// with separators normalised and any trailing one removed; empty stays
// empty. The client resolves a folder argument with this before sending it,
// because the app would otherwise resolve a relative path against its own
// working directory -- which is wherever it happened to be started from, and
// never what the caller meant. Returns `path` unchanged if it cannot be
// resolved at all, so the app reports "no such folder" on what was asked
// for rather than on something invented here.
std::wstring CliAbsolutePath(const std::wstring& path);
