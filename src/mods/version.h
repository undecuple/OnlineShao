#pragma once
#include <string_view>
namespace openshao::mods {
inline constexpr const char* RecompVersion = "0.6.0-online.2";
// Mods name the upstream version they need; the "-online.N" suffix does not change compatibility.
inline constexpr std::string_view CompatibleVersion =
    std::string_view(RecompVersion).substr(0, std::string_view(RecompVersion).find("-online."));
}
