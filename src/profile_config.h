#pragma once
#include "config.h"

std::wstring NormalizeProfilePath(const std::wstring& path);
std::wstring DefaultProviderPath(ProfileType type); // legacy migration / detection only
std::wstring ProfileId(const Profile& profile);
const wchar_t* ProfileTypeName(ProfileType type);
void ReadProfileConfig(const std::string& content, Config& config);

// profile_<n>_key as the rest of the app sees it: trimmed, lowercased, and
// empty for anything that isn't 1-32 characters of a-z, 0-9, '-' or '_'
// (warned about, since the user meant to name the account something).
// `slot` only names the slot in that warning.
std::wstring NormalizeProfileKey(const std::wstring& key, int slot);

// profile_<n>_tags split on commas: trimmed, lowercased, blanks and
// duplicates dropped, in the order written.
std::vector<std::wstring> SplitProfileTags(const std::wstring& value);

// Pure conversion, then an exact backup + atomic replacement wrapper.
// New-format files are never reinterpreted using legacy defaults.
bool MigrateLegacyProfiles(const std::string& content, std::string& converted);
std::string MigrateProfileConfigFile(const std::wstring& path, const std::string& content);
