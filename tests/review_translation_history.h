// Host-only checks for the identity and VM inputs to timeline prediction.
#include "code_signature.h"
#include "guest_memory.h"
#include <algorithm>
#include <chrono>
#include <stdexcept>

static void require_history(bool ok) {
    if (!ok) throw std::runtime_error("translation history check failed");
}

static void review_history_inputs() {
    using namespace ipa;
    // Two synthetic plaintexts with the same signed directory. This is an
    // in-memory input to verify_code_signature, not a Mach-O or a bundle.
    constexpr size_t page = 4096, cd = 2 * page, bytes = 48 + 2 * 32;
    std::vector<uint8_t> file(cd + bytes);
    auto field = [&](unsigned offset, uint32_t value) {
        for (unsigned i = 0; i < 4; ++i) file[cd + offset + i] = uint8_t(value >> (24 - 8 * i));
    };
    field(0, 0xfade0c02);
    field(4, bytes);
    field(8, 0x20000);
    field(12, 2);
    field(16, 48);
    field(20, 44);
    field(28, 2);
    field(32, cd);
    file[cd + 36] = 32;
    file[cd + 37] = 2;
    file[cd + 39] = 12;
    file[cd + 44] = 'a';
    for (size_t i = 0; i < 2; ++i) {
        auto hash = sha256({file.data() + page * i, page});
        std::copy(hash.begin(), hash.end(), file.begin() + cd + 48 + i * 32);
    }
    std::string error;
    const auto plain = verify_code_signature(file, cd, bytes, error);
    require_history(plain && plain->cdhash == plain->history_id);
    const DecryptedCopy copy{16, page, cd};
    file[page] = 1;
    const auto a = verify_code_signature(file, cd, bytes, error, SignaturePolicy::Development, &copy);
    file[page] = 2;
    const auto b = verify_code_signature(file, cd, bytes, error, SignaturePolicy::Development, &copy);
    require_history(a && b && a->mismatches.empty() && b->mismatches.empty() &&
                    a->cdhash == b->cdhash && a->history_id != b->history_id);
    const auto bad = verify_code_signature(file, cd, bytes, error, SignaturePolicy::Development);
    require_history(bad && !bad->mismatches.empty() && bad->history_id == std::array<uint8_t, 20>{});

    auto memory = std::make_unique<GuestMemory>();
    constexpr uint64_t size = 1 << 20, address = 0x100000000;
    constexpr int rw = kProtRead | kProtWrite, rx = kProtRead | kProtExec;
    auto data = std::make_shared<std::vector<uint8_t>>(size, 0x12);
    const auto version = memory->map_version();
    require_history(memory->map(address, size, rw, "mmap:/A"));
    require_history(memory->defer_file_copy(address, size, std::shared_ptr<const uint8_t>(data, data->data()), 0, size));
    require_history(memory->protect(address, size, rx));
    require_history(memory->lock_map_version(version + 3).owns_lock());
    uint32_t word = 0;
    const auto before = memory->residency(address, GuestMemory::kPage);
    require_history(before && before->front() == 0);
    require_history(!memory->fetch_image_instructions(address, &word, 1, "mmap:/A"));
    require_history(before == memory->residency(address, GuestMemory::kPage));
    require_history(memory->fetch_instructions(address, &word, 1) && word == 0x12121212);
    require_history(memory->fetch_image_instructions(address, &word, 1, "mmap:/A"));
    require_history(!memory->fetch_image_instructions(address, &word, 1, "mmap:/B"));
    require_history(memory->unmap(address, size) && memory->map(address, size, rx, "mmap:/A"));
    require_history(!memory->lock_map_version(version + 3).owns_lock());
    std::puts("identity, residency and remap checks passed");
    require_history(memory->unmap(address, size));
    // Isolate VM registration and invalidation. No file lookup, callback
    // capture, translation or disk access in this synthetic map loop.
    for (int round = 0; round < 4; ++round) {
        for (bool track : {false, true}) {
            Translations history;
            memory->executable_removed = [&](uint64_t start, uint64_t bytes) { history.invalidate(start, bytes); };
            constexpr auto n = GuestMemory::kPage;
            const auto start = std::chrono::steady_clock::now();
            for (unsigned i = 0; i < 512; ++i) {
                const auto expected = track ? memory->map_version() + 2 : 0;
                require_history(memory->map(address, n, rw, "mmap:/A"));
                require_history(memory->protect(address, n, rx));
                if (track) {
                    auto stable = memory->lock_map_version(expected);
                    require_history(stable.owns_lock());
                    history.track_image(address, n, {1}, i * n);
                }
                require_history(memory->unmap(address, n));
            }
            const auto end = std::chrono::steady_clock::now();
            for (unsigned i = 0; i < 16384; ++i) history.invalidate(address + size, 64);
            const auto done = std::chrono::steady_clock::now();
            memory->executable_removed = {};
            std::printf("tracking=%d map_unmap_ns=%.1f invalidate_ns=%.1f\n", int(track),
                        std::chrono::duration<double, std::nano>(end - start).count() / 512,
                        std::chrono::duration<double, std::nano>(done - end).count() / 16384);
        }
    }
}
