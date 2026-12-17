#pragma once
#include <algorithm>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace openshao::cli {
// The options of Configure() that take a value. Each also works joined: --game=folder.
inline constexpr std::wstring_view kValueOptions[] = {
    L"--restart-parent", L"--restart-ready-handle", L"--restart-language", L"--restart-voice-language",
    L"--language-pack", L"--data-dir", L"--register-disc", L"--validate-disc", L"--save-dir", L"--virtual-gamepads",
    L"--launcher-test", L"--game", L"--disc", L"--record", L"--replay", L"--hash-out", L"--hash-every", L"--rng-log",
    L"--dump-dir", L"--dump-at", L"--input-script", L"--netplay-host", L"--netplay-server", L"--netplay-room",
    L"--netplay-join", L"--netplay-delay", L"--seed", L"--timeout",
};

inline bool TakesValue(std::wstring_view name) {
    return std::find(std::begin(kValueOptions), std::end(kValueOptions), name) != std::end(kValueOptions);
}

// Rewrites "--option=value" as "--option" "value" for the options above, split at the first '='. Everything else stays
// as given: the program name, the two-argument form, and the argument after a value-taking option, which is its value
// even when it looks like an option.
inline std::vector<std::wstring> ExpandJoined(const std::vector<std::wstring>& arguments) {
    std::vector<std::wstring> result;
    result.reserve(arguments.size() + 4);
    for (size_t i = 0; i < arguments.size(); ++i) {
        const std::wstring& argument = arguments[i];
        if (i == 0) { result.push_back(argument); continue; }
        if (TakesValue(argument)) {
            result.push_back(argument);
            if (i + 1 < arguments.size()) result.push_back(arguments[++i]);
            continue;
        }
        const size_t equals = argument.find(L'=');
        if (argument.starts_with(L"--") && equals != std::wstring::npos &&
            TakesValue(std::wstring_view(argument).substr(0, equals))) {
            result.push_back(argument.substr(0, equals));
            result.push_back(argument.substr(equals + 1));
        } else {
            result.push_back(argument);
        }
    }
    return result;
}
}
