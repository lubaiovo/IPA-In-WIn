#include "window_drop.h"
#include "alert.h"
#include "guest_process.h"
#include "file_picker.h"
#include "host_names.h"
#include "render_window.h"
#define NOMINMAX
#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>

namespace ipa {
bool unpack_dib(const std::vector<uint8_t>&, Kernel::CopiedPicture&); // window_input.cpp

bool Kernel::subscribe_drop(uint32_t name) {
    std::lock_guard lock(mutex_);
    auto* e = entry(name);
    if (!e || !e->receive || !e->port || e->port->receiver != this) return false;
    drop_port_ = e->port;
    return true;
}

void Kernel::wake_drop() {
    std::lock_guard lock(mutex_);
    auto port = drop_port_.lock();
    if (port && port->active && port->receiver == this && !process_.exiting) wake_input_port(*port, "drop");
}

namespace {
using Bytes = std::vector<uint8_t>;
constexpr size_t max_bytes = 64u << 20;
constexpr size_t max_transfers = 16; // drops of which the App still has a provider

struct Representation {
    uint32_t kind;
    CLIPFORMAT format;
    Bytes data;
};

FORMATETC format_for(CLIPFORMAT id) {
    return {id, nullptr, DVASPECT_CONTENT, -1, DWORD(id == CF_BITMAP ? TYMED_GDI : TYMED_HGLOBAL)};
}

struct Medium {
    STGMEDIUM value{};
    bool owned = false;
    ~Medium() { if (owned) ReleaseStgMedium(&value); }
    bool get(IDataObject* object, CLIPFORMAT id, LONG index = -1) {
        auto format = format_for(id);
        format.lindex = index;
        const auto expected = format.tymed;
        // GetData transfers ownership only on success. Even an unexpected
        // medium must then be released, on this apartment.
        if (object->GetData(&format, &value) != S_OK) return false;
        owned = true;
        return value.tymed == expected && value.hGlobal;
    }
    Bytes bytes(size_t limit) const {
        size_t count = GlobalSize(value.hGlobal);
        if (!count || count > limit) return {};
        Bytes result(count);
        void* data = GlobalLock(value.hGlobal);
        if (!data) return {};
        std::memcpy(result.data(), data, count);
        GlobalUnlock(value.hGlobal);
        return result;
    }
};

// Bound both the list and the individual names before passing anything to
// the filesystem. Shell HDROPs on Windows are normally Unicode.
std::vector<std::wstring> paths(IDataObject* object) {
    Medium medium;
    if (!medium.get(object, CF_HDROP)) return {};
    auto bytes = medium.bytes(4u << 20);
    DROPFILES head{};
    if (bytes.size() < sizeof head) return {};
    std::memcpy(&head, bytes.data(), sizeof head);
    if (head.pFiles < sizeof head || head.pFiles >= bytes.size() || (head.fWide && (head.pFiles & 1))) return {};
    std::vector<std::wstring> result;
    for (size_t pos = head.pFiles; pos < bytes.size();) {
        std::wstring name;
        if (head.fWide) {
            auto start = reinterpret_cast<const wchar_t*>(bytes.data() + pos);
            auto end = start + (bytes.size() - pos) / 2;
            auto zero = std::find(start, end, L'\0');
            if (zero == end) return {};
            name.assign(start, zero);
            pos += (name.size() + 1) * 2;
        } else {
            auto start = reinterpret_cast<const char*>(bytes.data() + pos);
            auto end = start + (bytes.size() - pos);
            auto zero = std::find(start, end, '\0');
            if (zero == end) return {};
            if (zero != start) {
                int size = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, start, int(zero - start), nullptr, 0);
                if (!size) return {};
                name.resize(size);
                if (!MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, start, int(zero - start), name.data(), size)) return {};
            }
            pos += zero - start + 1;
        }
        if (name.empty()) return result;
        if (result.size() >= 1024 || name.size() >= 32768) return {};
        result.push_back(std::move(name));
    }
    return {};
}

Bytes bitmap(Medium& medium) {
    Kernel::CopiedPicture picture;
    if (medium.value.tymed == TYMED_GDI) {
        BITMAP bm{};
        if (!GetObjectW(medium.value.hBitmap, sizeof bm, &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0 ||
            uint64_t(bm.bmWidth) * bm.bmHeight > max_bytes / 4) return {};
        picture.width = bm.bmWidth;
        picture.height = bm.bmHeight;
        picture.pixels.resize(size_t(bm.bmWidth) * bm.bmHeight * 4);
        BITMAPINFO info{};
        info.bmiHeader = {sizeof(BITMAPINFOHEADER), bm.bmWidth, -bm.bmHeight, 1, 32, BI_RGB};
        auto dc = CreateCompatibleDC(nullptr);
        if (!dc) return {};
        int got = GetDIBits(dc, medium.value.hBitmap, 0, bm.bmHeight, picture.pixels.data(), &info, DIB_RGB_COLORS);
        DeleteDC(dc);
        if (got != bm.bmHeight) return {};
    } else {
        // A few compressed bytes can stand for a picture of any size: look before it is unpacked.
        const auto dib = medium.bytes(max_bytes);
        BITMAPINFOHEADER head;
        if (dib.size() < sizeof head) return {};
        std::memcpy(&head, dib.data(), sizeof head);
        if (head.biWidth <= 0 || uint64_t(head.biWidth) * uint64_t(std::abs(int64_t(head.biHeight))) > max_bytes / 4 ||
            !unpack_dib(dib, picture)) return {};
    }
    // The clipboard decoder returns top-down BGRX. Give ImageIO a BMP.
    BITMAPINFOHEADER info{sizeof info, LONG(picture.width), -LONG(picture.height), 1, 32, BI_RGB};
    BITMAPFILEHEADER file{};
    file.bfType = 0x4d42;
    file.bfOffBits = sizeof file + sizeof info;
    file.bfSize = file.bfOffBits + DWORD(picture.pixels.size());
    Bytes result(file.bfSize);
    std::memcpy(result.data(), &file, sizeof file);
    std::memcpy(result.data() + sizeof file, &info, sizeof info);
    std::memcpy(result.data() + file.bfOffBits, picture.pixels.data(), picture.pixels.size());
    return result;
}

Bytes contents(IDataObject* object, const Representation& rep) {
    Medium medium;
    if (!medium.get(object, rep.format)) return {};
    if (rep.kind == IPADropBMP) return bitmap(medium);
    auto data = medium.bytes(max_bytes);
    if (data.empty()) return {};
    if (rep.kind == IPADropPNG) {
        if (data.size() < 8 || std::memcmp(data.data(), "\x89PNG\r\n\x1a\n", 8)) return {};
        return data;
    }
    if (rep.kind == IPADropHTML) {
        // CF_HTML offsets count UTF-8 bytes from the beginning of the header.
        std::string_view html(reinterpret_cast<const char*>(data.data()), data.size());
        auto offset = [&](std::string_view key) -> size_t {
            auto at = html.substr(0, 4096).find(key);
            if (at == html.npos) return html.npos;
            at += key.size();
            while (at < html.size() && html[at] == ' ') ++at;
            size_t result = 0;
            auto [p, ec] = std::from_chars(html.data() + at, html.data() + html.size(), result);
            return ec == std::errc{} ? result : html.npos;
        };
        auto start = offset("StartFragment:"), end = offset("EndFragment:");
        if (start >= end || end > data.size()) return {};
        return Bytes(data.begin() + start, data.begin() + end);
    }
    auto begin = reinterpret_cast<const wchar_t*>(data.data());
    auto end = begin + data.size() / 2;
    auto zero = std::find(begin, end, L'\0');
    if (zero == end || zero == begin) return {};
    auto text = utf8(std::wstring(begin, zero));
    if (rep.kind == IPADropURL && _strnicmp(text.c_str(), "https://", 8) && _strnicmp(text.c_str(), "http://", 7))
        return {};
    return Bytes(text.begin(), text.end());
}

template<typename T> void append(Bytes& out, const T& item) {
    const auto* data = reinterpret_cast<const uint8_t*>(&item);
    out.insert(out.end(), data, data + sizeof item);
}
}

// Does not change any more once the App has it: any of its threads may read.
struct DropContents {
    std::vector<std::wstring> selection;
    std::vector<DroppedFile> files;
    std::vector<Representation> formats;

    bool offer(Process& p, IDataObject* object) {
        auto offered = [&](CLIPFORMAT id) {
            auto format = format_for(id);
            return id && object->QueryGetData(&format) == S_OK;
        };
        if (offered(CF_HDROP)) {
            selection = paths(object);
            for (const auto& name : selection) {
                DropProblem problem;
                if (open_dropped(p, name, files, problem)) continue;
                std::fprintf(stderr, "[drop] refused: %s\n", utf8(problem.text()).c_str());
                return false;
            }
            if (files.empty()) std::fprintf(stderr, "[drop] refused: a list of files that cannot be read, or of more than 1024\n");
            return !files.empty();
        }
        auto add = [&](uint32_t kind, UINT id) {
            if (!offered(CLIPFORMAT(id))) return false;
            formats.push_back({kind, CLIPFORMAT(id), {}});
            return true;
        };
        if (!add(IPADropPNG, RegisterClipboardFormatW(L"PNG")) && !add(IPADropBMP, CF_DIBV5) && !add(IPADropBMP, CF_DIB))
            add(IPADropBMP, CF_BITMAP);
        add(IPADropURL, RegisterClipboardFormatW(L"UniformResourceLocatorW"));
        add(IPADropHTML, RegisterClipboardFormatW(L"HTML Format"));
        add(IPADropText, CF_UNICODETEXT);
        return !formats.empty();
    }

    // The button is up: what is in the folders, and the bytes of what is not a file.
    bool collect(Process& p, IDataObject* object, DropProblem& problem) {
        if (!files.empty()) {
            if (selection != paths(object) || !confirm_dropped(p, selection, files, problem) ||
                !expand_dropped(p, files, problem)) return false;
            // All descendants now have handles of their own.
            for (auto& file : files) if (file.directory) file.handle.reset();
            return true;
        }
        size_t total = 0;
        for (auto& rep : formats) {
            rep.data = contents(object, rep);
            if (total + rep.data.size() > max_bytes) rep.data = {}; // the others may do without it
            total += rep.data.size();
        }
        std::erase_if(formats, [](auto& rep) { return rep.data.empty(); });
        return !formats.empty();
    }

    Bytes packet(IPADropEvent event) const {
        Bytes result;
        if (event.phase != IPADropLeave) event.count = uint32_t(files.size() + formats.size());
        append(result, event);
        if (!event.count) return result;
        for (const auto& f : files) {
            const bool full = event.phase == IPADropPerform;
            auto dot = f.name.rfind('.');
            std::string name = full ? f.name : !f.directory && dot != f.name.npos && dot ? f.name.substr(dot) : "";
            append(result, IPADropEntry{uint32_t(f.directory ? IPADropFolder : IPADropFile), uint32_t(name.size()),
                                       full ? f.size : 0, full ? f.modified : 0, f.parent});
            result.insert(result.end(), name.begin(), name.end());
            result.resize((result.size() + 7) & ~size_t(7));
        }
        for (const auto& rep : formats) append(result, IPADropEntry{rep.kind, 0, rep.data.size()});
        return result;
    }

    int64_t read(Process& p, const IPADropCall& call) const {
        if (call.index >= files.size() + formats.size() || !call.capacity || call.capacity > 1u << 20) return -22;
        if (!files.empty()) {
            const auto& file = files[size_t(call.index)];
            if (file.directory) return -21;
            if (call.offset >= file.size) return 0;
            Bytes buffer(size_t(std::min(file.size - call.offset, call.capacity)));
            OVERLAPPED at{};
            at.Offset = DWORD(call.offset);
            at.OffsetHigh = DWORD(call.offset >> 32);
            DWORD count = 0;
            // Nothing before the size it had: somebody has shortened it since, and half a file is no copy.
            if (!ReadFile(file.handle.get(), buffer.data(), DWORD(buffer.size()), &count, &at) || !count) return -5;
            return p.mem.write(call.bytes, buffer.data(), count) ? int64_t(count) : -14;
        }
        const auto& data = formats[size_t(call.index)].data;
        if (call.offset >= data.size()) return 0;
        const size_t count = size_t(std::min<uint64_t>(data.size() - call.offset, call.capacity));
        return p.mem.write(call.bytes, data.data() + call.offset, count) ? int64_t(count) : -14;
    }
};

uint64_t DropInbox::call(Process& p, uint64_t op, uint64_t argument) {
    if (op >= IPADragClaim && op <= IPADragActive) return export_call(p, op, argument);
    if (op == IPADropSubscribe) {
        if (!p.kernel.subscribe_drop(uint32_t(argument))) return 0;
        subscribed = true;
        return IPA_DROP_TAG;
    }
    IPADropCall request{};
    if (!subscribed || !p.mem.read(argument, &request, sizeof request)) return 0;
    std::unique_lock lock(mutex);
    switch (op) {
    case IPADropNext: {
        if (events.empty()) return 0;
        const size_t size = events.front().size();
        if (size > request.capacity) return size;
        const auto packet = std::move(events.front());
        events.pop_front();
        lock.unlock(); // the window never waits for the memory of the App
        return p.mem.write(request.bytes, packet.data(), size) ? size : 0;
    }
    case IPADropReply:
        if (!pending || request.session != session || request.index <= answered || request.index > pending) return 0;
        accepted = !!request.capacity;
        answered = request.index;
        if (replied) SetEvent(replied);
        return 1;
    case IPADropRead:
    case IPADropRelease: {
        const auto it = transfers.find(request.session);
        if (it == transfers.end()) return uint64_t(-2);
        const auto contents = it->second;
        if (op == IPADropRelease) transfers.erase(it);
        lock.unlock();
        return op == IPADropRead ? uint64_t(contents->read(p, request)) : 0;
    }
    }
    return uint64_t(-22);
}

namespace {
// Windows only tells the source that nothing was dropped. Why, is for the user.
void tell_refused(Process& p, const DropProblem& problem) {
    const auto text = problem.text();
    std::fprintf(stderr, "[drop] not taken: %s\n", utf8(text).c_str());
    const auto& alerts = p.kernel.domain().alerts;
    if (!alerts || !alerts->asks_user()) return;
    Alert::Page page;
    page.heading = chinese() ? L"没有拖入应用" : L"The App did not get this";
    page.message = text;
    page.buttons = {chinese() ? L"好" : L"OK"};
    page.escape = 0;
    alerts->show(std::move(page), [](int) -> std::optional<Alert::Page> { return {}; });
}
}

struct WindowDrop::Target final : IDropTarget {
    std::atomic<ULONG> refs{1};
    Process* process;
    HWND picture;
    std::shared_ptr<DropContents> offer;
    IPADropEvent event{};
    HANDLE replied;
    bool busy = false;

    Target(Process& p, HWND window, HANDLE reply) : process(&p), picture(window), replied(reply) {}
    STDMETHODIMP QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != IID_IUnknown && id != IID_IDropTarget) return E_NOINTERFACE;
        *out = static_cast<IDropTarget*>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs; }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG left = --refs;
        if (!left) delete this;
        return left;
    }

    // No guest or OLE call with the inbox locked. A Mach wake covers all
    // pending packets. A busy App needs only the last hover at release.
    bool post(uint32_t phase) {
        auto& inbox = *process->drops;
        std::unique_lock lock(inbox.mutex);
        event.phase = phase;
        event.sequence = ++inbox.serial;
        if (!event.session) {
            event.session = event.sequence;
            inbox.session = event.session;
            inbox.answered = event.sequence - 1;
            inbox.accepted = false;
        }
        if (phase == IPADropPerform) {
            if (inbox.transfers.size() >= max_transfers) return false;
            inbox.transfers.emplace(event.session, offer);
        }
        const bool wake = inbox.events.empty();
        if (!wake) {
            IPADropEvent tail;
            std::memcpy(&tail, inbox.events.back().data(), sizeof tail);
            if (tail.session == event.session && tail.phase == IPADropHover) inbox.events.pop_back();
        }
        inbox.events.push_back(offer->packet(event));
        inbox.pending = phase == IPADropHover ? event.sequence : 0;
        lock.unlock();
        if (wake) process->kernel.wake_drop();
        return true;
    }

    // Until the App has answered the last hover. Its threads send messages to this window, also under locks that the
    // main thread needs for the answer (RenderWindow::fit_drawable and turn), so the wait has to take them.
    bool wait(std::chrono::milliseconds limit) {
        const auto end = std::chrono::steady_clock::now() + limit;
        for (;;) {
            {
                std::lock_guard lock(process->drops->mutex);
                if (process->drops->answered == event.sequence) return true;
            }
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
            if (left <= 0 || process->exiting) return false;
            if (MsgWaitForMultipleObjectsEx(1, &replied, DWORD(std::min<int64_t>(left, 50)), QS_SENDMESSAGE,
                                            MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0 + 1) {
                MSG none;
                PeekMessageW(&none, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
            }
        }
    }
    void leave() {
        if (offer && event.session && process && !process->exiting) post(IPADropLeave);
        offer.reset();
        event = {};
    }

    // What the App said last holds while the mouse moves on: a busy App is some answers behind, and Windows drops
    // nothing on a target that did not accept the last DragOver. The drop itself needs the answer for its place.
    bool hover(POINTL point, bool final) {
        POINT at{point.x, point.y};
        RECT area{};
        if (!offer || process->exiting || !ScreenToClient(picture, &at) ||
            !GetClientRect(picture, &area) || !PtInRect(&area, at)) return false;
        const double x = double(at.x) / area.right, y = double(at.y) / area.bottom;
        const bool moved = !event.session || x != event.x || y != event.y;
        event.x = x;
        event.y = y;
        auto& inbox = *process->drops;
        bool waiting;
        {
            std::lock_guard lock(inbox.mutex);
            waiting = !moved && inbox.pending == event.sequence && inbox.answered != event.sequence;
        }
        if (!waiting) post(IPADropHover);
        const bool answered = wait(std::chrono::milliseconds(final ? 1500 : 16));
        if (final && !answered) std::fprintf(stderr, "[drop] the App did not answer in time\n");
        std::lock_guard lock(inbox.mutex);
        return inbox.accepted && (answered || !final) && !process->exiting;
    }

    HRESULT update(IDataObject* object, POINTL point, DWORD* effect, bool enter, bool drop) {
        if (!effect) return E_POINTER;
        const bool copy = (*effect & DROPEFFECT_COPY) != 0;
        *effect = DROPEFFECT_NONE;
        if (busy || !process) return S_OK;
        busy = true;
        try {
            if (enter) leave();
            if (copy && !process->exiting && process->drops->subscribed &&
                !GetPropW(picture, L"IPAWorkbench.Launching")) {
                if (enter && object) {
                    auto data = std::make_shared<DropContents>();
                    bool room;
                    {
                        std::lock_guard lock(process->drops->mutex);
                        room = process->drops->events.size() < 32 && process->drops->transfers.size() < max_transfers;
                    }
                    if (!room) std::fprintf(stderr, "[drop] refused: the App still holds what was dropped before\n");
                    else if (data->offer(*process, object)) offer = std::move(data);
                }
                if (hover(point, drop)) {
                    if (!drop) *effect = DROPEFFECT_COPY;
                    else if (DropProblem problem; object && !offer->collect(*process, object, problem)) {
                        tell_refused(*process, problem);
                    } else if (object && !process->exiting && post(IPADropPerform)) {
                        *effect = DROPEFFECT_COPY;
                        offer.reset();
                    }
                }
            }
            if (drop) leave();
        } catch (...) {
            *effect = DROPEFFECT_NONE;
            try { leave(); } catch (...) { offer.reset(); }
        }
        busy = false;
        return S_OK;
    }
    STDMETHODIMP DragEnter(IDataObject* object, DWORD, POINTL point, DWORD* effect) override {
        return update(object, point, effect, true, false);
    }
    STDMETHODIMP DragOver(DWORD, POINTL point, DWORD* effect) override {
        return update(nullptr, point, effect, false, false);
    }
    STDMETHODIMP DragLeave() override {
        if (!busy) {
            try { leave(); } catch (...) { offer.reset(); }
        }
        return S_OK;
    }
    STDMETHODIMP Drop(IDataObject* object, DWORD, POINTL point, DWORD* effect) override {
        return update(object, point, effect, false, true);
    }
};

WindowDrop::WindowDrop(Process& p, void* picture) {
    initialized_ = SUCCEEDED(OleInitialize(nullptr));
    if (!initialized_) return;
    replied_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!replied_) return;
    auto* target = new Target(p, static_cast<HWND>(picture), replied_);
    if (const HRESULT failed = RegisterDragDrop(target->picture, target); SUCCEEDED(failed)) {
        target_ = target;
        std::lock_guard lock(p.drops->mutex);
        p.drops->replied = replied_;
    } else {
        std::fprintf(stderr, "[drop] Windows did not register the window: 0x%08lx\n", static_cast<unsigned long>(failed));
        target->Release();
    }
}

WindowDrop::~WindowDrop() {
    if (target_) {
        {
            std::lock_guard lock(target_->process->drops->mutex);
            target_->process->drops->replied = nullptr;
        }
        target_->process = nullptr;
        RevokeDragDrop(target_->picture);
        target_->Release();
    }
    if (replied_) CloseHandle(replied_);
    if (initialized_) OleUninitialize();
}

// Hidden-window diagnostic only, explicitly opted in by the runner's
// parent. Use a shell IDataObject and the registered target on its STA.
// Never consult the clipboard, send input, or move the system cursor.
intptr_t WindowDrop::simulate(uintptr_t data) {
    const auto* msg = reinterpret_cast<const COPYDATASTRUCT*>(data);
    if (!target_ || !msg || !msg->lpData || msg->cbData < 12 || msg->cbData > 4u << 20 ||
        msg->dwData != IPA_DROP_TAG || !std::getenv("IPA_TEST_WINDOW_DROP")) return 0;
    auto* bytes = static_cast<const uint8_t*>(msg->lpData);
    uint32_t fields[3];
    std::memcpy(fields, bytes, sizeof fields);
    RECT rect{};
    GetClientRect(target_->picture, &rect);
    POINT at{MulDiv(int(fields[1]), rect.right, 10000), MulDiv(int(fields[2]), rect.bottom, 10000)};
    ClientToScreen(target_->picture, &at);
    POINTL point{at.x, at.y};
    DWORD effect = DROPEFFECT_COPY;
    const uint32_t phase = fields[0] >> 16;
    if (phase == 2) target_->DragOver(0, point, &effect);
    else if (phase == 4) {
        target_->DragLeave();
        effect = DROPEFFECT_NONE;
    } else {
        IDataObject* object = nullptr;
        if (FAILED(SHCreateDataObject(nullptr, 0, nullptr, nullptr, IID_PPV_ARGS(&object)))) return 0;
        auto format = format_for(CLIPFORMAT(fields[0]));
        STGMEDIUM medium{};
        medium.tymed = TYMED_HGLOBAL;
        medium.hGlobal = GlobalAlloc(GHND, msg->cbData - 12);
        void* dest = GlobalLock(medium.hGlobal);
        if (dest) {
            std::memcpy(dest, bytes + 12, msg->cbData - 12);
            GlobalUnlock(medium.hGlobal);
        }
        if (!dest || format.tymed != TYMED_HGLOBAL || FAILED(object->SetData(&format, &medium, TRUE))) {
            ReleaseStgMedium(&medium);
            object->Release();
            return 0;
        }
        if (phase == 1) target_->DragEnter(object, MK_LBUTTON, point, &effect);
        else target_->Drop(object, 0, point, &effect);
        object->Release();
    }
    return effect == DROPEFFECT_COPY ? 2 : 1;
}
#include "window_drag.inc"
} // namespace ipa
