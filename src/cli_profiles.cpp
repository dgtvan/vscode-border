#include "cli_profiles.h"

#include "ai_cli.h"
#include "assistant_profile.h"
#include "cli_protocol.h"
#include "profile_config.h"
#include "usage_rings.h"

#include <algorithm>
#include <cwctype>

namespace {

std::wstring Lower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), ::towlower);
    return s;
}

bool SameText(const std::wstring& a, const std::wstring& b) {
    return !a.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0;
}

std::string Number(double value) {
    char buffer[32] = {};
    snprintf(buffer, sizeof(buffer), "%.1f", value);
    return buffer;
}

std::string Integer(long long value) {
    char buffer[32] = {};
    snprintf(buffer, sizeof(buffer), "%lld", value);
    return buffer;
}

// The cached usage numbers for `id`, or "null" when this account has none
// -- it is switched off, its usage is off, or nothing has been read yet.
// Deliberately whatever the hub's rings currently show: a separate query
// here would both cost a network round trip per listed account and be able
// to disagree with what is on screen.
std::string UsageJson(const std::wstring& id) {
    for (const ProjectListHudUsageRing& ring : BuildProfileUsageRings()) {
        if (!SameProfile(ring.profile, id)) continue;
        std::vector<std::string> members;
        members.push_back(JsonRaw(L"session_percent", ring.sessionPercent < 0 ? "null" : Number(ring.sessionPercent)));
        members.push_back(JsonRaw(L"weekly_percent", ring.weeklyPercent < 0 ? "null" : Number(ring.weeklyPercent)));
        members.push_back(JsonRaw(L"stale", JsonBool(ring.stale)));
        members.push_back(JsonRaw(L"available", JsonBool(!ring.unavailable)));
        return JsonObject(members);
    }
    return "null";
}

struct CommandDoc {
    const wchar_t* name;
    const wchar_t* summary;
    const wchar_t* usage;
};

const CommandDoc kCommands[] = {
    {L"describe", L"Everything a program needs to use this CLI: the commands, the fields and the accounts.",
     L"vscb describe [--json] [--include-paths]"},
    {L"profiles list", L"The configured assistant accounts, in slot order, with what each is for.",
     L"vscb profiles list [--json] [--enabled-only] [--include-paths]"},
    {L"profiles get", L"One account, named the same way --profile names it.",
     L"vscb profiles get <selector> [--json] [--include-paths]"},
    {L"open", L"Opens a working directory as a given account: a VS Code window, an AI CLI session, or both.",
     L"vscb open <folder> [--profile <selector>] [--mode window|cli|both] [--alias <alias>] [--json]"},
    {L"focus", L"Brings the window already open on a folder to the front instead of opening another.",
     L"vscb focus <folder> [--json]"},
    {L"alias set", L"Names a folder's project, as the hub's own right-click > Set Alias does.",
     L"vscb alias set <folder> <alias> [--json]"},
    {L"alias clear", L"Removes a folder's alias, so its label goes back to \"repo - branch\".",
     L"vscb alias clear <folder> [--json]"},
    {L"alias list", L"Every alias the app has saved, with the project each one names.",
     L"vscb alias list [--json]"},
    {L"windows list", L"What is open now: each tracked window's folder, account and assistant status.",
     L"vscb windows list [--json]"},
    {L"recents list", L"The folders this app has opened, newest first.", L"vscb recents list [--json] [--max <n>]"},
    {L"ping", L"Whether the app is running, and which version is answering.", L"vscb ping [--json]"},
};

std::string CommandsJson() {
    std::vector<std::string> items;
    for (const CommandDoc& command : kCommands)
        items.push_back(JsonObject({JsonField(L"name", command.name), JsonField(L"summary", command.summary),
                                    JsonField(L"usage", command.usage)}));
    return JsonArray(items);
}

// What each reported field means, so an agent choosing an account doesn't
// have to be told out of band -- in particular that `purpose` and `tags`
// are the user's own words and the only thing that says what an account is
// for, and that `handle` is what to pass back to `open`.
std::string FieldsJson() {
    const wchar_t* pairs[][2] = {
        {L"handle", L"Pass this to --profile. A short name the user chose, or slot:<n> when they chose none."},
        {L"type", L"Which assistant the account belongs to: Claude or Codex."},
        {L"name", L"The account's display name, as the app's own menus show it. May be empty."},
        {L"purpose", L"The user's one-line description of what this account is for. Empty when they wrote none."},
        {L"tags", L"The user's own labels for the account, lowercased. Empty when they wrote none."},
        {L"enabled", L"False means switched off: it is not offered anywhere, and open refuses it."},
        {L"has_cli", L"Whether this account's assistant has a terminal CLI, so --mode cli works for it."},
        {L"usage", L"The account's last-known usage, as the hub's rings show it, or null when the account "
                   L"has none at all (switched off, or usage monitoring off for it)."},
        {L"session_percent", L"Percent of the current session's usage limit consumed, or null when unknown."},
        {L"weekly_percent", L"Percent of the weekly usage limit consumed, or null when unknown."},
        {L"stale", L"True when the numbers are old enough that the hub greys them out."},
        {L"available", L"False when usage can't currently be read at all, whatever the reason. True with "
                       L"both percents null means the first read hasn't come back yet."},
        {L"ai_status", L"The assistant's state in that window: working, attention, waiting, or none."},
        {L"kind", L"window for a VS Code window, cli for a terminal running an AI CLI session."},
        {L"label", L"What the app shows for a window: its alias when one is set, otherwise raw_label."},
        {L"raw_label", L"The label the window would carry with no alias set: \"repo - branch\", or the folder's name."},
        {L"alias", L"The name the user (or a caller of alias set) gave this project, empty when none is set."},
        {L"alias_key", L"What an alias is filed under -- the raw label, so it follows the project rather than "
                       L"the window, and the VS Code window and the AI CLI terminal on one folder share it. It "
                       L"carries the git branch, so switching branch means a different key and no alias."},
        {L"previous", L"alias set: the alias that was in place before this call, empty when there was none. "
                      L"Keep it if you mean to put the user's own alias back."},
    };
    std::vector<std::string> items;
    for (const auto& pair : pairs) items.push_back(JsonField(pair[0], pair[1]));
    return JsonObject(items);
}

}  // namespace

std::wstring ProfileHandle(const Profile& profile) {
    if (!profile.key.empty()) return profile.key;
    return L"slot:" + std::to_wstring(profile.slot);
}

int ResolveProfileSelector(const std::wstring& selector, std::wstring& outId, std::wstring& outError) {
    outId.clear();
    outError.clear();
    std::wstring wanted = selector;
    while (!wanted.empty() && iswspace(wanted.front())) wanted.erase(wanted.begin());
    while (!wanted.empty() && iswspace(wanted.back())) wanted.pop_back();
    if (wanted.empty() || Lower(wanted) == L"none") return kCliOk; // None: a window with no assistant

    const Profile* found = nullptr;
    std::wstring lowered = Lower(wanted);
    if (lowered.rfind(L"slot:", 0) == 0) {
        long slot = wcstol(lowered.c_str() + 5, nullptr, 10);
        for (const Profile& p : g_config.profiles) if (p.slot == slot) found = &p;
    }
    if (!found) for (const Profile& p : g_config.profiles) if (!p.key.empty() && p.key == lowered) found = &p;
    if (!found) {
        // A name two accounts share resolves to neither: picking the first
        // would launch the wrong account and look like it had worked.
        const Profile* match = nullptr;
        int matches = 0;
        for (const Profile& p : g_config.profiles) {
            if (!SameText(p.name, wanted)) continue;
            ++matches;
            match = &p;
        }
        if (matches > 1) {
            outError = L"more than one account is named \"" + wanted + L"\"; use its key or slot:<n> instead";
            return kCliNoProfile;
        }
        found = match;
    }
    if (!found) for (const Profile& p : g_config.profiles) if (SameProfile(ProfileId(p), wanted)) found = &p;
    if (!found) {
        outError = L"no assistant account matches \"" + wanted + L"\"; `vscb profiles list` shows the handles";
        return kCliNoProfile;
    }
    if (!found->enabled) {
        outError = L"account \"" + ProfileHandle(*found) + L"\" is switched off (profile_" +
                   std::to_wstring(found->slot) + L"_enabled=false)";
        return kCliNoProfile;
    }
    outId = ProfileId(*found);
    return kCliOk;
}

bool NormalizeCliAlias(const std::wstring& raw, std::wstring& outAlias, std::wstring& outError) {
    outAlias.clear();
    outError.clear();
    std::wstring alias = raw;
    while (!alias.empty() && iswspace(alias.front())) alias.erase(alias.begin());
    while (!alias.empty() && iswspace(alias.back())) alias.pop_back();
    if (alias.empty()) {
        outError = L"an empty alias says nothing; `vscb alias clear <folder>` is how an alias is removed";
        return false;
    }
    for (wchar_t c : alias) {
        // Tabs and newlines included: the hub chip and the border's label
        // are one line each, and label_aliases.ini is line-based.
        if (c >= 0x20 && c != 0x7F) continue;
        outError = L"an alias can't contain control characters, tabs or newlines";
        return false;
    }
    if (alias.size() > kCliAliasMaxChars) {
        outError = L"an alias is at most " + std::to_wstring(kCliAliasMaxChars) + L" characters";
        return false;
    }
    outAlias = alias;
    return true;
}

std::string CliProfileJson(const Profile& profile, bool includePaths) {
    std::wstring id = ProfileId(profile);
    std::vector<std::string> tags;
    for (const std::wstring& tag : profile.tags) tags.push_back(JsonString(tag));
    std::vector<std::string> members;
    members.push_back(JsonField(L"handle", ProfileHandle(profile)));
    members.push_back(JsonRaw(L"slot", Integer(profile.slot)));
    members.push_back(JsonField(L"key", profile.key));
    members.push_back(JsonField(L"type", ProfileTypeName(profile.type)));
    members.push_back(JsonField(L"name", profile.name));
    members.push_back(JsonField(L"purpose", profile.purpose));
    members.push_back(JsonRaw(L"tags", JsonArray(tags)));
    members.push_back(JsonRaw(L"enabled", JsonBool(profile.enabled)));
    members.push_back(JsonRaw(L"has_cli", JsonBool(AiCliSupported(profile.type))));
    members.push_back(JsonField(L"cli_command", AiCliCommand(profile.type)));
    members.push_back(JsonField(L"vscode_profile", profile.vscodeProfile));
    members.push_back(JsonRaw(L"usage", UsageJson(id)));
    if (includePaths) {
        members.push_back(JsonField(L"account_folder", profile.configDir));
        members.push_back(JsonField(L"id", id));
    }
    return JsonObject(members);
}

std::string CliProfilesJson(bool enabledOnly, bool includePaths) {
    std::vector<std::string> items;
    for (const Profile& profile : g_config.profiles) {
        if (enabledOnly && !profile.enabled) continue;
        items.push_back(CliProfileJson(profile, includePaths));
    }
    return JsonObject({JsonRaw(L"profiles", JsonArray(items))});
}

std::string CliDescribeJson(bool includePaths) {
    std::vector<std::string> items;
    for (const Profile& profile : g_config.profiles) items.push_back(CliProfileJson(profile, includePaths));
    return JsonObject({
        JsonField(L"protocol_version", kCliProtocolVersion),
        JsonField(L"summary",
                  L"Controls vscode-border: lists the assistant accounts it is configured with, opens a folder "
                  L"in a VS Code window or an AI CLI session as one of them, and names the projects it shows."),
        JsonField(L"choosing",
                  L"Pick an account by reading each one's purpose and tags, then pass its handle to "
                  L"`vscb open <folder> --profile <handle>`. An account with enabled=false cannot be used."),
        JsonRaw(L"commands", CommandsJson()),
        JsonRaw(L"fields", FieldsJson()),
        JsonRaw(L"exit_codes", JsonObject({
            JsonField(L"0", L"ok"),
            JsonField(L"2", L"the command line is wrong"),
            JsonField(L"3", L"vscode_border.exe isn't running"),
            JsonField(L"4", L"no such account, or it is switched off"),
            JsonField(L"5", L"the folder doesn't exist"),
            JsonField(L"6", L"the app tried to launch and couldn't"),
            JsonField(L"7", L"the app was busy, timed out, or speaks another protocol version"),
        })),
        JsonRaw(L"profiles", JsonArray(items)),
    });
}

namespace {

std::wstring UsageText(const std::wstring& id) {
    for (const ProjectListHudUsageRing& ring : BuildProfileUsageRings()) {
        if (!SameProfile(ring.profile, id)) continue;
        if (ring.unavailable) return L"unavailable";
        if (ring.sessionPercent < 0 && ring.weeklyPercent < 0) return L"-";
        std::wstring text = ring.sessionPercent < 0 ? L"?" : std::to_wstring((int)(ring.sessionPercent + 0.5)) + L"%";
        text += L"/" + (ring.weeklyPercent < 0 ? std::wstring(L"?")
                                               : std::to_wstring((int)(ring.weeklyPercent + 0.5)) + L"%");
        return ring.stale ? text + L" (stale)" : text;
    }
    return L"-";
}

}  // namespace

std::wstring CliColumn(const std::wstring& text, size_t width) {
    if (text.size() > width) return width > 1 ? text.substr(0, width - 1) + L"…" : text.substr(0, width);
    return text + std::wstring(width - text.size(), L' ');
}

std::wstring CliProfilesText(bool enabledOnly) {
    std::wstring out = CliColumn(L"HANDLE", 14) + CliColumn(L"TYPE", 8) + CliColumn(L"NAME", 18) +
                       CliColumn(L"USAGE", 14) + L"PURPOSE\n";
    size_t shown = 0;
    for (const Profile& profile : g_config.profiles) {
        if (enabledOnly && !profile.enabled) continue;
        ++shown;
        std::wstring purpose = profile.purpose.empty() ? L"(no purpose set)" : profile.purpose;
        if (!profile.tags.empty()) {
            purpose += L"  [";
            for (size_t i = 0; i < profile.tags.size(); ++i) purpose += (i ? L", " : L"") + profile.tags[i];
            purpose += L"]";
        }
        if (!profile.enabled) purpose = L"(switched off) " + purpose;
        out += CliColumn(ProfileHandle(profile), 14) + CliColumn(ProfileTypeName(profile.type), 8) +
               CliColumn(profile.name, 18) + CliColumn(UsageText(ProfileId(profile)), 14) + purpose +
               L"\n";
    }
    if (!shown)
        out += L"(no assistant accounts are configured; see profile_1_* in the app's config.ini)\n";
    return out;
}

std::wstring CliProfileText(const Profile& profile) {
    std::wstring out;
    out += L"handle:         " + ProfileHandle(profile) + L"\n";
    out += L"slot:           " + std::to_wstring(profile.slot) + L"\n";
    out += L"type:           " + std::wstring(ProfileTypeName(profile.type)) + L"\n";
    out += L"name:           " + profile.name + L"\n";
    out += L"purpose:        " + (profile.purpose.empty() ? L"(none set)" : profile.purpose) + L"\n";
    out += L"tags:           ";
    for (size_t i = 0; i < profile.tags.size(); ++i) out += (i ? L", " : L"") + profile.tags[i];
    out += (profile.tags.empty() ? L"(none set)\n" : L"\n");
    out += L"enabled:        " + std::wstring(profile.enabled ? L"yes" : L"no (switched off)") + L"\n";
    out += L"terminal CLI:   " +
           std::wstring(AiCliSupported(profile.type) ? AiCliCommand(profile.type) : L"(none for this assistant)") +
           L"\n";
    out += L"usage:          " + UsageText(ProfileId(profile)) + L"  (session/weekly)\n";
    if (!profile.vscodeProfile.empty()) out += L"VS Code profile: " + profile.vscodeProfile + L"\n";
    return out;
}

std::wstring CliDescribeText() {
    std::wstring out = L"vscb -- drives the running vscode-border app.\n\nCommands:\n";
    for (const CommandDoc& command : kCommands)
        out += L"  " + std::wstring(command.usage) + L"\n      " + command.summary + L"\n";
    out += L"\nAssistant accounts:\n" + CliProfilesText(false);
    out += L"\nPass an account's HANDLE to --profile. An account shown as switched off cannot be used.\n";
    return out;
}
