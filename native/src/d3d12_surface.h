// D3D12 output for a host window or an unattached DXGI composition swap chain.
#pragma once
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>
#include <array>
#include <chrono>
#include <span>
#include <vector>

namespace ipa {
namespace overlay_contract { template<class Overlay> class PresentOverlayPlanes; }
struct WindowOverlay {
    // Display pixels of the root composition, independent of any bitmap
    // plane (a small mask may be the only bitmap in the whole overlay).
    UINT display_width = 0, display_height = 0;
    std::vector<uint8_t> rgba;
    Microsoft::WRL::ComPtr<ID3D12Resource> texture;
    UINT width = 0, height = 0;
    uint64_t revision = 0;
    uint64_t bitmap_revision = 0;
    float x = 0, y = 0, span_x = 1, span_y = 1;
    bool backdrop = false;
    bool masked = false; // the texture shown through the coverage alpha of the bitmap
    float sigma_x = 0, sigma_y = 0, saturation = 1;
    float curve[4] = {0, 0, 1, 0}, curve_amount = 0, brightness = 0;
    float crop[4] = {0, 0, 1, 1}; // shown part of the picture: origin and size in texture coordinates
    float color_matrix[12] = {}; // three rows of RGB coefficients and an alpha-scaled bias
    uint32_t color_matrix_mode = 0; // 0: legacy color path, 1: alpha-preserving RGB matrix, 2: alpha becomes curve[0]*alpha + curve[1]
    std::vector<WindowOverlay> layers; // ordered planes, empty for the legacy single-plane form
};

class D3D12Surface {
public:
    static Microsoft::WRL::ComPtr<ID3D12Device> create_device();
    static Microsoft::WRL::ComPtr<ID3D12CommandQueue> create_queue(ID3D12Device* device);
    // IPA_D3D12_DRED: the removal reason, breadcrumbs and page fault of a
    // removed device, to stderr. Without the variable it does nothing.
    static void report_removal(ID3D12Device* device);
    D3D12Surface(HWND window, UINT width, UINT height, ID3D12Device* device = nullptr,
                 DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM);
    ~D3D12Surface();
    void retire(); // while the caller still owns the surface, before detaching
    D3D12Surface(const D3D12Surface&) = delete;
    D3D12Surface& operator=(const D3D12Surface&) = delete;
    void clear(const std::array<float, 4>& rgba);
    void upload_rgba(std::span<const uint8_t> pixels, size_t row_bytes);
    void wait_for_submission(ID3D12Fence* fence, UINT64 value);
    void set_output_size(UINT width, UINT height);
    void copy_texture(ID3D12Resource* texture, uint32_t wide_format = 0, bool linear = false, bool p3 = false);
    void restore_drawable();
    void blend_overlay(const overlay_contract::PresentOverlayPlanes<WindowOverlay>& overlay);
    void present(std::vector<uint8_t>* readback = nullptr, double* changed = nullptr) {
        submit(readback, changed);
        finish(readback, changed);
        wait_for_gpu();
    }
    // For an uncaptured frame, return when DXGI accepts it. begin(), resize,
    // readback and destruction still wait before reusing or retiring GPU resources.
    void present_without_drain() {
        submit(nullptr, nullptr);
        finish(nullptr, nullptr);
    }
    // The two halves of present(): submit() hands the frame to the GPU, and finish()
    // shows it once the source drawable can be used again. The rest of the
    // composition can still run; wait_for_gpu() comes before the next frame.
    void submit(const std::vector<uint8_t>* readback, const double* changed);
    void finish(std::vector<uint8_t>* readback, double* changed);
    void wait_for_gpu() { wait_for_gpu(frame_); }
    ID3D12CommandQueue* queue() const { return queue_.Get(); }
    ID3D12Fence* fence() const { return fence_.Get(); }
    UINT64 base_copied() const { return base_copied_; } // the frame value behind the last copy_texture()
    double presented_time() const { return presented_time_; }
    // The next finish() has the picture ready and shows it at this time, or at once when that is over.
    void show_at(std::chrono::steady_clock::time_point due) { due_ = due; }
    std::chrono::steady_clock::duration held() const { return held_; } // how long the last finish() waited for it
    // The accepted size and pixels of the last Present. Returns empty before
    // the first Present or after replacing its buffers. Between frames only.
    D3D12_RESOURCE_DESC read_presented(std::vector<uint8_t>& pixels);
private:
    friend struct MetalPresentProbeAccess; // observes the probe's own attachment only
    template <typename T> using Ptr = Microsoft::WRL::ComPtr<T>;
    void begin(D3D12_RESOURCE_STATES state);
    void record(D3D12_RESOURCE_STATES state); // without a wait for the preceding commands
    void transition(D3D12_RESOURCE_STATES state);
    bool retired_ = false;
    HRESULT signal_error_ = S_OK;
    void signal(const char* operation, ID3D12CommandList* list = nullptr);
    const char* operation_ = "surface";
    ID3D12CommandList* submitted_ = nullptr;
    void wait_for_gpu(UINT64 frame);
    void acquire_targets();
    Ptr<ID3D12Resource> make_transfer_buffer(UINT64 bytes, bool for_upload) const;
    void ensure_readback(bool full);
    void draw_base();
    void scale_base();
    void create_overlay_pipeline();
    void create_backdrop_pipelines();
    void upload_overlay(const WindowOverlay&, size_t slot);
    Ptr<ID3D12RootSignature> overlay_root_;
    Ptr<ID3D12PipelineState> overlay_pipeline_;
    Ptr<ID3D12PipelineState> scale_pipeline_, xr_pipeline_;
    bool linear_ = false, p3_ = false;
    uint32_t wide_format_ = 0; // encoding of last_drawable_, also for restore_drawable
    Ptr<ID3D12DescriptorHeap> base_view_;
    static constexpr UINT kOverlayViews = 12; // descriptors of one plane
    Ptr<ID3D12PipelineState> backdrop_reduce_, backdrop_blur_, backdrop_pipeline_, masked_pipeline_;
    Ptr<ID3D12Resource> backdrop_source_;
    std::array<Ptr<ID3D12Resource>, 2> backdrop_small_;
    std::vector<Ptr<ID3D12Resource>> backdrop_retired_;
    Ptr<ID3D12DescriptorHeap> backdrop_rtv_;
    void blend_backdrop(const WindowOverlay& layer, size_t slot, D3D12_CPU_DESCRIPTOR_HANDLE output);
    Ptr<ID3D12DescriptorHeap> overlay_view_;
    struct OverlaySlot {
        Ptr<ID3D12Resource> texture, upload, gpu_texture;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT upload_layout{};
        uint8_t* mapped_upload = nullptr; // valid only for the current upload allocation
        // Descriptor identities in the current heap: uploaded bitmap and GPU plane.
        std::array<bool, 2> ordinary_views{};
        uint64_t revision = 0;
        D3D12_RECT content{}; // texture coordinates, follows bitmap revision
        D3D12_RECT uploaded_content{}; // potential nonzero pixels actually held by the GPU texture
        bool skipped_empty_bitmap = false; // old allocation does not contain the current all-zero revision
    };
    std::vector<OverlaySlot> overlay_slots_;
    size_t overlay_view_count_ = 0;
    Ptr<ID3D12Device> device_;
    Ptr<ID3D12CommandQueue> queue_;
    Ptr<IDXGISwapChain3> swap_;
    Ptr<ID3D12CommandAllocator> allocator_;
    Ptr<ID3D12GraphicsCommandList> list_;
    Ptr<ID3D12CommandAllocator> base_allocator_;
    Ptr<ID3D12GraphicsCommandList> base_list_; // copies the drawable
    Ptr<ID3D12DescriptorHeap> views_;
    Ptr<ID3D12Fence> fence_;
    Microsoft::WRL::Wrappers::Event event_;
    std::array<Ptr<ID3D12Resource>, 2> targets_;
    Ptr<ID3D12Resource> upload_, readback_;
    Ptr<ID3D12Resource> last_drawable_;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint_{}, readback_layout_{};
    UINT64 readback_bytes_ = 0;
    bool readback_full_ = false;
    std::vector<std::array<uint8_t, 3>> previous_samples_;
    std::vector<uint64_t> previous_wide_samples_;
    UINT width_, height_, index_ = 0, descriptor_stride_ = 0;
    UINT capacity_width_ = 0, capacity_height_ = 0;
    UINT64 frame_ = 0, base_copied_ = 0, transfer_bytes_ = 0;
    Microsoft::WRL::ComPtr<ID3D12Fence> awaited_; // the Metal submission the queue last had to wait for
    UINT64 awaited_value_ = 0;
    std::chrono::steady_clock::time_point due_{};
    std::chrono::steady_clock::duration held_{};
    double presented_time_ = 0;
    struct PresentedFrame { UINT width = 0, height = 0, index = 0; } last_presented_;
    D3D12_RESOURCE_STATES state_ = D3D12_RESOURCE_STATE_PRESENT;
    bool recording_ = false;
    bool sampling_ = false;
};
} // namespace ipa
