#include "d3d12_surface.h"
#include "gpu_fence.h"
#include "d3d12_overlay_contract.h"
#include "frame_capture_pixels.h"
#include "d3d12_metal.h"
#include "guest_memory.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <system_error>
#include <exception>
#include <latch>
#include <thread>
#include <mutex>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The checked entry the production presenter uses (d3d12_metal.cpp present_impl).
static void blend(ipa::D3D12Surface& surface, const ipa::WindowOverlay& overlay) {
    surface.blend_overlay(ipa::overlay_contract::PresentOverlayPlanes<ipa::WindowOverlay>::check(&overlay));
}

// The RGBA allocation used for sampling is not the IOSurface's byte layout.
// Exercise both blit paths, including a private buffer with aligned pitch.
static bool planar_access(ipa::MetalGraphics& metal, ipa::GuestMemory& memory, uint64_t address) {
    const auto queue = metal.new_queue();
    const auto planar = metal.create_420_surface({2,540,4,4,1,1,1,1,1}, {address,8,address+64,16}, memory);
    const auto rgba = metal.create_texture({2,70,4,4,1,1,1,1,1});
    const auto buffer = metal.new_buffer(1024,0,0,memory);
    unsigned rejected = 0, tested = 0;
    auto check = [&](const char* name, auto operation) {
        ++tested;
        try { operation(); }
        catch (const std::invalid_argument& e) {
            // Texture::require_nonplanar and new_texture_view name it so, for every format.
            if (std::string_view(e.what()).find("video picture") == std::string_view::npos) throw;
            ++rejected;
            return;
        }
        std::fprintf(stderr, "unexpected planar access: %s\n", name);
    };
    check("read", [&] { metal.read(planar,{0,0,4,4,0,16}); });
    check("view", [&] { metal.new_texture_view(planar,{{2,70,4,4,1,1,1,1,1}}); });
    IPAMetalTransfer region{0,0,0,4,4,1,0,0,address+256,16,0};
    for (bool upload : {false,true}) {
        check("transfer", [&] { metal.transfer(planar,region,memory,upload); });
        IPAMetalCommand cmd{};
        auto submit = [&] { metal.submit(queue,{&cmd,1},memory); };
        cmd.kind = upload ? IPAMetalBufferToTexture : IPAMetalTextureToBuffer;
        cmd.texture_copy = {buffer,planar,0,0,region};
        cmd.texture_copy.region.bytes = 0;
        check("compact buffer", submit);
        cmd.texture_copy.region.row_stride = 256;
        check("aligned buffer", submit);
        cmd.kind = IPAMetalCopyTexture;
        cmd.image_copy = {upload ? rgba : planar, upload ? planar : rgba, 0,0,0,0,{},{},{4,4,1}};
        check("texture copy",submit);
    }
    check("buffer alias", [&] { metal.link_buffer_texture(planar,buffer,0,256); });
    check("reattach", [&] { metal.attach_surface(planar,address,16,memory); });
    check("resolve", [&] {
        IPAMetalCommand cmd{};
        cmd.kind = IPAMetalResolveColor;
        cmd.resolve = {planar,rgba,0,0};
        metal.submit(queue,{&cmd,1},memory);
    });
    check("clear", [&] {
        IPAMetalClear clear{planar,{}};
        metal.commit(queue,{&clear,1});
    });
    std::mutex mutex;
    std::unique_lock lock(mutex);
    const auto layer = metal.new_layer();
    double time = 0;
    ipa::WindowOverlay overlay;
    check("overlay snapshot", [&] { metal.snapshot_overlay(planar,overlay,lock); });
    check("overlay accept", [&] { metal.accept_overlay(planar,lock); });
    check("present", [&] { metal.present(layer,planar,nullptr,nullptr,time,lock,nullptr); });
    check("discard", [&] { metal.discard(planar,memory); });
    // A failed copy must not poison the next valid use of the same queue.
    std::array<uint8_t,64> pattern{};
    for (size_t i=0; i<pattern.size(); ++i) pattern[i]=uint8_t(3*i+29);
    if (!memory.write(region.bytes,pattern.data(),pattern.size())) return false;
    metal.transfer(rgba,region,memory,true);
    IPAMetalCommand cmds[2]{};
    cmds[0].kind = IPAMetalTextureToBuffer;
    cmds[0].texture_copy = {buffer,rgba,0,0,{0,0,0,4,4,1,0,0,0,256,0}};
    const auto out = metal.create_texture({2,70,4,4,1,1,1,1,1});
    cmds[1].kind = IPAMetalBufferToTexture;
    cmds[1].texture_copy = cmds[0].texture_copy;
    cmds[1].texture_copy.texture = out;
    metal.submit(queue,cmds,memory);
    const auto result = metal.read(out,{0,0,4,4,0,16});
    if (!std::equal(pattern.begin(),pattern.end(),result.begin(),result.end())) return false;
    metal.release(out);
    metal.release(layer);
    metal.release(rgba);
    metal.release(planar);
    metal.release(buffer);
    metal.release(queue);
    std::printf("D3D12 RGB8_420_2P: %u/%u unsupported accesses rejected\n",rejected,tested);
    return rejected == tested;
}

// A paused 2x2 Metal base, enlarged to a 6x6 composition. The one-pixel
// stripe in the overlay must never be reduced to the drawable resolution.
static bool scaled_overlay(ipa::MetalGraphics& metal, ipa::GuestMemory& memory, uint64_t address, uint32_t format) {
    const uint8_t base[] = {0,0,0,0, 120,0,0,120, 0,120,0,120, 120,120,0,240};
    if (!memory.write(address,base,sizeof base)) return false;
    const auto texture = metal.create_texture({2,format,2,2,1,1,1,1,1});
    metal.transfer(texture,{0,0,0,2,2,1,0,0,address,8,0},memory,true);
    const auto layer = metal.new_layer();
    ipa::WindowOverlay overlay;
    overlay.width = overlay.height = overlay.display_width = overlay.display_height = 6;
    overlay.revision = overlay.bitmap_revision = 1;
    overlay.rgba.resize(6*6*4);
    for (int y=0; y<6; ++y) {
        auto* stripe = &overlay.rgba[(y*6+3)*4];
        std::fill_n(stripe,4,255);
    }
    std::mutex mutex;
    std::unique_lock lock(mutex);
    // First grow on a UIKit-only commit, toggle several times, then update
    // the base while compositing and after returning to direct copying.
    for (int pass=0; pass<9; ++pass) {
        const bool visible = pass % 2;
        const unsigned n = visible ? 6 : 2;
        std::vector<uint8_t> pixels, last;
        double time = 0;
        const auto desc = metal.present(layer, pass==0 || pass>=7 ? texture : 0, nullptr,
                                        &pixels,time,lock,visible ? &overlay : nullptr);
        const auto shown = metal.read_presented(layer,last);
        if (desc.Width!=n || desc.Height!=n || shown.Width!=n || shown.Height!=n ||
            pixels.size()!=n*n*4 || last!=pixels || !time) {
            std::fprintf(stderr,"format %u pass %d width %llu, height %u, capture %zu, last %zu\n",
                         format,pass,desc.Width,desc.Height,pixels.size(),last.size());
            return false;
        }
        if (!visible) {
            if (!std::equal(std::begin(base),std::end(base),pixels.begin())) {
                std::fprintf(stderr,"format %u pass %d: unscaled bytes differ, last alpha %u\n",
                             format,pass,pixels.back());
                return false;
            }
            continue;
        }
        // Bilinear clamp: destination centres map to source -1/3 .. 4/3.
        constexpr int ramp[] = {0,0,40,80,120,120};
        for (int y=0; y<6; ++y) for (int x=0; x<6; ++x) {
            const int expected[] = {ramp[x],ramp[y],0,ramp[x]+ramp[y]};
            for (int k=0; k<4; ++k) {
                const int value = pixels[(y*6+x)*4+k];
                if (std::abs(value-(x==3 ? 255 : expected[k])) > 1) {
                    std::fprintf(stderr,"format %u pass %d (%d,%d) channel %d: %d\n",format,pass,x,y,k,value);
                    return false;
                }
            }
        }
    }
    metal.release(texture);
    metal.release(layer);
    return true;
}

// The first plane moves and changes without changing the second. The latter
// alternates between a masked drawable, an unmasked drawable and a bitmap.
// In particular, scissoring the first plane must not clip the next one.
static bool sparse_overlay(ipa::MetalGraphics& metal, ipa::GuestMemory& memory, uint64_t address) {
    constexpr unsigned w = 256, h = 128;
    ipa::D3D12Surface surface(nullptr,w,h,metal.device());
    ipa::WindowOverlay mix;
    mix.layers.resize(2);
    auto& a = mix.layers[0];
    auto& b = mix.layers[1];
    const uint8_t green[] = {0,255,0,255};
    if (!memory.write(address,green,sizeof green)) return false;
    const auto texture = metal.create_texture({2,70,1,1,1,1,1,1,1});
    metal.transfer(texture,{0,0,0,1,1,1,0,0,address,4,0},memory,true);
    std::mutex mutex;
    std::unique_lock lock(mutex);
    // Like a drawable presented by the guest, complete the upload before
    // taking its compositor snapshot.
    metal.accept_overlay(texture,lock);
    for (unsigned pass=0; pass<9; ++pass) {
        ++mix.revision;
        const unsigned dx = pass==1 ? 25 : 0;
        const unsigned dy = pass==1 ? 28 : 0;
        const unsigned x = pass==4 ? 0 : pass==5 ? 190 : 41;
        const unsigned y = pass==4 ? 0 : pass==5 ? 96 : 71;
        a.x = float(dx)/w; a.y = float(dy)/h;
        a.width = 191; a.height = 97;
        a.span_x = float(a.width)/w; a.span_y = float(a.height)/h;
        if (pass!=1) {
            ++a.bitmap_revision;
            a.rgba.assign(a.width*a.height*4,0);
            if (pass!=2) {
                auto* p = &a.rgba[(a.width*y+x)*4];
                p[0] = 120;
                p[3] = pass==3 ? 0 : 120; // RGB still adds with source blend ONE.
            }
        }
        if (pass>=6) {
            b.x = .875f; b.y = .75f; b.span_x = .125f; b.span_y = .25f;
            b.masked = pass==6;
            if (pass!=8) metal.snapshot_overlay(texture,b,lock);
            else b.texture.Reset();
            b.width = b.height = 32;
            ++b.bitmap_revision;
            b.rgba.clear();
            if (pass!=7) {
                b.rgba.resize(32*32*4);
                for (unsigned j=0; j<32*32; ++j)
                    if (!b.masked || j%32<9) b.rgba[4*j+1] = b.rgba[4*j+3] = 255;
            }
        }
        std::vector<uint8_t> pixels;
        surface.clear({0,0,1,1});
        blend(surface, mix);
        surface.present(&pixels);
        for (unsigned row=0; row<h; ++row) for (unsigned col=0; col<w; ++col) {
            std::array<uint8_t,4> expected{0,0,255,255};
            if (col==dx+x && row==dy+y && pass!=2)
                expected = {120,0,uint8_t(pass==3 ? 255 : 135),255};
            if (pass>=6 && row>=96 && col>=224 && (pass!=6 || col<233))
                expected = {0,255,0,255};
            if (!std::equal(expected.begin(),expected.end(),pixels.begin()+4*(row*w+col))) {
                std::fprintf(stderr,"sparse overlay mismatch pass %u at %u,%u\n",pass,col,row);
                return false;
            }
        }
    }
    metal.release(texture);
    return true;
}

// Non-aligned row lengths, last partial blocks, a crop and a scaled plane.
// Exercise a bitmap revision that stays unchanged when only the crop changes.
static bool overlay_edges(ipa::MetalGraphics& metal) {
    constexpr unsigned w = 256, h = 128;
    ipa::D3D12Surface surface(nullptr,w,h,metal.device());
    ipa::WindowOverlay layer;
    auto render = [&](const std::vector<uint8_t>& expected) {
        std::vector<uint8_t> pixels;
        ++layer.revision;
        surface.clear({0,0,0,0});
        blend(surface, layer);
        surface.present(&pixels);
        if (pixels==expected) return true;
        const auto mismatch = std::mismatch(pixels.begin(),pixels.end(),expected.begin(),expected.end());
        std::fprintf(stderr,"overlay edges, width %u, pass %llu, byte %zu\n",layer.width,
                     static_cast<unsigned long long>(layer.revision),size_t(mismatch.first-pixels.begin()));
        return false;
    };
    layer.height=h;
    for (unsigned width : {1u,7u,15u,16u,17u,30u,31u,32u,33u,63u,65u,129u,251u}) {
        layer.width=width;
        layer.span_x=float(width)/w;
        ++layer.bitmap_revision;
        layer.rgba.assign(width*h*4,0);
        std::vector<uint8_t> expected(w*h*4);
        // The left/right extremes lie strictly between the top/bottom marks.
        for (unsigned j=1; j<=5; ++j) {
            const unsigned x=j==2 ? width-1 : j==4 ? 0 : width/2;
            const unsigned y=j*20;
            for (unsigned k=0; k<4; ++k)
                layer.rgba[(y*width+x)*4+k]=expected[(y*w+x)*4+k]=uint8_t(100+j);
        }
        if (!render(expected)) return false;
    }
    layer.span_x=1;
    for (unsigned pass=0; pass<3; ++pass) {
        layer.width=pass==2 ? w/2 : w;
        const unsigned left=pass==2 ? 40 : 168;
        if (pass!=1) {
            ++layer.bitmap_revision;
            layer.rgba.assign(layer.width*h*4,0);
            for (unsigned y=0; y<h; ++y)
                std::fill_n(layer.rgba.begin()+(y*layer.width+left)*4,32*4,200);
        }
        layer.crop[0]=pass==1 ? .5f : 0;
        layer.crop[2]=pass==1 ? .5f : 1;
        std::vector<uint8_t> expected(w*h*4);
        for (unsigned y=0; y<h; ++y) {
            auto row=expected.begin()+y*w*4;
            if (!pass) std::fill_n(row+168*4,32*4,200);
            else {
                // Two destination pixels per texel. At either side of an
                // edge the linear filter sees one or three quarters white.
                std::fill_n(row+81*4,62*4,200);
                for (unsigned x : {79u,144u}) std::fill_n(row+x*4,4,50);
                for (unsigned x : {80u,143u}) std::fill_n(row+x*4,4,150);
            }
        }
        if (!render(expected)) return false;
    }
    return true;
}

// Opt-in timing only. One overlay bitmap at phone resolution, with/without
// upload. The fence is included, readback and first-time setup are excluded.
static int benchmark_overlay() {
    constexpr unsigned w=1170, h=2532, frames=20;
    ipa::D3D12Surface surface(nullptr,w,h);
    ipa::WindowOverlay layer;
    layer.width=w; layer.height=h;
    layer.rgba.resize(w*h*4);
    using Clock = std::chrono::steady_clock;
    for (unsigned extent : {96u,h,0u}) {
        std::fill(layer.rgba.begin(),layer.rgba.end(),0);
        std::fill_n(layer.rgba.end()-extent*w*4,extent*w*4,128);
        ++layer.bitmap_revision;
        for (bool upload : {false,true}) {
            std::array<double,frames> ms{};
            for (int i=-3; i<int(frames); ++i) {
                ++layer.revision;
                if (upload) {
                    ++layer.bitmap_revision;
                    if (extent) layer.rgba[layer.rgba.size()-4] ^= 1;
                }
                const auto t=Clock::now();
                surface.clear({0,0,1,1});
                blend(surface, layer);
                surface.present();
                if (i>=0) ms[i]=std::chrono::duration<double,std::milli>(Clock::now()-t).count();
            }
            std::printf("rows=%u upload=%u ms",extent,unsigned(upload));
            for (auto v : ms) std::printf(" %.3f",v);
            std::puts("");
        }
    }
    return 0;
}

// A layer may appear more than once. Each slot must retain its original
// image even when the source is immediately reused for the next frame.
static int snapshot_probe(bool benchmark) {
    ipa::GuestMemory memory;
    constexpr uint64_t address = 0x10000;
    constexpr unsigned side = 256;
    if (!memory.map(address, side*side*4, ipa::kProtRead | ipa::kProtWrite, "overlay probe")) return 14;
    ipa::MetalGraphics metal;
    if (benchmark) std::printf("adapter=%s\n",metal.adapter_name().c_str());
    const uint64_t a = metal.create_texture({2,70,side,side,1,1,1,1,1});
    const uint64_t b = metal.create_texture({2,80,side,side,1,1,1,1,1});
    std::mutex mutex;
    std::unique_lock lock(mutex);
    std::vector<uint8_t> data(side*side*4,255);
    const auto paint = [&](unsigned phase) {
        for (unsigned i=0; i<side*side; ++i) {
            data[4*i] = uint8_t(20+phase);
            data[4*i+1] = uint8_t(40+phase);
            data[4*i+2] = uint8_t(90+phase);
        }
        if (!memory.write(address,data.data(),data.size())) return false;
        for (auto id : {a,b}) metal.transfer(id,{0,0,0,side,side,1,0,0,address,side*4,0},memory,true);
        metal.accept_overlay(a,lock);
        return true;
    };
    if (!paint(0)) return 15;
    ipa::WindowOverlay mix;
    ipa::D3D12Surface surface(nullptr,512,32,metal.device());
    std::array<uint64_t,128> ids{};
    std::array<ipa::MetalGraphics::OverlaySnapshot,128> batch;
    using Clock = std::chrono::steady_clock;
    for (unsigned n : {1u, 4u, 16u, 2u, 8u, 128u, 1u}) {
        if (benchmark && (n == 128 || n == 2 || n == 8)) continue;
        mix.layers.resize(n);
        const int runs = benchmark ? 35 : 3;
        std::vector<double> us;
        for (int j=0; j<runs; ++j) {
            if (!benchmark && !paint(j)) return 16;
            ++mix.revision;
            for (unsigned i=0; i<n; ++i) {
                auto& dst = mix.layers[i];
                ids[i] = ((i+(benchmark ? 0 : j))&1) ? b : a;
                dst.x = float(i)/n;
                dst.span_x = 1.f/n;
                batch[i] = {ids[i],&dst};
            }
            const auto begin = Clock::now();
            metal.snapshot_overlays({batch.data(),n},lock);
            if (benchmark) {
                if (j>=5) us.push_back(std::chrono::duration<double,std::micro>(Clock::now()-begin).count());
                continue;
            }
            if (!lock.owns_lock() || !paint(40+j)) return 17;
            // Deliberately fail after one recorded copy. A rejected batch
            // must not submit that copy or poison the next frame's list.
            if (n == 4 && j == 1) {
                auto bad = batch;
                bad[1].texture = 0;
                const auto prior = bad[0].target->revision;
                try {
                    metal.snapshot_overlays({bad.data(),n},lock);
                    return 20;
                } catch (const std::invalid_argument& error) {
                    if (std::string(error.what()).find("names no live object") == std::string::npos)
                        throw;
                }
                if (!lock.owns_lock() || bad[0].target->revision != prior) return 21;
            }
            std::vector<uint8_t> pixels;
            surface.clear({0,0,0,1});
            blend(surface, mix);
            surface.present(&pixels);
            if (pixels.size()!=512*32*4) return 18;
            for (unsigned i=0; i<512*32; ++i) {
                const bool bgra = ids[(i%512)*n/512] == b;
                if (pixels[4*i] != (bgra ? 90 : 20)+j || pixels[4*i+1] != 40+j ||
                    pixels[4*i+2] != (bgra ? 20 : 90)+j || pixels[4*i+3] != 255) {
                    std::fprintf(stderr,"snapshot mismatch n=%u pass=%d pixel=%u\n",n,j,i);
                    return 19;
                }
            }
        }
        if (benchmark) {
            std::printf("snapshots=%u us",n);
            for (auto v : us) std::printf(" %.3f",v);
            std::puts("");
        }
    }
    metal.release(a);
    metal.release(b);
    if (!benchmark) std::puts("D3D12 snapshots: 21 frames, 344064 pixels, drawable reuse, rejected batch and RGBA/BGRA verified");
    return 0;
}

static void expect_transfer_read(ipa::D3D12Surface& surface, std::span<const uint8_t> source,
                                 UINT width, UINT height, size_t stride) {
    std::vector<uint8_t> pixels;
    const auto desc = surface.read_presented(pixels);
    const size_t row = size_t(width) * 4;
    if (desc.Width != width || desc.Height != height || desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
        pixels.size() != row * height)
        throw std::runtime_error("staging readback dimensions or format mismatch");
    for (UINT y = 0; y < height; ++y) {
        auto line = source.subspan(y * stride, row);
        if (!std::equal(line.begin(), line.end(), pixels.begin() + y * row))
            throw std::runtime_error("staging readback pixel mismatch");
    }
}

static int verify_transfer_lifecycle() {
    auto device = ipa::D3D12Surface::create_device();
    constexpr UINT w = 13, h = 7;
    {
        // The first read may be a snapshot of a frame that neither captured
        // nor sampled its contents at presentation.
        ipa::D3D12Surface delayed(nullptr, w, h, device.Get());
        std::vector<uint8_t> red(size_t(w) * h * 4);
        for (size_t i = 0; i < red.size(); i += 4)
            red[i] = red[i + 3] = 255;
        delayed.clear({1, 0, 0, 1});
        delayed.present();
        expect_transfer_read(delayed, red, w, h, w * 4);
    }
    ipa::D3D12Surface surface(nullptr, w, h, device.Get());
    double changed = 0;
    surface.clear({0, 1, 0, 1});
    surface.present();
    surface.clear({0, 1, 0, 1});
    surface.present(nullptr, &changed);
    if (changed != -1) return 21;
    surface.clear({1, 0, 0, 1});
    surface.present(nullptr, &changed);
    if (changed != 1) return 22;
    for (const auto& [width, height] : std::array<std::array<UINT, 2>, 4>{{{13, 7}, {19, 11}, {9, 5}, {22, 8}}}) {
        surface.set_output_size(width, height);
        const size_t stride = size_t(width) * 4 + 20;
        std::vector<uint8_t> image(stride * height, 0xf3);
        for (UINT y = 0; y < height; ++y) {
            for (UINT x = 0; x < width; ++x) {
                auto* pixel = image.data() + y * stride + x * 4;
                pixel[0] = uint8_t(x * 3 + 11);
                pixel[1] = uint8_t(y * 7 + 13);
                pixel[2] = uint8_t(width + height);
                pixel[3] = 255;
            }
        }
        surface.upload_rgba(image, stride);
        surface.present();
        expect_transfer_read(surface, image, width, height, stride);
        // The sizes straddle original capacity and texture row padding. Make
        // sure the capture-at-present path agrees with a deferred snapshot.
        std::vector<uint8_t> pixels;
        surface.upload_rgba(image, stride);
        surface.present(&pixels);
        if (pixels.size() != size_t(width) * height * 4) return 23;
        for (UINT y = 0; y < height; ++y) {
            const auto begin = image.data() + y * stride;
            if (!std::equal(begin, begin + width * 4, pixels.begin() + y * width * 4)) return 24;
        }
    }
    std::puts("D3D12 staging lifecycle: deferred snapshot, sample-only, and padded uploads across four sizes");
    return 0;
}

static int verify_snapshot_resize(bool grow) {
    constexpr UINT w = 13, h = 7;
    ipa::D3D12Surface surface(nullptr, w, h);
    std::vector<uint8_t> pixels;
    const auto expect = [&](const char* name, UINT width, UINT height, const std::array<uint8_t, 4>& rgba) {
        const auto desc = surface.read_presented(pixels);
        if (desc.Width != width || desc.Height != height || pixels.size() != size_t(width) * height * 4) {
            std::fprintf(stderr, "%s: expected %ux%u, observed %llux%u / %zu bytes\n",
                         name, width, height, static_cast<unsigned long long>(desc.Width), desc.Height, pixels.size());
            return false;
        }
        for (size_t i = 0; i < pixels.size(); ++i) {
            if (pixels[i] != rgba[i % 4]) {
                std::fprintf(stderr, "%s: pixel mismatch at byte %zu\n", name, i);
                return false;
            }
        }
        return true;
    };
    surface.clear({1, 0, 0, 1});
    surface.present();
    surface.clear({0, 1, 0, 1});
    surface.present();
    if (!expect("before resize", w, h, {0, 255, 0, 255})) return 26;

    const UINT next_w = grow ? 17 : 9;
    const UINT next_h = grow ? 8 : 5;
    surface.set_output_size(next_w, next_h);
    if (grow) {
        const auto desc = surface.read_presented(pixels);
        if (desc.Width || desc.Height || !pixels.empty()) {
            std::fprintf(stderr, "after buffer growth: no presented frame expected, got %llux%u / %zu bytes\n",
                         static_cast<unsigned long long>(desc.Width), desc.Height, pixels.size());
            return 27;
        }
    } else if (!expect("after source shrink, before present", w, h, {0, 255, 0, 255})) {
        return 28;
    }

    surface.clear({0, 0, 1, 1});
    surface.present();
    if (!expect("first frame after resize", next_w, next_h, {0, 0, 255, 255})) return 29;
    std::printf("D3D12 snapshot after %s: no stale dimensions or pixels\n", grow ? "buffer growth" : "source shrink");
    return 0;
}

static int overlay_accept_probe(bool benchmark) {
    constexpr UINT side = 32;
    constexpr uint64_t address = 0x10000;
    constexpr std::array<std::array<uint8_t, 4>, 3> colors{{
        {255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255},
    }};
    ipa::GuestMemory memory;
    if (!memory.map(address, ipa::GuestMemory::kPage, ipa::kProtRead | ipa::kProtWrite, "overlay accept probe")) return 31;
    ipa::MetalGraphics metal;
    const std::array<uint64_t, 2> queues{metal.new_queue(), metal.new_queue()};
    const std::array<uint64_t, 2> textures{
        metal.create_texture({2, 70, side, side, 1, 1, 1, 1, 5}),
        metal.create_texture({2, 70, side, side, 1, 1, 1, 1, 5}),
    };
    std::mutex mutex;
    std::unique_lock lock(mutex);
    const auto paint = [&](unsigned slot, unsigned color) {
        IPAMetalCommand cmd{};
        cmd.kind = IPAMetalClearColor;
        cmd.clear.texture = textures[slot];
        for (unsigned channel = 0; channel < 4; ++channel)
            cmd.clear.color[channel] = float(colors[color][channel]) / 255;
        return metal.schedule(queues[slot], {&cmd, 1}, memory);
    };
    double last = 0;
    const auto accept = [&](unsigned slot) {
        const double accepted = metal.accept_overlay(textures[slot], lock);
        if (!lock.owns_lock() || !(accepted > 0) || accepted < last)
            throw std::runtime_error("invalid overlay acceptance time or lock");
        last = accepted;
    };
    if (benchmark) {
        const auto warm_a = paint(0, 0), warm_b = paint(1, 1);
        accept(0);
        metal.complete(warm_b, memory, &lock);
        metal.complete(warm_a, memory, &lock);
        std::printf("adapter=%s\n", metal.adapter_name().c_str());
        std::puts("mode,round,accept_us");
        using Clock = std::chrono::steady_clock;
        for (bool queued : {false, true}) {
            for (unsigned i = 0; i < 104; ++i) {
                uint64_t a = 0, b = 0;
                if (queued) {
                    a = paint(0, i % 3);
                    b = paint(1, (i + 1) % 3);
                }
                const auto begin = Clock::now();
                accept(i % 2);
                const double us = std::chrono::duration<double, std::micro>(Clock::now() - begin).count();
                if (queued) {
                    metal.complete(b, memory, &lock);
                    metal.complete(a, memory, &lock);
                }
                if (i >= 8) std::printf("%s,%u,%.3f\n", queued ? "two_queues" : "idle", i - 8, us);
            }
        }
        return 0;
    }

    ipa::WindowOverlay mix;
    mix.display_width = side * 2;
    mix.display_height = side;
    mix.layers.resize(2);
    std::array<ipa::MetalGraphics::OverlaySnapshot, 2> batch;
    for (unsigned i = 0; i < 2; ++i) {
        mix.layers[i].x = .5f * i;
        mix.layers[i].span_x = .5f;
        batch[i] = {textures[i], &mix.layers[i]};
    }
    ipa::D3D12Surface surface(nullptr, side * 2, side, metal.device());
    unsigned frames = 0;
    const auto expect = [&](unsigned a, unsigned b) {
        ++mix.revision;
        metal.snapshot_overlays(batch, lock);
        if (!lock.owns_lock()) throw std::runtime_error("overlay snapshot lost caller's device lock");
        std::vector<uint8_t> pixels;
        surface.clear({0, 0, 0, 1});
        blend(surface, mix);
        surface.present(&pixels);
        if (pixels.size() != size_t(side * 2) * side * 4)
            throw std::runtime_error("overlay probe readback size");
        for (unsigned y = 0; y < side; ++y)
            for (unsigned x = 0; x < side * 2; ++x) {
                const auto& rgb = colors[x < side ? a : b];
                if (!std::equal(rgb.begin(), rgb.end(), pixels.begin() + (y * side * 2 + x) * 4))
                    throw std::runtime_error("overlay drawable reused or accepted before its content was ready");
            }
        ++frames;
    };
    for (unsigned i = 0; i < 24; ++i) {
        const auto a = i % 3, b = (i + 1) % 3;
        const auto t0 = paint(0, a), t1 = paint(1, b);
        accept(i % 2);
        accept((i + 1) % 2);
        expect(a, b);
        // Acceptance must not retire a guest ticket or consume its waiter.
        metal.complete(t1, memory, &lock);
        metal.complete(t0, memory, &lock);
    }
    std::array<uint8_t, side * side * 4> green;
    for (size_t i = 0; i < green.size(); ++i) green[i] = colors[1][i % 4];
    if (!memory.write(address, green.data(), green.size())) return 32;
    metal.transfer(textures[0], {0, 0, 0, side, side, 1, 0, 0, address, side * 4, 0}, memory, true);
    accept(0); // No guest command was scheduled to flush the upload.
    expect(1, 0);
    std::printf("D3D12 overlay acceptance: %u frames, two queues, independent retirement and deferred upload\n", frames);
    return 0;
}

static int verify_transparent_overlay() {
    constexpr unsigned w = 17, h = 13, glyph_x = 6, glyph_y = 8;
    constexpr std::array<uint8_t, 4> blue{0, 0, 255, 255}, green{0, 255, 0, 255}, additive{128, 0, 255, 255};
    ipa::MetalGraphics metal;
    ipa::D3D12Surface surface(nullptr, w, h, metal.device());
    std::mutex mutex;
    std::unique_lock lock(mutex);
    ipa::WindowOverlay mix;
    mix.display_width = w;
    mix.display_height = h;
    mix.layers.resize(1);
    auto& layer = mix.layers.front();
    layer.width = w;
    layer.height = h;
    layer.rgba.resize(w * h * 4);
    layer.bitmap_revision = 1;
    unsigned frames = 0;
    const auto expect = [&](const char* stage, const auto& standard, const auto& pixel_at_glyph) {
        ++mix.revision;
        std::vector<uint8_t> pixels;
        surface.clear({0, 0, 1, 1});
        blend(surface, mix);
        surface.present(&pixels);
        if (pixels.size() != w * h * 4) throw std::runtime_error("transparent overlay probe size");
        for (unsigned y = 0; y < h; ++y)
            for (unsigned x = 0; x < w; ++x) {
                const auto& color = (x == glyph_x && y == glyph_y) ? pixel_at_glyph : standard;
                if (!std::equal(color.begin(), color.end(), pixels.begin() + (y * w + x) * 4)) {
                    std::fprintf(stderr, "%s: pixel mismatch at %u,%u\n", stage, x, y);
                    throw std::runtime_error("transparent overlay probe color");
                }
            }
        ++frames;
    };

    expect("initial transparent bitmap", blue, blue);
    const size_t glyph = (glyph_y * w + glyph_x) * 4;
    layer.rgba[glyph] = 128; // Nonzero RGB with zero alpha is still additive.
    ++layer.bitmap_revision;
    expect("zero alpha is not proof of empty content", blue, additive);
    layer.rgba[glyph] = 0;
    ++layer.bitmap_revision;
    layer.x = .05f;
    layer.span_x = .9f;
    layer.crop[0] = .125f;
    layer.crop[2] = .875f;
    expect("transparent bitmap after visible bitmap, scaled and cropped", blue, blue);
    layer.x = 0;
    layer.span_x = 1;
    layer.crop[0] = 0;
    layer.crop[2] = 1;

    const auto queue = metal.new_queue();
    const auto texture = metal.create_texture({2, 70, w, h, 1, 1, 1, 1, 5});
    const IPAMetalClear paint{texture, {0, 1, 0, 1}};
    metal.commit(queue, {&paint, 1});
    metal.snapshot_overlay(texture, layer, lock);
    expect("transparent bitmap does not suppress GPU overlay", green, green);
    layer.masked = true; // Same CPU revision now represents mask coverage.
    expect("same transparent revision used as GPU mask", blue, blue);
    std::fill_n(layer.rgba.begin() + glyph, 4, 255);
    ++layer.bitmap_revision;
    expect("new nonempty coverage", blue, green);
    layer.masked = false;
    std::fill_n(layer.rgba.begin() + glyph, 4, 0);
    ++layer.bitmap_revision;
    expect("plain transparent bitmap restored", green, green);
    layer.texture.Reset();
    expect("GPU overlay removed without changing bitmap", blue, blue);
    std::printf("D3D12 transparent overlay: %u frames, zero-alpha RGB, scaled crop, GPU and masked reuse verified\n", frames);
    return 0;
}

static int verify_sparse_overlay_copies() {
    constexpr unsigned w = 74, h = 38;
    constexpr std::array<uint8_t, 4> blue{0, 0, 255, 255};
    struct ImageCase { UINT width, height; int first_x, first_y, second_x, second_y; bool dense; };
    const std::array<ImageCase, 9> frames{{
        {37, 19, 2, 1, 4, 2, false},
        {37, 19, 36, 18, -1, 0, false},
        {37, 19, -1, 0, -1, 0, false},
        {37, 19, 8, 6, 12, 3, false},
        {37, 19, 0, 18, 35, 0, false},
        {41, 17, 38, 3, 30, 10, false},
        {41, 17, -1, 0, -1, 0, true},
        {41, 17, 0, 0, 1, 1, false},
        {27, 15, 26, 14, 18, 7, false},
    }};
    auto device = ipa::D3D12Surface::create_device();
    ipa::D3D12Surface reused(nullptr, w, h, device.Get());
    ipa::WindowOverlay layer;
    const auto render = [&](ipa::D3D12Surface& surface) {
        std::vector<uint8_t> pixels;
        surface.clear({0, 0, 1, 1});
        blend(surface, layer);
        surface.present(&pixels);
        if (pixels.size() != w * h * 4) throw std::runtime_error("sparse copy probe size");
        return pixels;
    };
    for (unsigned i = 0; i < frames.size(); ++i) {
        const auto& frame = frames[i];
        layer.width = frame.width;
        layer.height = frame.height;
        layer.revision = layer.bitmap_revision = i + 1;
        layer.rgba.assign(size_t(layer.width) * layer.height * 4, frame.dense ? 50 : 0);
        const auto dot = [&](int x, int y, std::array<uint8_t, 4> color) {
            if (x >= 0)
                std::copy(color.begin(), color.end(), layer.rgba.begin() + (y * layer.width + x) * 4);
        };
        dot(frame.first_x, frame.first_y, {120, 0, 0, 0});
        dot(frame.second_x, frame.second_y, {0, 120, 0, 120});

        // Frame pixels are deliberately scaled to the output, so plain layer
        // scissoring cannot hide stale pixels outside the current bounds.
        const auto actual = render(reused);
        ipa::D3D12Surface always_fresh(nullptr, w, h, device.Get());
        const auto full = render(always_fresh); // fresh allocation must initialize the whole texture
        if (actual != full) {
            std::fprintf(stderr, "sparse bitmap frame %u differs from full fresh upload\n", i + 1);
            return 33;
        }
        bool visible = false;
        for (size_t at = 0; at < full.size(); at += 4)
            if (!std::equal(blue.begin(), blue.end(), full.begin() + at)) { visible = true; break; }
        if (visible != (frame.dense || frame.first_x >= 0 || frame.second_x >= 0)) return 34;
    }
    std::printf("D3D12 sparse overlay copies: %zu scaled frames match fresh full uploads\n", frames.size());
    return 0;
}

static int verify_shader_cache() {
    std::latch start(1);
    std::array<std::exception_ptr, 2> failure;
    std::array<LUID, 2> adapters{};
    const auto draw = [&](unsigned id) {
        try {
            start.wait();
            constexpr UINT w = 11, h = 9;
            const auto format = id ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
            auto device = ipa::D3D12Surface::create_device();
            if (id && !GetEnvironmentVariableW(L"IPA_D3D12_WARP", nullptr, 0)) {
                // D3D12CreateDevice can reuse a device for the same adapter.
                // Test independent device state using WARP beside the GPU.
                Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
                Microsoft::WRL::ComPtr<IDXGIAdapter> warp;
                if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
                    FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
                    FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.ReleaseAndGetAddressOf()))))
                    throw std::runtime_error("shader cache probe WARP device");
            }
            adapters[id] = device->GetAdapterLuid();
            ipa::D3D12Surface surface(nullptr, w, h, device.Get(), format);
            ipa::WindowOverlay layer;
            layer.width = w;
            layer.height = h;
            layer.rgba.resize(size_t(w) * h * 4);
            constexpr std::array<uint8_t, 4> source{232, 0, 11, 255};
            auto pixel = source;
            if (id) std::swap(pixel[0], pixel[2]);
            for (size_t i = 0; i < layer.rgba.size(); i += 4)
                std::copy(source.begin(), source.end(), layer.rgba.begin() + i);
            layer.bitmap_revision = 1;
            for (unsigned i = 1; i <= 8; ++i) {
                layer.revision = i;
                surface.clear({0, 0, 1, 1});
                blend(surface, layer);
                std::vector<uint8_t> readback;
                surface.present(&readback);
                if (readback.size() != layer.rgba.size()) throw std::runtime_error("shader cache probe size");
                for (size_t at = 0; at < readback.size(); at += 4)
                    if (!std::equal(pixel.begin(), pixel.end(), readback.begin() + at))
                        throw std::runtime_error("shader cache probe color");
            }
        } catch (...) {
            failure[id] = std::current_exception();
        }
    };
    std::jthread a(draw, 0);
    try {
        std::jthread b(draw, 1);
        start.count_down();
        a.join();
        b.join();
    } catch (...) {
        if (!start.try_wait()) start.count_down();
        throw;
    }
    for (const auto& error : failure) if (error) std::rethrow_exception(error);
    const bool separate = adapters[0].HighPart != adapters[1].HighPart || adapters[0].LowPart != adapters[1].LowPart;
    std::printf("D3D12 overlay shader cache: 16 frames across %s with RGBA/BGRA formats\n",
                separate ? "distinct adapters" : "two surfaces on one adapter");
    return 0;
}

static int overlay_warmup_probe(bool benchmark) {
    constexpr UINT w = 32, h = 24;
    ipa::MetalGraphics metal;
    ipa::WindowOverlay layer;
    layer.width = w;
    layer.height = h;
    layer.display_width = w;
    layer.display_height = h;
    layer.rgba.resize(size_t(w) * h * 4);
    layer.revision = layer.bitmap_revision = 1;
    for (size_t i = 0; i < layer.rgba.size(); i += 4)
        layer.rgba[i + 1] = layer.rgba[i + 3] = 255;
    if (benchmark) {
        using Clock = std::chrono::steady_clock;
        std::printf("adapter=%s\n", metal.adapter_name().c_str());
        std::puts("round,first_blend_ms,through_first_present_ms");
        for (unsigned i = 0; i < 9; ++i) {
            ipa::D3D12Surface surface(nullptr, w, h, metal.device());
            surface.clear({0, 0, 1, 1});
            const auto begin = Clock::now();
            blend(surface, layer);
            const auto blended = Clock::now();
            surface.present();
            const auto presented = Clock::now();
            std::printf("%u,%.4f,%.4f\n", i, std::chrono::duration<double,std::milli>(blended - begin).count(),
                        std::chrono::duration<double,std::milli>(presented - begin).count());
        }
        return 0;
    }

    constexpr std::array<uint8_t, 4> blue{0, 0, 255, 255}, red{255, 0, 0, 255}, green{0, 255, 0, 255};
    const auto expect = [&](ipa::D3D12Surface& target, const char* stage, const auto& left, const auto& right) {
        target.clear({0, 0, 1, 1});
        blend(target, layer);
        std::vector<uint8_t> pixels;
        target.present(&pixels);
        if (pixels.size() != size_t(w) * h * 4) throw std::runtime_error("overlay variant readback size");
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x) {
                const auto& color = x < w / 2 ? left : right;
                if (!std::equal(color.begin(), color.end(), pixels.begin() + (y * w + x) * 4)) {
                    std::fprintf(stderr, "%s mismatch at %u,%u\n", stage, x, y);
                    throw std::runtime_error("overlay variant pixel");
                }
            }
    };
    const auto backdrop = [&](bool left) {
        layer.backdrop = true;
        layer.sigma_x = .5f;
        layer.sigma_y = .5f;
        layer.color_matrix_mode = 1;
        const float swap[12]{0,0,1,0, 0,1,0,0, 1,0,0,0};
        std::copy(std::begin(swap), std::end(swap), std::begin(layer.color_matrix));
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
                std::fill_n(layer.rgba.begin() + (y * w + x) * 4, 4, (x < w / 2) == left ? 255 : 0);
        ++layer.revision;
        ++layer.bitmap_revision;
    };
    ipa::D3D12Surface surface(nullptr, w, h, metal.device());
    expect(surface, "ordinary first", green, green);
    backdrop(true);
    expect(surface, "first optional backdrop after a plain frame", red, blue);
    backdrop(false);
    expect(surface, "reused optional backdrop", blue, red);
    layer.backdrop = false;
    layer.color_matrix_mode = 0;
    std::fill(layer.rgba.begin(), layer.rgba.end(), 0);
    ++layer.revision;
    ++layer.bitmap_revision;
    expect(surface, "back to an ordinary frame", blue, blue);
    ipa::D3D12Surface fresh(nullptr, w, h, metal.device());
    backdrop(true);
    expect(fresh, "backdrop on a fresh surface", red, blue);
    std::puts("D3D12 overlay variants: 5 frames, plain first, backdrop first, and return to plain verified");
    return 0;
}

static int verify_backdrop_resize() {
    auto device=ipa::D3D12Surface::create_device();
    constexpr std::array<uint8_t,4> red{255,0,0,255}, blue{0,0,255,255}, green{0,255,0,255};
    constexpr std::array<float,4> clear_red{1,0,0,1}, clear_blue{0,0,1,1};
    uint64_t revision=0;
    const auto plane=[&](UINT w,UINT h,float sigma,bool green_from_red=false) {
        ipa::WindowOverlay layer;
        layer.display_width=w; layer.display_height=h;
        layer.width=layer.height=1;
        layer.rgba={255,255,255,255};
        layer.revision=layer.bitmap_revision=++revision;
        layer.backdrop=true;
        layer.sigma_x=layer.sigma_y=sigma;
        layer.color_matrix_mode=1;
        constexpr float swap_rb[]{0,0,1,0, 0,1,0,0, 1,0,0,0};
        constexpr float blue_to_green[]{0,0,0,0, 0,0,1,0, 0,0,0,0};
        std::memcpy(layer.color_matrix,green_from_red ? blue_to_green : swap_rb,sizeof(layer.color_matrix));
        return layer;
    };
    const auto capture=[](ipa::D3D12Surface& surf,const char* name,
                          const ipa::WindowOverlay& layer,std::vector<uint8_t>& pixels) {
        blend(surf, layer);
        std::vector<uint8_t> last;
        surf.present(&pixels);
        const auto desc=surf.read_presented(last);
        if (desc.Width!=layer.display_width || desc.Height!=layer.display_height || pixels!=last ||
            pixels.size()!=size_t(layer.display_width)*layer.display_height*4) {
            std::fprintf(stderr,"%s: unexpected backdrop sample size or capture history\n",name);
            return false;
        }
        return true;
    };
    const auto frame=[&](ipa::D3D12Surface& surf,const char* name,const auto& clear,
                         const ipa::WindowOverlay& layer,const auto& expected) {
        surf.clear(clear);
        std::vector<uint8_t> pixels;
        if (!capture(surf,name,layer,pixels)) return false;
        for (size_t at=0;at<pixels.size();at+=4)
            if (!std::equal(expected.begin(),expected.end(),pixels.begin()+at)) {
                std::fprintf(stderr,"%s: unexpected background at %zu,%zu = %u,%u,%u,%u\n",
                             name,(at/4)%layer.display_width,(at/4)/layer.display_width,
                             pixels[at],pixels[at+1],pixels[at+2],pixels[at+3]);
                return false;
            }
        return true;
    };
    {
        ipa::D3D12Surface smaller_first(nullptr,32,32,device.Get());
        smaller_first.set_output_size(16,16);
        if (!frame(smaller_first,"first backdrop after shrink",clear_blue,plane(16,16,0),red)) return 201;
        smaller_first.set_output_size(32,32);
        if (!frame(smaller_first,"source fits within-capacity regrowth",clear_red,plane(32,32,0),blue)) return 202;
    }
    {
        ipa::D3D12Surface same_width(nullptr,32,32,device.Get());
        if (!frame(same_width,"full-size source with reduced blur",clear_blue,plane(32,32,.25f),red)) return 203;
        same_width.set_output_size(32,16);
        if (!frame(same_width,"narrower logical height with full-width scratch",clear_red,plane(32,16,0),blue)) return 204;
        same_width.set_output_size(32,32);
        if (!frame(same_width,"same-width scratch height grows",clear_blue,plane(32,32,0),red)) return 205;
    }
    {
        ipa::D3D12Surface same_frame(nullptr,32,32,device.Get());
        ipa::WindowOverlay layers;
        layers.display_width=layers.display_height=32;
        layers.revision=++revision;
        layers.layers.push_back(plane(32,32,.25f));
        layers.layers.push_back(plane(32,32,0,true));
        if (!frame(same_frame,"earlier reduced plane remains alive after full-size allocation",clear_red,layers,green)) return 206;
    }

    {
        // The 32x32 seed leaves blue beyond the later 17x11 active region.
        // Zero sigma still runs both passes; their scratch allocations are
        // then reused at a different logical size. The fresh surface is the
        // control for the same pixels without the larger backing textures.
        constexpr UINT w=17,h=11;
        constexpr std::array<UINT,3> xs{0,8,16},ys{0,5,10};
        ipa::D3D12Surface reused(nullptr,32,32,device.Get());
        ipa::D3D12Surface fresh(nullptr,w,h,device.Get());
        auto seed=plane(32,32,0);
        seed.color_matrix_mode=0;
        if (!frame(reused,"seed blue backdrop cache",clear_blue,seed,blue)) return 228;
        reused.set_output_size(w,h);
        std::vector<uint8_t> stripes(size_t(w)*h*4);
        for (UINT y=0;y<h;++y) for (UINT x=0;x<w;++x) {
            const auto i=(size_t(y)*w+x)*4;
            stripes[i]=std::find(xs.begin(),xs.end(),x)!=xs.end() ? 255 : 0;
            stripes[i+1]=std::find(ys.begin(),ys.end(),y)!=ys.end() ? 255 : 0;
            stripes[i+3]=255;
        }
        const auto sample=[](const auto& pixels,UINT x,UINT y,int c) -> int {
            return pixels[(size_t(y)*w+x)*4+unsigned(c)];
        };
        const auto anchors=[&](const auto& pixels) {
            return std::abs(sample(pixels,0,5,0)-178)<=2 && std::abs(sample(pixels,16,5,0)-178)<=2 &&
                   std::abs(sample(pixels,8,5,0)-102)<=2 && std::abs(sample(pixels,8,0,1)-178)<=2 &&
                   std::abs(sample(pixels,8,10,1)-178)<=2 && std::abs(sample(pixels,8,5,1)-102)<=2;
        };
        for (bool blur:{false,true}) {
            auto layer=plane(w,h,0);
            layer.color_matrix_mode=0;
            layer.sigma_x=blur ? 1.f/w : 0.f;
            layer.sigma_y=blur ? 1.f/h : 0.f;
            std::vector<uint8_t> a,b;
            // Upload itself begins the next frame; each test draws exactly
            // the original pattern, not the previous presented buffer.
            reused.upload_rgba(stripes,w*4);
            if (!capture(reused,"reused nonuniform backdrop",layer,a)) return 229;
            fresh.upload_rgba(stripes,w*4);
            if (!capture(fresh,"fresh nonuniform backdrop",layer,b)) return 230;
            if (!blur) {
                if (a!=stripes || b!=stripes) {
                    std::fputs("zero-sigma backdrop did not preserve the uploaded stripes\n",stderr);
                    return 231;
                }
                std::puts("[backdrop-spatial] zero sigma: fresh and reused 187 pixels exactly match source");
                continue;
            }
            int max_difference=0;
            for (size_t i=0;i<a.size();i+=4) {
                if (a[i+2] || b[i+2] || a[i+3]!=255 || b[i+3]!=255) {
                    std::fprintf(stderr,"backdrop stale blue or changed alpha at %zu,%zu\n",(i/4)%w,(i/4)/w);
                    return 232;
                }
                for (int c:{0,1}) max_difference=(std::max)(max_difference,std::abs(int(a[i+c])-int(b[i+c])));
            }
            if (max_difference>2 || !anchors(a) || !anchors(b)) {
                const auto print=[&](const char* label,const auto& pixels) {
                    std::fprintf(stderr,"%s stripe anchors: R=%d/%d/%d G=%d/%d/%d\n",label,
                        sample(pixels,0,5,0),sample(pixels,8,5,0),sample(pixels,16,5,0),
                        sample(pixels,8,0,1),sample(pixels,8,5,1),sample(pixels,8,10,1));
                };
                print("reused",a);
                print("fresh",b);
                std::fprintf(stderr,"backdrop per-channel max difference=%d\n",max_difference);
                return 233;
            }
            std::printf("[backdrop-spatial] one pixel sigma: R=%d/%d/%d G=%d/%d/%d max_delta=%d blue=0 alpha=255\n",
                sample(a,0,5,0),sample(a,8,5,0),sample(a,16,5,0),
                sample(a,8,0,1),sample(a,8,5,1),sample(a,8,10,1),max_difference);
        }
    }
    std::puts("D3D12 backdrop resize: 11 pixel frames, logical regrowth, height-only, same-list lifetime and spatial cache verified");
    return 0;
}

static int benchmark_host_cadence(bool high_resolution) {
    using Clock = std::chrono::steady_clock;
    using Tick = std::chrono::nanoseconds;
    constexpr unsigned rate = 120, frames = 120, strip_rows = 32;
    std::unique_ptr<void,decltype(&CloseHandle)> timer(nullptr,CloseHandle);
    if (high_resolution) {
        timer.reset(CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                           TIMER_MODIFY_STATE | SYNCHRONIZE));
        if (!timer) throw std::system_error(int(GetLastError()),std::system_category(),"Create high-resolution cadence timer");
    }
    const auto wait_until = [&](Clock::time_point deadline) {
        if (!timer) {
            std::this_thread::sleep_until(deadline);
            return;
        }
        using HundredNanoseconds = std::chrono::duration<int64_t,std::ratio<1,10000000>>;
        for (;;) {
            const auto remaining = deadline - Clock::now();
            if (remaining <= Clock::duration::zero()) return;
            LARGE_INTEGER due{};
            due.QuadPart = -std::chrono::ceil<HundredNanoseconds>(remaining).count();
            if (!SetWaitableTimer(timer.get(),&due,0,nullptr,nullptr,FALSE))
                throw std::system_error(int(GetLastError()),std::system_category(),"Set cadence timer");
            if (WaitForSingleObject(timer.get(),1000) != WAIT_OBJECT_0)
                throw std::runtime_error("cadence timer did not signal");
        }
    };
    std::fprintf(stderr,"cadence timer %s\n", high_resolution ? "waitable-high-resolution" : "std-sleep-until");
    ipa::MetalGraphics metal;
    std::printf("adapter=%s\n", metal.adapter_name().c_str());
    std::puts("width,height,trial,frame,planned_us,started_us,bitmap_ready_us,returned_us");
    for (const auto& [width, height] : std::array<std::array<UINT, 2>, 2>{{{640, 360}, {1170, 2532}}}) {
        ipa::D3D12Surface surface(nullptr, width, height, metal.device());
        ipa::WindowOverlay layer;
        layer.width = width;
        layer.height = height;
        const size_t row = size_t(width) * 4;
        layer.rgba.resize(row * height);
        unsigned strip_y = 0;
        uint8_t gray = 0;
        const auto prepare = [&](unsigned index) {
            std::fill_n(layer.rgba.begin() + strip_y * row, strip_rows * row, uint8_t(0));
            strip_y = (index * 7) % (height - strip_rows);
            gray = uint8_t(64 + (index % 128));
            std::fill_n(layer.rgba.begin() + strip_y * row, strip_rows * row, gray);
            ++layer.revision;
            ++layer.bitmap_revision;
        };
        const auto draw = [&] {
            surface.clear({0, 0, 1, 1});
            blend(surface, layer);
            surface.present();
        };
        for (unsigned i = 0; i < 8; ++i) {
            prepare(i);
            draw();
        }
        for (unsigned trial = 1; trial <= 3; ++trial) {
            const auto epoch = Clock::now() + std::chrono::milliseconds(20);
            struct Timing { int64_t target, start, bitmap, cleared, blended, queued, presented, end; };
            std::array<Timing, frames> timings;
            const auto micros = [&](Clock::time_point t) {
                return std::chrono::duration_cast<std::chrono::microseconds>(t - epoch).count();
            };
            for (unsigned i = 0; i < frames; ++i) {
                const auto deadline = epoch + Tick(int64_t(i) * 1000000000 / rate);
                wait_until(deadline);
                const auto start = Clock::now();
                prepare((trial - 1) * frames + i + 8);
                const auto bitmap_ready = Clock::now();
                surface.clear({0, 0, 1, 1});
                const auto cleared = Clock::now();
                blend(surface, layer);
                const auto blended = Clock::now();
                surface.submit(nullptr,nullptr);
                const auto queued = Clock::now();
                surface.finish(nullptr,nullptr);
                const auto presented = Clock::now();
                surface.wait_for_gpu();
                timings[i] = {micros(deadline),micros(start),micros(bitmap_ready),micros(cleared),micros(blended),
                              micros(queued),micros(presented),micros(Clock::now())};
            }

            // Only read a frame after the trial. This checks what really
            // rendered without adding full GPU readback to the timed loop.
            std::vector<uint8_t> pixels;
            const auto desc = surface.read_presented(pixels);
            if (desc.Width != width || desc.Height != height || pixels.size() != layer.rgba.size()) return 35;
            for (unsigned y = 0; y < height; ++y) {
                const unsigned red = y >= strip_y && y < strip_y + strip_rows ? gray : 0;
                for (unsigned x = 0; x < width; ++x) {
                    const auto* recorded = pixels.data() + y * row + x * 4;
                    if (recorded[0] != red || recorded[1] != red || recorded[2] != 255 || recorded[3] != 255) {
                        std::fprintf(stderr,"cadence pixel mismatch at %u,%u, %ux%u trial %u\n",x,y,width,height,trial);
                        return 36;
                    }
                }
            }
            for (unsigned i = 0; i < timings.size(); ++i) {
                const auto& [planned,start,bitmap,cleared,blended,queued,presented,end] = timings[i];
                std::printf("%u,%u,%u,%u,%lld,%lld,%lld,%lld\n",width,height,trial,i,
                            static_cast<long long>(planned),static_cast<long long>(start),
                            static_cast<long long>(bitmap),static_cast<long long>(end));
                std::fprintf(stderr,"cadence stage %u,%u,%u,%u,%lld,%lld,%lld,%lld,%lld\n",width,height,trial,i,
                             static_cast<long long>(cleared-bitmap),static_cast<long long>(blended-cleared),
                             static_cast<long long>(queued-blended),static_cast<long long>(presented-queued),
                             static_cast<long long>(end-presented));
            }
            std::fprintf(stderr,"cadence captured %ux%u trial %u verified\n",width,height,trial);
            std::fflush(stdout);
        }
    }
    return 0;
}

static int benchmark_transfers() {
    using Clock = std::chrono::steady_clock;
    const auto micros = [](auto start, auto end) {
        return std::chrono::duration<double, std::micro>(end - start).count();
    };
    auto device = ipa::D3D12Surface::create_device();
    std::puts("round,width,height,construct_us,first_gpu_frame_us,first_snapshot_us,first_upload_frame_us");
    for (unsigned i = 0; i < 10; ++i) {
        for (const auto& [width, height] : std::array<std::array<UINT, 2>, 2>{{{1280, 720}, {1170, 2532}}}) {
            const size_t stride = size_t(width) * 4;
            std::vector<uint8_t> image(stride * height, 0xff), readback;
            const auto begin = Clock::now();
            ipa::D3D12Surface surface(nullptr, width, height, device.Get());
            const auto constructed = Clock::now();
            surface.clear({0, 1, 0, 1});
            surface.present();
            const auto presented = Clock::now();
            const auto desc = surface.read_presented(readback);
            const auto captured = Clock::now();
            if (desc.Width != width || desc.Height != height || readback.size() != image.size() ||
                readback[0] != 0 || readback[1] != 255 || readback[2] != 0) return 25;
            surface.upload_rgba(image, stride);
            surface.present();
            const auto uploaded = Clock::now();
            std::printf("%u,%u,%u,%.3f,%.3f,%.3f,%.3f\n", i, width, height, micros(begin, constructed),
                        micros(constructed, presented), micros(presented, captured), micros(captured, uploaded));
        }
    }
    return 0;
}

// A padded source row also covers software-frame staging when dimensions change.
static std::vector<uint8_t> software_pattern(UINT w, UINT h, size_t stride, unsigned seed) {
    std::vector<uint8_t> bytes(size_t(h) * stride, 0xee);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            auto* p = bytes.data() + size_t(y) * stride + size_t(x) * 4;
            p[0] = uint8_t(x + seed);
            p[1] = uint8_t(y * 3 + seed);
            p[2] = uint8_t(x + y * 5 + seed);
            p[3] = 255;
        }
    return bytes;
}
static bool software_matches(const char* name, const std::vector<uint8_t>& pixels,
                             const std::vector<uint8_t>& source, UINT w, UINT h, size_t stride) {
    const size_t row = size_t(w) * 4;
    if (pixels.size() != row * h) {
        std::fprintf(stderr, "%s: expected %zu bytes, observed %zu\n", name, row * h, pixels.size());
        return false;
    }
    for (UINT y = 0; y < h; ++y) {
        if (!std::equal(pixels.data() + size_t(y) * row, pixels.data() + (size_t(y) + 1) * row,
                        source.data() + size_t(y) * stride)) {
            std::fprintf(stderr, "%s: stale or corrupted software pixels at row %u\n", name, y);
            return false;
        }
    }
    return true;
}

static int verify_software_present_without_drain(bool large = false) {
    const UINT w = large ? 1170 : 37, h = large ? 2532 : 19;
    const UINT sw = large ? 617 : 17, sh = large ? 901 : 11;
    const UINT gw = large ? 1177 : 43, gh = large ? 2539 : 21;
    const size_t stride = size_t(gw) * 4 + 20;
    const auto a = software_pattern(w, h, stride, 11);
    const auto b = software_pattern(w, h, stride, 211);
    const auto small_image = software_pattern(sw, sh, stride, 25);
    const auto grown = software_pattern(gw, gh, stride, 82);
    ipa::D3D12Surface surface(nullptr, w, h);
    std::vector<uint8_t> pixels;
    const auto defer = [&](const auto& image) {
        surface.upload_rgba(image, stride);
        surface.present_without_drain();
    };
    const auto snapshot = [&](const char* name, const auto& image, UINT width, UINT height) {
        const auto desc = surface.read_presented(pixels);
        if (desc.Width != width || desc.Height != height || desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) {
            std::fprintf(stderr, "%s: unexpected snapshot size or format\n", name);
            return false;
        }
        return software_matches(name, pixels, image, width, height, stride);
    };
    defer(a);
    const double first = surface.presented_time();
    if (!(first > 0) || !snapshot("direct read after an undrained present", a, w, h)) return 70;

    // Without a snapshot or an explicit wait between uploads, shared staging
    // and the command allocator still cannot be reused before the last fence.
    for (unsigned i = 0; i < 16; ++i) {
        defer(a);
        defer(b);
    }
    if (surface.presented_time() < first ||
        !snapshot("last queued software frame", b, w, h)) return 71;

    defer(b);
    surface.upload_rgba(a, stride);
    double changed = 0;
    surface.present(&pixels, &changed);
    if (changed != -1 || !software_matches("synchronous capture amid undrained frames", pixels, a, w, h, stride))
        return 72;
    defer(a);
    surface.upload_rgba(b, stride);
    surface.present(nullptr, &changed);
    if (changed != 1 || !snapshot("sampling-only capture", b, w, h)) return 73;

    defer(a);
    surface.set_output_size(sw, sh);
    if (!snapshot("pre-shrink frame after an undrained present", a, w, h)) return 74;
    defer(small_image);
    if (!snapshot("first frame after shrink", small_image, sw, sh)) return 75;
    defer(small_image);
    surface.set_output_size(gw, gh);
    const auto empty = surface.read_presented(pixels);
    if (empty.Width || empty.Height || !pixels.empty()) return 76;
    defer(grown);
    if (!snapshot("first frame after growth", grown, gw, gh)) return 77;
    defer(grown); // destructor must retire the last submitted and presented work
    std::puts("D3D12 uncaptured software present: snapshots, staging, resize and capture verified");
    return 0;
}

static int benchmark_software_present_without_drain() {
    using Clock = std::chrono::steady_clock;
    const auto us = [](auto time) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(time).count() / 1000.;
    };
    constexpr unsigned frames = 48;
    std::puts("mode,width,height,trial,frame,upload_us,present_return_us,burst_including_drain_us,final_drain_us");
    for (const auto [w, h] : {std::array<UINT, 2>{640, 360}, {1170, 2532}}) {
        const size_t row = size_t(w) * 4;
        const std::array images{software_pattern(w, h, row, 21), software_pattern(w, h, row, 195)};
        for (unsigned trial = 0; trial < 4; ++trial)
            for (unsigned order = 0; order < 2; ++order) {
                const bool defer = bool((trial + order) % 2);
                const char* name = defer ? "deferred" : "synchronous";
                ipa::D3D12Surface surface(nullptr, w, h);
                surface.upload_rgba(images[0], row);
                surface.present(); // keep lazy allocation and device creation out of the comparison
                std::array<std::array<double, 2>, frames> times{};
                const auto start = Clock::now();
                for (unsigned i = 0; i < frames; ++i) {
                    const auto before = Clock::now();
                    surface.upload_rgba(images[i % 2], row);
                    const auto uploaded = Clock::now();
                    if (defer) surface.present_without_drain();
                    else surface.present();
                    const auto returned = Clock::now();
                    times[i] = {us(uploaded - before), us(returned - uploaded)};
                }
                const auto before_drain = Clock::now();
                surface.wait_for_gpu();
                const auto end = Clock::now();
                std::vector<uint8_t> observed;
                const auto desc = surface.read_presented(observed);
                if (desc.Width != w || desc.Height != h ||
                    !software_matches(name, observed, images[(frames - 1) % 2], w, h, row)) return 78;
                for (unsigned i = 0; i < frames; ++i)
                    std::printf("%s,%u,%u,%u,%u,%.3f,%.3f,,\n",
                                name, w, h, trial, i, times[i][0], times[i][1]);
                std::printf("%s,%u,%u,%u,,,," "%.3f,%.3f\n",
                            name, w, h, trial, us(end - start), us(end - before_drain));
            }
    }
    return 0;
}

namespace {
constexpr uint64_t mip_memory = 0x20000;
constexpr size_t mip_memory_size = 4 * 1024 * 1024;

bool prepare_mip_memory(ipa::GuestMemory& mem) {
    return mem.map(mip_memory,mip_memory_size,ipa::kProtRead | ipa::kProtWrite,"owned mipmap fixture");
}

void mip_upload(ipa::MetalGraphics& metal, ipa::GuestMemory& mem, uint64_t texture,
                UINT level, UINT slice, UINT w, UINT h, const std::vector<uint8_t>& input, UINT depth=1) {
    if (input.size() != size_t(w)*h*4*depth || input.size() > mip_memory_size || !mem.write(mip_memory,input.data(),input.size()))
        throw std::runtime_error("mipmap fixture upload bounds");
    metal.transfer(texture,{0,0,0,w,h,depth,level,slice,mip_memory,w*4,depth>1 ? uint64_t(w)*h*4 : 0},mem,true);
}

std::vector<uint8_t> mip_download(ipa::MetalGraphics& metal, ipa::GuestMemory& mem, uint64_t texture,
                                  UINT level, UINT slice, UINT w, UINT h, UINT depth=1) {
    std::vector<uint8_t> output(size_t(w)*h*4*depth);
    if (output.size() > mip_memory_size || !mem.write(mip_memory,output.data(),output.size()))
        throw std::runtime_error("mipmap fixture download bounds");
    metal.transfer(texture,{0,0,0,w,h,depth,level,slice,mip_memory,w*4,depth>1 ? uint64_t(w)*h*4 : 0},mem,false);
    if (!mem.read(mip_memory,output.data(),output.size())) throw std::runtime_error("mipmap fixture download");
    return output;
}



int verify_metal_disjoint_compute_mips() {
    // Owned HLSL on the actual Metal compute submission path; t0 is a
    // one-mip SRV, u1/space17 denotes slot 1 with view-relative LOD 1.
    static constexpr char shader[]=R"(
        Texture2D<uint> sourceMip : register(t0, space0);
        RWTexture2D<uint> targetMip : register(u1, space17);
        [numthreads(1,1,1)]
        void readMipWriteOther(uint3 id : SV_DispatchThreadID) {
            targetMip[id.xy] = sourceMip.Load(int3(int2(id.xy)*2,0)) + 0x00300011u;
        }
    )";
    constexpr UINT width=16,height=8,levels=4;
    constexpr uint64_t packet_address=mip_memory+0x1000;
    static_assert(mip_memory+size_t(width)*height*4<=packet_address);
    static_assert(packet_address+sizeof(IPAMetalDispatch)<=mip_memory+mip_memory_size);
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem)) throw std::runtime_error("owned disjoint compute fixture memory");
    ipa::MetalGraphics metal;
    const auto queue=metal.new_queue();
    const auto parent=metal.create_texture({2,53,width,height,1,levels,1,1,3});
    if (!parent) throw std::runtime_error("owned disjoint compute parent texture");
    const auto srv=metal.new_texture_view(parent,{{2,53,width/2,height/2,1,1,1,1,1},1,0,0});
    const auto uav=metal.new_texture_view(parent,{{2,53,width/2,height/2,1,3,1,1,2},1,0,0});
    const auto seed=[](UINT level,UINT x,UINT y) {
        return uint32_t{0x10203000u}+level*0x10000u+y*0x100u+x*7u;
    };
    for (UINT level=0;level<levels;++level) {
        const auto w=width>>level,h=height>>level;
        std::vector<uint8_t> data(size_t(w)*h*4);
        for (UINT y=0;y<h;++y) for (UINT x=0;x<w;++x) {
            const auto n=seed(level,x,y);
            std::memcpy(data.data()+(size_t(y)*w+x)*4,&n,sizeof(n));
        }
        mip_upload(metal,mem,parent,level,0,w,h,data);
    }
    Microsoft::WRL::ComPtr<ID3DBlob> code,diagnostics;
    if (FAILED(D3DCompile(shader,sizeof(shader)-1,nullptr,nullptr,nullptr,"readMipWriteOther","cs_5_1",
                          D3DCOMPILE_ENABLE_STRICTNESS,0,&code,&diagnostics)) || !code) {
        if (diagnostics) std::fwrite(diagnostics->GetBufferPointer(),1,diagnostics->GetBufferSize(),stderr);
        throw std::runtime_error("owned disjoint compute shader compile");
    }
    ipa::MetalShaderBinding read{},write{};
    read.kind=write.kind=ipa::MetalShaderBinding::Texture;
    read.dimension=write.dimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    read.argument_buffer=write.argument_buffer=-1;
    read.slot=0; read.level=-1;
    write.slot=1; write.level=1; write.writable=true;
    const auto* bytes=static_cast<const uint8_t*>(code->GetBufferPointer());
    const auto fn=metal.new_function("readMipWriteOther","cs_5_1","{}",std::string(63,'0')+"4",
                std::vector<uint8_t>(bytes,bytes+code->GetBufferSize()),{read,write});
    metal.prepare_compute(fn);
    IPAMetalDispatch d{};
    d.function=fn;
    d.bindings.textures[0]=srv; d.bindings.textures[1]=uav;
    d.groups[0]=d.grid[0]=width/4; d.groups[1]=d.grid[1]=height/4; d.groups[2]=d.grid[2]=1;
    if (!mem.write(packet_address,&d,sizeof(d))) throw std::runtime_error("owned disjoint compute packet");
    IPAMetalCommand cmd{};
    cmd.kind=IPAMetalDispatchCall;
    cmd.draw_address=packet_address;
    metal.submit(queue,{&cmd,1},mem);

    for (UINT level=0;level<levels;++level) {
        const auto w=width>>level,h=height>>level;
        const auto data=mip_download(metal,mem,parent,level,0,w,h);
        for (UINT y=0;y<h;++y) for (UINT x=0;x<w;++x) {
            uint32_t got{};
            std::memcpy(&got,data.data()+(size_t(y)*w+x)*4,sizeof(got));
            const auto want=level==2 ? seed(1,2*x,2*y)+0x00300011u : seed(level,x,y);
            if (got!=want) {
                std::fprintf(stderr,"disjoint compute level=%u at %u,%u got=%08x expected=%08x\n",
                             level,x,y,unsigned(got),unsigned(want));
                throw std::runtime_error("owned disjoint compute word mismatch");
            }
        }
        std::printf("[metal-compute-disjoint-mips] physical=%u words=%u %s\n",
                    level,w*h,level==2 ? "written" : "unchanged");
    }
    metal.release(fn);
    metal.release(uav);
    metal.release(srv);
    metal.release(parent);
    metal.release(queue);
    std::puts("Metal disjoint compute mips: 8 written and 162 unchanged words verified");
    return 0;
}

int verify_metal_1d_uav() {
    static constexpr char shader[] = R"(
        RWTexture1D<uint> lineOut : register(u0, space0);
        RWTexture1DArray<uint> arrayOut : register(u1, space0);
        RWTexture1DArray<uint> arrayMipZero : register(u0, space17);

        [numthreads(1,1,1)]
        void writeLine(uint3 id : SV_DispatchThreadID) {
            lineOut[id.x + 1u] = 0x12340000u + id.x;
        }
        [numthreads(1,1,1)]
        void writeParent(uint3 id : SV_DispatchThreadID) {
            arrayOut[uint2(id.x + 1u, 1u)] = 0x56780000u + id.x;
        }
        [numthreads(1,1,1)]
        void writeView(uint3 id : SV_DispatchThreadID) {
            arrayMipZero[uint2(id.x + 1u, 0u)] = 0x9abc0000u + id.x;
        }
    )";
    constexpr UINT width = 8;
    constexpr uint64_t words_address = mip_memory;
    constexpr uint64_t packet_address = mip_memory + 0x1000;
    using Words = std::array<uint32_t, width>;
    static_assert(words_address + sizeof(Words) <= packet_address);
    static_assert(packet_address + sizeof(IPAMetalDispatch) <= mip_memory + mip_memory_size);

    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem))
        throw std::runtime_error("owned 1D shader-write fixture memory");
    const auto queue = metal.new_queue();

    const auto compile = [&](const char* entry, unsigned slot, int level, char fixture_id) {
        Microsoft::WRL::ComPtr<ID3DBlob> code, diagnostics;
        const auto hr = D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr,
                                   entry, "cs_5_1", D3DCOMPILE_ENABLE_STRICTNESS, 0,
                                   &code, &diagnostics);
        if (FAILED(hr) || !code) {
            if (diagnostics)
                std::fwrite(diagnostics->GetBufferPointer(), 1, diagnostics->GetBufferSize(), stderr);
            throw std::runtime_error(std::string("owned 1D shader: ") + entry);
        }
        const auto* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
        ipa::MetalShaderBinding binding{};
        binding.kind = ipa::MetalShaderBinding::Texture;
        binding.slot = slot;
        binding.writable = true;
        binding.dimension = slot == 0 ? D3D12_SRV_DIMENSION_TEXTURE1D
                                      : D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
        binding.argument_buffer = -1;
        binding.level = level;
        // Host-only identifier for three independent shader bytecodes, not a cache key.
        auto id = std::string(64, '0');
        id.back() = fixture_id;
        const auto fn = metal.new_function(entry, "cs_5_1", "{}", std::move(id),
            std::vector<uint8_t>(bytes, bytes + code->GetBufferSize()), {binding});
        metal.prepare_compute(fn);
        return fn;
    };
    const auto line_fn = compile("writeLine", 0, -1, '1');
    const auto parent_fn = compile("writeParent", 1, -1, '2');
    const auto view_fn = compile("writeView", 1, 0, '3');

    const auto dispatch = [&](uint64_t fn, uint64_t tex, unsigned slot) {
        IPAMetalDispatch d{};
        d.function = fn;
        d.bindings.textures[slot] = tex;
        d.groups[0] = d.grid[0] = width - 2;
        d.groups[1] = d.groups[2] = d.grid[1] = d.grid[2] = 1;
        if (!mem.write(packet_address, &d, sizeof(d)))
            throw std::runtime_error("owned 1D shader dispatch packet");
        IPAMetalCommand cmd{};
        cmd.kind = IPAMetalDispatchCall;
        cmd.draw_address = packet_address;
        metal.submit(queue, std::span<const IPAMetalCommand>{&cmd, 1}, mem);
    };

    // MTLPixelFormatR32Uint, shader-write, one mip and one sample.
    const auto line = metal.create_texture({0,53,width,1,1,1,1,1,2});
    const auto parent = metal.create_texture({1,53,width,1,1,1,3,1,2});
    if (!line || !parent)
        throw std::runtime_error("owned 1D shader texture allocation");
    const auto view = metal.new_texture_view(parent, {{1,53,width,1,1,1,1,1,2},0,1,0});

    const auto region = [&](UINT slice) -> IPAMetalTransfer {
        return {0,0,0,width,1,1,0,slice,words_address,sizeof(Words),0};
    };
    const auto sentinel = [](UINT slice, UINT x) {
        return uint32_t{0xf0000000u} | (uint32_t(slice) << 8) | uint32_t(x);
    };
    const auto seed = [&](uint64_t tex, UINT slice) {
        Words words{};
        for (UINT x = 0; x < width; ++x) words[x] = sentinel(slice, x);
        if (!mem.write(words_address, words.data(), sizeof(words)))
            throw std::runtime_error("owned 1D shader seed");
        metal.transfer(tex, region(slice), mem, true);
    };
    const auto expect = [&](const char* label, uint64_t tex, UINT slice, uint32_t pattern) {
        Words words;
        words.fill(0xdeadbeefu);
        if (!mem.write(words_address, words.data(), sizeof(words)))
            throw std::runtime_error("owned 1D shader readback setup");
        metal.transfer(tex, region(slice), mem, false);
        if (!mem.read(words_address, words.data(), sizeof(words)))
            throw std::runtime_error("owned 1D shader readback");
        for (UINT x = 0; x < width; ++x) {
            const uint32_t want = pattern && x > 0 && x + 1 < width
                ? pattern + x - 1 : sentinel(slice, x);
            if (words[x] != want) {
                std::fprintf(stderr, "%s slice=%u x=%u got=%08x expected=%08x\n",
                             label, slice, x, unsigned(words[x]), unsigned(want));
                throw std::runtime_error("owned 1D shader word mismatch");
            }
        }
        std::printf("[metal-write-1d] %s slice=%u words=%u\n",label,slice,width);
    };

    seed(line, 0);
    for (UINT s = 0; s < 3; ++s) seed(parent, s);
    dispatch(line_fn, line, 0);
    expect("standalone", line, 0, 0x12340000u);
    dispatch(parent_fn, parent, 1);
    for (UINT s = 0; s < 3; ++s)
        expect("parent", parent, s, s == 1 ? 0x56780000u : 0u);
    dispatch(view_fn, view, 1);
    for (UINT s = 0; s < 3; ++s)
        expect("view-mip-zero", parent, s, s == 1 ? 0x9abc0000u : 0u);

    metal.release(view);
    metal.release(parent);
    metal.release(line);
    metal.release(view_fn);
    metal.release(parent_fn);
    metal.release(line_fn);
    metal.release(queue);
    std::puts("Metal 1D UAV: 56 words verified across standalone, parent and slice view");
    return 0;
}


int verify_metal_fp16_resolve() {
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem)) throw std::runtime_error("owned FP16 resolve fixture memory");
    const auto queue = metal.new_queue();

    constexpr auto fmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{fmt};
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS msaa{fmt,4,D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE,0};
    if (FAILED(metal.device()->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&support,sizeof support)) ||
        FAILED(metal.device()->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS,&msaa,sizeof msaa)))
        throw std::runtime_error("owned 4x FP16 resolve capability query failed");
    if (!(support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RENDERTARGET) ||
        !(support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE) || !msaa.NumQualityLevels)
        throw std::runtime_error("adapter does not support owned 4x FP16 resolve fixture");

    using Pixel = std::array<uint16_t, 4>;
    static_assert(sizeof(Pixel)==8);
    constexpr Pixel resolved{0x4000,0x3800,0x3400,0x3c00};
    constexpr uint8_t pad=0x6a;
    constexpr size_t guard=16;
    constexpr unsigned mips=2,slices=3;
    constexpr unsigned format=115,rt=4,pixel_view=16;
    struct Case { const char* name; unsigned source_usage,target_usage; bool subview; };
    constexpr Case cases[]{
        {"typed-control",rt,rt,false},
        {"typed-to-typeless-view",rt,rt|pixel_view,true},
        {"typeless-to-typed",rt|pixel_view,rt,false},
    };

    for (const auto& test : cases) {
        const auto source=metal.create_texture({4,format,4,4,1,1,1,4,test.source_usage});
        const auto parent=metal.create_texture({3,format,8,8,1,mips,slices,1,test.target_usage});
        if (!source || !parent) throw std::runtime_error("owned FP16 resolve fixture allocation");
        const auto destination=test.subview
            ? metal.new_texture_view(parent,{{3,format,4,4,1,1,1,1,test.target_usage},1,1,0}) : parent;
        unsigned resolved_pixels=0,canary_pixels=0;
        const auto check_or_seed=[&](bool seed) {
            for (unsigned slice=0;slice<slices;++slice) for (unsigned level=0;level<mips;++level) {
                const unsigned n=8u>>level,pitch=n*sizeof(Pixel)+8;
                IPAMetalTransfer region{0,0,0,n,n,1,level,slice,mip_memory+guard,pitch,0};
                const Pixel canary{uint16_t(0xb000+0x20*slice+level),0x3800,0x3000,0x3c00};
                const bool changed=!seed && level==1 && slice==1;
                const Pixel expected=changed ? resolved : canary;
                std::vector<uint8_t> bytes(guard+size_t(pitch)*n+guard,pad);
                auto matching=bytes;
                for (unsigned y=0;y<n;++y) for (unsigned x=0;x<n;++x)
                    std::memcpy(matching.data()+guard+size_t(y)*pitch+x*sizeof(Pixel),expected.data(),sizeof(Pixel));
                const auto& initial=seed ? matching : bytes;
                if (!mem.write(mip_memory,initial.data(),initial.size()))
                    throw std::runtime_error("owned FP16 resolve fixture initial bytes");
                metal.transfer(parent,region,mem,seed);
                if (!seed) {
                    if (!mem.read(mip_memory,bytes.data(),bytes.size()) || bytes!=matching) {
                        std::fprintf(stderr,"%s fp16 resolve: raw pixels or guards mismatched at mip=%u slice=%u\n",
                                     test.name,level,slice);
                        throw std::runtime_error("owned FP16 resolve fixture readback");
                    }
                    (changed ? resolved_pixels : canary_pixels)+=n*n;
                }
            }
        };
        check_or_seed(true);
        IPAMetalCommand commands[2]{};
        commands[0].kind=IPAMetalClearColor;
        commands[0].clear={source,{2.f,.5f,.25f,1.f}};
        commands[1].kind=IPAMetalResolveColor;
        commands[1].resolve={source,destination,test.subview ? 0u : 1u,test.subview ? 0u : 1u};
        metal.submit(queue,commands,mem);
        check_or_seed(false);
        if (resolved_pixels!=16 || canary_pixels!=224) throw std::logic_error("owned FP16 resolve fixture count");
        if (test.subview) metal.release(destination);
        metal.release(parent);
        metal.release(source);
        std::printf("[metal-fp16-resolve] %s resolved=16 canaries=224 guards=ok\n",test.name);
    }
    metal.release(queue);
    std::puts("Metal FP16 resolve: 3 format pairs, 48 resolved texels and 672 canaries verified");
    return 0;
}


int verify_metal_depth_to_shared() {
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem))
        throw std::runtime_error("owned depth blit fixture memory");
    constexpr uint64_t target_addr=mip_memory+0x8000,offset=40,pitch=40;
    constexpr unsigned extent=4;
    constexpr uint8_t sentinel=0xa7;
    using Buffer=std::array<uint8_t,256>;
    const auto queue=metal.new_queue();
    const auto depth=metal.create_texture({3,260,8,8,1,2,2,1,4});
    const auto target=metal.new_buffer(sizeof(Buffer),target_addr,0,mem);
    if (!depth || !target) throw std::runtime_error("owned depth blit fixture resources");
    const auto left=metal.new_texture_view(depth,{{3,260,extent,extent,1,1,1,1,4},1,0,0});
    const auto right=metal.new_texture_view(depth,{{3,260,extent,extent,1,1,1,1,4},1,1,0});

    const auto run=[&](bool fence_by_blit) {
        Buffer initial;
        initial.fill(sentinel);
        if (!mem.write(target_addr,initial.data(),initial.size()))
            throw std::runtime_error("owned depth blit fixture initialize buffer");
        IPAMetalCommand cmds[3]{};
        cmds[0].kind=cmds[1].kind=IPAMetalClearDepthStencil;
        cmds[0].depth_clear={left,.625f,0x29,3};
        cmds[1].depth_clear={right,fence_by_blit ? .875f : .375f,0x9b,3};
        cmds[2].kind=IPAMetalTextureToBuffer;
        cmds[2].texture_copy={target,fence_by_blit ? right : depth,offset,1,
            {0,0,0,extent,extent,1,fence_by_blit ? 0u : 1u,fence_by_blit ? 0u : 1u,0,pitch,0}};
        if (fence_by_blit) {
            const auto earlier=metal.schedule(queue,{cmds,2},mem)&~IPAMetalTicketWritesShared;
            metal.submit(queue,{cmds+2,1},mem);
            metal.complete(earlier,mem); // No explicit wait before the blit reads the depth.
        } else metal.submit(queue,cmds,mem);

        const uint32_t word=fence_by_blit ? 0x3f600000u : 0x3ec00000u;
        auto expected=initial;
        for (unsigned y=0;y<extent;++y) for (unsigned x=0;x<extent;++x)
            std::memcpy(expected.data()+offset+y*pitch+x*sizeof(word),&word,sizeof(word));
        Buffer observed{};
        if (!mem.read(target_addr,observed.data(),observed.size()) || expected!=observed) {
            std::fprintf(stderr,"%s depth blit: float32 slice, padding or guard mismatch\n",
                         fence_by_blit ? "queued-view" : "same-list-parent");
            throw std::runtime_error("owned depth blit fixture bytes");
        }
        std::printf("[metal-depth-blit] %s floats=16 word=%08x guard=ok\n",
                    fence_by_blit ? "queued-view" : "same-list-parent",unsigned(word));
    };
    run(false);
    run(true);

    {
        // A 33-pixel row crosses the 256-byte pitch boundary on storage
        // where the combined plane has eight bytes per texel.
        constexpr unsigned w=33,h=3;
        constexpr uint64_t addr=target_addr+0x1000,wide_pitch=160;
        using Wide=std::array<uint8_t,1024>;
        const auto source=metal.create_texture({2,260,w,h,1,1,1,1,4});
        const auto padded=metal.new_buffer(sizeof(Wide),addr,0,mem);
        if (!source || !padded) throw std::runtime_error("owned wide depth blit fixture resources");
        Wide expected,observed{};
        expected.fill(sentinel);
        if (!mem.write(addr,expected.data(),expected.size()))
            throw std::runtime_error("owned wide depth blit initialize buffer");
        IPAMetalCommand cmds[2]{};
        cmds[0].kind=IPAMetalClearDepthStencil;
        cmds[0].depth_clear={source,.5625f,0x5b,3};
        cmds[1].kind=IPAMetalTextureToBuffer;
        cmds[1].texture_copy={padded,source,offset,1,{0,0,0,w,h,1,0,0,0,wide_pitch,0}};
        metal.submit(queue,cmds,mem);
        constexpr uint32_t word=0x3f100000u;
        for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x)
            std::memcpy(expected.data()+offset+y*wide_pitch+x*sizeof(word),&word,sizeof(word));
        if (!mem.read(addr,observed.data(),observed.size()) || expected!=observed)
            throw std::runtime_error("owned wide depth blit raw data, padding or guards");

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width=w; desc.Height=h;
        desc.DepthOrArraySize=desc.MipLevels=desc.SampleDesc.Count=1;
        desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        const auto native_pitch=[&](DXGI_FORMAT format) {
            desc.Format=format;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
            UINT64 size=0;
            metal.device()->GetCopyableFootprints(&desc,0,1,0,&layout,nullptr,nullptr,&size);
            if (size==UINT64_MAX || !size || !layout.Footprint.RowPitch)
                throw std::runtime_error("owned wide depth blit native footprint query");
            return layout.Footprint.RowPitch;
        };
        const auto combined=native_pitch(DXGI_FORMAT_R32G8X24_TYPELESS);
        const auto plain=native_pitch(DXGI_FORMAT_R32_TYPELESS);
        std::printf("[metal-depth-wide-footprint] combined_pitch=%u plain_pitch=%u\n",combined,plain);
        std::puts("[metal-depth-blit] wide-row floats=99 word=3f100000 guard=ok");
        metal.release(padded);
        metal.release(source);
    }
    metal.release(right);
    metal.release(left);
    metal.release(target);
    metal.release(depth);
    metal.release(queue);
    std::puts("Metal depth-plane blit: 131 floats, parent, queued view and wide padded rows verified");
    return 0;
}


int verify_metal_depth_to_private() {
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem))
        throw std::runtime_error("owned private depth blit fixture memory");
    constexpr uint64_t observe_addr=mip_memory+0x8000,offset=40;
    constexpr uint8_t sentinel=0xa7;
    using Buffer=std::array<uint8_t,1024>;
    const auto queue=metal.new_queue();

    const auto run=[&](UINT w,UINT h,uint64_t pitch,float clear,uint32_t word,bool earlier) {
        const auto src=metal.create_texture({2,260,w,h,1,1,1,1,4});
        const auto target=metal.new_buffer(sizeof(Buffer),0,0,mem);
        const auto observed_buffer=metal.new_buffer(sizeof(Buffer),observe_addr,0,mem);
        if (!src || !target || !observed_buffer)
            throw std::runtime_error("owned private depth blit fixture resources");
        Buffer before;
        before.fill(0xe3);
        if (!mem.write(observe_addr,before.data(),before.size()))
            throw std::runtime_error("owned private depth blit inspection initialization");

        IPAMetalCommand cmds[4]{};
        cmds[0].kind=IPAMetalClearDepthStencil;
        cmds[0].depth_clear={src,clear,0x83,3};
        cmds[1].kind=IPAMetalFillBuffer;
        cmds[1].copy.destination=target;
        cmds[1].copy.length=sizeof(Buffer);
        cmds[1].copy.fill_value=sentinel;
        cmds[2].kind=IPAMetalTextureToBuffer;
        cmds[2].texture_copy={target,src,offset,1,{0,0,0,w,h,1,0,0,0,pitch,0}};
        cmds[3].kind=IPAMetalCopyBuffer;
        cmds[3].copy={target,observed_buffer,0,0,sizeof(Buffer),0};
        if (earlier) {
            const auto before_blit=metal.schedule(queue,{cmds,2},mem)&~IPAMetalTicketWritesShared;
            metal.submit(queue,{cmds+2,2},mem);
            metal.complete(before_blit,mem);
        } else metal.submit(queue,cmds,mem);

        Buffer expected,observed{};
        expected.fill(sentinel);
        for (UINT y=0;y<h;++y) for (UINT x=0;x<w;++x)
            std::memcpy(expected.data()+offset+y*pitch+x*sizeof(word),&word,sizeof(word));
        if (!mem.read(observe_addr,observed.data(),observed.size()) || expected!=observed)
            throw std::runtime_error("owned private depth blit float32, suffix order, padding or guard mismatch");
        std::printf("[metal-private-depth-blit] %s floats=%u pitch=%llu word=%08x guard=ok\n",
                    earlier ? "queued-wide" : "same-list",w*h,static_cast<unsigned long long>(pitch),unsigned(word));
        metal.release(observed_buffer);
        metal.release(target);
        metal.release(src);
    };
    run(4,4,40,.375f,0x3ec00000u,false);
    run(33,3,160,.5625f,0x3f100000u,true);
    metal.release(queue);
    std::puts("Metal private depth blit: 115 floats and GPU-ordered padding verified");
    return 0;
}


// Query the hardware's own metadata before attempting a stencil-plane copy.
// This entry point never allocates or copies a depth/stencil resource.
int verify_metal_stencil_footprints() {
    auto device=ipa::D3D12Surface::create_device();
    constexpr auto combined=DXGI_FORMAT_R32G8X24_TYPELESS;
    D3D12_FEATURE_DATA_FORMAT_INFO info{combined,0};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO,&info,sizeof info)) || info.PlaneCount!=2)
        throw std::runtime_error("D32F/S8 native plane capability query failed");
    unsigned eligible=0;
    for (const UINT w:{4u,257u}) {
        constexpr UINT h=3;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width=w*2; desc.Height=h*2;
        desc.DepthOrArraySize=desc.MipLevels=2;
        desc.Format=combined; desc.SampleDesc.Count=1;
        desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        // Select the second mip, second array slice, stencil plane (1).
        constexpr UINT subresource=1+1*2+1*2*2;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
        UINT rows=0;
        UINT64 row_bytes=0,total=0;
        device->GetCopyableFootprints(&desc,subresource,1,0,&layout,&rows,&row_bytes,&total);
        const auto& f=layout.Footprint;
        if (!total || total==UINT64_MAX || !row_bytes || !rows || !f.RowPitch)
            throw std::runtime_error("D32F/S8 stencil footprint query did not return a layout");
        const bool r8=f.Format==DXGI_FORMAT_R8_TYPELESS || f.Format==DXGI_FORMAT_R8_UINT;
        const bool fits=layout.Offset<=total && uint64_t(h-1)*f.RowPitch+w<=total-layout.Offset;
        const bool can_copy=r8 && f.Width==w && f.Height==h && f.Depth==1 && rows==h &&
            row_bytes==w && f.RowPitch>=w && f.RowPitch%D3D12_TEXTURE_DATA_PITCH_ALIGNMENT==0 &&
            layout.Offset%D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT==0 && fits;
        eligible+=can_copy;
        std::printf("[metal-stencil-footprint] width=%u height=%u subresource=%u format=%u rows=%u raw_row=%llu "
                    "pitch=%u total=%llu r8_plane1=%u\n",w,h,subresource,unsigned(f.Format),rows,
                    static_cast<unsigned long long>(row_bytes),f.RowPitch,static_cast<unsigned long long>(total),unsigned(can_copy));
    }
    std::printf("Metal stencil footprint: metadata complete; %u/2 one-byte candidate layouts; no copy submitted\n",eligible);
    return 0;
}


int verify_metal_stencil_to_shared() {
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem)) throw std::runtime_error("owned stencil fixture memory");
    const auto queue=metal.new_queue();
    constexpr UINT w=257,h=3;
    constexpr unsigned format=260,usage=4;
    constexpr uint64_t addr=mip_memory+0x8000,offset=40,pitch=280;
    constexpr uint8_t sentinel=0xa7;
    using Buffer=std::array<uint8_t,1024>;
    const auto src=metal.create_texture({3,format,w*2,h*2,1,2,2,1,usage});
    const auto target=metal.new_buffer(sizeof(Buffer),addr,0,mem);
    if (!src || !target) throw std::runtime_error("owned stencil fixture resources");
    const auto left=metal.new_texture_view(src,{{3,format,w,h,1,1,1,1,usage},1,0,0});
    const auto right=metal.new_texture_view(src,{{3,format,w,h,1,1,1,1,usage},1,1,0});
    for (bool earlier:{false,true}) {
        Buffer expected,observed{};
        expected.fill(sentinel);
        if (!mem.write(addr,expected.data(),expected.size()))
            throw std::runtime_error("owned stencil fixture buffer initialization");
        IPAMetalCommand cmds[3]{};
        cmds[0].kind=cmds[1].kind=IPAMetalClearDepthStencil;
        cmds[0].depth_clear={left,.625f,0x29,3};
        cmds[1].depth_clear={right,.375f,0x9b,3};
        cmds[2].kind=IPAMetalTextureToBuffer;
        cmds[2].texture_copy={target,earlier ? right : src,offset,2,
                             {0,0,0,w,h,1,earlier ? 0u : 1u,0,0,pitch,0}};
        if (earlier) {
            const auto previous=metal.schedule(queue,{cmds,2},mem)&~IPAMetalTicketWritesShared;
            const auto blit=metal.schedule(queue,{cmds+2,1},mem)&~IPAMetalTicketWritesShared;
            const auto times=metal.complete(blit,mem);
            metal.complete(previous,mem);
            if (!std::isfinite(times.start) || !std::isfinite(times.end) || !(times.start>0) || times.end<times.start)
                throw std::runtime_error("owned stencil blit timestamp sanity");
        } else metal.submit(queue,cmds,mem);
        const uint8_t value=earlier ? 0x9b : 0x29;
        for (UINT y=0;y<h;++y) std::fill_n(expected.data()+offset+y*pitch,w,value);
        if (!mem.read(addr,observed.data(),observed.size()) || expected!=observed)
            throw std::runtime_error("owned stencil fixture byte, slice, padding or queue-order mismatch");
        std::printf("[metal-stencil-blit] %s bytes=771 value=%02x guard=ok\n",
                    earlier ? "queued-view" : "same-list-parent",unsigned(value));
    }
    metal.release(right);
    metal.release(left);
    metal.release(src);
    metal.release(target);
    metal.release(queue);
    std::puts("Metal stencil-plane blit: 1542 bytes, two selectors and padded shared rows verified");
    return 0;
}


int verify_metal_stencil_to_private() {
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem)) throw std::runtime_error("owned private stencil fixture memory");
    const auto queue=metal.new_queue();
    constexpr uint64_t addr=mip_memory+0x8000,offset=40;
    constexpr uint8_t sentinel=0xa7;
    using Buffer=std::array<uint8_t,1024>;

    const auto run=[&](UINT w,UINT h,uint64_t pitch,uint8_t value,bool earlier) {
        const auto src=metal.create_texture({2,260,w,h,1,1,1,1,4});
        const auto target=metal.new_buffer(sizeof(Buffer),0,0,mem);
        const auto inspected=metal.new_buffer(sizeof(Buffer),addr,0,mem);
        if (!src || !target || !inspected) throw std::runtime_error("owned private stencil fixture resources");
        Buffer expected,observed{};
        expected.fill(0xe3);
        if (!mem.write(addr,expected.data(),expected.size()))
            throw std::runtime_error("owned private stencil fixture inspection preparation");
        IPAMetalCommand cmds[4]{};
        cmds[0].kind=IPAMetalClearDepthStencil;
        cmds[0].depth_clear={src,earlier ? .75f : .25f,value,3};
        cmds[1].kind=IPAMetalFillBuffer;
        cmds[1].copy.destination=target;
        cmds[1].copy.length=sizeof(Buffer);
        cmds[1].copy.fill_value=sentinel;
        cmds[2].kind=IPAMetalTextureToBuffer;
        cmds[2].texture_copy={target,src,offset,2,{0,0,0,w,h,1,0,0,0,pitch,0}};
        cmds[3].kind=IPAMetalCopyBuffer;
        cmds[3].copy={target,inspected,0,0,sizeof(Buffer),0};
        if (earlier) {
            const auto prefix=metal.schedule(queue,{cmds,2},mem)&~IPAMetalTicketWritesShared;
            metal.submit(queue,{cmds+2,2},mem);
            metal.complete(prefix,mem);
        } else metal.submit(queue,cmds,mem);
        expected.fill(sentinel);
        for (UINT y=0;y<h;++y) std::fill_n(expected.data()+offset+y*pitch,w,value);
        if (!mem.read(addr,observed.data(),observed.size()) || observed!=expected)
            throw std::runtime_error("owned private stencil fixture bytes, padding or following GPU copy");
        std::printf("[metal-stencil-private] %s bytes=%u value=%02x guard=ok\n",
                    earlier ? "queued-wide" : "same-list",w*h,unsigned(value));
        metal.release(inspected);
        metal.release(target);
        metal.release(src);
    };
    run(33,3,64,0x25,false);
    run(257,3,280,0xd4,true);
    metal.release(queue);
    std::puts("Metal private stencil blit: 870 bytes and GPU-ordered padding verified");
    return 0;
}


int verify_metal_volume_padded_blits() {
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem)) throw std::runtime_error("owned volume blit fixture memory");
    const auto queue=metal.new_queue();
    constexpr UINT W=8,H=6,D=4, x0=2,y0=1,z0=1, w=5,h=3,d=2;
    constexpr uint64_t src_addr=mip_memory+0x8000, dst_addr=mip_memory+0x10000;
    constexpr uint64_t src_offset=512,dst_offset=1024;
    constexpr size_t source_size=6*1024, target_size=10*1024;
    struct Case { const char* label; uint64_t src_row,dst_row,src_image,dst_image; bool padded; };
    constexpr Case cases[]{
        {"packed",256,512,256*h,512*h,false},
        {"padded",256,512,1024,2048,true},
        {"non-row-multiple",768,1280,2560,4096,true},
    };
    metal.measure_submissions=true;
    for (const auto& item:cases) {
        const auto [label,src_row,dst_row,src_image,dst_image,padded]=item;
        auto base=std::vector<uint8_t>(size_t(W)*H*D*4);
        auto source=std::vector<uint8_t>(source_size,0x6d);
        auto expected_buffer=std::vector<uint8_t>(target_size,0xa7);
        for (size_t i=0;i<base.size();++i) base[i]=uint8_t(17+13*i);
        auto expected_volume=base;
        for (UINT z=0;z<d;++z) for (UINT y=0;y<h;++y) for (UINT x=0;x<w;++x) for (UINT c=0;c<4;++c) {
            const auto value=uint8_t(3+67*z+21*y+9*x+11*c);
            source[src_offset+z*src_image+y*src_row+4*x+c]=value;
            expected_buffer[dst_offset+z*dst_image+y*dst_row+4*x+c]=value;
            expected_volume[(size_t(z0+z)*W*H+size_t(y0+y)*W+x0+x)*4+c]=value;
        }
        const std::vector<uint8_t> before_inspection(target_size,0xe3);
        if (!mem.write(src_addr,source.data(),source.size()) ||
            !mem.write(dst_addr,before_inspection.data(),before_inspection.size()))
            throw std::runtime_error("owned volume blit fixture mapped bytes");
        const auto volume=metal.create_texture({7,70,W,H,D,1,1,1,1});
        const auto input=metal.new_buffer(source.size(),0,src_addr,mem);
        const auto target=metal.new_buffer(expected_buffer.size(),0,0,mem);
        const auto inspected=metal.new_buffer(expected_buffer.size(),dst_addr,0,mem);
        if (!volume || !input || !target || !inspected)
            throw std::runtime_error("owned volume blit fixture allocations");
        mip_upload(metal,mem,volume,0,0,W,H,base,D);

        IPAMetalCommand cmds[4]{};
        cmds[0].kind=IPAMetalFillBuffer;
        cmds[0].copy.destination=target;
        cmds[0].copy.length=target_size;
        cmds[0].copy.fill_value=0xa7;
        cmds[1].kind=IPAMetalBufferToTexture;
        cmds[1].texture_copy={input,volume,src_offset,0,{x0,y0,z0,w,h,d,0,0,0,src_row,src_image}};
        cmds[2].kind=IPAMetalTextureToBuffer;
        cmds[2].texture_copy={target,volume,dst_offset,0,{x0,y0,z0,w,h,d,0,0,0,dst_row,dst_image}};
        cmds[3].kind=IPAMetalCopyBuffer;
        cmds[3].copy={target,inspected,0,0,target_size,0};
        const auto uploads=metal.timings.gpu_padded_volume_uploads;
        const auto downloads=metal.timings.gpu_padded_volume_downloads;
        metal.submit(queue,cmds,mem);
        const auto added_up=metal.timings.gpu_padded_volume_uploads-uploads;
        const auto added_down=metal.timings.gpu_padded_volume_downloads-downloads;
        if (added_up!=unsigned(padded) || added_down!=unsigned(padded))
            throw std::runtime_error("owned volume blit took an unexpected copy route");

        auto observed_buffer=std::vector<uint8_t>(target_size);
        if (!mem.read(dst_addr,observed_buffer.data(),observed_buffer.size()) || observed_buffer!=expected_buffer)
            throw std::runtime_error("owned volume blit buffer bytes, row/image padding or GPU ordering");
        const auto observed_volume=mip_download(metal,mem,volume,0,0,W,H,D);
        if (observed_volume!=expected_volume)
            throw std::runtime_error("owned volume blit whole texture did not match independent XYZ oracle");
        std::printf("[metal-volume-stride] %s subregion=120 whole_volume=768 guard=ok padded_gpu=%u/%u\n",
                    label,unsigned(added_up),unsigned(added_down));
        metal.release(inspected);
        metal.release(target);
        metal.release(input);
        metal.release(volume);
    }
    metal.release(queue);
    std::puts("Metal volume blits: packed and two aligned padded layouts, bidirectional GPU routing and exact bytes verified");
    return 0;
}

IPAMetalCommand mip_command(uint64_t texture) {
    IPAMetalCommand cmd{};
    cmd.kind = IPAMetalGenerateMipmaps;
    cmd.clear.texture = texture;
    return cmd;
}

enum class MipPattern { Ramp, Constant, Srgb };
struct MipCase {
    const char* name;
    UINT type, format, usage, w, h, levels, slices;
    UINT first_level, level_count, first_slice, slice_count, view_format;
    MipPattern pattern;
};

std::array<uint8_t,4> mip_seed(const MipCase& c, UINT x, UINT y, UINT slice) {
    if (c.pattern==MipPattern::Srgb)
        return x%2 ? std::array<uint8_t,4>{240,224,192,208} : std::array<uint8_t,4>{16,32,64,48};
    if (c.pattern==MipPattern::Constant) return {22,127,191,255};
    return {uint8_t(24+4*x+8*y+14*slice),uint8_t(30+8*x+4*y+14*slice),uint8_t(100+4*x+4*y+14*slice),255};
}

std::array<uint8_t,4> mip_expected(const MipCase& c, UINT level, UINT slice, UINT x, UINT y) {
    if (slice < c.first_slice || slice >= c.first_slice + c.slice_count ||
        level < c.first_level || level >= c.first_level + c.level_count) {
        const auto sentinel=uint8_t(157+9*level+8*slice);
        return {sentinel,uint8_t(sentinel-19),uint8_t(sentinel-39),uint8_t(sentinel-59)};
    }
    const UINT n=level-c.first_level;
    if (!n || c.pattern==MipPattern::Constant) return mip_seed(c,x,y,slice);
    if (c.pattern==MipPattern::Srgb) {
        // The two columns alternate in each source row. RGB is averaged in
        // linear light, while alpha is already linear. Later levels are flat.
        const auto a=mip_seed(c,0,0,slice), b=mip_seed(c,1,0,slice);
        const auto decode=[](double v) {
            v/=255.0;
            return v<=0.04045 ? v/12.92 : std::pow((v+0.055)/1.055,2.4);
        };
        const auto encode=[](double v) {
            return uint8_t(std::lround(255*(v<=0.0031308 ? 12.92*v : 1.055*std::pow(v,1/2.4)-0.055)));
        };
        return {encode((decode(a[0])+decode(b[0]))/2), encode((decode(a[1])+decode(b[1]))/2),
                encode((decode(a[2])+decode(b[2]))/2),uint8_t((unsigned(a[3])+b[3])/2)};
    }
    // A power-of-two ramp can be checked against the corners' mean, without
    // baking in the GPU implementation. Each component's mean is integral.
    const auto bx=(std::min)(c.w>>c.first_level,1u<<n), by=(std::min)(c.h>>c.first_level,1u<<n);
    const auto a=mip_seed(c,x*bx,y*by,slice),b=mip_seed(c,x*bx+bx-1,y*by+by-1,slice);
    return {uint8_t((unsigned(a[0])+b[0])/2),uint8_t((unsigned(a[1])+b[1])/2),uint8_t((unsigned(a[2])+b[2])/2),255};
}

int verify_metal_mipmap_matrix(bool verify_arrays = false) {
    constexpr MipCase standard_cases[]{
        {"rgba-renderable",2,70,5,8,4,4,1,0,4,0,1,0,MipPattern::Ramp},
        {"rgba-shader-read",2,70,1,8,4,4,1,0,4,0,1,0,MipPattern::Ramp},
        {"array-slices",3,70,1,8,4,4,2,0,4,0,2,0,MipPattern::Ramp},
        {"bgra-srgb-view",2,80,5,8,4,4,1,0,4,0,1,81,MipPattern::Srgb},
        {"mip-range-view",2,70,5,16,8,5,1,1,3,0,1,70,MipPattern::Ramp},
        {"odd-extent",2,70,5,7,5,3,1,0,3,0,1,0,MipPattern::Constant},
        {"single-level",2,70,5,4,2,1,1,0,1,0,1,0,MipPattern::Ramp},
        {"nonzero-array-slice-view",3,70,5,8,4,4,3,0,4,1,1,70,MipPattern::Ramp},
    };
    constexpr MipCase array_cases[]{
        {"renderable-array",3,70,5,8,4,4,3,0,4,0,3,0,MipPattern::Ramp},
        {"srgb-array-mip-subset",3,80,5,16,8,5,4,1,3,1,2,81,MipPattern::Srgb},
        {"bounded-eight-array",3,70,5,8,4,4,8,0,4,0,8,0,MipPattern::Constant},
        {"nine-array-fallback",3,70,5,8,4,4,9,0,4,0,9,0,MipPattern::Constant},
    };
    const std::span<const MipCase> cases=verify_arrays ? std::span<const MipCase>(array_cases) : std::span<const MipCase>(standard_cases);
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem)) return 176;
    const auto queue=metal.new_queue();
    unsigned verified=0;
    for (const auto& c:cases) {
        const auto texture=metal.create_texture({c.type,c.format,c.w,c.h,1,c.levels,c.slices,1,c.usage});
        const auto target=c.view_format ? metal.new_texture_view(texture,
            {{c.slice_count==1 ? 2u : c.type,c.view_format,c.w>>c.first_level,c.h>>c.first_level,1,c.level_count,c.slice_count,1,c.usage},
             c.first_level,c.first_slice,0}) : texture;
        for (UINT slice=0; slice<c.slices; ++slice)
            for (UINT level=0; level<c.levels; ++level) {
                const auto w=(std::max)(1u,c.w>>level), h=(std::max)(1u,c.h>>level);
                std::vector<uint8_t> seed(size_t(w)*h*4,0x55);
                const bool overwritten=slice>=c.first_slice && slice<c.first_slice+c.slice_count &&
                                       level>c.first_level && level<c.first_level+c.level_count;
                if (!overwritten)
                    for (UINT y=0; y<h; ++y)
                        for (UINT x=0; x<w; ++x) {
                            const auto rgba=mip_expected(c,level,slice,x,y);
                            std::copy(rgba.begin(),rgba.end(),seed.data()+(size_t(y)*w+x)*4);
                        }
                mip_upload(metal,mem,texture,level,slice,w,h,seed);
            }
        const auto cmd=mip_command(target);
        metal.submit(queue,{&cmd,1},mem);
        uint64_t digest=14695981039346656037ull;
        for (UINT slice=0; slice<c.slices; ++slice)
            for (UINT level=0; level<c.levels; ++level) {
                const auto w=(std::max)(1u,c.w>>level), h=(std::max)(1u,c.h>>level);
                const auto pixels=mip_download(metal,mem,texture,level,slice,w,h);
                for (const auto byte:pixels) digest=(digest ^ byte)*1099511628211ull;
                for (UINT y=0; y<h; ++y)
                    for (UINT x=0; x<w; ++x) {
                        const auto want=mip_expected(c,level,slice,x,y);
                        const auto px=pixels.data()+(size_t(y)*w+x)*4;
                        for (UINT ch=0; ch<4; ++ch) {
                            const int tol=c.pattern==MipPattern::Srgb && level>c.first_level && ch<3 ? 2 : 0;
                            if (std::abs(int(px[ch])-want[ch])>tol) {
                                std::fprintf(stderr,"%s slice=%u level=%u (%u,%u) channel=%u got=%u expected=%u\n",
                                             c.name,slice,level,x,y,ch,px[ch],want[ch]);
                                return 177;
                            }
                        }
                    }
                ++verified;
            }
        std::printf("[mip-case] %s subresources=%u\n",c.name,c.levels*c.slices);
        std::printf("[mip-digest] %s %016llx\n",c.name,static_cast<unsigned long long>(digest));
        if (target!=texture) metal.release(target);
        metal.release(texture);
    }
    metal.release(queue);
    if (verify_arrays) {
        std::printf("Metal array mipmap matrix: 4 cases and %u subresources verified\n",verified);
        return verified==100 ? 0 : 184;
    }
    std::printf("Metal mipmap matrix: 8 cases and %u subresources verified\n",verified);
    return verified==41 ? 0 : 178;
}

// The first mip result must survive a later base write and second generation
// on the same list, even if its views and source handles are released before
// the host waits on the ticket. Exercise renderable and shader-read scratch.
int verify_metal_mipmap_ordering() {
    constexpr UINT w=64,h=32,levels=6,dw=w>>(levels-1),dh=h>>(levels-1);
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem)) return 181;
    const auto queue=metal.new_queue();
    const auto copy=[](uint64_t src, UINT from, uint64_t dst, UINT to, UINT tw, UINT th) {
        IPAMetalCommand cmd{};
        cmd.kind=IPAMetalCopyTexture;
        cmd.image_copy={src,dst,from,0,to,0,{},{},{tw,th,1}};
        return cmd;
    };
    unsigned checked=0;
    for (const UINT usage:{1u,5u})
        for (unsigned round=0;round<4;++round) {
            const auto src_a=metal.create_texture({2,70,w,h,1,1,1,1,1});
            const auto src_b=metal.create_texture({2,70,w,h,1,1,1,1,1});
            const auto target=metal.create_texture({2,70,w,h,1,levels,1,1,usage});
            const auto view=metal.new_texture_view(target,{{2,70,w,h,1,levels,1,1,usage},0,0,0});
            const auto out_a=metal.create_texture({2,70,dw,dh,1,1,1,1,1});
            const auto out_b=metal.create_texture({2,70,dw,dh,1,1,1,1,1});
            const uint8_t a=uint8_t(21+round*13+usage),b=uint8_t(198-round*11-usage);
            mip_upload(metal,mem,src_a,0,0,w,h,std::vector<uint8_t>(size_t(w)*h*4,a));
            mip_upload(metal,mem,src_b,0,0,w,h,std::vector<uint8_t>(size_t(w)*h*4,b));
            mip_upload(metal,mem,target,0,0,w,h,std::vector<uint8_t>(size_t(w)*h*4,167));
            mip_upload(metal,mem,target,levels-1,0,dw,dh,std::vector<uint8_t>(size_t(dw)*dh*4,91));
            const IPAMetalCommand cmds[]{
                copy(src_a,0,view,0,w,h),mip_command(view),copy(view,levels-1,out_a,0,dw,dh),
                copy(src_b,0,target,0,w,h),mip_command(target),copy(target,levels-1,out_b,0,dw,dh)
            };
            const auto ticket=metal.schedule(queue,cmds,mem) & ~IPAMetalTicketWritesShared;
            for (const auto id:{src_a,src_b,view,target}) metal.release(id);
            metal.complete(ticket,mem);
            const auto first=mip_download(metal,mem,out_a,0,0,dw,dh);
            const auto second=mip_download(metal,mem,out_b,0,0,dw,dh);
            const auto solid=[](const auto& bytes,uint8_t want) {
                return std::all_of(bytes.begin(),bytes.end(),[=](uint8_t value) { return value==want; });
            };
            if (!solid(first,a) || !solid(second,b)) {
                std::fprintf(stderr,"mipmap ordering mismatch: usage=%u round=%u\n",usage,round);
                return 182;
            }
            metal.release(out_a);
            metal.release(out_b);
            ++checked;
        }
    metal.release(queue);
    std::printf("Metal mipmap ordering: %u submissions and %u independent results verified\n",checked,checked*2);
    return checked==8 ? 0 : 183;
}

// A screen that keeps drawing but uploads nothing more: what each frame releases has to go away with that frame.
int verify_metal_release_after_upload() {
    constexpr UINT w=64,h=32;
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem)) return 181;
    const auto queue=metal.new_queue();
    const auto source=metal.create_texture({2,70,w,h,1,1,1,1,1});
    size_t most=0;
    unsigned frames=0;
    for (unsigned uploads=1;uploads<=3;++uploads) { // the last few images that the client fills
        for (unsigned i=0;i<uploads;++i) mip_upload(metal,mem,source,0,0,w,h,std::vector<uint8_t>(size_t(w)*h*4,uint8_t(40+i)));
        for (unsigned frame=0;frame<30;++frame,++frames) {
            const auto target=metal.create_texture({2,70,w,h,1,1,1,1,5});
            IPAMetalCommand cmd{};
            cmd.kind=IPAMetalCopyTexture;
            cmd.image_copy={source,target,0,0,0,0,{},{},{w,h,1}};
            const auto ticket=metal.schedule(queue,{&cmd,1},mem) & ~IPAMetalTicketWritesShared;
            metal.release(target);
            metal.complete(ticket,mem);
            most=(std::max)(most,metal.retired_objects());
        }
    }
    metal.release(source);
    metal.release(queue);
    std::printf("Metal release after upload: %u frames, at most %zu released objects kept\n",frames,most);
    return most ? 182 : 0;
}

// The same with the threads of a client: one draws, one fills images, one hands drawables to the compositor, and
// each lets go of the device while it waits (as in bridge.cpp).
int verify_metal_release_threads() {
    constexpr UINT w=64,h=32;
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem)) return 181;
    std::mutex device;
    const auto source=metal.create_texture({2,70,w,h,1,1,1,1,1});
    mip_upload(metal,mem,source,0,0,w,h,std::vector<uint8_t>(size_t(w)*h*4,40));
    std::atomic<bool> stop=false;
    std::atomic<unsigned> frames=0,uploads=0,handed=0;
    std::string failure;
    const auto run=[&](auto body) {
        return std::thread([&,body] {
            unsigned turn=0; // the lock is not a fair one: every thread leaves it alone for a moment
            try {
                while (!stop) {
                    { std::unique_lock lock(device); body(lock); }
                    const auto until=std::chrono::steady_clock::now()+std::chrono::microseconds(turn++%7*30);
                    while (std::chrono::steady_clock::now()<until) std::this_thread::yield();
                }
            }
            catch (const std::exception& e) { std::lock_guard lock(device); failure+=std::string(e.what())+"; "; stop=true; }
        });
    };
    const auto draw=[&](std::unique_lock<std::mutex>& lock) {
        static thread_local uint64_t queue=0;
        if (!queue) queue=metal.new_queue();
        const auto target=metal.create_texture({2,70,w,h,1,1,1,1,5});
        IPAMetalCommand cmd{};
        cmd.kind=IPAMetalCopyTexture;
        cmd.image_copy={source,target,0,0,0,0,{},{},{w,h,1}};
        const auto ticket=metal.schedule(queue,{&cmd,1},mem) & ~IPAMetalTicketWritesShared;
        metal.release(target);
        metal.complete(ticket,mem,&lock);
        ++frames;
    };
    std::vector<std::thread> threads;
    threads.push_back(run(draw));
    threads.push_back(run(draw));
    threads.push_back(run([&](std::unique_lock<std::mutex>&) {
        const auto image=metal.create_texture({2,70,w,h,1,1,1,1,1});
        mip_upload(metal,mem,image,0,0,w,h,std::vector<uint8_t>(size_t(w)*h*4,uint8_t(uploads++)));
        metal.release(image);
    }));
    // Two of them: they wait on one fence, which may be past the mark of the first when it looks again.
    for (int i=0;i<2;++i) threads.push_back(run([&](std::unique_lock<std::mutex>& lock) { metal.accept_overlay(source,lock); ++handed; }));
    std::this_thread::sleep_for(std::chrono::seconds(8));
    stop=true;
    for (auto& t:threads) t.join();
    std::printf("Metal release with threads: %u frames, %u uploads, %u drawables %s\n",
                frames.load(),uploads.load(),handed.load(),failure.empty() ? "verified" : failure.c_str());
    if (!failure.empty() || !frames || !uploads || !handed) return 182;
    std::puts("Metal release with threads: nothing freed before the GPU was done with it");
    return 0;
}

// The production candidate's area test uses the first *visible* mip of one
// slice, not the full texture's area or the sum of all slices.
int verify_metal_array_mipmap_policy() {
    struct PolicyCase { const char* name; UINT w,h,slices,first; };
    constexpr PolicyCase cases[]{
        {"just-under-area",1024,511,2,0},
        {"equal-to-area",1024,512,2,0},
        {"many-small-slices",512,512,8,0},
        {"smaller-view-base",1024,1024,2,1},
        {"physical-array-limit",1024,512,9,0},
    };
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem)) return 185;
    const auto queue=metal.new_queue();
    unsigned captures=0, preserved=0;
    for (const auto& c:cases) {
        std::printf("[mip-policy-case] %s\n",c.name);
        const auto tex=metal.create_texture({3,70,c.w,c.h,1,c.first+2,c.slices,1,5});
        const auto w=c.w>>c.first,h=c.h>>c.first;
        const auto handle=c.first ? metal.new_texture_view(tex,{{3,70,w,h,1,2,c.slices,1,5},c.first,0,0}) : tex;
        const auto solid=[](const auto& bytes,uint8_t v) {
            return std::all_of(bytes.begin(),bytes.end(),[=](uint8_t x) { return x==v; });
        };
        if (c.first) mip_upload(metal,mem,tex,0,0,c.w,c.h,std::vector<uint8_t>(size_t(c.w)*c.h*4,197));
        for (UINT slice=0;slice<c.slices;++slice) {
            const uint8_t v=uint8_t(23+slice*12);
            mip_upload(metal,mem,tex,c.first,slice,w,h,std::vector<uint8_t>(size_t(w)*h*4,v));
            mip_upload(metal,mem,tex,c.first+1,slice,w/2,h/2,std::vector<uint8_t>(size_t(w/2)*(h/2)*4,189));
        }
        const auto cmd=mip_command(handle);
        metal.submit(queue,{&cmd,1},mem);
        for (UINT slice=0;slice<c.slices;++slice) {
            const auto bytes=mip_download(metal,mem,tex,c.first+1,slice,w/2,h/2);
            if (!solid(bytes,uint8_t(23+slice*12))) return 186;
            ++captures;
        }
        if (c.first) {
            const auto bytes=mip_download(metal,mem,tex,0,0,c.w,c.h);
            if (!solid(bytes,197)) return 187;
            ++preserved;
        }
        if (handle!=tex) metal.release(handle);
        metal.release(tex);
    }
    metal.release(queue);
    std::printf("Metal array policy: 5 cases, %u last-mip captures and %u preserved parent verified\n",captures,preserved);
    return captures==23 && preserved==1 ? 0 : 188;
}

int verify_metal_volume_mipmaps() {
    enum class Pattern { Ramp, Srgb, Odd };
    struct VolumeCase { const char* name; UINT w,h,d,levels,first,range,format,usage; Pattern pattern; };
    constexpr VolumeCase cases[]{
        {"xyz-linear-ramp",8,4,4,4,0,4,70,1,Pattern::Ramp},
        {"nonzero-volume-mip-view",16,8,8,5,1,3,70,5,Pattern::Ramp},
        {"srgb-z-filter",4,4,4,3,0,3,71,5,Pattern::Srgb},
        {"odd-three-depth",7,5,3,3,0,3,70,1,Pattern::Odd},
        {"only-z-shrinks",1,1,8,4,0,4,70,1,Pattern::Ramp},
    };
    const auto varied=[](UINT z) {
        return z%2 ? std::array<uint8_t,4>{240,224,192,208} : std::array<uint8_t,4>{16,32,64,48};
    };
    const auto base=[](const VolumeCase& c, UINT x, UINT y, UINT z) {
        if (c.pattern==Pattern::Odd) {
            const uint8_t value=std::array<uint8_t,3>{8,112,252}.at(z);
            return std::array<uint8_t,4>{value,uint8_t(value/2),uint8_t(value/4),255};
        }
        return std::array<uint8_t,4>{uint8_t(36+4*x),uint8_t(60+8*y),uint8_t(12+16*z),uint8_t(200+4*z)};
    };
    const auto want=[&](const VolumeCase& c, UINT level, UINT x, UINT y, UINT z) -> std::array<uint8_t,4> {
        if (level<c.first || level>=c.first+c.range) return {uint8_t(144+12*level),93,222,126};
        const UINT n=level-c.first;
        if (c.pattern==Pattern::Srgb) {
            if (!n) return varied(z);
            // Same analytically averaged pair as the 2D fixture, now along Z,
            // where a wrong array-like shader would pick one unfiltered plane.
            const MipCase srgb{"reference",2,71,5,4,4,3,1,0,3,0,1,0,MipPattern::Srgb};
            return mip_expected(srgb,n,0,0,0);
        }
        if (!n || c.pattern==Pattern::Odd) return base(c,x,y,n ? 1u : z);
        const auto factor=[&](UINT size) { return (std::min)((std::max)(1u,size>>c.first),1u<<n); };
        const auto sx=factor(c.w), sy=factor(c.h), sz=factor(c.d);
        const auto a=base(c,x*sx,y*sy,z*sz),b=base(c,(x+1)*sx-1,(y+1)*sy-1,(z+1)*sz-1);
        return {uint8_t((unsigned(a[0])+b[0])/2),uint8_t((unsigned(a[1])+b[1])/2),
                uint8_t((unsigned(a[2])+b[2])/2),uint8_t((unsigned(a[3])+b[3])/2)};
    };
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem)) return 189;
    const auto queue=metal.new_queue();
    unsigned checked=0;
    for (const auto& c:cases) {
        const auto tex=metal.create_texture({7,c.format,c.w,c.h,c.d,c.levels,1,1,c.usage});
        const auto view=c.first ? metal.new_texture_view(tex,
            {{7,c.format,c.w>>c.first,c.h>>c.first,c.d>>c.first,c.range,1,1,c.usage},c.first,0,0}) : tex;
        for (UINT level=0;level<c.levels;++level) {
            const UINT w=(std::max)(1u,c.w>>level),h=(std::max)(1u,c.h>>level),d=(std::max)(1u,c.d>>level);
            std::vector<uint8_t> input(size_t(w)*h*d*4,0xdd);
            if (level<=c.first || level>=c.first+c.range)
                for (UINT z=0;z<d;++z)
                    for (UINT y=0;y<h;++y)
                        for (UINT x=0;x<w;++x) {
                            const auto expected=want(c,level,x,y,z);
                            std::copy(expected.begin(),expected.end(),input.data()+((size_t(z)*h+y)*w+x)*4);
                        }
            mip_upload(metal,mem,tex,level,0,w,h,input,d);
        }
        const auto cmd=mip_command(view);
        metal.submit(queue,{&cmd,1},mem);
        for (UINT level=0;level<c.levels;++level) {
            const UINT w=(std::max)(1u,c.w>>level),h=(std::max)(1u,c.h>>level),d=(std::max)(1u,c.d>>level);
            const auto data=mip_download(metal,mem,tex,level,0,w,h,d);
            for (UINT z=0;z<d;++z)
                for (UINT y=0;y<h;++y)
                    for (UINT x=0;x<w;++x) {
                        const auto expect=want(c,level,x,y,z);
                        const auto px=data.data()+((size_t(z)*h+y)*w+x)*4;
                        for (UINT a=0;a<4;++a) {
                            const int tolerance=c.pattern==Pattern::Srgb && level>c.first && a<3 ? 2 : 0;
                            if (std::abs(int(px[a])-expect[a])>tolerance) {
                                std::fprintf(stderr,"%s mip=%u xyz=%u,%u,%u ch=%u got=%u expected=%u\n",
                                    c.name,level,x,y,z,a,px[a],expect[a]);
                                return 190;
                            }
                        }
                    }
            ++checked;
        }
        std::printf("[volume-case] %s subresources=%u\n",c.name,c.levels);
        if (view!=tex) metal.release(view);
        metal.release(tex);
    }
    metal.release(queue);
    std::printf("Metal volume mipmaps: 5 cases and %u subresources verified\n",checked);
    return checked==19 ? 0 : 191;
}

int verify_metal_volume_mip_ordering() {
    constexpr UINT w=16,h=8,d=4,levels=5;
    constexpr size_t active=w*4,row=active+12,plane=row*h+16,padded_size=plane*d;
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem)) return 192;
    const auto queue=metal.new_queue();
    const auto copy=[](uint64_t src, UINT from, uint64_t dst, UINT to, UINT width, UINT height, UINT depth) {
        IPAMetalCommand cmd{};
        cmd.kind=IPAMetalCopyTexture;
        cmd.image_copy={src,dst,from,0,to,0,{},{},{width,height,depth}};
        return cmd;
    };
    const auto solid=[](const auto& bytes,uint8_t expected) {
        return std::all_of(bytes.begin(),bytes.end(),[=](uint8_t x){ return x==expected; });
    };
    unsigned rounds=0;
    for (unsigned round=0;round<6;++round) {
        const auto v_first=metal.create_texture({7,70,w,h,d,1,1,1,1});
        const auto v_second=metal.create_texture({7,70,w,h,d,1,1,1,1});
        const auto v_target=metal.create_texture({7,70,w,h,d,levels,1,1,5});
        const auto v_view=metal.new_texture_view(v_target,{{7,70,w,h,d,levels,1,1,5},0,0,0});
        const auto v_out_a=metal.create_texture({7,70,1,1,1,1,1,1,1});
        const auto v_out_b=metal.create_texture({7,70,1,1,1,1,1,1,1});
        const auto surface_in=metal.create_texture({2,70,w,h,1,1,1,1,1});
        const auto surface_mips=metal.create_texture({2,70,w,h,1,levels,1,1,5});
        const auto surface_out=metal.create_texture({2,70,1,1,1,1,1,1,1});
        const uint8_t a=uint8_t(13+round*8),b=uint8_t(193-round*11),c=uint8_t(207-round*7);
        std::vector<uint8_t> padded(padded_size,0xdc);
        for (UINT z=0;z<d;++z)
            for (UINT y=0;y<h;++y)
                std::fill_n(padded.data()+size_t(z)*plane+size_t(y)*row,active,a);
        if (!mem.write(mip_memory,padded.data(),padded_size)) return 193;
        const IPAMetalTransfer region{0,0,0,w,h,d,0,0,mip_memory,row,plane};
        metal.transfer(v_first,region,mem,true);
        std::fill(padded.begin(),padded.end(),0xd5);
        if (!mem.write(mip_memory,padded.data(),padded_size)) return 194;
        metal.transfer(v_first,region,mem,false);
        if (!mem.read(mip_memory,padded.data(),padded_size)) return 195;
        for (size_t i=0;i<padded_size;++i) {
            const auto offset=i%plane;
            const auto want=offset<row*h && offset%row<active ? a : uint8_t(0xd5);
            if (padded[i]!=want) {
                std::fprintf(stderr,"3D transfer changed row/image padding at byte %zu in round %u\n",i,round);
                return 196;
            }
        }
        mip_upload(metal,mem,v_second,0,0,w,h,std::vector<uint8_t>(size_t(w)*h*d*4,b),d);
        mip_upload(metal,mem,surface_in,0,0,w,h,std::vector<uint8_t>(size_t(w)*h*4,c));
        const IPAMetalCommand cmds[]{
            copy(v_first,0,v_view,0,w,h,d),mip_command(v_view),copy(v_view,levels-1,v_out_a,0,1,1,1),
            copy(surface_in,0,surface_mips,0,w,h,1),mip_command(surface_mips),copy(surface_mips,levels-1,surface_out,0,1,1,1),
            copy(v_second,0,v_target,0,w,h,d),mip_command(v_target),copy(v_target,levels-1,v_out_b,0,1,1,1)
        };
        const auto ticket=metal.schedule(queue,cmds,mem)&~IPAMetalTicketWritesShared;
        for (const auto handle:{v_first,v_second,v_view,v_target,surface_in,surface_mips}) metal.release(handle);
        metal.complete(ticket,mem);
        if (!solid(mip_download(metal,mem,v_out_a,0,0,1,1),a) ||
            !solid(mip_download(metal,mem,surface_out,0,0,1,1),c) ||
            !solid(mip_download(metal,mem,v_out_b,0,0,1,1),b)) {
            std::fprintf(stderr,"Mixed 3D/2D texture commands caused stale mip colors in round %u\n",round);
            return 197;
        }
        for (const auto handle:{v_out_a,v_out_b,surface_out}) metal.release(handle);
        ++rounds;
    }
    metal.release(queue);
    std::printf("Metal volume mip ordering: %u mixed lists, %u colors and %u padded transfers verified\n",rounds,rounds*3,rounds);
    return rounds==6 ? 0 : 198;
}

int benchmark_metal_volume_mipmaps() {
    using Clock=std::chrono::steady_clock;
    const auto us=[](auto duration){ return std::chrono::duration<double,std::micro>(duration).count(); };
    constexpr std::array<std::array<UINT,4>,3> shapes{{{32,16,8,6},{128,96,16,7},{192,128,32,8}}};
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem)) return 199;
    const auto queue=metal.new_queue();
    std::printf("adapter=%s\n",metal.adapter_name().c_str());
    std::puts("width,height,depth,levels,trial,frame,schedule_us,complete_us,total_us");
    for (const auto [w,h,d,levels]:shapes) {
        const auto texture=metal.create_texture({7,70,w,h,d,levels,1,1,5});
        const auto cmd=mip_command(texture);
        const auto tw=(std::max)(1u,w>>(levels-1)),th=(std::max)(1u,h>>(levels-1)),td=(std::max)(1u,d>>(levels-1));
        mip_upload(metal,mem,texture,0,0,w,h,std::vector<uint8_t>(size_t(w)*h*d*4,44),d);
        for (unsigned i=0;i<4;++i) metal.submit(queue,{&cmd,1},mem);
        constexpr unsigned frames=18;
        for (unsigned trial=0;trial<3;++trial) {
            const uint8_t seed=uint8_t(21+trial*41);
            mip_upload(metal,mem,texture,0,0,w,h,std::vector<uint8_t>(size_t(w)*h*d*4,seed),d);
            mip_upload(metal,mem,texture,levels-1,0,tw,th,std::vector<uint8_t>(size_t(tw)*th*td*4,0xd4),td);
            std::array<std::array<double,3>,frames> times{};
            for (unsigned i=0;i<frames;++i) {
                const auto start=Clock::now();
                const auto ticket=metal.schedule(queue,{&cmd,1},mem)&~IPAMetalTicketWritesShared;
                const auto queued=Clock::now();
                metal.complete(ticket,mem);
                const auto end=Clock::now();
                times[i]={us(queued-start),us(end-queued),us(end-start)};
            }
            const auto pixels=mip_download(metal,mem,texture,levels-1,0,tw,th,td);
            if (!std::all_of(pixels.begin(),pixels.end(),[=](uint8_t x){ return x==seed; })) return 200;
            for (unsigned i=0;i<frames;++i)
                std::printf("%u,%u,%u,%u,%u,%u,%.3f,%.3f,%.3f\n",w,h,d,levels,trial,i,times[i][0],times[i][1],times[i][2]);
        }
        metal.release(texture);
    }
    metal.release(queue);
    return 0;
}

int benchmark_metal_mipmaps(bool bench_arrays = false, bool sweep = false) {
    using Clock=std::chrono::steady_clock;
    const auto us=[](auto duration) { return std::chrono::duration<double,std::micro>(duration).count(); };
    ipa::MetalGraphics metal;
    ipa::GuestMemory mem;
    if (!prepare_mip_memory(mem)) return 179;
    const auto queue=metal.new_queue();
    std::printf("adapter=%s\n",metal.adapter_name().c_str());
    std::puts("width,height,levels,slices,trial,frame,schedule_us,complete_us,total_us");
    const std::array<std::array<UINT,4>,2> standard{{
        {640,384,7,bench_arrays ? 2u : 1u},{1024,512,9,bench_arrays ? 4u : 1u}
    }};
    constexpr std::array<std::array<UINT,4>,8> sweep_shapes{{
        {256,256,7,2},{640,384,7,2},{512,512,8,4},{1024,256,8,4},
        {1024,512,9,2},{512,512,8,8},{1024,512,9,4},{1024,1024,9,2}
    }};
    const std::span<const std::array<UINT,4>> shapes=sweep ? std::span<const std::array<UINT,4>>(sweep_shapes)
                                                          : std::span<const std::array<UINT,4>>(standard);
    const bool reverse=sweep && std::getenv("IPA_METAL_MIP_REVERSE_SWEEP") != nullptr;
    for (size_t i=0; i<shapes.size(); ++i) {
        const auto [w,h,levels,slices]=shapes[reverse ? shapes.size()-i-1 : i];
        const auto texture=metal.create_texture({bench_arrays ? 3u : 2u,70,w,h,1,levels,slices,1,5});
        const auto cmd=mip_command(texture);
        const auto tw=w>>(levels-1), th=h>>(levels-1);
        for (UINT slice=0; slice<slices; ++slice)
            mip_upload(metal,mem,texture,0,slice,w,h,std::vector<uint8_t>(size_t(w)*h*4,uint8_t(63+slice*11)));
        for (unsigned i=0; i<4; ++i) metal.submit(queue,{&cmd,1},mem);
        constexpr unsigned frame_capacity=20;
        const unsigned frames=sweep ? 12 : frame_capacity, trials=sweep ? 3 : 4;
        for (unsigned trial=0;trial<trials;++trial) {
            const uint8_t seed=uint8_t(33+trial*31);
            for (UINT slice=0; slice<slices; ++slice) {
                mip_upload(metal,mem,texture,0,slice,w,h,std::vector<uint8_t>(size_t(w)*h*4,uint8_t(seed+slice*11)));
                mip_upload(metal,mem,texture,levels-1,slice,tw,th,std::vector<uint8_t>(size_t(tw)*th*4,0xcc));
            }
            std::array<std::array<double,3>,frame_capacity> times{};
            for (unsigned i=0;i<frames;++i) {
                const auto start=Clock::now();
                const auto ticket=metal.schedule(queue,{&cmd,1},mem) & ~IPAMetalTicketWritesShared;
                const auto queued=Clock::now();
                metal.complete(ticket,mem);
                const auto end=Clock::now();
                times[i]={us(queued-start),us(end-queued),us(end-start)};
            }
            for (UINT slice=0; slice<slices; ++slice) {
                const auto output=mip_download(metal,mem,texture,levels-1,slice,tw,th);
                if (!std::all_of(output.begin(),output.end(),[=](uint8_t x){ return x==seed+slice*11; })) return 180;
            }
            for (unsigned i=0;i<frames;++i)
                std::printf("%u,%u,%u,%u,%u,%u,%.3f,%.3f,%.3f\n",w,h,levels,slices,trial,i,times[i][0],times[i][1],times[i][2]);
        }
        metal.release(texture);
    }
    metal.release(queue);
    return 0;
}
} // namespace

static bool verify_preview_values() {
    D3D12_RESOURCE_DESC desc{};
    desc.Width = 2;
    desc.Height = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    // Two adjacent pixels also check safe in-place compression: .5 scRGB,
    // fractional alpha, negative, infinity and NaN must stay deterministic.
    std::vector<uint8_t> pixels{0,56, 0,60, 0,0, 0,56, 0,126, 0,188, 0,124, 0,60};
    ipa::standardize_capture_preview(desc, pixels);
    if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
        pixels != std::vector<uint8_t>{188,255,0,128, 0,0,255,255}) return false;
    desc.Width = 1;
    desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    constexpr uint32_t packed = 512 | (256 << 10) | (1023u << 20) | (2u << 30);
    pixels = {uint8_t(packed), uint8_t(packed >> 8), uint8_t(packed >> 16), uint8_t(packed >> 24)};
    ipa::standardize_capture_preview(desc, pixels);
    if (pixels != std::vector<uint8_t>{128,64,255,170}) return false;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    ipa::standardize_capture_preview(desc, pixels);
    if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || pixels != std::vector<uint8_t>{128,64,255,170})
        return false;
    pixels.pop_back();
    try { ipa::standardize_capture_preview(desc, pixels); }
    catch (const std::invalid_argument&) { return true; }
    return false;
}

static int verify_wide_capture() {
    if (!verify_preview_values()) return 94;
    constexpr UINT w = 13, h = 7;
    for (bool floating : {true, false}) {
        const auto format = floating ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM;
        const std::array<uint8_t, 8> fp16{0, 60, 0, 56, 0, 0, 0, 60}; // half bits: 1, .5, 0, 1
        const std::array<uint8_t, 4> rgb10{0, 252, 15, 192}; // uint32 bits: 0, 1023, 0, 3
        const std::span<const uint8_t> native = floating ? std::span<const uint8_t>(fp16) : std::span<const uint8_t>(rgb10);
        const std::array<float, 4> color = floating ? std::array<float, 4>{1, .5f, 0, 1} : std::array<float, 4>{0, 1, 0, 1};
        ipa::D3D12Surface surface(nullptr, w, h, nullptr, format);
        std::vector<uint8_t> pixels;
        double changed = 0;
        const auto expect = [&](const char* what, UINT width, UINT height) {
            if (pixels.size() != size_t(width) * height * native.size()) {
                std::fprintf(stderr, "%s format %u: expected %zu bytes, got %zu\n",
                             what, unsigned(format), size_t(width) * height * native.size(), pixels.size());
                return false;
            }
            for (size_t i = 0; i < pixels.size(); ++i)
                if (pixels[i] != native[i % native.size()]) {
                    std::fprintf(stderr, "%s format %u: raw pixel mismatch\n", what, unsigned(format));
                    return false;
                }
            return true;
        };
        const auto later = [&](const char* name, UINT width, UINT height) {
            const auto desc = surface.read_presented(pixels);
            return desc.Width == width && desc.Height == height && desc.Format == format && expect(name, width, height);
        };
        surface.clear(color);
        surface.present(&pixels, &changed);
        if (changed != -1 || !expect("at present", w, h) || !later("after present", w, h)) return 95;
        surface.set_output_size(9, 5);
        if (!later("old full-size capture after shrink", w, h)) return 96;
        surface.clear(color);
        surface.present_without_drain();
        if (!later("smaller capture after present", 9, 5)) return 97;
        bool rejected = false;
        try { surface.upload_rgba(pixels, 9 * 4); }
        catch (const std::invalid_argument&) { rejected = true; }
        if (!rejected) return 98;
    }
    std::puts("D3D12 wide capture: FP16 and RGB10 raw rows and SDR previews verified");
    return 0;
}

static int verify_native_color_sampling() {
    for (bool floating : {true, false}) {
        const auto format = floating ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM;
        // Either both HDR values clip identically or both RGB10 values round
        // to 127 in an SDR preview: the sample must still distinguish them.
        const float first = floating ? 2.0f : 510.0f / 1023;
        const float second = floating ? 3.0f : 511.0f / 1023;
        const size_t stride = floating ? 8 : 4;
        ipa::D3D12Surface surface(nullptr, 37, 19, nullptr, format);
        std::vector<uint8_t> pixels;
        double observed = -2;
        const auto expect = [&](const char* name, float r, float alpha, bool full, double expected) {
            surface.clear({r, .25f, 0, alpha});
            surface.present(full ? &pixels : nullptr, &observed);
            if (observed != expected) {
                std::fprintf(stderr, "%s format %u: expected changed=%g, observed %g\n",
                             name, unsigned(format), expected, observed);
                return false;
            }
            return true;
        };
        if (!expect("first sampled frame", first, 1, true, -1) || pixels.size() != 37*19*stride ||
            !expect("same native RGB, sample only", first, 1, false, 0) ||
            !expect("alpha only", first, 0, false, 0) ||
            !expect("RGB change hidden by SDR quantization", second, 0, true, 1) ||
            !expect("sampling matches full-frame offset", second, 0, false, 0))
            return 100;
        surface.set_output_size(19, 13);
        if (!expect("shrunk sample resets baseline", second, 0, false, -1) ||
            !expect("shrunk native change", first, 0, true, 1) || pixels.size() != 19*13*stride)
            return 101;
        surface.set_output_size(1, 1);
        if (!expect("empty sampling ROI", first, 0, false, -1)) return 102;
    }
    std::puts("D3D12 native RGB samples: FP16 and RGB10 change, alpha and ROI verified");
    return 0;
}

static int verify_compact_sampling() {
    constexpr UINT w = 1170, h = 2532, nw = 1177, nh = 2539, sw = 615, sh = 901;
    const std::vector<uint8_t> rgba8{0,255,0,255}, rgb10{0,252,15,192}, fp16{0,0,0,60,0,0,0,60};
    for (const auto format : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM,
                              DXGI_FORMAT_R16G16B16A16_FLOAT}) {
        std::fprintf(stderr, "compact fixture format=%u\n", unsigned(format));
        ipa::D3D12Surface surface(nullptr, w, h, nullptr, format);
        std::vector<uint8_t> pixels;
        double changed = -2;
        const std::array<float, 4> green{0,1,0,1}, blue{0,0,1,1};
        const auto expect = [&](const char* name, const auto& color, double wanted,
                                std::vector<uint8_t>* output = nullptr) {
            surface.clear(color);
            surface.present(output, &changed);
            if (changed == wanted) return true;
            std::fprintf(stderr, "compact format %u, %s: expected change %g, got %g\n",
                         unsigned(format), name, wanted, changed);
            return false;
        };
        const auto match = [&](UINT width, UINT height) {
            const auto& pixel = format == DXGI_FORMAT_R8G8B8A8_UNORM ? rgba8 :
                                format == DXGI_FORMAT_R10G10B10A2_UNORM ? rgb10 : fp16;
            if (pixels.size() != size_t(width) * height * pixel.size()) return false;
            for (size_t i = 0; i < pixels.size(); ++i)
                if (pixels[i] != pixel[i % pixel.size()]) return false;
            return true;
        };
        if (!expect("sample first", green, -1) || !expect("same compact sample", green, 0) ||
            !expect("different compact sample", blue, 1)) return 111;
        surface.set_output_size(sw, sh);
        if (!expect("compact reuse after shrink", green, -1)) return 112;
        const auto desc = surface.read_presented(pixels);
        if (desc.Width != sw || desc.Height != sh || desc.Format != format || !match(sw, sh)) return 113;
        if (!expect("full buffer sample keeps history", green, 0)) return 114;
        surface.set_output_size(nw, nh);
        if (!expect("compact reallocation after growth", green, -1) ||
            !expect("capture on compact upgrade", green, 0, &pixels) || !match(nw, nh)) return 115;
    }
    std::puts("D3D12 compact sampling: RGBA8, RGB10, FP16 pixels and promotion verified");
    return 0;
}

static int verify_bounded_capacity_reuse() {
    constexpr UINT w = 1170, h = 2532, nw = 1196, nh = 2447;
    constexpr UINT tw = 420, th = 940;
    const std::array<uint8_t, 4> green{0,255,0,255}, blue{0,0,255,255};
    const auto expect = [](ipa::D3D12Surface& surface, UINT width, UINT height,
                           const std::array<uint8_t, 4>& expected) {
        std::vector<uint8_t> pixels;
        const auto desc = surface.read_presented(pixels);
        if (desc.Width != width || desc.Height != height || pixels.size() != size_t(width) * height * 4) {
            std::fprintf(stderr, "capacity check expected %ux%u, saw %llux%u and %zu bytes\n",
                         width, height, static_cast<unsigned long long>(desc.Width), desc.Height, pixels.size());
            return false;
        }
        for (size_t i = 0; i < pixels.size(); ++i)
            if (pixels[i] != expected[i % 4]) return false;
        return true;
    };
    const auto empty = [](ipa::D3D12Surface& surface) {
        std::vector<uint8_t> pixels;
        const auto desc = surface.read_presented(pixels);
        return !desc.Width && !desc.Height && pixels.empty();
    };
    ipa::D3D12Surface surface(nullptr, w, h);
    surface.clear({0,1,0,1});
    surface.present();
    surface.set_output_size(nw, nh);
    if (!empty(surface)) return 116; // initial width growth must replace the chain's buffers
    surface.clear({0,0,1,1});
    surface.present_without_drain();
    surface.set_output_size(w, h);
    if (!expect(surface, nw, nh, blue)) return 117;
    surface.clear({0,1,0,1});
    surface.present_without_drain();
    surface.set_output_size(nw, nh);
    if (!expect(surface, w, h, green)) return 118;
    ipa::D3D12Surface tight(nullptr, tw, th);
    tight.clear({0,1,0,1});
    tight.present();
    tight.set_output_size(th, tw);
    if (!empty(tight)) return 119;
    tight.clear({0,0,1,1});
    tight.present();
    tight.set_output_size(tw, th);
    if (!empty(tight)) return 120; // a square with >25% surplus is not retained
    std::puts("D3D12 capacity reuse: nearby extents retained; oversized combination rejected");
    return 0;
}

static int benchmark_bounded_capacity_reuse() {
    using Clock = std::chrono::steady_clock;
    constexpr UINT w = 1170, h = 2532, nw = 1196, nh = 2447;
    constexpr unsigned rounds = 18;
    std::puts("trial,resize,requested_width,requested_height,resize_us");
    for (unsigned trial = 0; trial < 4; ++trial) {
        ipa::D3D12Surface surface(nullptr, w, h);
        surface.clear({0,1,0,1});
        surface.present();
        for (unsigned i = 0; i < rounds; ++i) {
            const UINT width = i % 2 ? w : nw, height = i % 2 ? h : nh;
            const auto start = Clock::now();
            surface.set_output_size(width, height);
            const auto us = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
            surface.clear({0,1,0,1});
            surface.present();
            std::printf("%u,%u,%u,%u,%.3f\n", trial, i, width, height, us);
        }
        std::vector<uint8_t> pixels;
        const auto desc = surface.read_presented(pixels);
        if (desc.Width != w || desc.Height != h || pixels.size() != size_t(w) * h * 4)
            return 121;
        const std::array<uint8_t, 4> color{0,255,0,255};
        for (size_t i = 0; i < pixels.size(); ++i)
            if (pixels[i] != color[i % 4]) return 122;
    }
    return 0;
}

static int verify_offscreen_overlay() {
    constexpr UINT w = 16, h = 16, span = 8;
    ipa::D3D12Surface surface(nullptr, w, h);
    ipa::WindowOverlay overlay;
    overlay.revision = 1;
    overlay.layers.resize(1);
    auto& layer = overlay.layers.front();
    layer.width = layer.height = span;
    layer.span_x = layer.span_y = 0.5f;
    layer.bitmap_revision = 1;
    layer.rgba.resize(span * span * 4, 0);
    auto fill = [&](unsigned channel) {
        for (size_t i = 0; i < layer.rgba.size(); i += 4) {
            for (unsigned c = 0; c < 3; ++c) layer.rgba[i+c] = c == channel ? 255 : 0;
            layer.rgba[i+3] = 255;
        }
    };
    fill(0);
    std::vector<uint8_t> pixels;
    const auto attempt = [&](const char* name, int left, int top, unsigned channel) {
        layer.x = float(left) / w;
        layer.y = float(top) / h;
        surface.clear({0,0,1,1});
        blend(surface, overlay);
        surface.present(&pixels);
        if (pixels.size() != size_t(w)*h*4) return false;
        for (int y = 0; y < int(h); ++y)
            for (int x = 0; x < int(w); ++x) {
                const bool covered = left <= x && x < left + int(span) && top <= y && y < top + int(span);
                const size_t i = (size_t(y)*w+x)*4;
                for (unsigned c = 0; c < 4; ++c)
                    if (pixels[i+c] != (c == 3 || c == (covered ? channel : 2) ? 255 : 0)) {
                        std::fprintf(stderr, "%s: stale or clipped pixel at %d,%d\n", name, x, y);
                        return false;
                    }
            }
        return true;
    };
    if (!attempt("outside left, no visible pixel", -8, 4, 0) ||
        !attempt("outside top, no visible pixel", 4, -8, 0) ||
        !attempt("outside right, no visible pixel", 16, 4, 0) ||
        !attempt("outside bottom, no visible pixel", 4, 16, 0) ||
        !attempt("same revision enters left", -4, 4, 0) ||
        !attempt("one pixel retained at right", 15, 4, 0))
        return 130;
    ++layer.bitmap_revision;
    fill(1);
    if (!attempt("new bitmap while outside", 16, 4, 1) ||
        !attempt("changed revision enters without another update", 12, 4, 1))
        return 131;
    std::puts("D3D12 offscreen overlay: four edges, partial pixels and hidden revisions verified");
    return 0;
}

static int benchmark_offscreen_overlay(bool outside) {
    using Clock = std::chrono::steady_clock;
    constexpr UINT w = 1170, h = 2532, tw = 256, th = 256;
    constexpr unsigned layers = 12, frames = 28;
    ipa::D3D12Surface surface(nullptr, w, h);
    ipa::WindowOverlay mix;
    mix.revision = 1;
    mix.layers.resize(layers);
    for (unsigned k = 0; k < layers; ++k) {
        auto& layer = mix.layers[k];
        layer.x = outside ? -0.5f : float(k % 4) / 4;
        layer.y = float(k / 4) / 3;
        layer.span_x = layer.span_y = .18f;
        layer.width = tw;
        layer.height = th;
        layer.rgba.resize(size_t(tw) * th * 4);
        for (size_t i = 0; i < layer.rgba.size(); i += 4)
            layer.rgba[i] = layer.rgba[i+3] = 255;
    }
    const auto render = [&](unsigned revision) {
        for (auto& layer : mix.layers) layer.bitmap_revision = revision;
        surface.clear({0,0,1,1});
        const auto start = Clock::now();
        blend(surface, mix);
        const auto body = Clock::now();
        surface.present();
        const auto end = Clock::now();
        return std::array{std::chrono::duration<double, std::micro>(body-start).count(),
                          std::chrono::duration<double, std::micro>(end-start).count()};
    };
    render(1);
    std::puts("frame,blend_cpu_us,blend_and_present_us");
    for (unsigned i = 0; i < frames; ++i) {
        const auto us = render(i + 2);
        std::printf("%u,%.3f,%.3f\n", i, us[0], us[1]);
    }
    std::vector<uint8_t> pixels;
    const auto desc = surface.read_presented(pixels);
    if (desc.Width != w || desc.Height != h || pixels.size() != size_t(w)*h*4) return 132;
    const std::array<uint8_t,4> blue{0,0,255,255}, red{255,0,0,255};
    const auto& first = outside ? blue : red;
    if (!std::equal(first.begin(), first.end(), pixels.begin()) ||
        !std::equal(blue.begin(), blue.end(), pixels.end()-4)) return 133;
    return 0;
}

static int verify_ordinary_overlay_views() {
    constexpr UINT w = 16, h = 16;
    ipa::MetalGraphics metal;
    const auto queue = metal.new_queue();
    const auto gpu_green = metal.create_texture({2,70,w,h,1,1,1,1,5});
    const auto gpu_red = metal.create_texture({2,70,w,h,1,1,1,1,5});
    const IPAMetalClear paints[]{{gpu_green,{0,1,0,1}},{gpu_red,{1,0,0,1}}};
    metal.commit(queue, paints);
    std::mutex mutex;
    std::unique_lock lock(mutex);
    ipa::WindowOverlay first_gpu, second_gpu;
    metal.snapshot_overlay(gpu_green, first_gpu, lock);
    metal.snapshot_overlay(gpu_red, second_gpu, lock);
    ipa::D3D12Surface surface(nullptr, w, h, metal.device());
    ipa::WindowOverlay mix;
    mix.revision = 1;
    mix.layers.resize(1);
    const std::array<uint8_t,4> red{255,0,0,255}, green{0,255,0,255}, blue{0,0,255,255}, white{255,255,255,255};
    const auto fill = [&](UINT dim, const auto& color) {
        auto& p = mix.layers[0];
        p.width = p.height = dim;
        ++p.bitmap_revision;
        p.rgba.resize(size_t(dim)*dim*4);
        for (size_t i = 0; i < p.rgba.size(); i += 4)
            std::copy(color.begin(), color.end(), p.rgba.begin() + i);
    };
    const auto check = [&](const char* name, const auto& color) {
        surface.clear({0,0,1,1});
        blend(surface, mix);
        std::vector<uint8_t> observed;
        surface.present(&observed);
        if (observed.size() != size_t(w)*h*4) return false;
        for (size_t i = 0; i < observed.size(); i += 4)
            if (!std::equal(color.begin(),color.end(),observed.begin()+i)) {
                std::fprintf(stderr, "ordinary view %s: wrong pixel\n", name);
                return false;
            }
        return true;
    };
    fill(w, red);
    if (!check("first bitmap", red) || !check("same bitmap", red)) return 134;
    fill(w, green);
    if (!check("updated pixels on the same bitmap texture", green)) return 135;
    fill(w/2, red);
    if (!check("new bitmap allocation", red)) return 136;
    mix.layers[0].rgba.clear();
    mix.layers[0].texture = first_gpu.texture;
    if (!check("first GPU texture", green) || !check("same GPU texture", green)) return 137;
    mix.layers[0].texture = second_gpu.texture;
    if (!check("new GPU texture", red)) return 138;
    fill(w/2, white);
    mix.layers[0].masked = true;
    if (!check("mask overwrites ordinary descriptor slots", red)) return 139;
    mix.layers[0].masked = false;
    mix.layers[0].texture.Reset();
    if (!check("ordinary bitmap returns after mask", white)) return 140;
    mix.layers.resize(2); // requires a new descriptor heap
    mix.layers[1].x = 2;
    if (!check("bitmap on a new heap", white)) return 141;
    mix.layers[0].rgba.clear();
    mix.layers[0].texture = second_gpu.texture;
    if (!check("GPU texture on a new heap", red)) return 142;
    mix.layers[0].x = 2;
    if (!check("hidden GPU texture", blue)) return 143;
    mix.layers[0].x = 0;
    if (!check("GPU returns after being hidden", red)) return 144;
    std::puts("D3D12 ordinary views: stable, changed, masked, hidden and new heap pixels verified");
    return 0;
}

static int benchmark_stable_ordinary_views(bool dynamic = false) {
    using Clock = std::chrono::steady_clock;
    constexpr UINT w = 640, h = 360, tw = 16, th = 16;
    constexpr unsigned frames = 56, layers = 96;
    ipa::D3D12Surface surface(nullptr, w, h);
    ipa::WindowOverlay mix;
    mix.revision = 1;
    mix.layers.resize(layers);
    for (unsigned k = 0; k < layers; ++k) {
        auto& plane = mix.layers[k];
        plane.x = float(k % 12) / 12;
        plane.y = float(k / 12) / 8;
        plane.span_x = .07f;
        plane.span_y = .10f;
        plane.width = tw;
        plane.height = th;
        plane.rgba.resize(size_t(tw)*th*4);
        plane.bitmap_revision = 1;
        for (size_t i = 0; i < plane.rgba.size(); i += 4)
            plane.rgba[i] = plane.rgba[i+3] = 255;
    }
    const auto frame = [&] {
        if (dynamic) for (auto& plane : mix.layers) ++plane.bitmap_revision;
        surface.clear({0,0,1,1});
        const auto start = Clock::now();
        blend(surface, mix);
        const auto end = Clock::now();
        surface.present();
        return std::array{std::chrono::duration<double, std::micro>(end-start).count(),
                          std::chrono::duration<double, std::micro>(Clock::now()-start).count()};
    };
    for (unsigned i = 0; i < 5; ++i) frame();
    std::puts("frame,blend_cpu_us,blend_and_present_us");
    for (unsigned i = 0; i < frames; ++i) {
        const auto time = frame();
        std::printf("%u,%.3f,%.3f\n", i, time[0], time[1]);
    }
    std::vector<uint8_t> pixels;
    const auto desc = surface.read_presented(pixels);
    if (desc.Width != w || desc.Height != h || pixels.size() != size_t(w)*h*4) return 145;
    const std::array<uint8_t,4> red{255,0,0,255}, blue{0,0,255,255};
    if (!std::equal(red.begin(), red.end(), pixels.begin()) ||
        !std::equal(blue.begin(), blue.end(), pixels.end()-4)) return 146;
    return 0;
}

static int verify_overlay_upload_mapping() {
    constexpr UINT w = 103, h = 71;
    auto device = ipa::D3D12Surface::create_device();
    ipa::D3D12Surface reused(nullptr, w, h, device.Get());
    ipa::WindowOverlay layer;
    struct Phase { UINT w, h; int x, y; bool dense; };
    constexpr Phase cases[]{
        {63,17,0,0,false}, {63,17,62,16,false}, {63,17,-1,-1,false}, {63,17,20,5,false},
        {65,17,64,0,false}, {65,17,0,16,false}, {65,19,32,9,true}, {63,17,32,8,false}
    };
    for (unsigned i = 0; i < std::size(cases); ++i) {
        const auto& phase = cases[i];
        layer.revision = layer.bitmap_revision = i + 1;
        layer.width = phase.w;
        layer.height = phase.h;
        layer.rgba.assign(size_t(phase.w)*phase.h*4,0);
        if (phase.dense) {
            for (size_t at=0; at<layer.rgba.size(); at+=4)
                layer.rgba[at+1] = layer.rgba[at+3] = 255;
        } else if (phase.x >= 0) {
            const size_t at = (size_t(phase.y)*phase.w + phase.x)*4;
            layer.rgba[at] = layer.rgba[at+3] = 255;
        }
        const auto render = [&](ipa::D3D12Surface& surface) {
            std::vector<uint8_t> pixels;
            surface.clear({0,0,1,1});
            blend(surface, layer);
            surface.present(&pixels);
            return pixels;
        };
        std::fprintf(stderr, "overlay upload fixture reused phase=%u\n", i);
        const auto actual = render(reused);
        ipa::D3D12Surface fresh(nullptr, w, h, device.Get());
        std::fprintf(stderr, "overlay upload fixture fresh phase=%u\n", i);
        const auto expected = render(fresh);
        if (actual != expected || actual.size() != size_t(w)*h*4) {
            std::fprintf(stderr, "overlay upload fixture mismatch after phase %u\n", i);
            return 150;
        }
        constexpr std::array<uint8_t,4> blue{0,0,255,255};
        bool colored = false;
        for (size_t at=0; at<actual.size(); at+=4)
            if (!std::equal(blue.begin(),blue.end(),actual.begin()+at)) { colored=true; break; }
        if (colored != (phase.x >= 0 || phase.dense)) return 151;
    }
    std::puts("D3D12 overlay upload mapping: dirty regions, pitches and lifetime verified");
    return 0;
}

static bool snapshot_color(ipa::D3D12Surface& surface, const ipa::WindowOverlay& plane,
                           const std::array<uint8_t,4>& expected) {
    surface.clear({0,0,0,1});
    blend(surface, plane);
    std::vector<uint8_t> pixels;
    surface.present(&pixels);
    if (pixels.size() != 32u*24u*4u) return false;
    for (size_t at=0; at<pixels.size(); at+=4)
        if (!std::equal(expected.begin(),expected.end(),pixels.begin()+at)) return false;
    return true;
}

static int verify_snapshot_source_runs() {
    constexpr UINT w=32,h=24;
    ipa::MetalGraphics metal;
    const auto queue=metal.new_queue();
    const auto a=metal.create_texture({2,70,w,h,1,1,1,1,5}), b=metal.create_texture({2,70,w,h,1,1,1,1,5});
    ipa::D3D12Surface surface(nullptr,w,h,metal.device());
    std::mutex mutex;
    std::unique_lock lock(mutex);
    constexpr std::array<uint8_t,4> red{255,0,0,255}, green{0,255,0,255}, blue{0,0,255,255}, white{255,255,255,255};
    const IPAMetalClear first[]{{a,{0,1,0,1}},{b,{1,0,0,1}}};
    const IPAMetalClear second[]{{a,{0,0,1,1}},{b,{1,1,1,1}}};
    const std::array source_ids{a,a,b,b,b,a,b};
    const std::array reversed_ids{b,b,b,a,a,b,a};
    std::array<ipa::WindowOverlay,7> targets;
    std::array<ipa::MetalGraphics::OverlaySnapshot,7> batch;
    const auto collect = [&](const auto& sources) {
        for (size_t i=0; i<batch.size(); ++i) batch[i]={sources[i],&targets[i]};
        metal.snapshot_overlays(batch,lock);
    };
    metal.commit(queue,first);
    collect(source_ids);
    // The copy should stay frozen when the source is painted again.
    metal.commit(queue,second);
    for (size_t i=0; i<targets.size(); ++i)
        if (!snapshot_color(surface,targets[i],source_ids[i]==a ? green : red)) return 152;
    collect(reversed_ids);
    for (size_t i=0; i<targets.size(); ++i)
        if (!snapshot_color(surface,targets[i],reversed_ids[i]==a ? blue : white)) return 153;
    const ipa::MetalGraphics::OverlaySnapshot ordered[]{{a,&targets[0]},{b,&targets[0]}};
    metal.snapshot_overlays(ordered,lock);
    if (!snapshot_color(surface,targets[0],white)) return 154;
    std::puts("D3D12 snapshot source runs: ordered independent frozen pixels verified");
    return 0;
}

static int benchmark_snapshot_source_runs(bool repeated) {
    constexpr UINT w=32,h=24,count=48,rounds=28;
    using Clock=std::chrono::steady_clock;
    ipa::MetalGraphics metal;
    const auto queue=metal.new_queue();
    std::array<uint64_t,count> sources{};
    std::array<IPAMetalClear,count> paints{};
    std::array<ipa::WindowOverlay,count> targets;
    std::array<ipa::MetalGraphics::OverlaySnapshot,count> batch;
    for (unsigned i=0; i<count; ++i) {
        sources[i]=metal.create_texture({2,70,w,h,1,1,1,1,5});
        paints[i]={sources[i],{0,1,0,1}};
        batch[i]={sources[repeated ? 0 : i],&targets[i]};
    }
    metal.commit(queue,paints);
    std::mutex mutex;
    std::unique_lock lock(mutex);
    for (unsigned i=0; i<3; ++i) metal.snapshot_overlays(batch,lock);
    std::puts("round,snapshot_us");
    for (unsigned i=0; i<rounds; ++i) {
        const auto start=Clock::now();
        metal.snapshot_overlays(batch,lock);
        const auto us=std::chrono::duration<double,std::micro>(Clock::now()-start).count();
        std::printf("%u,%.3f\n",i,us);
    }
    ipa::D3D12Surface surface(nullptr,w,h,metal.device());
    constexpr std::array<uint8_t,4> green{0,255,0,255};
    if (!snapshot_color(surface,targets.front(),green) ||
        !snapshot_color(surface,targets.back(),green)) return 155;
    return 0;
}

static int verify_srgb_snapshot_encoding() {
    constexpr UINT w=32,h=24;
    constexpr uint64_t address=0x40000;
    constexpr std::array<uint8_t,4> display{211,117,43,255};
    constexpr std::array<uint8_t,4> swapped{43,117,211,255};
    ipa::GuestMemory memory;
    if (!memory.map(address,ipa::GuestMemory::kPage,ipa::kProtRead | ipa::kProtWrite,"sRGB snapshot fixture"))
        return 156;
    ipa::MetalGraphics metal;
    ipa::D3D12Surface surface(nullptr,w,h,metal.device());
    std::mutex mutex;
    std::unique_lock lock(mutex);
    ipa::WindowOverlay plane;
    for (uint32_t format : {70u,71u,80u,81u}) {
        const bool bgra=format>=80;
        const auto& encoded=bgra ? swapped : display;
        std::vector<uint8_t> guest_pixels(size_t(w)*h*4);
        for (size_t at=0; at<guest_pixels.size(); at+=4)
            std::copy(encoded.begin(),encoded.end(),guest_pixels.begin()+at);
        if (!memory.write(address,guest_pixels.data(),guest_pixels.size())) return 157;
        const auto source=metal.create_texture({2,format,w,h,1,1,1,1,1});
        metal.transfer(source,{0,0,0,w,h,1,0,0,address,w*4,0},memory,true);
        metal.accept_overlay(source,lock);
        try { metal.snapshot_overlay(source,plane,lock); }
        catch (const std::invalid_argument& err) {
            std::fprintf(stderr,"snapshot format %u refused: %s\n",format,err.what());
            return 158;
        }
        const auto typed=bgra ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
        if (!plane.texture || plane.texture->GetDesc().Format!=typed || !snapshot_color(surface,plane,display)) {
            std::fprintf(stderr,"snapshot format %u changed encoded colors\n",format);
            return 159;
        }
        plane.masked=true;
        plane.width=w; plane.height=h;
        ++plane.bitmap_revision;
        plane.rgba.assign(size_t(w)*h*4,255);
        if (!snapshot_color(surface,plane,display)) return 160;
        plane.masked=false;
        plane.rgba.clear();
        metal.release(source);
    }
    std::puts("D3D12 snapshot encoding: RGBA and BGRA linear-code and sRGB-code byte views verified");
    return 0;
}

struct HiddenDxgiProbeWindow {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    HWND handle = nullptr;
    static constexpr wchar_t class_name[] = L"IPAHostHiddenDxgiProbe";
    HiddenDxgiProbeWindow() {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = instance;
        wc.lpszClassName = class_name;
        if (!RegisterClassW(&wc)) throw std::runtime_error("register private hidden DXGI window");
        handle = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,class_name,L"Private DXGI probe",
                                 WS_POPUP,0,0,96,64,nullptr,nullptr,instance,nullptr);
        if (!handle || IsWindowVisible(handle)) {
            if (handle) DestroyWindow(handle);
            UnregisterClassW(class_name,instance);
            throw std::runtime_error("create private hidden DXGI window");
        }
    }
    ~HiddenDxgiProbeWindow() {
        DestroyWindow(handle);
        UnregisterClassW(class_name,instance);
    }
    void pump() const {
        MSG m{};
        while (PeekMessageW(&m,handle,0,0,PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
};

// This uses the actual D3D12Surface software presentation path rather than
// the independent raw swap-chain readiness fixture. No visible window is
// needed to exercise its accepted frames, logical size and readback.
static int verify_hidden_hwnd_software_resize() {
    constexpr UINT w=37,h=19,sw=17,sh=11,gw=43,gh=21;
    constexpr size_t stride=gw*4+20;
    const auto a=software_pattern(w,h,stride,15);
    const auto b=software_pattern(w,h,stride,64);
    const auto c=software_pattern(sw,sh,stride,111);
    const auto d=software_pattern(gw,gh,stride,192);
    const auto e=software_pattern(gw,gh,stride,241);
    HiddenDxgiProbeWindow window;
    {
        ipa::D3D12Surface surface(window.handle,w,h);
        std::vector<uint8_t> pixels;
        const auto empty=[&](const char* name) {
            pixels.assign(13,0xcc);
            const auto desc=surface.read_presented(pixels);
            if (desc.Width || desc.Height || !pixels.empty()) {
                std::fprintf(stderr,"%s: unexpected retained pixels on the owned HWND\n",name);
                return false;
            }
            std::printf("[hidden-surface] %s empty=1\n",name);
            return true;
        };
        const auto snapshot=[&](const char* name,const auto& input,UINT width,UINT height) {
            const auto desc=surface.read_presented(pixels);
            if (desc.Width!=width || desc.Height!=height || desc.Format!=DXGI_FORMAT_R8G8B8A8_UNORM ||
                !software_matches(name,pixels,input,width,height,stride)) return false;
            std::printf("[hidden-surface] %s width=%u height=%u\n",name,width,height);
            return true;
        };
        if (!empty("before-first")) return 207;
        surface.upload_rgba(a,stride);
        surface.present(&pixels);
        if (!software_matches("hidden HWND immediate capture",pixels,a,w,h,stride) ||
            !snapshot("first",a,w,h)) return 208;
        const auto first=surface.presented_time();
        if (!(first>0)) return 209;
        const auto defer=[&](const auto& input) {
            window.pump();
            surface.upload_rgba(input,stride);
            surface.present_without_drain();
        };
        defer(b);
        if (surface.presented_time()<first) return 210;
        surface.set_output_size(sw,sh);
        if (!snapshot("after-logical-shrink-before-next",b,w,h)) return 211;
        defer(c);
        if (!snapshot("after-shrink",c,sw,sh)) return 212;
        surface.set_output_size(gw,gh);
        if (!empty("after-capacity-grow-before-next")) return 213;
        defer(d);
        if (!snapshot("after-grow",d,gw,gh)) return 214;
        defer(e); // retire the last queued Present in the destructor
        if (IsWindowVisible(window.handle)) return 215;
    }
    window.pump();
    if (IsWindowVisible(window.handle)) return 216;
    std::puts("Owned hidden HWND software resize: 5 frames, retained pixels, dimensions and retirement verified; visible=0");
    return 0;
}

static int verify_hidden_hwnd_metal_snapshots() {
    constexpr UINT width=32,height=24;
    constexpr std::array<float,4> red{1,0,0,1},green{0,1,0,1};
    constexpr std::array<uint8_t,4> red_bytes{255,0,0,255}, green_bytes{0,255,0,255};
    ipa::GuestMemory memory;
    ipa::MetalGraphics metal;
    HiddenDxgiProbeWindow window;
    std::mutex mutex;
    std::unique_lock lock(mutex);
    const auto source=metal.create_texture({2,70,width,height,1,1,1,1,5});
    const auto first_queue=metal.new_queue(),second_queue=metal.new_queue();
    const auto snapshot=[&](uint64_t queue,const auto& color,ipa::WindowOverlay& captured) {
        IPAMetalCommand cmd{};
        cmd.kind=IPAMetalClearColor;
        cmd.clear.texture=source;
        std::copy(color.begin(),color.end(),cmd.clear.color);
        const auto ticket=metal.schedule(queue,{&cmd,1},memory)&~IPAMetalTicketWritesShared;
        const auto accepted=metal.accept_overlay(source,lock);
        if (!(accepted>0) || !lock.owns_lock())
            throw std::runtime_error("owned Metal snapshot acceptance");
        metal.snapshot_overlay(source,captured,lock);
        metal.complete(ticket,memory,&lock);
        if (!captured.texture || !lock.owns_lock())
            throw std::runtime_error("owned Metal snapshot missing texture");
    };
    ipa::WindowOverlay captured_red,captured_green;
    snapshot(first_queue,red,captured_red);
    snapshot(second_queue,green,captured_green);
    if (captured_red.texture.Get()==captured_green.texture.Get()) return 217;
    {
        ipa::D3D12Surface surface(window.handle,width,height,metal.device());
        double last=0;
        const auto display=[&](const char* label,const ipa::WindowOverlay& frame,const auto& expected,bool defer) {
            window.pump();
            surface.copy_texture(frame.texture.Get());
            std::vector<uint8_t> pixels,retained;
            if (defer) surface.present_without_drain();
            else surface.present(&pixels);
            const auto desc=surface.read_presented(retained);
            if (desc.Width!=width || desc.Height!=height || desc.Format!=DXGI_FORMAT_R8G8B8A8_UNORM ||
                retained.size()!=size_t(width)*height*4 || (!defer && pixels!=retained)) {
                std::fprintf(stderr,"%s: unexpected owned HWND Metal readback dimensions or size\n",label);
                return false;
            }
            for (size_t i=0;i<retained.size();i+=4)
                if (!std::equal(expected.begin(),expected.end(),retained.begin()+i)) {
                    std::fprintf(stderr,"%s: mutable source changed frozen Metal pixel at %zu,%zu\n",
                                 label,(i/4)%width,(i/4)/width);
                    return false;
                }
            if (!(surface.presented_time()>0) || surface.presented_time()<last || IsWindowVisible(window.handle))
                return false;
            last=surface.presented_time();
            std::printf("[hidden-metal] %s mode=%s visible=0\n",label,defer ? "deferred" : "capture");
            return true;
        };
        // The shared source was already overwritten by the second queue.
        if (!display("frozen-red",captured_red,red_bytes,false) ||
            !display("second-queue-green",captured_green,green_bytes,true) ||
            !display("frozen-red-again",captured_red,red_bytes,true)) return 218;
    }
    metal.release(second_queue);
    metal.release(first_queue);
    metal.release(source);
    window.pump();
    if (IsWindowVisible(window.handle)) return 219;
    std::puts("Owned hidden HWND Metal snapshots: 3 GPU frames, two queues and frozen pixels verified; visible=0");
    return 0;
}



namespace ipa {
struct MetalPresentProbeAccess {

    struct LocalProducer {
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
        Microsoft::WRL::ComPtr<ID3D12Fence> gate, marker;
    };
    static LocalProducer producer(MetalGraphics& metal,uint64_t queue) {
        // A new logical queue has no host queue until its first use.
        LocalProducer local{metal.used_queue(queue),{},{}};
        if (FAILED(metal.device_->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&local.gate))) ||
            FAILED(metal.device_->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&local.marker))))
            throw std::runtime_error("owned pending producer fences");
        return local;
    }
    struct FrameFences {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        UINT64 frame{}, base{};
    };
    // Caller holds the probe's coordinator mutex. Finish never mutates these fields.
    static FrameFences frame_fences(MetalGraphics& metal,uint64_t layer) {
        const auto& surface=metal.layers_.at(layer).surface;
        if (!surface || !surface->fence_) throw std::runtime_error("owned pending surface fence");
        return {surface->fence_,surface->frame_,surface->base_copied_};
    }
    struct Attachment {
        const D3D12Surface* surface{};
        const IDXGISwapChain3* swap{};
        UINT capacity_width{},capacity_height{};
    };

    static D3D12_RESOURCE_DESC present(MetalGraphics& metal,uint64_t layer,uint64_t texture,HWND owned,
                                       std::vector<uint8_t>* pixels,double& time,std::unique_lock<std::mutex>& lock,
                                       const WindowOverlay* overlay) {
        DWORD process=0;
        if (!owned || !GetWindowThreadProcessId(owned,&process) || process!=GetCurrentProcessId() || IsWindowVisible(owned))
            throw std::runtime_error("expected the probe's own invisible window");
        return metal.present_impl(layer,texture,nullptr,owned,pixels,time,lock,overlay,nullptr);
    }
    static Attachment attached(MetalGraphics& metal,uint64_t layer,HWND expected,UINT expect_w,UINT expect_h) {
        const auto& owner=metal.layers_.at(layer).surface;
        if (!owner || !owner->swap_) throw std::runtime_error("owned HWND coordinator missing swap chain");
        HWND bound=nullptr;
        DXGI_SWAP_CHAIN_DESC1 desc{};
        UINT w=0,h=0;
        if (FAILED(owner->swap_->GetHwnd(&bound)) || bound!=expected || IsWindowVisible(bound) ||
            FAILED(owner->swap_->GetDesc1(&desc)) || FAILED(owner->swap_->GetSourceSize(&w,&h)) ||
            w!=expect_w || h!=expect_h || desc.Width<w || desc.Height<h)
            throw std::runtime_error("owned hidden swap chain attachment or source size");
        return {owner.get(),owner->swap_.Get(),desc.Width,desc.Height};
    }
};
} // namespace ipa

static int verify_metal_present_coordinator(bool hidden=false) {
    // Declaration order makes the renderer/swap chain die before the HWND
    // on every exit path, including an exception.
    auto window=hidden ? std::make_unique<HiddenDxgiProbeWindow>() : nullptr;
    constexpr UINT w=32,h=24;
    constexpr std::array<float,4> red{1,0,0,1}, green{0,1,0,1}, blue{0,0,1,1};
    constexpr std::array<uint8_t,4> red_pixel{255,0,0,255}, green_pixel{0,255,0,255}, blue_pixel{0,0,255,255};
    ipa::GuestMemory mem;
    ipa::MetalGraphics metal;
    const auto one=metal.new_queue(), two=metal.new_queue();
    const auto layer=metal.new_layer();
    const auto source=metal.create_texture({2,70,w,h,1,1,1,1,5});
    const auto resized=hidden ? 0 : metal.create_texture({2,70,43,21,1,1,1,1,5});
    if (!source || (!hidden && !resized)) throw std::runtime_error("owned present coordinator fixture allocation");
    std::mutex mutex;
    std::unique_lock lock(mutex);

    std::vector<uint8_t> initial_pixels(4,0x5a);
    const auto empty=metal.read_presented(layer,initial_pixels);
    if (empty.Width || empty.Height || !initial_pixels.empty())
        throw std::runtime_error("owned present coordinator initial layer was not empty");
    const auto schedule=[&](uint64_t queue,uint64_t texture,const auto& color) {
        IPAMetalCommand cmd{};
        cmd.kind=IPAMetalClearColor;
        cmd.clear.texture=texture;
        std::copy(color.begin(),color.end(),cmd.clear.color);
        return metal.schedule(queue,{&cmd,1},mem)&~IPAMetalTicketWritesShared;
    };
    const auto complete=[&](uint64_t ticket) {
        // The presenter waits GPU dependencies but leaves the guest's ticket
        // available to the normal completion path.
        const auto times=metal.complete(ticket,mem);
        if (!std::isfinite(times.start) || !std::isfinite(times.end) || times.end<times.start)
            throw std::runtime_error("owned present coordinator completion ticket");
    };
    ipa::MetalPresentProbeAccess::Attachment first_attachment{};
    const auto present=[&](const char* label,uint64_t texture,const ipa::WindowOverlay* overlay,
                           UINT expect_w,UINT expect_h,bool deferred,const auto& color,bool picture=false) {
        std::vector<uint8_t> immediate,retained;
        double time=-1;
        if (window) window->pump();
        const auto returned=window ? ipa::MetalPresentProbeAccess::present(
            metal,layer,texture,window->handle,deferred ? nullptr : &immediate,time,lock,overlay)
            : metal.present(layer,texture,nullptr,deferred ? nullptr : &immediate,time,lock,overlay);
        if (!lock.owns_lock() || !std::isfinite(time) || time<0)
            throw std::runtime_error("owned present coordinator did not restore lock or time");
        if (window) {
            const auto a=ipa::MetalPresentProbeAccess::attached(metal,layer,window->handle,expect_w,expect_h);
            if (!first_attachment.surface) first_attachment=a;
            else if (a.surface!=first_attachment.surface || a.swap!=first_attachment.swap ||
                     a.capacity_width!=first_attachment.capacity_width || a.capacity_height!=first_attachment.capacity_height)
                throw std::runtime_error("owned hidden swap chain or capacity was unexpectedly replaced");
        }
        const auto desc=metal.read_presented(layer,retained);
        if (returned.Width!=expect_w || returned.Height!=expect_h || returned.Format!=DXGI_FORMAT_R8G8B8A8_UNORM ||
            desc.Width!=expect_w || desc.Height!=expect_h || desc.Format!=returned.Format ||
            retained.size()!=size_t(expect_w)*expect_h*4 || (!deferred && immediate!=retained)) {
            std::fprintf(stderr,"%s: unexpected coordinator output/retained sizes %llu x %u, %llu x %u (%zu bytes)\n",
                        label,static_cast<unsigned long long>(returned.Width),returned.Height,
                        static_cast<unsigned long long>(desc.Width),desc.Height,retained.size());
            throw std::runtime_error("owned present coordinator frame extent");
        }
        for (UINT y=0;y<expect_h;++y) for (UINT x=0;x<expect_w;++x) {
            const auto& want=picture && x>=16 && x<48 && y>=12 && y<36 ? blue_pixel : color;
            const auto pixel=retained.begin()+(size_t(y)*expect_w+x)*4;
            if (!std::equal(want.begin(),want.end(),pixel)) {
                std::fprintf(stderr,"%s: unexpected retained pixel at %u,%u = %u,%u,%u,%u\n",
                            label,x,y,pixel[0],pixel[1],pixel[2],pixel[3]);
                throw std::runtime_error("owned present coordinator frame pixel");
            }
        }
        std::printf("[%s] %s %ux%u mode=%s pixels=%u\n",
                    window ? "metal-hidden-coordinator" : "metal-present-path",
                    label,expect_w,expect_h,deferred ? "deferred" : "capture",expect_w*expect_h);
    };

    ipa::WindowOverlay overlay;
    overlay.display_width=64; overlay.display_height=48;
    overlay.width=overlay.height=1;
    overlay.revision=overlay.bitmap_revision=1;
    overlay.x=overlay.y=.25f; overlay.span_x=overlay.span_y=.5f;
    overlay.rgba.assign(blue_pixel.begin(),blue_pixel.end());
    const auto a=schedule(one,source,red);
    // The hidden fixture establishes its capacity on the first present, so
    // subsequent shrink and restore exercise SetSourceSize, not HWND rebind.
    present("red-first",source,window ? &overlay : nullptr,window ? 64 : w,window ? 48 : h,
            false,red_pixel,window!=nullptr);
    complete(a);
    const auto b=schedule(two,source,green);
    present("green-second-queue",source,nullptr,w,h,true,green_pixel);
    complete(b);

    present("restore-plus-overlay",0,&overlay,64,48,true,green_pixel,true);
    present("restore-without-overlay",0,nullptr,w,h,false,green_pixel);

    if (!window) {
        const auto c=schedule(one,resized,blue);
        present("drawable-resize",resized,nullptr,43,21,false,blue_pixel);
        complete(c);
    }
    metal.detach_surface(layer);
    if (window) window->pump();
    initial_pixels.assign(4,0x5a);
    const auto detached=metal.read_presented(layer,initial_pixels);
    if (detached.Width || detached.Height || !initial_pixels.empty())
        throw std::runtime_error("owned present coordinator detached layer retained data");
    metal.release(layer);
    if (resized) metal.release(resized);
    metal.release(source);
    metal.release(two);
    metal.release(one);
    if (window)
        std::puts("Owned hidden Metal coordinator: 4 frames, stable attached swap chain, restore and capture verified; visible=0");
    else std::puts("Metal present coordinator: 5 offscreen frames, pending tickets, retained capture and restore verified");
    return 0;
}


static int verify_metal_present_pending(bool forced_timeout=false) {
    using Access=ipa::MetalPresentProbeAccess;
    using Clock=std::chrono::steady_clock;
    using namespace std::chrono_literals;
    constexpr UINT w=32,h=24;
    constexpr std::array<float,4> red{1,0,0,1},green{0,1,0,1};
    constexpr std::array<uint8_t,4> red_pixel{255,0,0,255},green_pixel{0,255,0,255};
    ipa::GuestMemory mem;
    ipa::MetalGraphics metal;
    const auto warm_queue=metal.new_queue(), own_queue=metal.new_queue();
    const auto layer=metal.new_layer();
    const auto source=metal.create_texture({2,70,w,h,1,1,1,1,5});
    if (!source) throw std::runtime_error("owned pending texture allocation");
    std::mutex mutex;
    std::unique_lock main_lock(mutex);
    const auto schedule=[&](uint64_t queue,const auto& color) {
        IPAMetalCommand cmd{};
        cmd.kind=IPAMetalClearColor;
        cmd.clear.texture=source;
        std::copy(color.begin(),color.end(),cmd.clear.color);
        return metal.schedule(queue,{&cmd,1},mem)&~IPAMetalTicketWritesShared;
    };
    const auto complete=[&](uint64_t ticket) {
        const auto times=metal.complete(ticket,mem);
        if (!std::isfinite(times.start) || !std::isfinite(times.end) || times.end<times.start)
            throw std::runtime_error("owned pending completion ticket");
    };
    const auto verify=[&](const auto& desc,const auto& pixels,double time,const auto& color) {
        if (!main_lock.owns_lock()) throw std::runtime_error("owned pending coordinator lost mutex");
        std::vector<uint8_t> retained;
        const auto read=metal.read_presented(layer,retained);
        if (!std::isfinite(time) || time<0 ||
            desc.Width!=w || desc.Height!=h || desc.Format!=DXGI_FORMAT_R8G8B8A8_UNORM ||
            read.Width!=w || read.Height!=h || read.Format!=desc.Format ||
            pixels.size()!=size_t(w)*h*4 || pixels!=retained)
            throw std::runtime_error("owned pending frame/readback extent");
        for (size_t i=0;i<pixels.size();i+=4)
            if (!std::equal(color.begin(),color.end(),pixels.begin()+i))
                throw std::runtime_error("owned pending frame pixel");
    };
    const auto first=schedule(warm_queue,red);
    std::vector<uint8_t> pixels;
    double time=-1;
    auto desc=metal.present(layer,source,nullptr,&pixels,time,main_lock);
    verify(desc,pixels,time,red_pixel);
    complete(first);
    const auto prior=Access::frame_fences(metal,layer);
    if (prior.fence->GetCompletedValue()!=prior.frame)
        throw std::runtime_error("owned warm surface frame not drained");
    std::puts("[metal-present-pending] warm red pixels=768");

    const auto owned=Access::producer(metal,own_queue);
    std::atomic<bool> in_present{false};
    const char* witness="deadline";
    bool observed=false;
    HRESULT release_result=E_FAIL;
    const auto deadline=Clock::now()+(forced_timeout ? 250ms : 750ms);
    // Construct before queuing Wait. Its cleanup always opens the gate, including
    // exceptions before/during present. It never blocks on the coordinator mutex.
    std::jthread watchdog([&](std::stop_token stop) noexcept {
        try {
            std::unique_lock observer(mutex,std::defer_lock);
            while (!stop.stop_requested() && Clock::now()<deadline) {
                if (!forced_timeout && observer.try_lock()) {
                    const auto now=Access::frame_fences(metal,layer);
                    if (in_present.load() && now.fence.Get()==prior.fence.Get() &&
                        now.base==prior.frame+1 && now.frame==now.base+1 &&
                        now.fence->GetCompletedValue()==prior.frame &&
                        owned.gate->GetCompletedValue()==0 && owned.marker->GetCompletedValue()==0 &&
                        Clock::now()<deadline) {
                        observed=true;
                        witness="submitted-with-producer-pending";
                    } else witness="coordinator-boundary-not-observed";
                    break;
                }
                std::this_thread::sleep_for(1ms);
            }
            if (stop.stop_requested() && !observed) witness="stopped";
        } catch (...) { witness="observer-error"; }
        // No mutex acquisition on any cleanup path. Do this before scope exit
        // even if the main thread is unwinding while still holding its lock.
        release_result=owned.gate->Signal(1);
    });

    if (FAILED(owned.queue->Wait(owned.gate.Get(),1)))
        throw std::runtime_error("owned pending queue wait");
    const auto ticket=schedule(own_queue,green);
    if (FAILED(owned.queue->Signal(owned.marker.Get(),1)) ||
        owned.gate->GetCompletedValue()!=0 || owned.marker->GetCompletedValue()!=0)
        throw std::runtime_error("owned pending producer not held at entry");
    time=-1;
    in_present.store(true);
    try { desc=metal.present(layer,source,nullptr,&pixels,time,main_lock); }
    catch (...) { in_present.store(false); throw; }
    in_present.store(false);
    watchdog.request_stop();
    watchdog.join();
    if (FAILED(release_result) || owned.gate->GetCompletedValue()!=1)
        throw std::runtime_error("owned pending watchdog could not open gate");
    verify(desc,pixels,time,green_pixel);
    const auto proof_deadline=Clock::now()+500ms;
    while (owned.marker->GetCompletedValue()==0 && Clock::now()<proof_deadline)
        std::this_thread::sleep_for(1ms);
    if (owned.marker->GetCompletedValue()!=1)
        throw std::runtime_error("owned pending producer did not drain");
    complete(ticket);
    metal.detach_surface(layer);
    metal.release(layer);
    metal.release(source);
    metal.release(own_queue);
    metal.release(warm_queue);

    if (!observed) {
        std::fprintf(stderr,"[metal-present-pending] watchdog=%s opened gate; owned queues drained\n",witness);
        return 189;
    }
    std::puts("[metal-present-pending] gate=0 marker=0 new_surface_copy_and_frame=pending");
    std::puts("[metal-present-pending] green immediate=768 retained=768 marker=1 original_ticket=retired");
    std::puts("Metal pending coordinator: ordered drawable capture verified; offscreen");
    return 0;
}

static int verify_dxgi_ready(bool backlog = false, UINT max_latency = 1, bool hwnd_path = false) {
    using Microsoft::WRL::ComPtr;
    using Clock = std::chrono::steady_clock;
    const auto checked = [](HRESULT hr, const char* where) {
        if (FAILED(hr)) {
            std::fprintf(stderr, "%s: 0x%08lx\n", where, static_cast<unsigned long>(hr));
            throw std::runtime_error(where);
        }
    };
    auto device = ipa::D3D12Surface::create_device();
    ComPtr<IDXGIFactory2> factory;
    checked(CreateDXGIFactory2(0,IID_PPV_ARGS(&factory)), "create DXGI readiness factory");
    auto window = hwnd_path ? std::make_unique<HiddenDxgiProbeWindow>() : nullptr;
    if (window) checked(factory->MakeWindowAssociation(window->handle,DXGI_MWA_NO_ALT_ENTER), "own hidden window association");
    for (bool flagged : {false,true}) {
        const char* mode = flagged ? "waitable" : "ordinary";
        const UINT flags = flagged ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0;
        ComPtr<ID3D12CommandQueue> queue;
        D3D12_COMMAND_QUEUE_DESC q{};
        q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        checked(device->CreateCommandQueue(&q,IID_PPV_ARGS(&queue)), "readiness command queue");
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width=37; desc.Height=19; desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count=1; desc.BufferCount=2; desc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.Scaling=DXGI_SCALING_STRETCH; desc.SwapEffect=DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.AlphaMode=DXGI_ALPHA_MODE_IGNORE; desc.Flags=flags;
        ComPtr<IDXGISwapChain1> chain;
        if (window)
            checked(factory->CreateSwapChainForHwnd(queue.Get(),window->handle,&desc,nullptr,nullptr,&chain), "create hidden HWND readiness swap chain");
        else
            checked(factory->CreateSwapChainForComposition(queue.Get(),&desc,nullptr,&chain), "create offscreen readiness swap chain");
        ComPtr<IDXGISwapChain3> swap;
        checked(chain.As(&swap), "readiness swap chain interface");
        if (window) {
            HWND attached = nullptr;
            checked(swap->GetHwnd(&attached), "get readiness HWND");
            if (attached != window->handle || IsWindowVisible(attached)) return 167;
        }
        Microsoft::WRL::Wrappers::Event ready;
        if (flagged) {
            checked(swap->SetMaximumFrameLatency(max_latency), "set test queue frame limit");
            ready.Attach(swap->GetFrameLatencyWaitableObject());
            if (!ready.IsValid()) throw std::runtime_error("missing DXGI readiness signal");
            UINT maximum = 0;
            checked(swap->GetMaximumFrameLatency(&maximum), "read DXGI queue limit");
            if (maximum != max_latency) return 164;
        }
        std::array<ComPtr<ID3D12CommandAllocator>,2> allocators;
        ComPtr<ID3D12GraphicsCommandList> list;
        for (auto& allocator : allocators)
            checked(device->CreateCommandAllocator(q.Type,IID_PPV_ARGS(&allocator)), "readiness command allocator");
        checked(device->CreateCommandList(0,q.Type,allocators.front().Get(),nullptr,IID_PPV_ARGS(&list)), "readiness command list");
        checked(list->Close(),"close initial readiness list");
        ComPtr<ID3D12Fence> fence, release_gate;
        if (backlog) checked(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&release_gate)), "synthetic queue gate");
        checked(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)), "readiness GPU fence");
        Microsoft::WRL::Wrappers::Event finished;
        finished.Attach(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        if (!finished.IsValid()) throw std::runtime_error("create readiness fence event");
        const auto gpu_done = [&] {
            const auto value = fence->GetCompletedValue();
            if (value == UINT64_MAX) throw std::runtime_error("readiness probe device lost");
            return value;
        };
        const auto retire = [&](UINT64 value) {
            if (gpu_done() >= value) return;
            checked(fence->SetEventOnCompletion(value,finished.Get()), "bind readiness retirement event");
            if (WaitForSingleObject(finished.Get(),1500)!=WAIT_OBJECT_0)
                throw std::runtime_error("readiness resource retirement timeout");
        };
        std::array<UINT64, 2> own_fences{};
        std::atomic<HRESULT> gate_result{S_OK};
        std::jthread unblock;
        std::array<ComPtr<ID3D12Resource>,2> buffers;
        ComPtr<ID3D12DescriptorHeap> heap;
        D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,2,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
        checked(device->CreateDescriptorHeap(&h,IID_PPV_ARGS(&heap)), "readiness RTV heap");
        const auto stride=device->GetDescriptorHandleIncrementSize(h.Type);
        const auto acquire=[&] {
            auto descriptor=heap->GetCPUDescriptorHandleForHeapStart();
            for (UINT i=0; i<buffers.size(); ++i) {
                checked(swap->GetBuffer(i,IID_PPV_ARGS(&buffers[i])), "get readiness back buffer");
                device->CreateRenderTargetView(buffers[i].Get(),nullptr,descriptor);
                descriptor.ptr += stride;
            }
        };
        acquire();
        unsigned occluded=0, other_status=0;
        try {
            for (unsigned i=0; i<18; ++i) {
                if (window) window->pump();
                if (i==9) {
                    retire(i); // including frames still in flight in the backlog test
                    for (auto& buffer : buffers) buffer.Reset();
                    checked(swap->ResizeBuffers(0,43,23,DXGI_FORMAT_UNKNOWN,flags), "resize readiness swap chain with same flags");
                    acquire();
                }
                const auto pre_ready = gpu_done();
                const auto start=Clock::now();
                if (flagged && WaitForSingleObjectEx(ready.Get(),1500,FALSE)!=WAIT_OBJECT_0) {
                    std::fprintf(stderr, "offscreen DXGI readiness not signaled: %s frame=%u\n",mode,i);
                    throw std::runtime_error("offscreen DXGI readiness timeout");
                }
                const auto awake=Clock::now();
                const auto post_ready=gpu_done();
                const UINT index=swap->GetCurrentBackBufferIndex();
                const auto resource_wait=Clock::now();
                retire(own_fences.at(index));
                const auto resource_available=Clock::now();
                const auto& resource=buffers.at(index);
                auto rtv=heap->GetCPUDescriptorHandleForHeapStart();
                rtv.ptr += index*stride;
                checked(allocators[index]->Reset(), "reset readiness allocator");
                checked(list->Reset(allocators[index].Get(),nullptr), "reset readiness list");
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition={resource.Get(),0,D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_RENDER_TARGET};
                list->ResourceBarrier(1,&barrier);
                const float color[]={0,(i%2) ? 1.0f : 0.0f,1,1};
                list->ClearRenderTargetView(rtv,color,0,nullptr);
                std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
                list->ResourceBarrier(1,&barrier);
                checked(list->Close(), "close readiness draw list");
                const bool gated = backlog && (i==2 || i==11);
                if (gated) {
                    if (unblock.joinable()) unblock.join();
                    checked(gate_result.load(), "release previous readiness gate");
                    const UINT64 gate_value = i;
                    checked(queue->Wait(release_gate.Get(),gate_value), "hold only the test submission queue");
                    unblock = std::jthread([gate = release_gate,&gate_result,gate_value] {
                        std::this_thread::sleep_for(std::chrono::milliseconds(40));
                        gate_result.store(gate->Signal(gate_value));
                    });
                }
                ID3D12CommandList* lists[]{list.Get()};
                queue->ExecuteCommandLists(1,lists);
                const auto pre=Clock::now();
                const auto present_result=swap->Present(0,0);
                checked(present_result, "present isolated readiness frame");
                const auto post=Clock::now();
                if (present_result == DXGI_STATUS_OCCLUDED) ++occluded;
                else if (present_result != S_OK) ++other_status;
                const UINT64 value=i+1;
                checked(queue->Signal(fence.Get(),value), "signal frame retirement");
                own_fences[index] = value;
                if (!backlog) retire(value);
                const auto us = [](auto duration) { return std::chrono::duration<double,std::micro>(duration).count(); };
                if (backlog)
                    std::printf("queued,%s,%u,%u,%llu,%llu,%.2f,%.2f,%.2f\n",mode,i,unsigned(gated),
                        static_cast<unsigned long long>(pre_ready),static_cast<unsigned long long>(post_ready),
                        us(awake-start),us(resource_available-resource_wait),us(post-pre));
                else
                    std::printf("%s,%u,%.2f,%.2f\n",mode,i,us(awake-start),us(post-pre));
            }
            retire(18);
            if (unblock.joinable()) unblock.join();
            checked(gate_result.load(), "release readiness gate");
            if (window) {
                if (IsWindowVisible(window->handle)) return 168;
                std::fprintf(stderr,"[hidden-dxgi] mode=%s occluded=%u other_status=%u visible=0\n",mode,occluded,other_status);
            }
        } catch (...) {
            if (unblock.joinable()) unblock.join();
            // Retire our submitted work on an early exit before dropping the
            // allocator and back buffers. A removed device cannot execute it.
            constexpr UINT64 cleanup = 1024;
            if (SUCCEEDED(queue->Signal(fence.Get(),cleanup))) {
                try { retire(cleanup); }
                catch (...) {}
            }
            throw;
        }
    }
    if (backlog) std::puts("D3D12 queued readiness: isolated queue delays and resource fences verified");
    else std::puts("D3D12 offscreen frame readiness: first, repeated and resized frames accepted");
    return 0;
}

// No shader load. One importing task exits while another still needs the
// same producer. An abandoned auto-reset event must not wake a later wait.
static int verify_gpu_wait_cancel() {
    using namespace ipa;
    using namespace std::chrono_literals;
    if (!GetEnvironmentVariableW(L"IPA_D3D12_WARP",nullptr,0) || std::getenv("IPA_D3D12_FENCE_DELAY_MS"))
        throw std::runtime_error("set IPA_D3D12_WARP=1 and unset the diagnostic delay");
    struct Task {
        unsigned pid;
        GpuCalls gpu_calls;
        std::atomic<bool> exiting{false};
    } leaving{7}, reader{8};
    auto device=D3D12Surface::create_device();
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence))))
        throw std::runtime_error("probe fence");
    const gpu::Command cmd{"probe",nullptr};
    gpu::Event shared;
    std::latch entered(2);
    std::atomic<bool> cancelled{}, copied{};
    std::exception_ptr errors[2];
    SharedAnonymousObject pixels;
    auto writer=std::make_shared<SurfaceReadback>();
    pixels.surface_readback=writer;
    writer->await=[&] {
        entered.count_down();
        gpu::wait(fence.Get(),1,cmd,GpuCall::current->pid==7 ? &shared : nullptr);
    };
    writer->copy=[&] {
        if (copied.exchange(true) || gpu::completed(fence.Get())<1)
            throw std::runtime_error("premature or duplicate publication");
    };
    gpu::published(fence.Get(),2,cmd);
    std::jthread watchdog([](std::stop_token stop) {
        for (unsigned n=0; n<500 && !stop.stop_requested(); ++n) std::this_thread::sleep_for(10ms);
        if (!stop.stop_requested()) std::_Exit(4);
    });
    std::jthread first([&] {
        try {
            GpuCall call(leaving);
            try { writer->finish(pixels); }
            catch (const GpuCancelled&) { cancelled=true; }
        } catch (...) { errors[0]=std::current_exception(); }
    });
    std::jthread second([&] {
        try { GpuCall call(reader); writer->finish(pixels); }
        catch (...) { errors[1]=std::current_exception(); }
    });
    entered.wait();
    leaving.exiting=true;
    leaving.gpu_calls.close();
    first.join();
    const bool isolated=cancelled && !copied && !shared.IsValid();
    if (FAILED(fence->Signal(2))) std::_Exit(2);
    second.join();
    for (const auto& e : errors) if (e) std::rethrow_exception(e);
    if (!isolated || !copied || pixels.surface_readback) throw std::runtime_error("import cancellation");
    try { GpuCall rejected(leaving,true); return 1; }
    catch (const GpuCancelled&) {}
    {
        GpuCall call(reader);
        gpu::published(fence.Get(),3,cmd);
        std::jthread signal([&] {
            std::this_thread::sleep_for(80ms);
            if (FAILED(fence->Signal(3))) std::_Exit(3);
        });
        gpu::wait(fence.Get(),3,cmd,&shared);
        if (gpu::completed(fence.Get())!=3) return 1;
        reader.exiting=true;
        gpu::wait(fence.Get(),3,cmd,&shared); // a completed target wins
    }
    reader.gpu_calls.close();
    Microsoft::WRL::ComPtr<ID3D12Device5> warp;
    if (FAILED(device.As(&warp))) throw std::runtime_error("WARP ID3D12Device5");
    warp->RemoveDevice(); // only this isolated WARP probe
    try { gpu::wait(fence.Get(),3,cmd); return 1; }
    catch (const std::runtime_error& e) {
        if (!std::strstr(e.what(),"D3D12 device removed")) throw;
    }
    std::puts("GPU wait: isolated cancellation, single publication, reuse, completion and removal verified");
    return 0;
}

int main(int argc, char** argv) {
    try {
        if (argc==2 && !std::strcmp(argv[1],"--verify-gpu-wait-cancel")) return verify_gpu_wait_cancel();
        if (argc==2 && !std::strcmp(argv[1],"--verify-dxgi-frame-readiness")) return verify_dxgi_ready();
        if (argc==2 && !std::strcmp(argv[1],"--verify-dxgi-queued-readiness")) return verify_dxgi_ready(true);
        if (argc==2 && !std::strcmp(argv[1],"--verify-dxgi-queued-latency-two")) return verify_dxgi_ready(true,2);
        if (argc==2 && !std::strcmp(argv[1],"--verify-hidden-hwnd-metal-snapshots")) return verify_hidden_hwnd_metal_snapshots();
        if (argc==2 && !std::strcmp(argv[1],"--verify-hidden-hwnd-software-resize")) return verify_hidden_hwnd_software_resize();
        if (argc==2 && !std::strcmp(argv[1],"--verify-dxgi-hidden-hwnd")) return verify_dxgi_ready(false,1,true);
        if (argc==2 && !std::strcmp(argv[1],"--verify-dxgi-hidden-hwnd-queued")) return verify_dxgi_ready(true,2,true);
        if (argc==2 && !std::strcmp(argv[1],"--verify-srgb-snapshot-encoding")) return verify_srgb_snapshot_encoding();
        if (argc==2 && !std::strcmp(argv[1],"--verify-snapshot-source-runs")) return verify_snapshot_source_runs();
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-repeated-snapshot-source")) return benchmark_snapshot_source_runs(true);
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-distinct-snapshot-sources")) return benchmark_snapshot_source_runs(false);
        if (argc==2 && !std::strcmp(argv[1],"--verify-overlay-upload-mapping")) return verify_overlay_upload_mapping();
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-dynamic-ordinary-uploads")) return benchmark_stable_ordinary_views(true);
        if (argc==2 && !std::strcmp(argv[1],"--verify-ordinary-overlay-views")) return verify_ordinary_overlay_views();
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-stable-ordinary-views")) return benchmark_stable_ordinary_views();
        if (argc==2 && !std::strcmp(argv[1],"--verify-offscreen-overlay")) return verify_offscreen_overlay();
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-offscreen-overlay")) return benchmark_offscreen_overlay(true);
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-visible-overlay-control")) return benchmark_offscreen_overlay(false);
        if (argc==2 && !std::strcmp(argv[1],"--verify-bounded-capacity")) return verify_bounded_capacity_reuse();
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-bounded-capacity")) return benchmark_bounded_capacity_reuse();
        if (argc==2 && !std::strcmp(argv[1],"--verify-compact-sampling")) return verify_compact_sampling();
        if (argc==2 && !std::strcmp(argv[1],"--verify-native-color-sampling")) return verify_native_color_sampling();
        if (argc==2 && !std::strcmp(argv[1],"--verify-wide-capture")) return verify_wide_capture();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-mipmap-matrix")) return verify_metal_mipmap_matrix();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-mipmap-ordering")) return verify_metal_mipmap_ordering();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-release-after-upload")) return verify_metal_release_after_upload();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-release-threads")) return verify_metal_release_threads();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-array-mipmaps")) return verify_metal_mipmap_matrix(true);
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-array-mipmap-policy")) return verify_metal_array_mipmap_policy();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-volume-mipmaps")) return verify_metal_volume_mipmaps();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-volume-mip-ordering")) return verify_metal_volume_mip_ordering();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-1d-uav")) return verify_metal_1d_uav();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-disjoint-compute-mips")) return verify_metal_disjoint_compute_mips();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-fp16-resolve")) return verify_metal_fp16_resolve();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-depth-to-shared")) return verify_metal_depth_to_shared();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-depth-to-private")) return verify_metal_depth_to_private();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-stencil-footprints")) return verify_metal_stencil_footprints();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-stencil-to-shared")) return verify_metal_stencil_to_shared();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-stencil-to-private")) return verify_metal_stencil_to_private();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-volume-padded-blits")) return verify_metal_volume_padded_blits();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-present-coordinator")) return verify_metal_present_coordinator();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-present-pending")) return verify_metal_present_pending();
        if (argc==2 && !std::strcmp(argv[1],"--verify-metal-present-pending-timeout")) return verify_metal_present_pending(true);
        if (argc==2 && !std::strcmp(argv[1],"--verify-hidden-metal-coordinator")) return verify_metal_present_coordinator(true);
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-metal-volume-mipmaps")) return benchmark_metal_volume_mipmaps();
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-metal-array-mipmap-sweep")) return benchmark_metal_mipmaps(true,true);
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-metal-array-mipmaps")) return benchmark_metal_mipmaps(true);
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-metal-mipmaps")) return benchmark_metal_mipmaps();
        if (argc==2 && !std::strcmp(argv[1],"--verify-backdrop-resize")) return verify_backdrop_resize();
        if (argc==2 && !std::strcmp(argv[1],"--verify-software-present-without-drain")) return verify_software_present_without_drain();
        if (argc==2 && !std::strcmp(argv[1],"--verify-software-present-growth-large")) return verify_software_present_without_drain(true);
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-software-present-without-drain")) return benchmark_software_present_without_drain();
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-snapshots")) return snapshot_probe(true);
        if (argc==2 && !std::strcmp(argv[1],"--verify-snapshots")) return snapshot_probe(false);
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-overlay")) return benchmark_overlay();
        if (argc==2 && !std::strcmp(argv[1],"--verify-transfer-lifecycle")) return verify_transfer_lifecycle();
        if (argc==2 && !std::strcmp(argv[1],"--verify-snapshot-shrink")) return verify_snapshot_resize(false);
        if (argc==2 && !std::strcmp(argv[1],"--verify-snapshot-grow")) return verify_snapshot_resize(true);
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-transfers")) return benchmark_transfers();
        if (argc==2 && !std::strcmp(argv[1],"--verify-overlay-accept")) return overlay_accept_probe(false);
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-overlay-accept")) return overlay_accept_probe(true);
        if (argc==2 && !std::strcmp(argv[1],"--verify-transparent-overlay")) return verify_transparent_overlay();
        if (argc==2 && !std::strcmp(argv[1],"--verify-sparse-overlay-copies")) return verify_sparse_overlay_copies();
        if (argc==2 && !std::strcmp(argv[1],"--verify-overlay-variants")) return overlay_warmup_probe(false);
        if (argc==2 && !std::strcmp(argv[1],"--verify-overlay-shader-cache")) return verify_shader_cache();
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-overlay-warmup")) return overlay_warmup_probe(true);
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-host-cadence")) return benchmark_host_cadence(false);
        if (argc==2 && !std::strcmp(argv[1],"--benchmark-host-cadence-highres")) return benchmark_host_cadence(true);
        constexpr unsigned width = 13, height = 7;
        ipa::D3D12Surface surface(nullptr, width, height);
        std::vector<uint8_t> pixels;
        double changed = 0;
        const std::array<uint8_t, 4> expected = {255, 0, 255, 255};
        surface.clear({1.0f, 0.0f, 1.0f, 1.0f});
        surface.present(&pixels, &changed);
        if (changed != -1) return 7;
        for (size_t i = 0; i < width * height * 4; ++i) {
            if (pixels.at(i) != expected[i % 4]) {
                std::fprintf(stderr, "clear mismatch at byte %zu, expected %u, read %u\n", i, expected[i % 4], pixels.at(i));
                return 1;
            }
        }
        constexpr size_t stride = width * 4 + 12;
        std::vector<uint8_t> image(height * stride, 0xee);
        for (unsigned y = 0; y < height; ++y)
            for (unsigned x = 0; x < width; ++x) {
                uint8_t* rgba = image.data() + y * stride + x * 4;
                rgba[0] = uint8_t(x);
                rgba[1] = uint8_t(y);
                rgba[2] = 17;
                rgba[3] = 255;
            }
        surface.upload_rgba(image, stride);
        surface.present(&pixels, &changed);
        if (changed != 1) return 8;
        for (unsigned y = 0; y < height; ++y)
            if (!std::equal(image.data() + y * stride, image.data() + y * stride + width * 4,
                            pixels.data() + y * width * 4)) return 2;
        std::puts("D3D12 clear RGBA 255 0 255 255, upload 91/91 pixels, 2 DXGI presents");
        // The 13x7 surface has two sampled pixels, at (3,1) and (7,1).
        ++image[stride + 3 * 4];
        --image[stride + 7 * 4 + 3];
        ++image[0];
        surface.upload_rgba(image, stride);
        surface.present(nullptr, &changed);
        if (changed != 0.5) return 9;
        surface.upload_rgba(image, stride);
        surface.present(&pixels, &changed);
        if (changed != 0) return 10;
        std::puts("D3D12 scene readback: first frame, all changed, half changed, unchanged");
        ipa::GuestMemory memory;
        constexpr uint64_t address = 0x10000;
        if (!memory.map(address, ipa::GuestMemory::kPage, ipa::kProtRead | ipa::kProtWrite, "PVRTC probe")) return 4;
        ipa::MetalGraphics metal;
        if (!planar_access(metal,memory,address)) return 14;
        for (uint32_t format = 160; format <= 167; ++format) {
            // PVRTC1: identical endpoints in every word. RGB with transparent
            // black endpoints must force opaque alpha. RGBA uses opaque green.
            uint32_t words[16]{};
            if (format >= 164)
                for (size_t i = 1; i < std::size(words); i += 2) words[i] = 0x83e083e0;
            if (!memory.write(address,words,sizeof words)) return 5;
            auto handle = metal.create_texture({2,format,16,8,1,1,1,1,1});
            metal.transfer(handle, {0,0,0,16,8,1,0,0,address,0,0}, memory,true);
            auto decoded = metal.read(handle, {0,0,16,8,0,64});
            const std::array<uint8_t,4> color{0, uint8_t(format >= 164 ? 255 : 0), 0, 255};
            for (size_t i = 0; i < 16*8*4; ++i) if (decoded.at(i) != color[i%4]) return 6;
            metal.release(handle);
        }
        std::puts("D3D12 PVRTC 2/4 bpp RGB/RGBA linear/sRGB, 1024 GPU texels verified");
        // MTLPixelFormat.h RGBA8/BGRA8, with and without sRGB conversion.
        for (uint32_t format : {70u,71u,80u,81u})
            if (!scaled_overlay(metal,memory,address,format)) return 11;
        std::puts("D3D12 scaled base: four formats, 36 presents, alpha and one-pixel overlay verified");
        if (!sparse_overlay(metal,memory,address)) return 12;
        std::puts("D3D12 sparse overlay: 9 frames, 294912 pixels, mask and drawable verified");
        if (!overlay_edges(metal)) return 13;
        std::puts("D3D12 overlay edges: 16 frames, 524288 pixels, crop and scale verified");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 3;
    }
}
