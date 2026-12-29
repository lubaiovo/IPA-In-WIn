#include "d3d12_surface.h"
#include "metal_wide.h"
#include "d3d12_overlay_hlsl.h"
#include "d3d12_overlay_blend.h"
#include "d3d12_overlay_contract.h"
#include "d3d12_overlay_upload.h"
#include "overlay_bitmap_scissor.h"
#include "d3d12_backdrop_region.h"
#include "backdrop_panel_geometry.h"
#include "d3d12_backdrop_kernel.h"
#ifdef IPA_EMBED_D3D12_OVERLAY_SHADERS
#include "ipa_overlay_bytecode.h"
#else
#include <d3dcompiler.h>
#endif
#include <cstring>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace ipa {
namespace {
void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw std::runtime_error(what);
}
void write_overlay_table(ID3D12Device& device,D3D12_CPU_DESCRIPTOR_HANDLE first,UINT stride,
                         std::initializer_list<ID3D12Resource*> visible) {
    overlay_contract::populate_texture_table(first,stride,visible,
        [&](ID3D12Resource* texture,const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,D3D12_CPU_DESCRIPTOR_HANDLE at) {
            device.CreateShaderResourceView(texture,desc,at);
        });
}


#ifndef IPA_EMBED_D3D12_OVERLAY_SHADERS
Microsoft::WRL::ComPtr<ID3DBlob> compile(const char* entry, const char* profile) {
    using overlay_hlsl::source;
    Microsoft::WRL::ComPtr<ID3DBlob> code, error;
    if (FAILED(D3DCompile(source, sizeof(source)-1, nullptr, nullptr, nullptr, entry, profile,
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &error)))
        throw std::runtime_error(error ? static_cast<const char*>(error->GetBufferPointer()) : "UIKit overlay shader");
    return code;
}
#endif

using overlay_hlsl::Program;

template<Program program>
D3D12_SHADER_BYTECODE program_code() {
    constexpr unsigned index = static_cast<unsigned>(program);
#ifdef IPA_EMBED_D3D12_OVERLAY_SHADERS
    constexpr auto& bytecode = overlay_hlsl::built::bytecode;
    static_assert(sizeof(bytecode) / sizeof(*bytecode) == static_cast<unsigned>(Program::Count));
    return bytecode[index];
#else
    // On a build without the generated variants, cache each immutable blob
    // on first use. Either path creates root signatures and PSOs per device.
    constexpr auto entry = overlay_hlsl::entries[index];
    static const auto code = compile(entry.name,entry.profile);
    return {code->GetBufferPointer(),code->GetBufferSize()};
#endif
}

D3D12_GRAPHICS_PIPELINE_STATE_DESC overlay_state(ID3D12RootSignature* root, D3D12_SHADER_BYTECODE pixel,
                                                  DXGI_FORMAT format, overlay_blend::Pass pass) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root;
    desc.VS = program_code<Program::Vertex>();
    desc.PS = pixel;
    desc.BlendState.RenderTarget[0] = overlay_blend::target(pass);
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.SampleMask = UINT_MAX;
    desc.SampleDesc.Count = desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = format;
    return desc;
}
}

void D3D12Surface::create_overlay_pipeline() {
    if (!overlay_root_) {
        const overlay_contract::RootLayout contract{};
        const auto root=contract.description();
        Ptr<ID3DBlob> blob;
        check(D3D12SerializeRootSignature(&root,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr), "Serialize UIKit overlay root");
        check(device_->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&overlay_root_)),
              "Create UIKit overlay root");
    }
    const auto pixel = wide_format_ ? program_code<Program::LinearBitmap>() : program_code<Program::Plain>();
    const auto desc = overlay_state(overlay_root_.Get(),pixel,targets_[0]->GetDesc().Format,overlay_blend::Pass::Bitmap);
    check(device_->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&overlay_pipeline_)), "Create UIKit overlay pipeline");
}

void D3D12Surface::create_backdrop_pipelines() {
    // A backdrop replaces the entire destination, including alpha. Do not
    // compile these variants for an ordinary bitmap or GPU-only layer.
    Ptr<ID3D12PipelineState> final, reduction, blur;
    auto desc = overlay_state(overlay_root_.Get(),program_code<Program::Backdrop>(),targets_[0]->GetDesc().Format,overlay_blend::Pass::BackdropChain);
    check(device_->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&final)), "Create backdrop pipeline");
    desc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.PS = program_code<Program::Reduce>();
    check(device_->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&reduction)), "Create backdrop reduction");
    desc.PS = program_code<Program::Blur>();
    check(device_->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&blur)), "Create backdrop filter");
    backdrop_pipeline_ = std::move(final);
    backdrop_reduce_ = std::move(reduction);
    backdrop_blur_ = std::move(blur);
}

void D3D12Surface::scale_base() {
    if (!overlay_pipeline_) create_overlay_pipeline();
    auto& pipeline = wide_format_ ? xr_pipeline_ : scale_pipeline_;
    if (!pipeline) {
        // Replace the full destination instead of blending a drawable with
        // whatever pixels this swap-chain buffer held in the previous frame.
        const auto pixel = wide_format_ ? program_code<Program::XR>() : program_code<Program::Plain>();
        const auto desc = overlay_state(overlay_root_.Get(),pixel,targets_[0]->GetDesc().Format,overlay_blend::Pass::BaseScale);
        check(device_->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&pipeline)), "Create drawable scaling pipeline");
    }
    if (!base_view_) {
        // Separate from the overlay heap: blend_overlay may resize or
        // overwrite its own descriptors while this draw is still recorded.
        D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,overlay_contract::texture_table_srvs,
                                      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
        Ptr<ID3D12DescriptorHeap> base;
        check(device_->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&base)), "Create drawable SRV heap");
        const UINT stride=device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        write_overlay_table(*device_.Get(),base->GetCPUDescriptorHandleForHeapStart(),stride,{last_drawable_.Get()});
        base_view_=std::move(base);
    }
    transition(D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {last_drawable_.Get(),0,D3D12_RESOURCE_STATE_COPY_SOURCE,
                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    list_->ResourceBarrier(1,&barrier);
    auto output = views_->GetCPUDescriptorHandleForHeapStart();
    output.ptr += index_*descriptor_stride_;
    list_->OMSetRenderTargets(1,&output,FALSE,nullptr);
    const D3D12_VIEWPORT viewport{0,0,float(width_),float(height_),0,1};
    const D3D12_RECT area{0,0,LONG(width_),LONG(height_)};
    list_->RSSetViewports(1,&viewport);
    list_->RSSetScissorRects(1,&area);
    list_->SetGraphicsRootSignature(overlay_root_.Get());
    list_->SetPipelineState(pipeline.Get());
    ID3D12DescriptorHeap* heaps[] = {base_view_.Get()};
    list_->SetDescriptorHeaps(1,heaps);
    list_->SetGraphicsRootDescriptorTable(overlay_contract::table_slot,base_view_->GetGPUDescriptorHandleForHeapStart());
    if (wide_format_) {
        const float flags[] = {float(metal_xr_srgb(wide_format_)), float(wide_format_ == metal_bgr10_xr || wide_format_ == metal_bgr10_xr_srgb),
                               float(linear_), float(p3_)};
        list_->SetGraphicsRoot32BitConstants(overlay_contract::constants_slot,4,flags,0);
    }
    const float crop[] = {0,0,1,1};
    list_->SetGraphicsRoot32BitConstants(overlay_contract::constants_slot,overlay_contract::crop_words,crop,overlay_contract::crop_offset_words);
    list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list_->DrawInstanced(3,1,0,0);
    std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
    list_->ResourceBarrier(1,&barrier);
}

// A Gaussian of a large radius has no detail that a smaller picture could not
// hold: reduce the source first, so that the cost does not grow with the radius.
void D3D12Surface::blend_backdrop(const WindowOverlay& layer, size_t slot, D3D12_CPU_DESCRIPTOR_HANDLE output) {
    const auto clipped = backdrop_panel::clip(width_,height_,layer.x,layer.y,layer.span_x,layer.span_y);
    if (!clipped) return;
    const D3D12_RECT panel{clipped->left,clipped->top,clipped->right,clipped->bottom};
    const float sigma_x = layer.sigma_x*width_, sigma_y = layer.sigma_y*height_;
    UINT factor = 1;
    while (factor < 64 && std::fmax(sigma_x,sigma_y) >= 4.f*factor) factor *= 2;
    const auto regions=backdrop_region::plan(width_,height_,panel,sigma_x,sigma_y,factor);
    if (!backdrop_pipeline_) create_backdrop_pipelines();
    const UINT small_w = (width_+factor-1)/factor, small_h = (height_+factor-1)/factor;
    auto create = [&](UINT w, UINT h, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, Ptr<ID3D12Resource>& out) {
        auto desc = targets_[index_]->GetDesc();
        desc.Width = w; desc.Height = h; desc.Format = format; desc.Flags = flags;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        check(device_->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
              nullptr,IID_PPV_ARGS(out.ReleaseAndGetAddressOf())), "Create backdrop texture");
    };
    const auto fits = [](ID3D12Resource* texture, UINT w, UINT h) {
        if (!texture) return false;
        const auto desc = texture->GetDesc();
        return desc.Width >= w && desc.Height >= h;
    };
    // The displayed source can grow without replacing the swap-chain buffers.
    // Scratch sizes also depend on each plane's blur reduction, not just width.
    if (!fits(backdrop_source_.Get(),width_,height_)) {
        Ptr<ID3D12Resource> replacement;
        create(width_,height_,targets_[index_]->GetDesc().Format,D3D12_RESOURCE_FLAG_NONE,replacement);
        if (backdrop_source_) backdrop_retired_.push_back(std::move(backdrop_source_));
        backdrop_source_ = std::move(replacement);
    }
    const UINT rtv_stride = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    if (!fits(backdrop_small_[0].Get(),small_w,small_h) || !fits(backdrop_small_[1].Get(),small_w,small_h)) {
        if (!backdrop_rtv_) {
            D3D12_DESCRIPTOR_HEAP_DESC rtv{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,2};
            check(device_->CreateDescriptorHeap(&rtv,IID_PPV_ARGS(&backdrop_rtv_)), "Create backdrop RTV");
        }
        std::array<Ptr<ID3D12Resource>,2> replacements;
        for (auto& texture:replacements)
            create(small_w,small_h,DXGI_FORMAT_R16G16B16A16_FLOAT,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,texture);
        auto view = backdrop_rtv_->GetCPUDescriptorHandleForHeapStart();
        for (size_t i=0; i<backdrop_small_.size(); ++i) {
            // Earlier planes bind their old views and may still use the old textures.
            if (backdrop_small_[i]) backdrop_retired_.push_back(std::move(backdrop_small_[i]));
            backdrop_small_[i] = std::move(replacements[i]);
            device_->CreateRenderTargetView(backdrop_small_[i].Get(),nullptr,view);
            view.ptr += rtv_stride;
        }
    }
    auto barrier = [&](ID3D12Resource* resource,D3D12_RESOURCE_STATES from,D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {resource,0,from,to}; list_->ResourceBarrier(1,&b);
    };
    const auto read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    // Aligned source range with the existing halo heuristic.
    const auto around=regions.source;
    transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(backdrop_source_.Get(),read,D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION to{backdrop_source_.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
                                from{targets_[index_].Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    const D3D12_BOX box{UINT(around.left),UINT(around.top),0,UINT(around.right),UINT(around.bottom),1};
    list_->CopyTextureRegion(&to,box.left,box.top,0,&from,&box);
    barrier(backdrop_source_.Get(),D3D12_RESOURCE_STATE_COPY_DEST,read);
    transition(D3D12_RESOURCE_STATE_RENDER_TARGET);

    overlay_contract::BackdropConstants constants{};
    constants.saturation = layer.saturation;
    std::copy(std::begin(layer.curve), std::end(layer.curve), std::begin(constants.curve));
    constants.curve_amount = layer.curve_amount; constants.brightness = layer.brightness;
    std::copy(std::begin(layer.crop), std::end(layer.crop), std::begin(constants.crop));
    std::copy(std::begin(layer.color_matrix), std::end(layer.color_matrix), std::begin(constants.color_matrix));
    constants.color_matrix_mode = layer.color_matrix_mode;
    constants.reduction = float(factor);
    UINT table = UINT(slot)*kOverlayViews;
    const UINT stride = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto bind = [&](std::initializer_list<ID3D12Resource*> textures, float w, float h) {
        auto cpu = overlay_view_->GetCPUDescriptorHandleForHeapStart();
        auto gpu = overlay_view_->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T(table)*stride; gpu.ptr += UINT64(table)*stride;
        write_overlay_table(*device_.Get(),cpu,stride,textures);
        list_->SetGraphicsRootDescriptorTable(overlay_contract::table_slot,gpu);
        table += overlay_contract::texture_table_srvs;
        const auto desc = (*textures.begin())->GetDesc();
        constants.texel[0] = 1.f/float(desc.Width); constants.texel[1] = 1.f/float(desc.Height);
        constants.size[0] = w; constants.size[1] = h;
        list_->SetGraphicsRoot32BitConstants(overlay_contract::constants_slot,overlay_contract::root_words,&constants,0);
    };
    const D3D12_VIEWPORT whole{0,0,float(small_w),float(small_h),0,1};
    list_->RSSetViewports(1,&whole);
    auto pass = [&](int target, ID3D12PipelineState* pipeline, D3D12_RECT area) {
        barrier(backdrop_small_[target].Get(),read,D3D12_RESOURCE_STATE_RENDER_TARGET);
        auto view = backdrop_rtv_->GetCPUDescriptorHandleForHeapStart();
        view.ptr += SIZE_T(target)*rtv_stride;
        list_->OMSetRenderTargets(1,&view,FALSE,nullptr);
        list_->RSSetScissorRects(1,&area);
        list_->SetPipelineState(pipeline);
        list_->DrawInstanced(3,1,0,0);
        barrier(backdrop_small_[target].Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,read);
    };
    const auto area=regions.reduced;
    // The variances of the steps add up. The square mean and the linear
    // enlargement have already spread each pixel a little.
    auto gaussian = [&](float sigma, float x, float y) {
        constants.axis[0] = x; constants.axis[1] = y;
        backdrop_region::gaussian_taps(sigma,factor,constants.taps);
    };
    ID3D12Resource* picture = backdrop_source_.Get();
    float picture_w = float(width_), picture_h = float(height_);
    if (factor > 1) {
        bind({picture,picture,picture},picture_w,picture_h);
        pass(1,backdrop_reduce_.Get(),area);
        picture = backdrop_small_[1].Get(); picture_w = float(small_w); picture_h = float(small_h);
    }
    gaussian(sigma_x,1,0);
    bind({picture,picture,picture},picture_w,picture_h);
    pass(0,backdrop_blur_.Get(),area);
    gaussian(sigma_y,0,1);
    picture = backdrop_small_[0].Get();
    bind({picture,picture,picture},float(small_w),float(small_h));
    pass(1,backdrop_blur_.Get(),area);
    picture = backdrop_small_[1].Get();
    bind({picture,overlay_slots_[slot].texture.Get(),backdrop_source_.Get()},float(small_w),float(small_h));
    const D3D12_VIEWPORT view{layer.x*width_,layer.y*height_,layer.span_x*width_,layer.span_y*height_,0,1};
    list_->RSSetViewports(1,&view);
    const D3D12_RECT window{0,0,LONG(width_),LONG(height_)};
    list_->RSSetScissorRects(1,&window);
    list_->OMSetRenderTargets(1,&output,FALSE,nullptr);
    list_->SetPipelineState(backdrop_pipeline_.Get());
    list_->DrawInstanced(3,1,0,0);
    list_->SetPipelineState(overlay_pipeline_.Get());
}


void D3D12Surface::upload_overlay(const WindowOverlay& overlay, size_t slot) {
    auto& cache = overlay_slots_.at(slot);
    const auto content = overlay.masked || overlay.backdrop
        ? D3D12_RECT{0,0,LONG(overlay.width),LONG(overlay.height)} : overlay_upload::bitmap_bounds(overlay.rgba,overlay.width,overlay.height);
    if (!content.bottom) {
        // Zero RGBA is a no-op for the ordinary bitmap blend, even if its
        // viewport is scaled. Keep old allocations for a later visible revision.
        cache.content = content;
        cache.revision = overlay.bitmap_revision;
        cache.skipped_empty_bitmap = true;
        return;
    }
    D3D12_RESOURCE_DESC tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex.Width = overlay.width;
    tex.Height = overlay.height;
    tex.MipLevels = tex.DepthOrArraySize = tex.SampleDesc.Count = 1;
    tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    const bool allocate = !cache.texture || !cache.upload || cache.upload_layout.Footprint.Width != tex.Width ||
                          cache.upload_layout.Footprint.Height != tex.Height;
    Ptr<ID3D12Resource> texture,upload;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout=cache.upload_layout;
    if (allocate) {
        layout={};
        UINT rows=0;
        UINT64 active_row=0,bytes=0;
        device_->GetCopyableFootprints(&tex,0,1,0,&layout,&rows,&active_row,&bytes);
        overlay_upload::preflight_rgba_footprint(layout,rows,active_row,bytes,overlay.width,overlay.height);
        D3D12_HEAP_PROPERTIES heap{};
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        check(device_->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&tex,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
              nullptr,IID_PPV_ARGS(&texture)), "Allocate UIKit overlay texture");
        auto buffer = tex;
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = bytes;
        buffer.Height = 1;
        buffer.Format = DXGI_FORMAT_UNKNOWN;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        check(device_->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,D3D12_RESOURCE_STATE_GENERIC_READ,
              nullptr,IID_PPV_ARGS(&upload)), "Allocate UIKit overlay upload");
    }
    // A replacement is provisional until all CPU work and copy recording
    // succeed. In particular a failed Map must not expose fresh storage with
    // the previous texture's uploaded_content, revision or descriptor flag.
    auto* const target=allocate ? texture.Get() : cache.texture.Get();
    auto* const staging=allocate ? upload.Get() : cache.upload.Get();
    const auto plan=overlay_upload::plan_bitmap(LONG(overlay.width),LONG(overlay.height),
                                                cache.uploaded_content,content,allocate);
    // Keep ordinary tools' precise written ranges in transient mode. The
    // regular path writes only between the preceding fence and this submit.
    static const bool transient = std::getenv("IPA_D3D12_DEBUG") || std::getenv("IPA_D3D12_TRANSIENT_OVERLAY_UPLOAD");
    static const bool trace = std::getenv("IPA_TRACE_OVERLAY") != nullptr;
    overlay_upload::publish_bitmap_when_ready(plan,[&](overlay_upload::Plan ready) -> uint8_t* {
        auto* mapping=allocate ? nullptr : cache.mapped_upload;
        if (!mapping) {
            void* bytes=nullptr;
            const D3D12_RANGE no_read{};
            check(staging->Map(0,&no_read,&bytes), "Map UIKit overlay");
            if (!bytes) throw std::runtime_error("Map UIKit overlay returned no address");
            mapping=static_cast<uint8_t*>(bytes);
            if (trace)
                std::fprintf(stderr,"[d3d12-overlay-upload] mode=%s extent=%ux%u pitch=%u\n",
                             transient ? "transient" : "persistent",overlay.width,overlay.height,layout.Footprint.RowPitch);
        }
        const auto pitch=layout.Footprint.RowPitch;
        overlay_upload::copy_rows(mapping,pitch,overlay.rgba.data(),size_t(overlay.width)*4,ready);
        const overlay_upload::BitmapCommand command(ready);
        if (transient) {
            const auto written=command.cpu_written(pitch);
            staging->Unmap(0,command.whole() ? nullptr : &written);
        }

        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition={target,0,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_DEST};
        list_->ResourceBarrier(1,&barrier);
        D3D12_TEXTURE_COPY_LOCATION dst{target,D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION src{staging,D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        src.PlacedFootprint=layout;
        list_->CopyTextureRegion(&dst,command.dst_x(),command.dst_y(),command.dst_z(),&src,command.source_box());
        std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
        list_->ResourceBarrier(1,&barrier);
        return transient ? nullptr : mapping;
    },[&](uint8_t* mapping) noexcept {
        if (allocate) {
            cache.ordinary_views[0]=false;
            cache.texture=std::move(texture);
            cache.upload=std::move(upload);
            cache.upload_layout=layout;
        }
        cache.mapped_upload=mapping;
        cache.content=content;
        cache.uploaded_content=content;
        cache.skipped_empty_bitmap=false;
        cache.revision=overlay.bitmap_revision;
    });
}

void D3D12Surface::blend_overlay(const overlay_contract::PresentOverlayPlanes<WindowOverlay>& overlay) {
    if (!recording_ || overlay.empty()) throw std::invalid_argument("invalid UIKit overlay");
    const auto planes=overlay.planes();
    const auto count=planes.size();
    if (!overlay_pipeline_) create_overlay_pipeline();
    overlay_contract::ensure_descriptor_heap(count,kOverlayViews,overlay_view_,overlay_view_count_,overlay_slots_,[&](UINT descriptors) {
        D3D12_DESCRIPTOR_HEAP_DESC srv{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,descriptors,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
        Ptr<ID3D12DescriptorHeap> candidate;
        check(device_->CreateDescriptorHeap(&srv,IID_PPV_ARGS(&candidate)), "Create UIKit overlay SRV heap");
        return candidate;
    });
    backdrop_retired_.clear(); // the previous frame is complete
    const UINT stride = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    transition(D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto rtv = views_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += index_*descriptor_stride_;
    list_->OMSetRenderTargets(1,&rtv,FALSE,nullptr);
    D3D12_RECT rect{0,0,LONG(width_),LONG(height_)};
    list_->RSSetScissorRects(1,&rect);
    list_->SetGraphicsRootSignature(overlay_root_.Get());
    list_->SetPipelineState(overlay_pipeline_.Get());
    ID3D12DescriptorHeap* heaps[] = {overlay_view_.Get()};
    list_->SetDescriptorHeaps(1,heaps);
    list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    size_t skipped = 0, written = 0, reused = 0;
    for (size_t slot = 0; slot < count; ++slot) {
        const auto& layer=planes[slot];
        auto& cache = overlay_slots_[slot];
        const D3D12_VIEWPORT viewport{layer.x*width_,layer.y*height_,layer.span_x*width_,layer.span_y*height_,0,1};
        const double right = double(viewport.TopLeftX) + viewport.Width;
        const double bottom = double(viewport.TopLeftY) + viewport.Height;
        const bool outside = viewport.TopLeftX >= width_ || viewport.TopLeftY >= height_ || right <= 0 || bottom <= 0;
        // The viewport is the full domain of the ordinary plane's draw.
        // Do not advance its cached bitmap revision unless the upload happens:
        // content can change while hidden, and later enter unchanged.
        if (outside && !layer.masked && !layer.backdrop && viewport.Width > 0 && viewport.Height > 0 &&
            std::isfinite(viewport.TopLeftX) && std::isfinite(viewport.TopLeftY) &&
            std::isfinite(right) && std::isfinite(bottom)) {
            cache.gpu_texture.Reset();
            cache.ordinary_views[1] = false;
            ++skipped;
            continue;
        }
        if (!layer.rgba.empty()) {
            // A previously skipped all-zero bitmap must still be materialized
            // if the same pixels become mask or backdrop coverage.
            if (cache.revision != layer.bitmap_revision || (cache.skipped_empty_bitmap && (layer.masked || layer.backdrop)))
                upload_overlay(layer,slot);
        }
        if (cache.gpu_texture.Get() != layer.texture.Get()) {
            cache.gpu_texture = layer.texture;
            cache.ordinary_views[1] = false;
        }
        if (layer.backdrop) {
            cache.ordinary_views = {}; // the backdrop passes can overwrite both tables
            blend_backdrop(layer,slot,rtv);
            continue;
        }
        list_->RSSetViewports(1,&viewport);
        overlay_contract::BackdropConstants plane_constants{};
        static_assert(sizeof plane_constants.crop == sizeof layer.crop);
        std::memcpy(plane_constants.crop,layer.crop,sizeof layer.crop);
        list_->SetGraphicsRoot32BitConstants(overlay_contract::constants_slot,overlay_contract::root_words,&plane_constants,0);
        if (layer.masked) {
            cache.ordinary_views = {}; // mask binds the same ordinary bitmap slot to the GPU source
            if (!cache.gpu_texture || layer.rgba.empty()) throw std::invalid_argument("masked UIKit overlay plane");
            if (!masked_pipeline_) {
                const auto pixel = wide_format_ ? program_code<Program::LinearMasked>() : program_code<Program::Masked>();
                const auto desc = overlay_state(overlay_root_.Get(),pixel,targets_[0]->GetDesc().Format,overlay_blend::Pass::Masked);
                check(device_->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&masked_pipeline_)), "Create masked overlay pipeline");
            }
            ID3D12Resource* texture = cache.gpu_texture.Get();
            auto cpu = overlay_view_->GetCPUDescriptorHandleForHeapStart(); cpu.ptr += slot*kOverlayViews*stride;
            auto gpu = overlay_view_->GetGPUDescriptorHandleForHeapStart(); gpu.ptr += slot*kOverlayViews*stride;
            write_overlay_table(*device_.Get(),cpu,stride,{texture,cache.texture.Get()});
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Transition = {texture,0,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            list_->ResourceBarrier(1,&barrier);
            list_->SetPipelineState(masked_pipeline_.Get());
            list_->SetGraphicsRootDescriptorTable(overlay_contract::table_slot,gpu);
            list_->DrawInstanced(3,1,0,0);
            list_->SetPipelineState(overlay_pipeline_.Get());
            std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
            list_->ResourceBarrier(1,&barrier);
            continue;
        }
        for (unsigned kind = 0; kind < 2; ++kind) {
            if (!kind && cache.skipped_empty_bitmap) continue;
            ID3D12Resource* texture = kind ? cache.gpu_texture.Get() : (!layer.rgba.empty() ? cache.texture.Get() : nullptr);
            if (!texture) continue;
            // Keep sampling and the viewport unchanged. Only the ordinary
            // bitmap can restrict the scissor to its cached content and halo.
            bool clipped = false;
            if (!kind) {
                const auto bounds = cache.content;
                const auto decision = overlay_scissor::choose({viewport.TopLeftX, viewport.TopLeftY,
                    viewport.Width, viewport.Height}, layer.width, layer.height, layer.crop,
                    {bounds.left, bounds.top, bounds.right, bounds.bottom}, width_, height_);
                if (decision.action == overlay_scissor::Action::Skip) continue;
                if (decision.action == overlay_scissor::Action::Clip) {
                    const auto& b = decision.rect;
                    const D3D12_RECT box{b.left,b.top,b.right,b.bottom};
                    list_->RSSetScissorRects(1,&box);
                    clipped = true;
                }
            }
            const auto offset = (slot*kOverlayViews+kind*overlay_contract::texture_table_srvs)*stride;
            auto gpu = overlay_view_->GetGPUDescriptorHandleForHeapStart(); gpu.ptr += offset;
            if (!cache.ordinary_views[kind]) {
                auto cpu = overlay_view_->GetCPUDescriptorHandleForHeapStart(); cpu.ptr += offset;
                write_overlay_table(*device_.Get(),cpu,stride,{texture});
                cache.ordinary_views[kind] = true;
                ++written;
            } else {
                ++reused;
            }
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Transition = {texture,0,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            if (kind) list_->ResourceBarrier(1,&barrier);
            list_->SetGraphicsRootDescriptorTable(overlay_contract::table_slot,gpu);
            list_->DrawInstanced(3,1,0,0);
            if (clipped) list_->RSSetScissorRects(1,&rect);
            if (kind) {
                std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
                list_->ResourceBarrier(1,&barrier);
            }
        }
    }
    static const bool trace = std::getenv("IPA_TRACE_OVERLAY") != nullptr;
    if (trace && skipped) std::fprintf(stderr, "[d3d12-overlay-offscreen] skipped=%zu\n", skipped);
    if (trace && (written || reused))
        std::fprintf(stderr, "[d3d12-ordinary-views] written=%zu reused=%zu\n", written, reused);
}
}
