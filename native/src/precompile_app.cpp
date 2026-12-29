#include "precompile_app.h"
#include "exec.h"
#include "guest_process.h"
#include "macho.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace ipa {
namespace {
using Bytes = std::span<const uint8_t>;

template<typename T>
T read(Bytes data, size_t at) {
    T value{};
    if (at <= data.size() && sizeof(T) <= data.size() - at)
        std::memcpy(&value, data.data() + at, sizeof value);
    return value;
}

bool uleb(Bytes data, size_t& at, uint64_t& value) {
    value = 0;
    for (unsigned shift = 0; shift < 64 && at < data.size(); shift += 7) {
        const auto byte = data[at++];
        if (shift == 63 && byte > 1) break;
        value |= uint64_t(byte & 127) << shift;
        if (!(byte & 128)) return true;
    }
    return false;
}

// Section bounds, not the execute bit of the entire __TEXT segment:
// constants and the Mach header are often mapped executable too.
struct Entries {
    std::map<uint64_t, uint64_t> ranges;
    std::vector<uint64_t> roots;

    bool contains(uint64_t pc) const {
        const auto next = ranges.upper_bound(pc);
        return !(pc & 3) && next != ranges.begin() && pc + 4 <= std::prev(next)->second;
    }

    void collect(const macho::Image& image, uint64_t slide, const std::string& name) {
        // Metadata from this image must not select or split another
        // image's ranges. Merge only after processing its hints.
        Entries local;
        const auto base = image.preferred_base();
        const auto slice = image.file.subspan(image.slice_off, image.slice_size);
        const size_t before = roots.size();
        for (const auto& seg : image.segments) {
            if ((seg.initprot & (kProtExec | kProtWrite)) != kProtExec) continue;
            const auto end = seg.vmaddr + seg.filesize;
            if (seg.sections.empty()) local.ranges[seg.vmaddr + slide] = end + slide;
            for (const auto& sec : seg.sections) {
                if (sec.addr < seg.vmaddr || sec.addr >= end || sec.size > end - sec.addr) continue;
                if (sec.sectname == "__text" || sec.type() == 8 || (sec.flags & 0x80000400u))
                    local.ranges[sec.addr + slide] = sec.addr + slide + sec.size;
            }
        }
        // xnu-10002.81.5 EXTERNAL_HEADERS/mach-o/loader.h:
        // data_in_code_entry.offset is relative to the Mach header.
        // Split the ranges used for both roots and direct successors.
        if (const auto r = image.data_in_code; r.present()) {
            const auto table = slice.subspan(r.off, r.size);
            for (size_t i = 0; i < table.size(); i += 8) {
                const auto offset = read<uint32_t>(table, i);
                const auto length = read<uint16_t>(table, i + 4);
                if (!length || uint64_t(offset) + length > slice.size()) continue;
                const auto start = base + slide + offset;
                auto it = local.ranges.upper_bound(start);
                if (it == local.ranges.begin()) continue;
                --it;
                const auto end = it->second;
                if (start + length > end) continue;
                if (start == it->first) local.ranges.erase(it);
                else it->second = start;
                if (start + length < end) local.ranges.emplace(start + length, end);
            }
        }
        // Repeated pointers (e.g. vtable slots) must not exhaust the
        // root budget of later libraries. One bit per instruction in
        // each populated 256-byte region, released before translation.
        std::unordered_map<uint64_t, uint64_t> marked;
        auto add = [&](uint64_t vm) {
            if (vm < base || vm >= GuestMemory::kAddressLimit || roots.size() >= (3u << 20)) return;
            const auto pc = vm + slide;
            if (!local.contains(pc)) return;
            auto& bits = marked[pc >> 8];
            const auto bit = uint64_t{1} << ((pc >> 2) & 63);
            if (bits & bit) return;
            bits |= bit;
            roots.push_back(pc); // reset FPCR, like a new A64JitState
        };
        auto offset = [&](uint64_t off) {
            if (off < GuestMemory::kAddressLimit) add(base + off);
        };
        if (image.entry_offset) offset(*image.entry_offset);
        if (image.thread_entry) add(*image.thread_entry);
        if (const auto r = image.function_starts; r.present()) {
            const auto data = slice.subspan(r.off, r.size);
            uint64_t delta, pc = base;
            size_t at = 0;
            while (uleb(data, at, delta) && delta && delta < GuestMemory::kAddressLimit - pc)
                add(pc += delta);
        }
        if (const auto r = image.symtab_syms; r.present() && image.nsyms == r.size / 16) {
            const auto data = slice.subspan(r.off, r.size);
            for (size_t at = 0; at < data.size(); at += 16)
                if ((data[at + 4] & 0xee) == 0x0e) add(read<uint64_t>(data, at + 8)); // N_SECT
        }
        // Walk addresses only. Aliases share a node and a malformed cycle
        // must not keep growing symbol names or the traversal stack.
        if (auto r = image.exports_trie.present() ? image.exports_trie : image.exports; r.present()) {
            const auto trie = slice.subspan(r.off, r.size);
            std::vector<size_t> todo{0};
            std::unordered_set<size_t> visited;
            size_t budget = trie.size();
            while (!todo.empty() && budget) {
                size_t at = todo.back();
                todo.pop_back();
                if (!visited.insert(at).second) continue;
                uint64_t len, flags, vm;
                if (!uleb(trie, at, len) || len > trie.size() - at) continue;
                const size_t children = at + len;
                const auto terminal = trie.first(children);
                if (len && uleb(terminal, at, flags) && !(flags & macho::EXPORT_SYMBOL_FLAGS_REEXPORT) &&
                    uleb(terminal, at, vm)) {
                    if (flags & macho::EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE) add(vm);
                    else offset(vm);
                    if ((flags & macho::EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER) && uleb(terminal, at, vm)) offset(vm);
                }
                if (children == trie.size()) continue;
                at = children + 1;
                for (unsigned i = 0; i < trie[children] && budget; ++i) {
                    while (budget && at < trie.size() && trie[at]) { ++at; --budget; }
                    if (!budget || at == trie.size()) break;
                    ++at;
                    --budget;
                    if (!uleb(trie, at, vm)) break;
                    if (vm < trie.size()) todo.push_back(vm);
                }
            }
        }

        // These are hints, never fixups. Try plain pointers and the local
        // target fields of DYLD_CHAINED_PTR_64(_OFFSET) and ARM64E rebases.
        auto pointer = [&](uint64_t raw) {
            if (!raw) return;
            add(raw);
            if (!image.chained_fixups.present()) return;
            if (!(raw >> 63)) {
                add(raw & 0xfffffffffull);
                offset(raw & 0xfffffffffull);
                if (!(raw & (1ull << 62))) offset(raw & 0x7ffffffffffull);
            } else if (!(raw & (1ull << 62))) {
                offset(uint32_t(raw)); // authenticated rebase
            }
        };
        for (const auto& seg : image.segments) {
            for (const auto& sec : seg.sections) {
                if (!sec.offset || sec.offset > slice.size() || sec.size > slice.size() - sec.offset ||
                    sec.addr < seg.vmaddr || sec.addr - seg.vmaddr >= seg.filesize ||
                    sec.size > seg.filesize - (sec.addr - seg.vmaddr) ||
                    sec.offset != seg.fileoff + (sec.addr - seg.vmaddr)) continue;
                const auto data = slice.subspan(sec.offset, sec.size);
                auto relative = [&](size_t field) {
                    const int32_t delta = read<int32_t>(data, field);
                    if (delta) add(sec.addr + field + delta);
                };
                if (sec.type() == macho::S_INIT_FUNC_OFFSETS || sec.sectname == "__init_offsets") {
                    for (size_t i = 0; i + 4 <= data.size(); i += 4) offset(read<uint32_t>(data, i));
                } else if (sec.type() == macho::S_MOD_INIT_FUNC_POINTERS || sec.sectname == "__mod_init_func" ||
                           (seg.name.starts_with("__DATA") && sec.sectname == "__const")) {
                    for (size_t i = 0; i + 8 <= data.size(); i += 8) pointer(read<uint64_t>(data, i));
                } else if (sec.sectname == "__objc_methlist" || sec.sectname == "__objc_const") {
                    // method_list_t: entsizeAndFlags, count, then triples.
                    for (size_t i = 0; i + 8 <= data.size(); i += 4) {
                        const auto flags = read<uint32_t>(data, i);
                        const auto count = read<uint32_t>(data, i + 4);
                        const bool small = (flags >> 31) != 0;
                        const size_t stride = small ? 12 : 24;
                        if ((flags & 0x3ffffffc) != stride || !count || count > (data.size() - i - 8) / stride) continue;
                        for (size_t j = 0; j < count; ++j) {
                            const auto entry = i + 8 + j * stride;
                            if (small) relative(entry + 8);
                            else pointer(read<uint64_t>(data, entry + 16));
                        }
                        i += 4 + count * stride;
                    }
                } else if (sec.sectname.starts_with("__swift5_") || sec.sectname == "__constg_swiftt" ||
                           (sec.sectname == "__const" && seg.name == "__TEXT" &&
                            image.section("__TEXT", "__swift5_types"))) {
                    // Swift relative direct pointers, including descriptor
                    // accessors and vtable implementations in __TEXT,__const.
                    for (size_t i = 0; i + 4 <= data.size(); i += 4) relative(i);
                }
            }
        }
        ranges.merge(local.ranges);
        std::fprintf(stderr, "[install] %s base=%#llx candidates=%zu\n", name.c_str(),
                     (unsigned long long)(base + slide), roots.size() - before);
    }
};

bool library_path(const std::string& path) {
    if (path.ends_with(".dylib")) return true;
    const auto end = path.rfind(".framework/");
    if (end == path.npos) return false;
    const auto start = path.rfind('/', end) + 1;
    return path.substr(end + 11) == path.substr(start, end - start);
}

bool checked_library(Process& p, const macho::Image& image, std::string& error) {
    if (image.filetype != macho::MH_DYLIB || image.encrypted || (image.platform && image.platform != 2)) return false;
    // Same CodeDirectory and ordinary Team ID checks as F_ADDFILESIGS_RETURN
    // and F_CHECK_LV (kernel_files.cpp). Nothing here grants a guest mapping.
    if (!image.code_signature.present()) return p.opts.signature_policy == SignaturePolicy::Development;
    const auto signature = verify_image_signature(image, error, p.opts.signature_policy);
    if (!signature) return false;
    return p.opts.signature_policy == SignaturePolicy::Development ||
           (!signature->team.empty() && p.executable_signature && p.executable_signature->team == signature->team);
}
} // namespace

bool precompile_app(Process& p, GuestThread& thread, const ExecImage& exec,
                    const std::vector<std::string>& inserted, Bytes shim) {
    try {
        const auto main = exec.executable.substr(p.files.bundle_root.size() + 1);
        auto program = p.bundle->view(main);
        if (!program) return false;
        auto parsed = macho::parse(*program, true);
        if (!parsed.image || parsed.image->preferred_base() != exec.header) return false;
        p.translations.begin_install();
        Cpu cpu(p, thread, 0); // constructs the normal UserConfig and shared cache, never calls Run
        if (!p.translations.owns_install_cache()) return false;
        const auto system = p.translations.install_system_locations();
        Entries entries;
        entries.collect(*parsed.image, 0, main);
        using Dependencies = std::vector<macho::DylibRef>;
        auto library = [&](const std::string& name, Bytes bytes, bool collect = true) -> Dependencies {
            auto dylib = macho::parse(bytes, true, std::nullopt, true);
            std::string error;
            uint64_t slide = 0;
            if (!dylib.image || (parsed.image->cpusubtype == macho::kSubArm64E && dylib.image->cpusubtype != macho::kSubArm64E) ||
                !checked_library(p, *dylib.image, error) ||
                !map_install_library(p, cpu, *dylib.image, name, slide, error)) {
                std::fprintf(stderr, "[install] skipped %s: %s\n", name.c_str(),
                             dylib.image ? error.c_str() : dylib.error.c_str());
                return {};
            }
            if (collect) entries.collect(*dylib.image, slide, name);
            return std::move(dylib.image->dylibs);
        };

        // dyld-1122.1.2 JustInTimeLoader::loadDependents maps the immediate
        // dependencies before descending into each child. Reserve inserted
        // libraries first. Late dlopen order is unknown; all addresses are
        // predictions, checked against actual mappings again on first use.
        std::set<std::string> remaining;
        for (const auto& path : p.bundle->list()) {
            if (library_path(path)) remaining.insert(path);
            if (!path.ends_with(".framework/Info.plist")) continue;
            if (auto info = p.bundle->read(path)) {
                const auto binary = read_info_plist(*info)["CFBundleExecutable"];
                if (!binary.empty() && binary.find_first_of("/\\") == binary.npos) {
                    const auto member = path.substr(0, path.rfind('/') + 1) + binary;
                    if (p.bundle->exists(member)) remaining.insert(member);
                }
            }
        }
        std::vector<Dependencies> work;
        // Preserve dyld's reservation and dependencies. Without system
        // history, avoid spending the App's candidate budget on the shim.
        if (!shim.empty()) work.push_back(library("inserted shim", shim, !system.empty()));
        auto visit = [&](const std::string& path) {
            if (auto data = p.bundle->view(path)) work.push_back(library(path, *data));
            remaining.erase(path);
        };
        remaining.insert(inserted.begin(), inserted.end());
        for (const auto& path : inserted)
            if (remaining.contains(path)) visit(path);
        work.push_back(std::move(parsed.image->dylibs));
        while (!work.empty() || !remaining.empty()) {
            if (work.empty()) {
                const auto path = *remaining.begin();
                visit(path);
                continue;
            }
            auto deps = std::move(work.back());
            work.pop_back();
            const auto begin = work.size();
            for (const auto& dep : deps) {
                if (!dep.path.starts_with('@')) continue;
                const auto suffix = dep.path.substr(dep.path.find('/') + 1);
                if (remaining.contains("Frameworks/" + suffix)) visit("Frameworks/" + suffix);
                else if (remaining.contains(suffix)) visit(suffix);
            }
            std::reverse(work.begin() + begin, work.end());
        }
        const bool ok = p.translations.install(entries.roots, system, [&](uint64_t pc) { return entries.contains(pc); });
        if (!ok) std::fprintf(stderr, "[install] incomplete or failed to save translations\n");
        return ok;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[install] stopped: %s\n", e.what());
        return false;
    }
}
} // namespace ipa
