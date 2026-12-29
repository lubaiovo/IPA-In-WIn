#include "open_link.h"
#include <algorithm>
#include <cstdio>
#include <thread>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#endif

namespace ipa {
static bool begins(std::string_view link, std::string_view scheme) {
    return link.size() > scheme.size() && std::equal(scheme.begin(), scheme.end(), link.begin(), [](char a, char b) {
        return a == (b >= 'A' && b <= 'Z' ? char(b + 32) : b);
    });
}

static size_t web(std::string_view link) { return begins(link, "https://") ? 8 : begins(link, "http://") ? 7 : 0; }

bool openable_link(std::string_view link) {
    if (link.size() > 16384 || !std::all_of(link.begin(), link.end(), [](char c) {
            return c > ' ' && c < 0x7f && std::string_view("\"<>\\^`{|}").find(c) == std::string_view::npos;
        })) return false;
    const size_t host = web(link);
    return host ? link.size() > host && std::string_view("/?#").find(link[host]) == std::string_view::npos : begins(link, "mailto:");
}

std::string link_for_log(std::string_view link) {
    const size_t host = web(link);
    if (!host) return std::string(link.substr(0, link.find(':') + 1));
    auto site = link.substr(host, link.find_first_of("/?#", host) - host);
    if (const auto user = site.rfind('@'); user != site.npos) site.remove_prefix(user + 1);
    return std::string(link.substr(0, host)).append(site);
}

bool app_in_front() {
#ifdef _WIN32
    DWORD owner = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &owner);
    return owner == GetCurrentProcessId();
#else
    return true;
#endif
}

void open_link(std::string link) {
#ifdef _WIN32
    // The shell may load extensions, which want an apartment (ShellExecuteExW, Remarks).
    std::thread([link = std::wstring(link.begin(), link.end())] {
        const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE));
        const auto result = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", link.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
        if (result <= 32) std::fprintf(stderr, "[link] Windows did not open it: %lld\n", static_cast<long long>(result));
        if (com) CoUninitialize();
    }).detach();
#endif
}
}
