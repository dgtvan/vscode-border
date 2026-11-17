#pragma once

#include <string>
#include <vector>

// Installing a PowerShell hook script into every configured Claude profile's
// settings.json, and taking it back out again.
//
// This started as ClaudeProvider's own code (the AI status indicator's hooks)
// and was lifted out when a second integration -- back-seat, the Telegram
// bridge (back_seat.h) -- needed exactly the same job done for a different
// script and a different set of events. The hard parts are all in the "and
// taking it back out again": a settings file is the user's, may contain hooks
// this app never wrote, and must survive a half-written JSON edit, a profile
// dropped from config.ini, and a relocated install. Those are solved once,
// here, rather than once per integration.
//
// Everything is driven by a ClaudeHookSpec, so an integration describes what it
// wants installed and nothing else.

// One hook event, and how long Claude Code should wait for the script on it.
struct ClaudeHookEvent {
    const wchar_t* name;
    int timeoutSeconds = 0; // omitted from the written JSON when 0
};

struct ClaudeHookSpec {
    // Prefix for this integration's log lines, e.g. "claude_provider".
    const char* logTag = "claude_hooks";

    // The script every event runs, as a full path inside the exe's folder. The
    // script is expected to branch on hook_event_name from stdin, so one path
    // serves every event.
    std::wstring scriptPath;

    // Where the list of settings files written to is kept, so a profile since
    // dropped from config.ini still gets its hooks removed.
    std::wstring manifestPath;

    std::vector<ClaudeHookEvent> events;
};

// Installs (enabled) or removes (!enabled) `spec`'s hooks across every Claude
// profile in g_config, plus any settings file its manifest remembers. Cheap and
// idempotent when already in the desired state, so it is safe to call at
// startup and on every config reload.
void SyncClaudeHooks(const ClaudeHookSpec& spec, bool enabled);
