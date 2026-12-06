// gipctl: asks the gipsvc helper service to report on or turn off Xbox
// controllers. Needs no admin rights. See tools/gipsvc/README.md.

#include "../common/helper.h"

namespace {

void Usage() {
    printf(
        "gipctl: talk to the Xbox controller helper service\n\n"
        "  gipctl status                what the helper can do, and its recent actions\n"
        "  gipctl list                  connected controllers\n"
        "  gipctl off [all|<id>]        turn controllers off (default: all)\n"
        "  gipctl policy                show the power policy\n"
        "  gipctl policy sleep on|off   turn controllers off when the PC sleeps\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        Usage();
        return 2;
    }
    std::wstring cmd = argv[1];
    std::string request;
    if ((cmd == L"status" || cmd == L"list") && argc == 2) {
        request = cmd == L"status" ? "status" : "list";
    } else if (cmd == L"off" && argc <= 3) {
        std::string target = "all";
        if (argc == 3) {
            target.clear();
            for (wchar_t c : std::wstring(argv[2])) target += c < 0x80 ? char(c) : '?';  // '?' fails the hex check
            uint64_t id = 0;
            if (target != "all" && !gip::ParseId(target, &id)) {
                printf("Device id must be 1-16 hex digits (see 'gipctl list').\n");
                return 2;
            }
        }
        request = "off " + target;
    } else if (cmd == L"policy" && argc == 2) {
        request = "policy";
    } else if (cmd == L"policy" && argc == 4 && std::wstring(argv[2]) == L"sleep" &&
               (std::wstring(argv[3]) == L"on" || std::wstring(argv[3]) == L"off")) {
        request = std::wstring(argv[3]) == L"on" ? "policy sleep on" : "policy sleep off";
    } else {
        Usage();
        return 2;
    }

    std::string response;
    DWORD err = 0;
    if (!helper::Request(request, &response, &err)) {
        printf("Cannot reach the helper service: %s\n", gip::ErrorText(err).c_str());
        if (err == ERROR_FILE_NOT_FOUND)
            printf("It is not running. Install it from an elevated terminal: gipsvc install\n");
        return 1;
    }
    size_t nl = response.find('\n');
    std::string first = response.substr(0, nl);
    std::string body = nl == std::string::npos ? "" : response.substr(nl + 1);
    if (first != "ok") printf("%s\n", first.c_str());
    printf("%s", body.c_str());
    return first == "ok" ? 0 : 1;
}
