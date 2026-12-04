#pragma once

#include "config.h"

#include <string>

// The half of the CLI (see docs/CLI.md) that needs nothing from the running
// app: naming an assistant account from a command line, checking an alias a
// caller asked for, and reporting the configured accounts as JSON so
// another program can choose between them.
//
// Separate from cli_server.cpp because none of this needs the running app's
// window state -- it reads `g_config` and nothing else, which is what lets
// the regression suite exercise selector resolution, alias checking and the
// JSON shape without a desktop, a message loop or a VS Code install.

// What `--profile` calls account `profile`: its `key`, or `slot:<n>` when it
// has none. Never its internal ID, which is an account folder path.
std::wstring ProfileHandle(const Profile& profile);

// The account `selector` names, as an internal profile ID (see
// assistant_profile.h) in `outId` -- empty meaning None. Accepts, in this
// order: nothing at all and `none` (both None), `slot:<n>`, a `key`, a
// configured `name` (case-insensitive), and the internal ID itself.
//
// Returns kCliOk, or kCliNoProfile with `outError` set to a line fit to
// print -- for an unknown selector, for a name two accounts share (which
// would otherwise launch whichever came first), and for an account that is
// configured but switched off, since the menus won't offer one either and a
// CLI that quietly ignored `profile_<n>_enabled` would be a way around it.
int ResolveProfileSelector(const std::wstring& selector, std::wstring& outId, std::wstring& outError);

// The alias `raw` asks for, trimmed, in `outAlias` -- or false with
// `outError` set to a line fit to print. Rejected: nothing but whitespace
// (an alias that says nothing; `alias clear` is how one is removed), any
// control character (the label chip is one line, and the alias file is
// line-based), and more than kCliAliasMaxChars characters.
//
// Anything else a person could type into the hub's own alias box is
// accepted, including spaces and non-ASCII text: a CLI-set alias and a
// hand-set one have to mean the same thing. The length cap is the one place
// this is stricter than the hub -- a person typing one sees the result
// immediately and a program does not, and a very long alias makes the hub
// chip and the CLI's own LABEL column useless.
const size_t kCliAliasMaxChars = 64;
bool NormalizeCliAlias(const std::wstring& raw, std::wstring& outAlias, std::wstring& outError);

// Every configured account as a JSON array, in slot order -- what
// `vscb profiles list` returns. `enabledOnly` leaves out the switched-off
// ones; `includePaths` adds each account's folder, left out by default so
// the usual output carries no local paths.
std::string CliProfilesJson(bool enabledOnly, bool includePaths);

// One account as a JSON object (the array's element shape).
std::string CliProfileJson(const Profile& profile, bool includePaths);

// Commands, flags, field meanings and the accounts themselves in one
// document -- what `vscb describe` returns, so a program that has never
// seen this CLI can learn the whole surface in a single call.
std::string CliDescribeJson(bool includePaths);

// The same three answers rendered for a person reading the terminal, as
// whole lines ending in a newline. Built here, beside the JSON, so the two
// can't describe different fields -- and so the console client needs no
// JSON parser of its own (see cli_protocol.h's CliResponse).
std::wstring CliProfilesText(bool enabledOnly);
std::wstring CliProfileText(const Profile& profile);
std::wstring CliDescribeText();

// `text` padded to `width` characters, or truncated with an ellipsis when it
// is longer -- one column of one of those renderings' tables. Shared so the
// account, window and recents tables line up with each other.
std::wstring CliColumn(const std::wstring& text, size_t width);
