#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ipa {
namespace macho { struct Image; }
enum class SignaturePolicy { Development, Strict };
struct PageMismatch {
    uint32_t directory, first_page, count, page_size;
};
// A FairPlay-protected image that was decrypted outside the device: its
// LC_ENCRYPTION_INFO{,_64} has cryptid 0, and the pages of the encrypted
// range hold plaintext. The CodeDirectory hashes the file as installed, with
// cryptid 1 and those pages encrypted.
struct DecryptedCopy {
    uint64_t cryptid_offset; // slice offset of the cryptid field
    uint64_t start, end;     // cryptoff, cryptoff + cryptsize
};
struct VerifiedCode {
    uint64_t code_limit;
    uint64_t end_offset; // UBC rounds up to the CodeDirectory hash page.
    uint32_t flags;
    uint32_t pages;
    std::string team;
    std::vector<uint8_t> der_entitlements;
    bool has_xml_entitlements = false;
    std::array<uint8_t, 20> cdhash{};
    uint8_t hash_type = 0;
    bool cms_signed = false;
    std::vector<PageMismatch> mismatches;
    std::string identifier; // CodeDirectory.identOffset, from the selected directory
    // Pages of a DecryptedCopy's encrypted range whose plaintext differs
    // from the signed ciphertext (per directory; not in `mismatches`).
    std::vector<PageMismatch> decrypted;
    // F_ADDSIGS authenticates this directory, not the vnode's pages.
    std::vector<uint8_t> detached_directory;
    // Host prediction only. Never substitute this for cdhash in guest APIs.
    // Zero when detached, unverified, or prediction data was unavailable.
    std::array<uint8_t, 20> history_id{};
};

// Darwin errno, or no result if evaluation needs an unimplemented policy.
std::optional<int> check_detached_signature(std::span<const uint8_t> blob, const std::string& static_cache,
    const std::string& cryptex_cache, VerifiedCode& code, std::string& stop);

// Offsets refer to the selected slice, or to one cache backing file.
std::optional<VerifiedCode> verify_code_signature(std::span<const uint8_t> file,
    uint64_t signature_offset, uint64_t signature_size, std::string& error,
    SignaturePolicy policy = SignaturePolicy::Strict, const DecryptedCopy* decrypted = nullptr);
std::optional<VerifiedCode> verify_image_signature(const macho::Image& image, std::string& error,
    SignaturePolicy policy = SignaturePolicy::Strict);
void report_signature_pages(const std::string& path, const VerifiedCode&);
bool matches_sha256(std::span<const uint8_t> bytes, const std::array<uint8_t, 32>& expected);
std::array<uint8_t, 20> sha1(std::span<const uint8_t> bytes);
std::array<uint8_t, 32> sha256(std::span<const uint8_t> bytes);
std::optional<bool> static_trust_member(const std::string& path, const VerifiedCode&, std::string& error);
std::optional<bool> cryptex_trust_member(const std::string& path, const VerifiedCode&, std::string& error);
std::optional<bool> signed_boolean_entitlement(const VerifiedCode&, std::string_view key);
}
