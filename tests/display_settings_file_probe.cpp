// A file-only executable for the production settings parser, no runner start.
#include "display_settings.h"

#include <cstdio>
#include <exception>
#include <fstream>
#include <iterator>
#include <string_view>

int wmain(int argc,wchar_t** argv) {
    if (argc!=3 && argc!=4) return 2;
    try {
        ipa::PlistStringArrays arrays;
        const std::wstring_view caps=argv[2];
        const auto key="UISupportedInterfaceOrientations";
        if (caps==L"plist") {
            if (argc!=4) return 2;
            const std::filesystem::path owned(argv[3]);
            if (owned.filename()!=L"Info.plist" || std::filesystem::file_size(owned)>4*1024*1024)
                return 2;
            std::ifstream in(owned,std::ios::binary);
            if (!in) return 2;
            const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(in),{}};
            (void)ipa::read_info_plist(bytes,&arrays);
        } else if (argc!=3) return 2;
        else if (caps==L"both") arrays[key]={"UIInterfaceOrientationPortrait","UIInterfaceOrientationLandscapeRight"};
        else if (caps==L"portrait") arrays[key]={"UIInterfaceOrientationPortrait"};
        else if (caps==L"ipad-left") {
            arrays[key]={"UIInterfaceOrientationPortrait"};
            arrays["UISupportedInterfaceOrientations~ipad"]={"UIInterfaceOrientationLandscapeLeft"};
        } else if (caps==L"phone-only") {
            arrays[key]={"UIInterfaceOrientationPortrait"};
            arrays["UIDeviceFamily"]={"1"};
        } else return 2;
        int orientation=0;
        double scale=1;
        const auto display=ipa::load_display_settings({},std::filesystem::path(argv[1]),arrays,orientation,scale);
        std::printf("{\"width\":%u,\"height\":%u,\"orientation\":%d,\"screen_scale\":%u,"
                    "\"refresh\":%u,\"window_scale\":%.8f,\"unlock\":%s}\n",
                    display.width_points,display.height_points,orientation,display.scale,
                    display.refresh_hz,scale,display.unlock_frame_rate ? "true" : "false");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr,"display settings probe: %s\n",e.what());
        return 1;
    }
}
