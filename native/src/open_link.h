#pragma once
#include <string>
#include <string_view>

namespace ipa {
// A link that goes to a program of the PC: an absolute http, https or mailto URL as RFC 3986 writes it, so that it
// carries no quote, space or control character.
bool openable_link(std::string_view link);
// The part for the log: a link may carry the name or the session of the user.
std::string link_for_log(std::string_view link);
// Whether a window of this process has the focus. iOS lets only the App in front open links; once the browser has come
// up, an App that goes on opening links stops there too.
bool app_in_front();
// Asks Windows to open it with the user's program for its scheme, on a thread of its own.
void open_link(std::string link);
}
