// Inject two ordinary one-file write failures after a real owned header.
#include "frame_capture_file_win.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Bytes=std::vector<std::uint8_t>;

void require(bool ok,const char* why) {
    if (!ok) throw std::runtime_error(why);
}

void force_failed_payload(const std::filesystem::path& path,bool short_write) {
    D3D12_RESOURCE_DESC desc{};
    desc.Width=2; desc.Height=2; desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    Bytes img{255,0,0,255, 17,128,201,9, 5,239,81,27, 132,250,44,120};

    unsigned calls=0;
    bool real_header=false, exercised_fault=false, unexpected=false;
    auto fault=[&](HANDLE file,const void* data,DWORD size,DWORD* wrote) -> BOOL {
        ++calls;
        if (calls==1 && size==54) {
            const BOOL ok=WriteFile(file,data,size,wrote,nullptr);
            real_header=ok && *wrote==54;
            return ok;
        }
        if (calls==2 && real_header && size==16) {
            if (short_write) {
                const BOOL ok=WriteFile(file,data,size-1,wrote,nullptr);
                exercised_fault=ok && *wrote==15;
                return ok;
            }
            *wrote=size; // Isolate FALSE from the separate short-count condition.
            exercised_fault=true;
            SetLastError(ERROR_WRITE_FAULT);
            return FALSE;
        }
        unexpected=true;
        *wrote=0;
        return FALSE;
    };
    bool failure_reported=false;
    try { ipa::capture_file_detail::write_bmp_exclusive_with(path,desc,img,fault); }
    catch (const std::runtime_error& error) {
        const std::string expected=short_write ?
            "could not write swap-chain capture BMP (short write 15/16)" :
            "could not write swap-chain capture BMP (Windows error "+std::to_string(ERROR_WRITE_FAULT)+")";
        require(expected==error.what(),"unexpected create/cleanup failure while testing payload");
        failure_reported=true;
    }
    require(!unexpected && calls==2 && real_header && exercised_fault && failure_reported,
            "fixture did not hit the selected payload write failure");
    const DWORD attributes=GetFileAttributesW(path.c_str());
    const DWORD status=attributes==INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
    require(attributes==INVALID_FILE_ATTRIBUTES && status==ERROR_FILE_NOT_FOUND,
            "incomplete owned BMP stayed or was inaccessible after handle closed");
}
} // namespace

int wmain(int argc,wchar_t** argv) {
    try {
        require(argc==2,"pass the new owned s323-author-faults directory");
        const std::filesystem::path folder(argv[1]);
        require(folder.is_absolute() && folder.filename()==L"s323-author-faults" &&
                std::filesystem::is_directory(folder) && std::filesystem::is_empty(folder),
                "fixture directory must be new, empty and explicitly named");
        force_failed_payload(folder/"short.bmp",true);
        force_failed_payload(folder/"refused.bmp",false);
        require(std::filesystem::is_empty(folder),"unexpected side files after both faults");
        std::puts("capture-file-fault-cpu: real_headers=2 short_success=1 short_bytes=15/16 injected_false=1 false_reported_bytes=16");
        std::puts("capture-file-fault-cpu: write_errors=2 remaining_files=0 close_cleanup=2 owned_fixture_only=1");
        return 0;
    } catch(const std::exception& error) {
        std::fprintf(stderr,"capture-file-fault-cpu failed: %s\n",error.what());
        return 1;
    }
}
