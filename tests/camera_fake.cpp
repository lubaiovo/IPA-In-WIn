// Standalone test: include the private connection implementation, never
// enumerate, activate or read a hardware source. Link mfplat mfuuid ole32 bcrypt.
#include "../native/src/camera_mf.cpp"
#include <cassert>
#include <fstream>
#include <mferror.h>
#ifdef NDEBUG
#error This test needs assertions enabled.
#endif

namespace ipa {
namespace {
void check(HRESULT hr) { assert(SUCCEEDED(hr)); }

struct FakeReader final : Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                                     IMFSourceReader> {
    ComPtr<Callback> callback;
    std::vector<ComPtr<IMFMediaType>> modes;
    ComPtr<IMFMediaType> current;
    ComPtr<IMFSample> sample;
    unsigned reads = 0;
    std::stop_source *cancel = nullptr;
    bool disconnected = false, rgb = false;
    LONGLONG time = 0;

    void mode(UINT32 w, UINT32 h, UINT32 fps, LONG pitch, UINT32 per = 1) {
        ComPtr<IMFMediaType> type;
        check(MFCreateMediaType(&type));
        check(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        check(type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12));
        check(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, w, h));
        check(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, fps, per));
        check(type->SetUINT32(MF_MT_DEFAULT_STRIDE, UINT32(pitch)));
        modes.push_back(type);
    }
    void fill(unsigned w, unsigned h, LONG pitch, bool truncated = false) {
        const DWORD stride = DWORD(std::abs(pitch)), size = stride*h;
        ComPtr<IMFMediaBuffer> pixels;
        check(MFCreateMemoryBuffer(size, &pixels));
        BYTE* base;
        check(pixels->Lock(&base, nullptr, nullptr));
        for (unsigned y = 0; y < h; ++y) {
            auto row = base + (pitch < 0 ? h-1-y : y)*stride;
            for (unsigned x = 0; x < w; ++x) {
                row[x*4] = BYTE(x);
                row[x*4+1] = BYTE(y);
                row[x*4+2] = 77;
                row[x*4+3] = 0;
            }
        }
        check(pixels->Unlock());
        check(pixels->SetCurrentLength(truncated ? size-stride : size));
        check(MFCreateSample(sample.ReleaseAndGetAddressOf()));
        check(sample->AddBuffer(pixels.Get()));
        check(sample->SetSampleDuration(333334));
    }
    STDMETHODIMP SetStreamSelection(DWORD id, BOOL enable) override {
        return (id == video && enable) || (id == DWORD(MF_SOURCE_READER_ALL_STREAMS) && !enable) ? S_OK : E_INVALIDARG;
    }
    STDMETHODIMP GetNativeMediaType(DWORD id, DWORD i, IMFMediaType** out) override {
        if (id != video || i >= modes.size()) return MF_E_NO_MORE_TYPES;
        return modes[i].CopyTo(out);
    }
    STDMETHODIMP SetCurrentMediaType(DWORD id, DWORD*, IMFMediaType* type) override {
        assert(id == video);
        GUID subtype;
        check(type->GetGUID(MF_MT_SUBTYPE, &subtype));
        if (subtype == MFVideoFormat_NV12) {
            check(MFCreateMediaType(&current));
            return type->CopyAllItems(current.Get());
        }
        assert(subtype == MFVideoFormat_RGB32 && current);
        rgb = true;
        return current->SetGUID(MF_MT_SUBTYPE, subtype);
    }
    STDMETHODIMP GetCurrentMediaType(DWORD, IMFMediaType** out) override { return current.CopyTo(out); }
    STDMETHODIMP ReadSample(DWORD id, DWORD, DWORD* index, DWORD* flags, LONGLONG* pts, IMFSample** out) override {
        assert(rgb && id == video && !index && !flags && !pts && !out);
        ++reads;
        if (cancel) {
            cancel->request_stop();
            return S_OK;
        }
        if (disconnected) return callback->OnReadSample(E_FAIL, id, MF_SOURCE_READERF_ERROR, 0, nullptr);
        return callback->OnReadSample(S_OK, id, sample ? 0 : MF_SOURCE_READERF_STREAMTICK, time, sample.Get());
    }
    STDMETHODIMP GetStreamSelection(DWORD, BOOL*) override { return E_NOTIMPL; }
    STDMETHODIMP SetCurrentPosition(REFGUID, REFPROPVARIANT) override { return E_NOTIMPL; }
    STDMETHODIMP Flush(DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP GetServiceForStream(DWORD, REFGUID, REFIID, void**) override { return E_NOTIMPL; }
    STDMETHODIMP GetPresentationAttribute(DWORD, REFGUID, PROPVARIANT*) override { return E_NOTIMPL; }
};

ComPtr<FakeReader> connect(Connection& stream) {
    auto fake = Microsoft::WRL::Make<FakeReader>();
    stream.callback = Microsoft::WRL::Make<Callback>();
    fake->callback = stream.callback;
    stream.reader = fake;
    fake->mode(320, 240, 30, 1280);
    fake->mode(640, 480, 15, 2560);
    return fake;
}

void exercise() {
    {
        const auto root = std::filesystem::temp_directory_path() /
                          (L"camera-fake-" + std::to_wstring(GetCurrentProcessId()));
        assert(std::filesystem::create_directory(root));
        const auto path = camera_modes::file(root, L"test-device-one");
        const auto other = camera_modes::file(root, L"test-device-two");
        assert(path != other && path.filename().wstring().size() == 69);
        assert(!camera_modes::known_hd(path));
        Connection stream;
        auto fake = connect(stream);
        fake->mode(640, 480, 30, 2560);
        fake->mode(1280, 720, 30000, 5120, 1001);
        assert(stream.configure({}, path) && stream.width == 640);
        assert(camera_modes::known_hd(path) && !camera_modes::known_hd(other));
        assert(std::filesystem::file_size(path) == camera_modes::hd.size());
        std::ofstream(path, std::ios::app | std::ios::binary) << 'x';
        assert(!camera_modes::known_hd(path));
        std::ofstream(path, std::ios::binary) << "v1:720";
        assert(!camera_modes::known_hd(path));
        camera_modes::save(path, true);
        Connection changed;
        auto lower = connect(changed);
        lower->mode(640, 480, 30, 2560);
        changed.hd = camera_modes::known_hd(path);
        assert(changed.hd && !changed.configure({}, path) && !camera_modes::known_hd(path));
        std::filesystem::remove(path);
        std::filesystem::remove(path.parent_path());
        std::filesystem::remove(root);
        std::puts("camera mode cache OK");
    }
    Connection unsupported;
    auto bad = connect(unsupported);
    assert(!unsupported.configure({}) && !bad->reads);
    // 30 Hz as real cameras state it, and rates that are not.
    struct { UINT32 num, den; bool usable; } rates[] = {{30000, 1001, true}, {10000000, 333333, true}, {25, 1, false}, {60, 1, false}, {24000, 1001, false}};
    for (const auto& rate : rates) {
        Connection stream;
        connect(stream)->mode(1280, 720, rate.num, 5120, rate.den);
        assert(stream.configure({}) == rate.usable);
    }
    ComPtr<Callback> late;
    LONGLONG pts = 0;
    {
        Connection hd;
        hd.hd = true;
        auto input = connect(hd);
        input->mode(640, 480, 30, 2560);
        input->mode(1920, 1080, 30, 7680);
        input->mode(1280, 720, 15, 5120);
        assert(!hd.configure({}) && !input->reads);
        input->mode(1280, 720, 30000, -5136, 1001);
        assert(hd.configure({}));
        input->fill(1280, 720, -5136);
        CameraFrame image;
        assert(hd.next({}, image, pts) && image.width == 1280 && image.height == 720);
        for (unsigned i = 0; i < 1280*720; ++i) {
            const auto p = &image.bgra[4*i];
            assert(p[0] == BYTE(i%1280) && p[1] == BYTE(i/1280) && p[2] == 77 && p[3] == 255);
        }
    }
    {
        Connection stream;
        auto fake = connect(stream);
        late = stream.callback;
        fake->mode(1280, 720, 30, 5120);
        fake->mode(640, 480, 30, -2576);
        assert(stream.configure({}) && stream.width == 640 && stream.stride == -2576);
        CameraFrame frame;
        assert(stream.next({}, frame, pts) && frame.bgra.empty());
        fake->time = 123456;
        fake->fill(640, 480, -2576);
        assert(stream.next({}, frame, pts) && pts == fake->time && frame.duration == 333334);
        assert(frame.width == 640 && frame.height == 480 && frame.bgra.size() == 640*480*4);
        for (unsigned i = 0; i < 640*480; ++i) {
            const auto p = &frame.bgra[4*i];
            assert(p[0] == BYTE(i%640) && p[1] == BYTE(i/640) && p[2] == 77 && p[3] == 255);
        }
        fake->disconnected = true;
        assert(!stream.next({}, frame, pts));
    }
    Connection again;
    auto fake = connect(again);
    fake->mode(1280, 720, 30, 5120);
    assert(again.configure({}));
    check(late->OnReadSample(E_FAIL, video, MF_SOURCE_READERF_ERROR, 0, nullptr));
    assert(!again.callback->done);
    fake->fill(1280, 720, 5120);
    CameraFrame frame;
    assert(again.next({}, frame, pts) && pts == 0);
    assert(frame.bgra[0] == 160 && frame.bgra[1] == 0);
    assert(frame.bgra[4*639] == (1119 & 255) && frame.bgra[4*640*479+1] == (719 & 255));
    auto bytes = frame.video_range();
    assert(bytes.size() == 640*480*3/2 && bytes[0] == 16 + ((66*77 + 25*160 + 128) >> 8));
    fake->fill(1280, 720, 5120, true);
    assert(!again.next({}, frame, pts));
    // An IMF2DBuffer supplies the actual scanline address and pitch,
    // which may differ from the default stride in the media type.
    ComPtr<IMFMediaBuffer> pixels;
    check(MFCreate2DMediaBuffer(1280, 720, MFVideoFormat_RGB32.Data1, TRUE, &pixels));
    ComPtr<IMF2DBuffer2> surface;
    check(pixels.As(&surface));
    BYTE* top;
    LONG pitch;
    check(surface->Lock2D(&top, &pitch));
    assert(pitch < 0);
    for (int y = 0; y < 720; ++y) std::memset(top + y*pitch, y, 1280*4);
    check(surface->Unlock2D());
    check(MFCreateSample(fake->sample.ReleaseAndGetAddressOf()));
    check(fake->sample->AddBuffer(pixels.Get()));
    assert(again.next({}, frame, pts) && frame.bgra[0] == 0 && frame.bgra[4*640*479] == (719 & 255));
    std::stop_source cancel;
    cancel.request_stop();
    assert(!again.next(cancel.get_token(), frame, pts) && fake->reads == 3);
    std::stop_source pending;
    fake->cancel = &pending;
    assert(!again.next(pending.get_token(), frame, pts) && fake->reads == 4);
}
} // namespace
} // namespace ipa

int main() {
    ipa::check(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    ipa::check(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET));
    ipa::exercise();
    ipa::check(MFShutdown());
    CoUninitialize();
    std::puts("fake IMFSourceReader OK");
}
