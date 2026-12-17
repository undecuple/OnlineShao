#include "option_args.h"
#include <cstdio>

static int failures = 0;
static void Check(bool value, const char* message) {
    if (!value) { ++failures; std::fprintf(stderr, "FAIL: %s\n", message); }
}

using Arguments = std::vector<std::wstring>;

int main() {
    using namespace openshao::cli;
    Check(ExpandJoined({L"OpenShao", L"--game=C:\\Games\\Shaolin Monks"}) == Arguments{L"OpenShao", L"--game", L"C:\\Games\\Shaolin Monks"},
          "a joined option is split into the option and its value");
    Check(ExpandJoined({L"OpenShao", L"--game", L"folder"}) == Arguments{L"OpenShao", L"--game", L"folder"},
          "the two-argument form is unchanged");
    Check(ExpandJoined({L"OpenShao", L"--data-dir=/a=b/c"}) == Arguments{L"OpenShao", L"--data-dir", L"/a=b/c"},
          "only the first equals sign splits");
    Check(ExpandJoined({L"OpenShao", L"--game="}) == Arguments{L"OpenShao", L"--game", L""}, "an empty joined value stays an empty value");
    Check(ExpandJoined({L"OpenShao", L"--background=1"}) == Arguments{L"OpenShao", L"--background=1"},
          "a flag without a value is not split, so it is still refused");
    Check(ExpandJoined({L"OpenShao", L"--unknown=1", L"game=1", L"-game=1"}) == Arguments{L"OpenShao", L"--unknown=1", L"game=1", L"-game=1"},
          "unknown options and arguments without two dashes are left alone");
    Check(ExpandJoined({L"OpenShao", L"--Game=x"}) == Arguments{L"OpenShao", L"--Game=x"}, "option names are case sensitive");
    Check(ExpandJoined({L"OpenShao", L"--record", L"--seed=3"}) == Arguments{L"OpenShao", L"--record", L"--seed=3"},
          "the value of a two-argument option is not split");
    Check(ExpandJoined({L"--game=x"}) == Arguments{L"--game=x"}, "the program name is never split");
    Check(ExpandJoined({L"OpenShao", L"--game"}) == Arguments{L"OpenShao", L"--game"}, "a value-taking option at the end stays alone");
    Check(ExpandJoined({L"OpenShao", L"--no-launcher", L"--game=a", L"--netplay-join=10.0.0.2:7000", L"--timeout=20", L"--save-dir", L"s"}) ==
              Arguments{L"OpenShao", L"--no-launcher", L"--game", L"a", L"--netplay-join", L"10.0.0.2:7000", L"--timeout", L"20", L"--save-dir", L"s"},
          "joined and separate options mix");
    Check(ExpandJoined({}).empty(), "no arguments");
    for (const auto option : kValueOptions) {
        const std::wstring name(option);
        Check(ExpandJoined({L"OpenShao", name + L"=v"}) == Arguments{L"OpenShao", name, L"v"}, "every listed option splits");
    }

    std::printf("Option arguments: %d failures\n", failures);
    return failures != 0;
}
