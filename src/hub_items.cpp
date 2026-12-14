#include "hub_items.h"

#include "file_util.h"
#include "label_alias.h"
#include "logger.h"
#include "text_util.h"

#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <cwctype>

namespace {

struct HubItem {
    std::wstring key;
    int colorIndex = -1;
};

std::wstring GetHubItemsFilePath() {
    return GetDataDir() + L"\\hub_items.ini";
}

std::wstring ToLowerCopy(const std::wstring& s) {
    std::wstring out = s;
    std::transform(out.begin(), out.end(), out.begin(), ::towlower);
    return out;
}

// A key worth storing: alias keys are what the hub already uses for aliases
// and drag positions, and a window with no folder open has only a per-run
// session key (see label_alias.h), which would match nothing after a
// restart.
bool Storable(const std::wstring& key) {
    return !key.empty() && !IsSessionAliasKey(key);
}

std::vector<HubItem> LoadAll() {
    std::vector<HubItem> result;
    std::string content = ReadFileBytes(GetHubItemsFilePath());
    StripUtf8Bom(content); // an editor may have added one (see text_util.h)

    size_t pos = 0;
    while (pos <= content.size()) {
        size_t eol = content.find('\n', pos);
        std::string line = content.substr(pos, (eol == std::string::npos ? content.size() : eol) - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (eol == std::string::npos) pos = content.size() + 1;
        else pos = eol + 1;
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;

        // Split on the first "=", like every other file here (see
        // text_util.h): an alias key is a folder, repo or branch name, which
        // may contain one.
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        HubItem item;
        item.key = UnescapeTextLine(line.substr(0, eq));
        if (!Storable(item.key)) continue;
        // A line with no usable colour still carries a position, which is
        // the more important half: keep it, with no colour.
        std::string value = line.substr(eq + 1);
        if (!value.empty() && value.find_first_not_of("0123456789") == std::string::npos) {
            long parsed = strtol(value.c_str(), nullptr, 10);
            if (parsed >= 0 && parsed < 4096) item.colorIndex = (int)parsed;
        }
        std::wstring lower = ToLowerCopy(item.key);
        if (std::any_of(result.begin(), result.end(),
                        [&](const HubItem& existing) { return ToLowerCopy(existing.key) == lower; })) {
            continue;
        }
        result.push_back(item);
        if (result.size() >= kMaxHubItems) break;
    }
    return result;
}

std::vector<HubItem> g_items;
bool g_loaded = false;

void EnsureLoaded() {
    if (!g_loaded) {
        g_items = LoadAll();
        g_loaded = true;
    }
}

void SaveAll() {
    std::string out;
    for (const HubItem& item : g_items) {
        out += EscapeTextLine(item.key) + "=";
        if (item.colorIndex >= 0) out += std::to_string(item.colorIndex);
        out += "\n";
    }
    WriteFileBytes(GetHubItemsFilePath(), out);
}

std::vector<HubItem>::iterator Find(const std::wstring& key) {
    std::wstring lower = ToLowerCopy(key);
    return std::find_if(g_items.begin(), g_items.end(),
                        [&](const HubItem& item) { return ToLowerCopy(item.key) == lower; });
}

bool SameKey(const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

} // namespace

std::vector<std::wstring> SavedHubItemOrder() {
    EnsureLoaded();
    std::vector<std::wstring> keys;
    keys.reserve(g_items.size());
    for (const HubItem& item : g_items) keys.push_back(item.key);
    return keys;
}

int SavedHubItemColor(const std::wstring& key) {
    EnsureLoaded();
    if (!Storable(key)) return -1;
    auto it = Find(key);
    return it == g_items.end() ? -1 : it->colorIndex;
}

bool HubItemColorClaimed(int colorIndex) {
    EnsureLoaded();
    if (colorIndex < 0) return false;
    return std::any_of(g_items.begin(), g_items.end(),
                       [&](const HubItem& item) { return item.colorIndex == colorIndex; });
}

void SaveHubItemColor(const std::wstring& key, int colorIndex) {
    EnsureLoaded();
    if (!Storable(key) || colorIndex < 0) return;
    auto it = Find(key);
    if (it != g_items.end()) {
        if (it->colorIndex == colorIndex) return;
        it->colorIndex = colorIndex;
    } else {
        if (g_items.size() >= kMaxHubItems) g_items.resize(kMaxHubItems - 1);
        g_items.push_back({key, colorIndex});
    }
    SaveAll();
    LogDiag(L"hub items: [%ls] remembered on palette colour %d", key.c_str(), colorIndex);
}

void SaveHubItemOrder(const std::vector<std::wstring>& keys, bool allOpenProjectsListed) {
    EnsureLoaded();

    // The projects open now, in the order the hub shows them, each keeping
    // whatever colour it is already remembered on.
    std::vector<HubItem> merged;
    for (const std::wstring& key : keys) {
        if (!Storable(key)) continue;
        // Two windows can share one project's key -- a VS Code window and
        // the CLI terminal launched in its folder (see ai_terminal.h).
        if (std::any_of(merged.begin(), merged.end(),
                        [&](const HubItem& item) { return SameKey(item.key, key); })) {
            continue;
        }
        auto known = Find(key);
        merged.push_back({key, known == g_items.end() ? -1 : known->colorIndex});
    }

    // Then the projects the hub isn't showing, which keep their colour but
    // not their place: behind every open project, in the order they were
    // stored in. That is what makes opening a project -- a new one, a
    // favourite, or one from Recent that this file still remembers -- append
    // its item to the end of the hub, since the stored order no longer has a
    // slot for it among the open ones.
    //
    // Unless some window is still loading (allOpenProjectsListed false): its
    // project is open but has no settled key yet, so it would be demoted
    // here for being absent and would then appear at the end instead of
    // where it was left. While that is the case every stored project keeps
    // its slot, each closed one directly after the project it used to
    // follow. Walking the stored list in order and following the open
    // projects' new positions is what keeps a run of them together, and in
    // their own order, wherever their neighbour has moved to.
    size_t at = 0; // where the next project that isn't open goes
    for (const HubItem& item : g_items) {
        auto live = std::find_if(merged.begin(), merged.end(),
                                 [&](const HubItem& kept) { return SameKey(kept.key, item.key); });
        if (live != merged.end()) {
            at = (size_t)(live - merged.begin()) + 1;
            continue;
        }
        if (allOpenProjectsListed) {
            merged.push_back(item);
            continue;
        }
        at = std::min(at, merged.size());
        merged.insert(merged.begin() + (ptrdiff_t)at, item);
        at++;
    }
    if (merged.size() > kMaxHubItems) merged.resize(kMaxHubItems);

    // Called from every hub sync, so the common case -- nothing moved -- has
    // to cost nothing but this comparison.
    if (merged.size() == g_items.size() &&
        std::equal(merged.begin(), merged.end(), g_items.begin(), [](const HubItem& a, const HubItem& b) {
            return a.colorIndex == b.colorIndex && SameKey(a.key, b.key);
        })) {
        return;
    }
    g_items = merged;
    SaveAll();
    LogDiag(L"hub items: order saved, %zu project(s)", g_items.size());
}
