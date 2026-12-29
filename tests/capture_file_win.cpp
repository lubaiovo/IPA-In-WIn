// Owned synthetic BMP file acceptance; uses no renderer, window or device.
#include "frame_capture_file_win.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Bytes=std::vector<std::uint8_t>;

void require(bool ok,const char* why) {
    if (!ok) throw std::runtime_error(why);
}

Bytes read_bytes(const std::filesystem::path& path) {
    std::ifstream in(path,std::ios::binary);
    require(in.is_open(),"cannot reopen owned BMP after writer closed");
    const std::istreambuf_iterator<char> begin(in),end;
    Bytes result(begin,end);
    require(!in.bad(),"error reading owned BMP");
    return result;
}
}

int wmain(int argc,wchar_t** argv) {
    try {
        require(argc==2,"pass the new owned s321-author-fixtures directory");
        const std::filesystem::path dest(argv[1]);
        require(dest.is_absolute() && dest.filename()==L"s321-author-fixtures" &&
                std::filesystem::is_directory(dest) && std::filesystem::is_empty(dest),
                "fixture directory must be new, empty and explicitly named");
        const auto picture=dest/"generated.bmp", invalid_path=dest/"must-not-exist.bmp";
        D3D12_RESOURCE_DESC desc{};
        desc.Width=2; desc.Height=2; desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        const Bytes rgba{255,0,0,255, 17,128,201,9, 5,239,81,27, 132,250,44,120};
        const Bytes expected{
            0x42,0x4d,70,0,0,0, 0,0,0,0, 54,0,0,0,
            40,0,0,0, 2,0,0,0, 0xfe,0xff,0xff,0xff, 1,0, 32,0, 0,0,0,0,
            16,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
            0,0,255,255, 201,128,17,9, 81,239,5,27, 44,250,132,120
        };
        Bytes raw=rgba;
        ipa::write_capture_bmp_exclusive(picture,desc,raw);
        const auto first=read_bytes(picture);
        require(first.size()==70 && first==expected,"file bytes differ from exact 2x2 golden");

        Bytes other(rgba.size(),0xa1);
        bool collision=false;
        try { ipa::write_capture_bmp_exclusive(picture,desc,other); }
        catch (const std::runtime_error& error) {
            const auto already_exists=std::string("cannot create new capture BMP, Windows error ")+
                std::to_string(ERROR_FILE_EXISTS);
            require(already_exists==error.what(),"failure was not ERROR_FILE_EXISTS from exclusive create");
            collision=true;
        }
        require(collision && read_bytes(picture)==first,"duplicate path replaced owned file bytes");

        Bytes short_frame(rgba.begin(),rgba.end()-1);
        const auto untouched=short_frame;
        bool bad=false;
        try { ipa::write_capture_bmp_exclusive(invalid_path,desc,short_frame); }
        catch (const std::invalid_argument&) { bad=true; }
        require(bad && short_frame==untouched && !std::filesystem::exists(invalid_path),
                "malformed data reached the file create");
        require(std::distance(std::filesystem::directory_iterator(dest),std::filesystem::directory_iterator{})==1,
                "wrong number of owned output files");
        std::puts("capture-file-cpu: created=1 exact_bytes=70 collisions_rejected=1 original_unchanged=1");
        std::puts("capture-file-cpu: malformed_rejected=1 malformed_created=0 owned_fixture_only=1");
        return 0;
    } catch(const std::exception& error) {
        std::fprintf(stderr,"capture-file-cpu failed: %s\n",error.what());
        return 1;
    }
}
