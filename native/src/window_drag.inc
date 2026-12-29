// An export can only consume a real captured mouse stroke that has
// crossed the picture boundary. The guest cannot initiate OLE by itself.
uint64_t DropInbox::export_call(Process& p, uint64_t op, uint64_t argument) {
    std::unique_lock lock(mutex, std::defer_lock);
    if (op == IPADragClaim) {
        lock.lock();
        if (outgoing || !pressed || !subscribed) return 0;
        outgoing = pressed;
        return outgoing;
    }
    IPADropCall call{};
    Bytes data;
    if (!p.mem.read(argument, &call, sizeof call)) return 0;
    if (op == IPADragOffer) { // before the lock: the window never waits for the memory of the App
        if (!call.capacity || call.capacity > 32u << 20) return 0;
        data.resize(size_t(call.capacity));
        if (!p.mem.read(call.bytes, data.data(), data.size())) return 0;
    }
    lock.lock();
    if (!outgoing || call.session != outgoing) return 0;
    if (op == IPADragActive) return pressed == outgoing;
    if (op == IPADragCancel) {
        outgoing = 0;
        export_data.clear();
        return 1;
    }
    if (op != IPADragOffer || pressed != outgoing || !export_data.empty() ||
        (call.index != IPADropText && call.index != IPADropPNG)) return 0;
    if (call.index == IPADropPNG) {
        if (data.size() < 8 || std::memcmp(data.data(), "\x89PNG\r\n\x1a\n", 8)) return 0;
    } else {
        std::string text(reinterpret_cast<const char*>(data.data()), data.size());
        if (text.find('\0') != text.npos || utf8(wide(text)) != text) return 0;
    }
    export_data = std::move(data);
    export_png = call.index == IPADropPNG;
    if (auto window = static_cast<HWND>(p.kernel.text_window.load()))
        PostMessageW(window, drag_ready_message, 0, 0);
    return 1;
}

namespace {
bool publish(IDataObject* object, CLIPFORMAT format, const void* data, size_t length, LONG index = -1) {
    auto spec = format_for(format);
    spec.lindex = index;
    STGMEDIUM medium{};
    medium.tymed = TYMED_HGLOBAL;
    medium.hGlobal = GlobalAlloc(GHND, length); // GlobalSize can include allocator padding
    if (void* dst = GlobalLock(medium.hGlobal)) {
        std::memcpy(dst, data, length);
        GlobalUnlock(medium.hGlobal);
        if (SUCCEEDED(object->SetData(&spec, &medium, TRUE))) return true;
    }
    ReleaseStgMedium(&medium);
    return false;
}

// Virtual files, so no temporary PC path has to outlive DoDragDrop and
// there is never a host file name chosen by the guest.
bool publish_export(IDataObject* object, const Bytes& data, bool png) {
    if (!png) {
        auto text = wide(std::string(reinterpret_cast<const char*>(data.data()), data.size()));
        if (!publish(object, CF_UNICODETEXT, text.c_str(), (text.size() + 1) * sizeof(wchar_t))) return false;
    } else if (!publish(object, CLIPFORMAT(RegisterClipboardFormatW(L"PNG")), data.data(), data.size())) return false;
    FILEGROUPDESCRIPTORW group{};
    group.cItems = 1;
    auto& file = group.fgd[0];
    file.dwFlags = FD_FILESIZE | FD_ATTRIBUTES | FD_UNICODE;
    file.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    file.nFileSizeLow = DWORD(data.size());
    wcscpy_s(file.cFileName, png ? L"Image.png" : L"Text.txt");
    return publish(object, CLIPFORMAT(RegisterClipboardFormatW(L"FileGroupDescriptorW")), &group, sizeof group) &&
           publish(object, CLIPFORMAT(RegisterClipboardFormatW(L"FileContents")), data.data(), data.size(), 0);
}

struct Source final : IDropSource {
    std::atomic<ULONG> refs{1};
    Process* process;
    uint64_t session;
    Source(Process& p, uint64_t id) : process(&p), session(id) {}
    STDMETHODIMP QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        *out = id == IID_IUnknown || id == IID_IDropSource ? static_cast<IDropSource*>(this) : nullptr;
        if (!*out) return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs; }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG left = --refs;
        if (!left) delete this;
        return left;
    }
    STDMETHODIMP QueryContinueDrag(BOOL escape, DWORD buttons) override {
        if (escape || !process || process->exiting) return DRAGDROP_S_CANCEL;
        std::lock_guard lock(process->drops->mutex);
        if (process->drops->outgoing != session) return DRAGDROP_S_CANCEL;
        return buttons & MK_LBUTTON ? S_OK : DRAGDROP_S_DROP;
    }
    STDMETHODIMP GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }
};

bool check_export(IDataObject* object, const Bytes& data, bool png) {
    Medium header;
    if (!header.get(object, CLIPFORMAT(RegisterClipboardFormatW(L"FileGroupDescriptorW")))) return false;
    auto group = header.bytes(4096);
    FILEGROUPDESCRIPTORW descriptor{};
    if (group.size() < sizeof descriptor) return false;
    std::memcpy(&descriptor, group.data(), sizeof descriptor);
    const auto& entry = descriptor.fgd[0];
    if (descriptor.cItems != 1 || entry.nFileSizeHigh || entry.nFileSizeLow != data.size() ||
        std::wcscmp(entry.cFileName, png ? L"Image.png" : L"Text.txt")) return false;
    Medium file;
    if (!file.get(object, CLIPFORMAT(RegisterClipboardFormatW(L"FileContents")), 0)) return false;
    auto copy = file.bytes(max_bytes);
    if (copy.size() < data.size() || !std::equal(data.begin(), data.end(), copy.begin())) return false;
    if (!png && contents(object, {IPADropText, CF_UNICODETEXT, {}}) != data) return false;
    if (png) {
        auto image = contents(object, {IPADropPNG, CLIPFORMAT(RegisterClipboardFormatW(L"PNG")), {}});
        if (image.size() < data.size() || !std::equal(data.begin(), data.end(), image.begin())) return false;
    }
    std::fprintf(stderr, "[drag] virtual file %s %zu bytes\n", png ? "Image.png" : "Text.txt", data.size());
    return true;
}
}

void WindowDrop::button(uint32_t phase) {
    if (!target_ || !target_->process) return;
    auto& p = *target_->process;
    auto& inbox = *p.drops;
    std::unique_lock lock(inbox.mutex);
    if (phase == IPAPointerDown) {
        inbox.pressed = ++inbox.serial;
    } else if (phase != IPAPointerMove) {
        inbox.pressed = 0;
        if (!inbox.outgoing || exporting_) return;
        auto id = std::exchange(inbox.outgoing, 0);
        inbox.export_data.clear();
        Bytes packet;
        append(packet, IPADropEvent{0, id, 0, 0, IPADragEnded, 0});
        inbox.events.push_back(std::move(packet));
        lock.unlock();
        p.kernel.wake_drop();
    }
}

void WindowDrop::outside(void* owner, std::function<void()> cancel) {
    if (!target_ || exporting_ || !target_->process || GetCapture() != owner) return;
    auto& p = *target_->process;
    auto& inbox = *p.drops;
    std::unique_lock lock(inbox.mutex);
    if (!inbox.pressed || inbox.pressed != inbox.outgoing || inbox.export_data.empty() || p.exiting) return;
    if (!p.opts.hide_window && !(GetKeyState(VK_LBUTTON) & 0x8000)) return; // as the messages, also with swapped buttons
    const uint64_t id = inbox.outgoing;
    const bool png = inbox.export_png;
    auto data = std::exchange(inbox.export_data, Bytes{});
    exporting_ = true;
    lock.unlock();
    cancel();
    bool copied = false;
    IDataObject* object = nullptr;
    if (SUCCEEDED(SHCreateDataObject(nullptr, 0, nullptr, nullptr, IID_PPV_ARGS(&object)))) {
        if (publish_export(object, data, png)) {
            auto* source = new Source(p, id);
            if (p.opts.hide_window) {
                if (std::getenv("IPA_TEST_WINDOW_DROP"))
                    copied = source->QueryContinueDrag(FALSE, MK_LBUTTON) == S_OK &&
                             source->QueryContinueDrag(TRUE, MK_LBUTTON) == DRAGDROP_S_CANCEL &&
                             source->QueryContinueDrag(FALSE, 0) == DRAGDROP_S_DROP &&
                             check_export(object, data, png);
            } else {
                DWORD effect = 0;
                copied = DoDragDrop(object, source, DROPEFFECT_COPY, &effect) == DRAGDROP_S_DROP &&
                         effect == DROPEFFECT_COPY;
            }
            source->process = nullptr;
            source->Release();
        }
        object->Release();
    }
    exporting_ = false;
    lock.lock();
    if (inbox.outgoing != id) return;
    inbox.outgoing = 0;
    Bytes packet;
    append(packet, IPADropEvent{0, id, 0, 0, IPADragEnded, uint32_t(copied)});
    inbox.events.push_back(std::move(packet));
    lock.unlock();
    p.kernel.wake_drop();
}
