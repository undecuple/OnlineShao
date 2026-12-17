#include "recomplauncher.h"
#include <cstdio>

static int failures = 0;
static void Check(bool value, const char* message) {
    if (!value) { ++failures; std::fprintf(stderr, "FAIL: %s\n", message); }
}

namespace fs = std::filesystem;

int main() {
    using namespace openshao::recomplauncher;
    const fs::path::string_type one = fs::path("1").native(), zero = fs::path("0").native(), yes = fs::path("true").native();
    const fs::path::string_type empty, relative = fs::path("data/folder").native();
    const fs::path absolute = fs::absolute("launcher-data");
    const fs::path::string_type absolute_text = absolute.native();

    Check(Running(one.c_str()), "RECOMPLAUNCHER=1 is running under the launcher");
    Check(!Running(zero.c_str()) && !Running(yes.c_str()) && !Running(empty.c_str()) && !Running(nullptr),
          "other values and an unset variable are not");

    Check(DataFolder(one.c_str(), absolute_text.c_str()) == absolute, "an absolute folder is the data folder");
    Check(DataFolder(one.c_str(), relative.c_str()).empty(), "a relative folder changes nothing");
    Check(DataFolder(one.c_str(), empty.c_str()).empty(), "an empty folder changes nothing");
    Check(DataFolder(one.c_str(), nullptr).empty(), "an unset folder changes nothing");
    Check(DataFolder(nullptr, absolute_text.c_str()).empty(), "a folder without RECOMPLAUNCHER changes nothing");
    Check(DataFolder(zero.c_str(), absolute_text.c_str()).empty(), "a folder with RECOMPLAUNCHER other than 1 changes nothing");

    fs::path data, saves;
    ApplyData(absolute, data, saves, false);
    Check(data == absolute && saves == absolute / "saves", "the saves go in a saves subfolder of the data folder");

    data.clear(); saves.clear();
    ApplyData({}, data, saves, false);
    Check(data.empty() && saves.empty(), "no folder leaves the options alone");

    data = "chosen-data"; saves.clear();
    ApplyData(absolute, data, saves, false);
    Check(data == "chosen-data" && saves.empty(), "--data-dir wins and the saves stay where they were");

    data.clear(); saves = "chosen-saves";
    ApplyData(absolute, data, saves, false);
    Check(data.empty() && saves == "chosen-saves", "--save-dir wins and the data folder stays where it was");

    data.clear(); saves.clear();
    ApplyData(absolute, data, saves, true);
    Check(data.empty() && saves.empty(), "--portable-saves wins");

    std::printf("Launcher environment: %d failures\n", failures);
    return failures != 0;
}
