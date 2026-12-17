#pragma once
#include <map>
#include <string>
#include <toml++/toml.hpp>
#include "launcher_settings.h"

namespace openshao::launcher {
bool Show();
bool DiscordPresenceEnabled();
bool ShouldPersist();
void Load(const void* table);
void Save(void* table);
bool Persist(const toml::table& table, std::string& error);
unsigned Language();
unsigned VoiceLanguageIndex();
float AudioGain();
const Settings& Current();
bool ApplyInGame(const Settings& settings,bool save,std::string& error);
Settings Saved();
// Online play (netplay/session_rules.h): the simulation-affecting values of the current settings, as the host sends them, and the
// guest's taking of the host's values for the session. In memory only: settings.toml keeps this player's own values.
std::map<std::string, std::string> RuleValues();
bool ApplySessionRules(const std::map<std::string, std::string>& host, std::string& error, std::string& summary);
bool LanguageAvailable(std::string_view language);
}
