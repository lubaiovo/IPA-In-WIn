// Native Windows test child. Never opens an IPA or launches another process.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <thread>

int wmain(int argc,wchar_t** argv) {
    if (argc < 5) return 98;
    const std::wstring_view scenario=argv[1];
    const bool valid=scenario==L"plain" || scenario==L"recognized" || scenario==L"structured" ||
                     scenario==L"silent" || scenario==L"success";
    if (!valid) return 98;
    const std::filesystem::path report(argv[2]), ready(argv[3]), proceed(argv[4]);
    if (report.parent_path().parent_path().parent_path()!=ready.parent_path().parent_path().parent_path() ||
        ready.parent_path()!=proceed.parent_path()) return 98;
    {
        std::ofstream sign(ready,std::ios::binary);
        sign << "Owned Windows test child\n";
        if (!sign) return 98;
    }
    const auto timeout=std::chrono::steady_clock::now()+std::chrono::seconds(12);
    while (!std::filesystem::exists(proceed)) {
        if (std::chrono::steady_clock::now()>timeout) return 99;
        std::this_thread::sleep_for(std::chrono::milliseconds(12));
    }
    if (scenario==L"structured" || scenario==L"success") {
        std::ofstream json(report,std::ios::binary);
        json << (scenario==L"structured"
            ? "{\"result\":{\"error\":\"Owned fixture: preview configuration could not be loaded.\"}}\n"
            : "{\"result\":{\"exit_code\":0},\"fixture\":\"no guest\"}\n");
        if (!json) return 98;
    }
    if (scenario==L"success") return 0;
    if (scenario==L"plain") {
        std::fputs(" \nOwned fixture: preview-data.bin is missing.\n \n",stderr);
    } else if (scenario==L"recognized") {
        std::fputs("ipa-runner: Owned fixture: preview renderer unavailable.\n"
                   "Owned fixture: cleanup finished.\n",stderr);
    } else if (scenario==L"structured") {
        std::fputs("ipa-runner: Owned fixture: this lower-priority message is unrelated.\n",stderr);
    }
    return 42;
}
