// Owned Windows child: paints finite synthetic pixels and writes a frame and
// receipt. Never loads an app, device, window, renderer, or external process.
#include "display_settings.h"
#include "frame_capture_file_win.h"
#include "frame_summary.h"
#include <chrono>
#include <cstdio>
#include <fstream>
#include <string_view>
#include <thread>

namespace fs=std::filesystem;
void frame(const fs::path& path, unsigned w, unsigned h, unsigned seed) {
    D3D12_RESOURCE_DESC desc{};
    desc.Width=w; desc.Height=h; desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    std::vector<uint8_t> pixels(std::size_t(w)*h*4);
    for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x) {
        const auto i=4*(std::size_t(y)*w+x);
        pixels[i]=uint8_t((seed+x*3+y*5)%251);
        pixels[i+1]=uint8_t((seed*2+x*7+y)%251);
        pixels[i+2]=uint8_t((seed*3+x+y*11)%251);
        pixels[i+3]=255;
    }
    ipa::write_capture_bmp_exclusive(path,desc,pixels);
}
void mark(const fs::path& path) {
    if (fs::exists(path)) throw std::runtime_error("owned frame marker already exists");
    std::ofstream f(path,std::ios::binary);
    f << "owned frame fixture\n";
    f.close();
    if (!f) throw std::runtime_error("owned frame marker was not written");
}

void await_marker(const fs::path& ready) {
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while (!fs::exists(ready)) {
        if (std::chrono::steady_clock::now()>=deadline) throw std::runtime_error("owned frame handshake timed out");
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
}

int wmain(int argc,wchar_t** argv) {
    try {
        if (argc<6 || std::wstring_view(argv[1])!=L"--owned-frame-session") return 98;
        const std::wstring_view phase=argv[2];
        const bool failure=phase==L"ordinary-error", resized=phase==L"resized";
        const bool live=phase==L"live-first";
        if (!failure && !resized && !live && phase!=L"first") return 98;
        const auto cwd=fs::current_path();
        const fs::path settings(argv[3]), dir(argv[4]), report(argv[5]);
        if (settings!=cwd/"app/settings.json" || dir!=cwd/".build/owned-frame-session"/phase ||
            report!=cwd/"app/logs"/(std::wstring(L"owned-frame-")+std::wstring(phase)+L".json") ||
            !fs::is_directory(dir) || !fs::is_empty(dir) || fs::exists(report)) return 98;
        if (failure) {
            std::fputs("Owned fixture: preview manifest file could not be opened.\n",stderr);
            return 42;
        }

        ipa::PlistStringArrays profile;
        profile["UISupportedInterfaceOrientations"]={"UIInterfaceOrientationPortrait","UIInterfaceOrientationLandscapeRight"};
        int orientation=0;
        double zoom=1;
        const auto display=ipa::load_display_settings({},settings,profile,orientation,zoom);
        const unsigned w=display.width_points*display.scale,h=display.height_points*display.scale;
        if ((resized && (w!=778 || h!=546 || orientation<=2)) ||
            (!resized && (w!=514 || h!=682 || orientation!=1))) return 98;
        const unsigned seed=resized ? 91 : 17;
        ipa::FrameSummary summary;
        frame(dir/"first.bmp",w,h,seed);
        // Deterministic synthetic acceptance times, not real presentation latency.
        summary.record(stdout,false,10600,47,10000);
        std::fflush(stdout);
        mark(dir/"ready");
        if (live) {
            await_marker(dir/"size-saved");
            frame(dir/"during.bmp",w,h,seed+5);
            summary.record(stdout,false,18800,49,10000);
            mark(dir/"during-ready");
        }
        await_marker(dir/"stop");
        frame(dir/"last.bmp",w,h,seed+11);
        summary.record(stdout,false,27267,51,10000);
        summary.finish(stdout);
        std::fflush(stdout);
        std::ofstream out(report,std::ios::binary);
        out << "{\"fixture\":\"owned synthetic host frames\",\"result\":{\"exit_code\":0},\"width\":"
            << w << ",\"height\":" << h << ",\"finalized\":true}\n";
        out.close();
        return out ? 0 : 98;
    } catch (const std::exception& e) {
        std::fprintf(stderr,"owned frame host: %s\n",e.what());
        return 98;
    }
}
