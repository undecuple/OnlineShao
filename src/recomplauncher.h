#pragma once
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>

// RecompLauncher starts the game with RECOMPLAUNCHER=1 and RECOMPLAUNCHER_DATA, the folder for everything the game writes.
namespace openshao::recomplauncher {
using Text = std::filesystem::path::value_type;  // wchar_t on Windows, char elsewhere

inline const Text* Variable(std::string_view name) {
    const std::string key(name);
#ifdef _WIN32
    return _wgetenv(std::wstring(key.begin(), key.end()).c_str());
#else
    return std::getenv(key.c_str());
#endif
}

// True for the value "1" only.
inline bool Running(const Text* launcher) { return launcher && launcher[0] == Text('1') && launcher[1] == Text(0); }
inline bool Running() { return Running(Variable("RECOMPLAUNCHER")); }

// The data folder when running under RecompLauncher and RECOMPLAUNCHER_DATA is an absolute path; empty otherwise.
inline std::filesystem::path DataFolder(const Text* launcher, const Text* data) {
    if (!Running(launcher) || !data || !*data) return {};
    const std::filesystem::path folder(data);
    return folder.is_absolute() ? folder : std::filesystem::path{};
}
inline std::filesystem::path DataFolder() { return DataFolder(Variable("RECOMPLAUNCHER"), Variable("RECOMPLAUNCHER_DATA")); }

// Makes the launcher's folder the data folder, and its "saves" subfolder the save folder. An explicit --data-dir, --save-dir
// or --portable-saves wins, and nothing changes without a folder.
inline void ApplyData(const std::filesystem::path& folder, std::filesystem::path& data_dir, std::filesystem::path& save_dir,
                      bool portable_saves) {
    if (folder.empty() || !data_dir.empty() || !save_dir.empty() || portable_saves) return;
    data_dir = folder;
    save_dir = folder / "saves";
}
}
