// Self-authored BMP bytes in an empty, explicitly named Windows test folder.
#include "frame_capture_file_win.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using Bytes = std::vector<uint8_t>;
using Path = std::filesystem::path;
constexpr std::array<uint8_t, 54> header{
    0x42,0x4D,62,0,0,0, 0,0,0,0, 54,0,0,0,
    40,0,0,0, 2,0,0,0, 0xFF,0xFF,0xFF,0xFF, 1,0, 32,0, 0,0,0,0,
    8,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
};

void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

Bytes bmp(const Bytes& payload) {
    Bytes out(header.begin(), header.end());
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

Bytes read_owned(const Path& path) {
    std::ifstream file(path, std::ios::binary);
    require(file.is_open(), "cannot open owned fixture for reading");
    const std::istreambuf_iterator<char> start(file), end;
    Bytes bytes(start, end);
    require(!file.bad(), "cannot read owned fixture");
    return bytes;
}

void make_seed(const Path& path, const Bytes& bytes) {
    Microsoft::WRL::Wrappers::FileHandle file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                                          CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    require(file.IsValid(), "cannot create owned seed");
    DWORD wrote = 0;
    require(WriteFile(file.Get(), bytes.data(), static_cast<DWORD>(bytes.size()), &wrote, nullptr) &&
            wrote == bytes.size(), "short owned seed");
}

std::set<Path> manifest(const Path& folder) {
    std::set<Path> items;
    for (const auto& it : std::filesystem::directory_iterator(folder)) items.insert(it.path().filename());
    return items;
}

D3D12_RESOURCE_DESC descriptor(DXGI_FORMAT format) {
    D3D12_RESOURCE_DESC desc{};
    desc.Width = 2;
    desc.Height = 1;
    desc.Format = format;
    return desc;
}

bool absent(const Path& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND;
}

void collision_retry(const Path& folder, const Path& seed, const Bytes& seed_bytes,
                     const Path& retry_leaf, D3D12_RESOURCE_DESC desc,
                     const Bytes& expected_raw, const Bytes& expected_bgra, bool old) {
    const auto before = manifest(folder);
    Bytes raw = expected_raw;
    unsigned writes = 0;
    const auto writer = [&](HANDLE, const void*, DWORD, DWORD*) -> BOOL {
        ++writes;
        return FALSE;
    };
    bool collision = false;
    try {
        ipa::capture_file_detail::write_bmp_exclusive_with(seed, desc, raw, writer);
    } catch (const std::runtime_error& problem) {
        collision = std::string(problem.what()) ==
            "cannot create new capture BMP, Windows error " + std::to_string(ERROR_FILE_EXISTS);
    }
    require(collision && writes == 0 && read_owned(seed) == seed_bytes && manifest(folder) == before,
            "collision modified the owned seed, manifest, or attempted a write");
    require(raw == (old ? expected_bgra : expected_raw), "collision input did not match the expected contract");
    const auto retry = folder / retry_leaf;
    bool invalid = false;
    try {
        // Deliberately don't restore the input, even for the old baseline.
        ipa::write_capture_bmp_exclusive(retry, desc, raw);
    } catch (const std::invalid_argument&) {
        invalid = true;
    }
    const bool fp16 = desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    auto after = before;
    if (old && fp16) {
        require(invalid && absent(retry), "old FP16 did not exhibit the expected size-retry failure");
    } else {
        after.insert(retry_leaf);
        const auto expected = old ? expected_raw : expected_bgra;
        require(!invalid && read_owned(retry) == bmp(expected), "same-vector retry did not match the expected BMP");
    }
    require(read_owned(seed) == seed_bytes && manifest(folder) == after, "retry touched an unexpected owned path");
    std::printf("capture-file-retry: format=%s collision_code=80 write_calls=0 retained_raw=%d retry_size=%d exact_retry=%d\n",
                fp16 ? "fp16" : "rgba8", !old, invalid ? 0 : 62, !old);
}

void reject_bad_preflight(const Path& folder, const Path& seed, const Bytes& seed_bytes) {
    auto desc = descriptor(DXGI_FORMAT_R8G8B8A8_UNORM);
    Bytes short_frame{1,2,3,4,5,6,7};
    const auto original = short_frame;
    const auto before = manifest(folder);
    bool invalid = false;
    try {
        ipa::write_capture_bmp_exclusive(seed, desc, short_frame);
    } catch (const std::invalid_argument&) {
        invalid = true;
    }
    require(invalid && short_frame == original && read_owned(seed) == seed_bytes && manifest(folder) == before,
            "malformed source failed preflight before a colliding open");
}

void throwing_writer(const Path& folder, bool old) {
    const auto leaf = Path(L"throw-on-payload.bmp");
    const auto path = folder / leaf;
    auto expected_manifest = manifest(folder);
    auto desc = descriptor(DXGI_FORMAT_R8G8B8A8_UNORM);
    Bytes raw{1,2,3,4,5,6,7,8};
    unsigned calls = 0;
    bool real_header = false;
    const auto callback = [&](HANDLE file, const void* data, DWORD size, DWORD* wrote) -> BOOL {
        ++calls;
        if (calls == 1 && size == header.size()) {
            const BOOL ok = WriteFile(file, data, size, wrote, nullptr);
            real_header = ok && *wrote == header.size();
            return ok;
        }
        require(calls == 2 && real_header && size == 8, "unexpected throwing fixture call");
        throw std::runtime_error("owned payload callback");
    };
    bool cause = false;
    try {
        ipa::capture_file_detail::write_bmp_exclusive_with(path, desc, raw, callback);
    } catch (const std::runtime_error& problem) {
        cause = std::string_view(problem.what()) == "owned payload callback";
    }
    require(cause && real_header && calls == 2, "owned callback did not reach its configured exception");
    if (old) {
        expected_manifest.insert(leaf);
        require(read_owned(path) == Bytes(header.begin(), header.end()), "baseline partial header not reproduced");
    } else {
        require(absent(path), "throwing callback left an incomplete owned file");
    }
    require(manifest(folder) == expected_manifest, "callback changed an unexpected owned path");
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        require(argc == 3, "pass the fixed owned fixture directory plus old/current mode");
        const auto mode = std::wstring_view(argv[2]);
        require(mode == L"--old" || mode == L"--current", "invalid owned fixture mode");
        const bool old = mode == L"--old";
        const Path folder(argv[1]);
        const DWORD attrib = GetFileAttributesW(folder.c_str());
        require(folder.is_absolute() && folder.filename() == (old ? L"s341-author-retry-before" : L"s341-author-retry-current")
                && attrib != INVALID_FILE_ATTRIBUTES && (attrib & FILE_ATTRIBUTE_DIRECTORY) &&
                !(attrib & FILE_ATTRIBUTE_REPARSE_POINT) && std::filesystem::is_empty(folder),
                "expected a fresh explicitly named owned test directory");
        const auto seed = folder / L"seed.bmp";
        const auto seed_values = bmp({2, 17, 35, 47, 99, 19, 14, 72});
        make_seed(seed, seed_values);
        collision_retry(folder, seed, seed_values, L"retry-rgba.bmp", descriptor(DXGI_FORMAT_R8G8B8A8_UNORM),
                        {0x11,0x47,0xB9,0x80,0xD2,0x6B,0x05,0x37}, {0xB9,0x47,0x11,0x80,0x05,0x6B,0xD2,0x37}, old);
        collision_retry(folder, seed, seed_values, L"retry-fp16.bmp", descriptor(DXGI_FORMAT_R16G16B16A16_FLOAT),
                        {0,0,0,0x38,0,0x3C,0,0x38, 0,0x3C,0,0,0,0x38,0,0},
                        {0xFF,0xBC,0,0x80,0xBC,0,0xFF,0}, old);
        reject_bad_preflight(folder, seed, seed_values);
        throwing_writer(folder, old);
        require(read_owned(seed) == seed_values, "unexpected final owned seed state");
        std::printf("capture-file-retry: baseline=%d seed_exact=1 malformed_before_open=1 callback_cause=1 partial_after_throw=%d\n",
                    old, old);
        return 0;
    } catch (const std::exception& problem) {
        std::fprintf(stderr, "capture-file-retry failed: %s\n", problem.what());
        return 1;
    }
}
