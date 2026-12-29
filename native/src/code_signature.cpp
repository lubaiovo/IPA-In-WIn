#include "code_signature.h"
#include "cms_agility.h"
#include "macho.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <cstdio>
#include <map>
#include <stdexcept>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>
#else
#include <openssl/evp.h>
#include <openssl/cms.h>
#include <openssl/x509.h>
#endif

namespace ipa {
namespace {
using Bytes = std::span<const uint8_t>;

// xnu-10002.81.5 osfmk/kern/cs_blobs.h: all blob fields are big endian.
uint32_t be32(Bytes b, size_t at) {
    return uint32_t(b[at]) << 24 | uint32_t(b[at+1]) << 16 | uint32_t(b[at+2]) << 8 | b[at+3];
}
// Mach-O headers and load commands are little endian.
uint32_t le32(Bytes b, size_t at) {
    return uint32_t(b[at+3]) << 24 | uint32_t(b[at+2]) << 16 | uint32_t(b[at+1]) << 8 | b[at];
}
constexpr uint32_t directory_magic = 0xfade0c02, signature_magic = 0xfade0cc0;

#ifdef _WIN32
bool signed_attributes(Bytes cms, CmsAgility& attrs) {
    const auto msg = CryptMsgOpenToDecode(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, 0, 0, nullptr, nullptr);
    if (!msg) return false;
    DWORD count = 0, size = sizeof count;
    bool ok = CryptMsgUpdate(msg, cms.data(), DWORD(cms.size()), TRUE) &&
        CryptMsgGetParam(msg, CMSG_SIGNER_COUNT_PARAM, 0, &count, &size) && count == 1 &&
        CryptMsgGetParam(msg, CMSG_SIGNER_INFO_PARAM, 0, nullptr, &size);
    std::vector<uint8_t> storage(size);
    if (ok) ok = CryptMsgGetParam(msg, CMSG_SIGNER_INFO_PARAM, 0, storage.data(), &size) != FALSE;
    if (ok && size >= sizeof(CMSG_SIGNER_INFO)) {
        const auto& list = reinterpret_cast<const CMSG_SIGNER_INFO*>(storage.data())->AuthAttrs;
        for (DWORD i = 0; ok && i < list.cAttr; ++i) {
            const auto& a = list.rgAttr[i];
            if (!CmsAgility::recognizes(a.pszObjId)) continue;
            std::vector<std::vector<uint8_t>> values;
            for (DWORD j = 0; j < a.cValue; ++j) {
                const auto& v = a.rgValue[j];
                if (!v.cbData) { ok = false; break; }
                values.emplace_back(v.pbData, v.pbData + v.cbData);
            }
            ok = ok && attrs.collect(a.pszObjId, values);
        }
    } else ok = false;
    CryptMsgClose(msg);
    return ok;
}
#else
bool signed_attributes(CMS_ContentInfo* message, CmsAgility& attrs) {
    auto* signers = CMS_get0_SignerInfos(message);
    if (!signers || sk_CMS_SignerInfo_num(signers) != 1) return false;
    auto* signer = sk_CMS_SignerInfo_value(signers, 0);
    for (int i = 0; i < CMS_signed_get_attr_count(signer); ++i) {
        auto* a = CMS_signed_get_attr(signer, i);
        char oid[80];
        const int len = OBJ_obj2txt(oid, sizeof oid, X509_ATTRIBUTE_get0_object(a), 1);
        if (len <= 0 || len >= int(sizeof oid) || !CmsAgility::recognizes(oid)) continue;
        std::vector<std::vector<uint8_t>> values;
        for (int j = 0; j < X509_ATTRIBUTE_count(a); ++j) {
            const auto* type = X509_ATTRIBUTE_get0_type(a, j);
            const auto size = i2d_ASN1_TYPE(type, nullptr);
            if (size <= 0) return false;
            auto& der = values.emplace_back(size_t(size));
            unsigned char* cursor = der.data();
            if (i2d_ASN1_TYPE(type, &cursor) != size) return false;
        }
        if (!attrs.collect(oid, values)) return false;
    }
    return true;
}
#endif

// Verify the CMS signer over the primary CodeDirectory. Trust-chain
// evaluation is outside the selected verification mode; neither entitlements
// nor platform-binary status are derived from this certificate.
bool verify_signer(Bytes cms, Bytes directory, const DirectoryDigests& hashes, const std::string& team, std::string& error) {
    // xnu-10002.81.5 libkern/libkern/coretrust/coretrust.h distinguishes
    // CTVerifyAmfiCMS from certificate-policy evaluation. ubc_subr.c
    // csblob_parse_teamid reads the team from the authenticated CodeDirectory.
    // The signer profile implemented here is the team certificate with that OU.
    error = "CMS signature verification failed for the primary CodeDirectory";
    CmsAgility agility;
#ifdef _WIN32
    CRYPT_VERIFY_MESSAGE_PARA params{};
    params.cbSize = sizeof params;
    params.dwMsgAndCertEncodingType = X509_ASN_ENCODING | PKCS_7_ASN_ENCODING;
    const BYTE* input = directory.data();
    DWORD size = DWORD(directory.size());
    PCCERT_CONTEXT certificate = nullptr;
    if (!CryptVerifyDetachedMessageSignature(&params, 0, cms.data(), DWORD(cms.size()), 1,
                                              &input, &size, &certificate)) return false;
    char oid[] = szOID_ORGANIZATIONAL_UNIT_NAME;
    const auto n = CertGetNameStringA(certificate, CERT_NAME_ATTR_TYPE, 0, oid, nullptr, 0);
    std::vector<char> unit(std::max<DWORD>(n, 1));
    const auto copied = CertGetNameStringA(certificate, CERT_NAME_ATTR_TYPE, 0, oid, unit.data(), DWORD(unit.size()));
    CertFreeCertificateContext(certificate);
    if (!signed_attributes(cms, agility)) { error = "invalid CMS signer or authenticated attributes"; return false; }
    if (!agility.check(hashes, error)) return false;
    if (!team.empty() && (!n || copied != n || team != unit.data())) {
        error = "CMS signature verified; signer OU does not match CodeDirectory Team ID (signer profile unsupported)";
        return false;
    }
#else
    const unsigned char* cursor = cms.data();
    auto* message = d2i_CMS_ContentInfo(nullptr, &cursor, long(cms.size()));
    if (!message) return false;
    BIO* input = BIO_new_mem_buf(directory.data(), int(directory.size()));
    bool valid = input && CMS_verify(message, nullptr, nullptr, input, nullptr,
                                     CMS_BINARY | CMS_NO_SIGNER_CERT_VERIFY) == 1;
    if (valid && !signed_attributes(message, agility)) { valid = false; error = "invalid CMS signer or authenticated attributes"; }
    if (valid) valid = agility.check(hashes, error);
    if (valid && !team.empty()) {
        auto* signers = CMS_get0_signers(message);
        char unit[256]{};
        if (!signers || sk_X509_num(signers) != 1) {
            valid = false;
            error = "CMS signature verified; expected one signer certificate for the CodeDirectory Team ID";
        } else if (X509_NAME_get_text_by_NID(X509_get_subject_name(sk_X509_value(signers, 0)),
                       NID_organizationalUnitName, unit, sizeof unit) != int(team.size()) || team != unit) {
            valid = false;
            error = "CMS signature verified; signer OU does not match CodeDirectory Team ID (signer profile unsupported)";
        }
        sk_X509_free(signers);
    }
    BIO_free(input);
    CMS_ContentInfo_free(message);
    if (!valid) return false;
#endif
    error.clear();
    return true;
}
class PageHash {
public:
    explicit PageHash(uint8_t type) {
        // bsd/kern/ubc_subr.c cs_find_md: SHA256_TRUNCATED uses the first
        // 20 bytes of a full SHA256 digest. The slot size is checked below.
#ifdef _WIN32
        auto name = type == 1 ? BCRYPT_SHA1_ALGORITHM : type == 4 ? BCRYPT_SHA384_ALGORITHM : BCRYPT_SHA256_ALGORITHM;
        if (BCryptOpenAlgorithmProvider(&algorithm_, name, nullptr, 0) >= 0)
            BCryptCreateHash(algorithm_, &hash_, nullptr, 0, nullptr, 0, BCRYPT_HASH_REUSABLE_FLAG);
#else
        algorithm_ = type == 1 ? EVP_sha1() : type == 4 ? EVP_sha384() : EVP_sha256();
        hash_ = EVP_MD_CTX_new();
#endif
        length_ = type == 1 ? 20 : type == 4 ? 48 : 32;
    }
    ~PageHash() {
#ifdef _WIN32
        if (hash_) BCryptDestroyHash(hash_);
        if (algorithm_) BCryptCloseAlgorithmProvider(algorithm_, 0);
#else
        EVP_MD_CTX_free(hash_);
#endif
    }
    bool digest(Bytes bytes, std::array<uint8_t, 48>& out) {
        if (!hash_) return false;
#ifdef _WIN32
        return BCryptHashData(hash_, const_cast<PUCHAR>(bytes.data()), ULONG(bytes.size()), 0) >= 0 &&
               BCryptFinishHash(hash_, out.data(), length_, 0) >= 0;
#else
        unsigned int n = 0;
        return EVP_DigestInit_ex(hash_, algorithm_, nullptr) && EVP_DigestUpdate(hash_, bytes.data(), bytes.size()) &&
               EVP_DigestFinal_ex(hash_, out.data(), &n) && n == length_;
#endif
    }
private:
    uint32_t length_ = 0;
#ifdef _WIN32
    BCRYPT_ALG_HANDLE algorithm_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
#else
    const EVP_MD* algorithm_ = nullptr;
    EVP_MD_CTX* hash_ = nullptr;
#endif
};

std::optional<VerifiedCode> validate_directory(Bytes cd, Bytes code, const std::map<uint32_t, Bytes>& blobs,
                                               uint32_t directory, SignaturePolicy policy, std::string& error,
                                               const DecryptedCopy* decrypted, bool hash_pages,
                                               std::vector<uint8_t>& actual_pages) {
    auto reject = [&](std::string why) -> std::optional<VerifiedCode> { error = std::move(why); return {}; };
    // bsd/kern/ubc_subr.c cs_validate_codedirectory, cs_validate_hash.
    if (cd.size() < 44 || be32(cd, 0) != directory_magic) return reject("invalid CodeDirectory header");
    const auto version = be32(cd, 8), flags = be32(cd, 12), hashes = be32(cd, 16);
    const auto special = be32(cd, 24), pages = be32(cd, 28);
    const auto slot_size = cd[36], type = cd[37], shift = cd[39];
    size_t header = 44;
    if (version >= 0x20100) header = 48;
    if (version >= 0x20200) header = 52;
    if (version >= 0x20300) header = 64;
    if (version >= 0x20400) header = 88;
    if (version >= 0x20500) header = 96;
    if (version >= 0x20600) header = 108;
    if (version > 0x20600 || cd.size() < header) return reject("unsupported or truncated CodeDirectory version");
    if (version >= 0x20100 && be32(cd, 44)) return reject("scatter CodeDirectory is not implemented");
    if (shift != 12 && shift != 14) return reject("unsupported CodeDirectory page size");
    if (type < 1 || type > 4 || slot_size != (type == 2 ? 32 : type == 4 ? 48 : 20))
        return reject("unsupported CodeDirectory hash type or size");
    uint64_t limit = be32(cd, 32);
    if (version >= 0x20300 && !limit) limit = uint64_t(be32(cd, 56)) << 32 | be32(cd, 60);
    const uint64_t page_size = uint64_t(1) << shift;
    if (!limit || limit != code.size() || pages != (limit + page_size - 1) / page_size)
        return reject("CodeDirectory does not cover the bytes before the signature");
    const uint64_t special_bytes = uint64_t(special) * slot_size;
    if (hashes < header + special_bytes || hashes > cd.size() || uint64_t(pages) * slot_size > cd.size() - hashes)
        return reject("CodeDirectory hash slots out of bounds");
    auto valid_string = [&](uint32_t offset) {
        const auto end = hashes - special_bytes;
        return offset >= header && offset < end && std::memchr(cd.data() + offset, 0, size_t(end - offset));
    };
    if (!valid_string(be32(cd, 20)) || (version >= 0x20200 && be32(cd, 48) && !valid_string(be32(cd, 48))))
        return reject("invalid CodeDirectory identifier");

    PageHash hash(type);
    std::vector<PageMismatch> mismatches, decrypted_pages;
    std::array<uint8_t, 48> digest{};
    // The pages are independent: executables of a few MiB and more hash them
    // on several threads, at least 64 pages each (dyld adds the signatures
    // of every framework on the launching thread). Each range keeps its
    // mismatching pages in order, and the ranges are merged in order, so the
    // result and the first rejected slot are those of a single pass.
    const uint32_t workers = !hash_pages ? 0u : std::clamp(std::min(std::thread::hardware_concurrency(), pages / 64), 1u, 16u);
    // The CDHash alone identifies ciphertext, not necessarily the bytes
    // mapped by exec. Reuse the page digests before cryptid normalization.
    // Each worker owns disjoint slots. Reserve a prefix for the CDHash.
    if (hash_pages && decrypted) {
        try {
            actual_pages.resize(20 + size_t(pages) * slot_size);
        } catch (const std::bad_alloc&) {} // optional history
    }
    std::vector<std::vector<uint32_t>> bad(workers), plaintext(workers);
    std::vector<char> failed(workers, 0);
    auto check_range = [&](uint32_t worker) {
        PageHash own(type);
        std::array<uint8_t, 48> out{};
        const uint32_t first = uint32_t(uint64_t(pages) * worker / workers), end = uint32_t(uint64_t(pages) * (worker + 1) / workers);
        for (uint32_t i = first; i < end; ++i) {
            const size_t start = size_t(i) * page_size;
            const size_t size = std::min<size_t>(page_size, code.size() - start);
            const uint8_t* expected = cd.data() + hashes + size_t(i) * slot_size;
            if (!own.digest(code.subspan(start, size), out)) { failed[worker] = 1; return; }
            if (!actual_pages.empty())
                std::memcpy(actual_pages.data() + 20 + size_t(i) * slot_size, out.data(), slot_size);
            if (std::memcmp(out.data(), expected, slot_size) == 0) continue;
            if (decrypted) {
                // The page with cryptid is verified exactly: as signed, the
                // field holds 1 (the image was FairPlay-encrypted).
                if (decrypted->cryptid_offset >= start && decrypted->cryptid_offset + 4 <= start + size) {
                    std::vector<uint8_t> original(code.begin() + start, code.begin() + start + size);
                    const uint32_t one = 1;
                    std::memcpy(original.data() + (decrypted->cryptid_offset - start), &one, 4);
                    if (!own.digest(original, out)) { failed[worker] = 1; return; }
                    if (std::memcmp(out.data(), expected, slot_size) == 0) continue;
                }
                // The signed bytes of the encrypted range are ciphertext,
                // which a decrypted copy no longer has.
                if (policy != SignaturePolicy::Strict && start < decrypted->end && start + size > decrypted->start) {
                    plaintext[worker].push_back(i);
                    continue;
                }
            }
            bad[worker].push_back(i);
            if (policy == SignaturePolicy::Strict) return; // the first mismatch of this range decides
        }
    };
    if (workers == 1) check_range(0);
    else if (workers > 1) {
        std::vector<std::thread> threads;
        for (uint32_t w = 1; w < workers; ++w) threads.emplace_back(check_range, w);
        check_range(0);
        for (auto& t : threads) t.join();
    }
    for (uint32_t w = 0; w < workers; ++w) {
        // A range that failed to hash stops at that page; an earlier range's
        // mismatch would have been reported first by a single pass.
        if (policy == SignaturePolicy::Strict && !bad[w].empty())
            return reject("CodeDirectory page hash mismatch at slot " + std::to_string(bad[w].front()));
        if (failed[w]) return reject("page digest calculation failed");
        for (const uint32_t i : bad[w]) {
            if (!mismatches.empty() && mismatches.back().first_page + mismatches.back().count == i)
                ++mismatches.back().count;
            else mismatches.push_back({directory, i, 1, uint32_t(page_size)});
        }
        for (const uint32_t i : plaintext[w]) {
            if (!decrypted_pages.empty() && decrypted_pages.back().first_page + decrypted_pages.back().count == i)
                ++decrypted_pages.back().count;
            else decrypted_pages.push_back({directory, i, 1, uint32_t(page_size)});
        }
    }
    // Embedded special slots (e.g. requirements) hash the whole indexed
    // blob, including the header. External bundle resources are not inputs
    // to the kernel code-page validator or used to confer signing rights.
    for (const auto& [slot, blob] : blobs) {
        if (!slot || slot >= 0x1000) continue;
        if (slot > special || !hash.digest(blob, digest) ||
            std::memcmp(digest.data(), cd.data() + hashes - size_t(slot) * slot_size, slot_size) != 0)
            return reject("CodeDirectory special slot mismatch at slot " + std::to_string(slot));
    }
    // xnu-10002.81.5 ubc_subr.c csblob_get_{der_,}entitlements:
    // an absent payload may only have an absent or all-zero special slot.
    // osfmk/kern/cs_blobs.h defines the two embedded entitlement types.
    for (uint32_t slot : {5u, 7u}) {
        if (auto it = blobs.find(slot); it != blobs.end()) {
            if (be32(it->second, 0) != (slot == 5 ? 0xfade7171u : 0xfade7172u))
                return reject("invalid embedded entitlement blob type");
        } else if (special >= slot) {
            auto hash_slot = cd.subspan(hashes - size_t(slot) * slot_size, slot_size);
            if (std::any_of(hash_slot.begin(), hash_slot.end(), [](uint8_t b) { return b != 0; }))
                return reject("missing signed entitlement payload at slot " + std::to_string(slot));
        }
    }
    std::string team;
    if (version >= 0x20200 && be32(cd, 48))
        team = reinterpret_cast<const char*>(cd.data() + be32(cd, 48));
    VerifiedCode result{limit, (limit + page_size - 1) & ~(page_size - 1), flags, pages, team};
    result.identifier = reinterpret_cast<const char*>(cd.data() + be32(cd, 20));
    result.mismatches = std::move(mismatches);
    result.decrypted = std::move(decrypted_pages);
    return result;
}
}

// xnu-10002.81.5 ubc_subr.c cs_validate_codedirectory. Unlike exec, this
// does not compare the code limit to EOF or read any file pages. The 21D61
// kernel at 0xfffffff0282aef8c checks sizeof(CS_CodeDirectory) even for old CDs.
static bool valid_detached_directory(Bytes cd) {
    if (cd.size() < 0x70 || be32(cd, 0) != directory_magic || (cd[39] != 12 && cd[39] != 14)) return false;
    constexpr unsigned sizes[] = {0, 20, 32, 20, 48}; // cs_find_md
    const unsigned type = cd[37], size = cd[36];
    if (!type || type > 4 || size != sizes[type]) return false;
    const uint32_t hashes = be32(cd, 16), version = be32(cd, 8);
    if (hashes > cd.size() || hashes / size < be32(cd, 24) || (cd.size() - hashes) / size < be32(cd, 28)) return false;
    if (version >= 0x20100 && be32(cd, 44)) {
        uint32_t pages = 0;
        for (size_t at = be32(cd, 44); ; at += 24) { // cs_blobs.h SC_Scatter
            if (at + 24 > cd.size()) return false;
            const uint32_t count = be32(cd, at);
            if (!count) break;
            if (count > UINT32_MAX - pages) return false;
            pages += count;
        }
    }
    auto terminated = [&](uint32_t at) {
        return !at || (at < cd.size() && std::memchr(cd.data() + at, 0, cd.size() - at));
    };
    if (!terminated(be32(cd, 20)) || (version >= 0x20200 && !terminated(be32(cd, 48)))) return false;
    return version < 0x20600 || !cd[96] || uint64_t(be32(cd, 100)) + be32(cd, 104) <= cd.size();
}

std::optional<int> check_detached_signature(Bytes blob, const std::string& static_cache,
    const std::string& cryptex_cache, VerifiedCode& code, std::string& stop) {
    // ubc_subr.c cs_validate_csblob, hash_rank, ubc_cs_reconstitute_code_signature.
    // osfmk/kern/cs_blobs.h slots and magic; bsd/sys/errno.h EBADEXEC.
    if (blob.size() < 8 || be32(blob, 4) > blob.size()) return 85;
    blob = blob.first(be32(blob, 4));
    if (blob.size() < 8) return 85;
    Bytes best;
    bool primary = false, cms = false;
    uint32_t cms_size = 0, auxiliary = 0;
    if (be32(blob, 0) == directory_magic) {
        if (!valid_detached_directory(blob)) return 85;
        best = blob;
    } else {
        if (be32(blob, 0) != signature_magic || blob.size() < 12) return 85;
        const auto count = be32(blob, 8);
        if (count > (blob.size() - 12) / 8) return 85;
        for (uint32_t i = 0; i < count; ++i) {
            const auto slot = be32(blob, 12 + 8*i), at = be32(blob, 16 + 8*i);
            if (at > blob.size() - 8) return 85;
            const auto magic = be32(blob, at), length = be32(blob, at + 4);
            if (length > blob.size() - at) return 85;
            if (!slot || (slot >= 0x1000 && slot < 0x1005)) {
                const auto cd = blob.subspan(at, length);
                if (!valid_detached_directory(cd)) return 85;
                if (!slot) primary = true;
                constexpr int rank[] = {0, 1, 3, 2, 4};
                if (!best.empty() && cd[37] == best[37]) return 85;
                if (best.empty() || rank[cd[37]] > rank[best[37]]) best = cd;
            } else if (slot == 5 || (slot >= 7 && slot <= 11)) {
                const auto expected = slot == 5 ? 0xfade7171u : slot == 7 ? 0xfade7172u : 0xfade8181u;
                if (magic != expected || (auxiliary & (1u << slot))) return 85;
                auxiliary |= 1u << slot;
            } else if (slot == 0x10000 && magic == 0xfade0b01 && !cms) {
                cms = true;
                cms_size = length;
            }
        }
        if (best.empty()) return 85;
        if (cms && !primary) return 22;
    }
    auto unsupported = [&](const char* what) -> std::optional<int> { stop = what; return {}; };
    std::array<uint8_t, 48> digest;
    code.hash_type = best[37];
    if (!PageHash(code.hash_type).digest(best, digest)) return unsupported("CodeDirectory digest");
    std::copy_n(digest.begin(), code.cdhash.size(), code.cdhash.begin());
    // 21D61 AMFI mpo_vnode_check_signature 0xfffffff029049520, trust-cache
    // lookup 0xfffffff0290498f8 -> 0xfffffff029047464. Never inherit the
    // caller's development profile or its own executable's trust decision.
    if (static_cache.empty() || cryptex_cache.empty()) return unsupported("21D61 trust caches unavailable");
    auto trusted = static_trust_member(static_cache, code, stop);
    if (trusted && !*trusted) trusted = cryptex_trust_member(cryptex_cache, code, stop);
    if (!trusted) return {};
    if (!*trusted) {
        // No compilation-service entries on this device. Missing CMS ->
        // 0xfffffff029049b8c..9ccc -> a59c -> a5d0 (EPERM). Empty wrapper
        // with CS_ADHOC has CT policy 0 (9e08..a160), except OOP-JIT.
        if (cms_size > 8) return unsupported("AMFI CoreTrust CMS policy");
        if (cms_size == 8 && (be32(best, 12) & 2) && be32(best, 8) >= 0x20600 && best[97] == 2)
            return unsupported("AMFI OOP-JIT signature policy");
        return 1;
    }
    // AMFI 0xfffffff02904990c, 0xfffffff02904c3a0: platform requires SHA256.
    if (code.hash_type != 2) return 1;
    if (auxiliary || be32(best, 24) >= 5) return unsupported("trusted entitlements or launch constraints");
    if (be32(best, 8) >= 0x20100 && be32(best, 44)) return unsupported("trusted scatter coverage");
    // cs_blob_init_validated and AMFI 0xfffffff029049d3c. Platform blobs
    // have no Team ID; retain the authenticated CD for later page validation.
    const uint64_t mask = (1u << best[39]) - 1;
    code.code_limit = be32(best, 32);
    code.end_offset = (code.code_limit + mask) & ~mask;
    code.pages = be32(best, 28);
    code.flags = (be32(best, 12) & 0x33f02) | 0x24000001; // CS_ALLOWED_MACHO | VALID, PLATFORM_BINARY, SIGNED
    code.detached_directory.assign(best.begin(), best.end());
    return 0;
}

std::optional<VerifiedCode> verify_code_signature(Bytes file, uint64_t offset, uint64_t size, std::string& error,
                                                   SignaturePolicy policy, const DecryptedCopy* decrypted) {
    auto reject = [&](std::string why) -> std::optional<VerifiedCode> { error = std::move(why); return {}; };
    if (!size) return reject("missing CodeDirectory");
    if (offset > file.size() || size > file.size() - offset || size < 8) return reject("signature outside file");
    Bytes blob = file.subspan(offset, size);
    const auto length = be32(blob, 4);
    if (length < 8 || length > blob.size()) return reject("invalid signature blob length");
    blob = blob.first(length);
    // bsd/kern/ubc_subr.c cs_validate_csblob accepts a raw CodeDirectory
    // or CS_SuperBlob. Verify every primary/alternate directory before use.
    std::map<uint32_t, Bytes> blobs;
    if (be32(blob, 0) == directory_magic) blobs.emplace(0, blob);
    else {
        if (be32(blob, 0) != signature_magic || length < 12) return reject("invalid embedded signature");
        const auto count = be32(blob, 8);
        if (count > (length - 12) / 8) return reject("invalid signature index");
        std::vector<std::pair<uint32_t, uint32_t>> ranges;
        for (uint32_t i = 0; i < count; ++i) {
            const auto type = be32(blob, 12 + 8*i), at = be32(blob, 16 + 8*i);
            if (at < 12 + 8*count || at > length - 8) return reject("invalid indexed blob offset");
            const auto n = be32(blob, at + 4);
            if (n < 8 || n > length - at) return reject("invalid indexed blob length");
            if (!blobs.emplace(type, blob.subspan(at, n)).second) return reject("duplicate signature slot");
            ranges.emplace_back(at, at + n);
        }
        std::sort(ranges.begin(), ranges.end());
        for (size_t i = 1; i < ranges.size(); ++i)
            if (ranges[i].first < ranges[i-1].second) return reject("overlapping signature slots");
    }
    if (!blobs.contains(0)) return reject("missing primary CodeDirectory");
    std::optional<VerifiedCode> result;
    DirectoryDigests hashes;
    std::vector<PageMismatch> mismatches, decrypted_pages;
    // xnu-10002.81.5 ubc_subr.c hash_rank / cs_validate_csblob: prefer
    // SHA384, full SHA256, truncated SHA256, then SHA1. Verify every CD.
    constexpr int rank[] = {0, 1, 3, 2, 4};
    // ubc_subr.c cs_validate_hash checks a page against csb_cd alone, the
    // directory that cs_validate_csblob ranked highest: the pages of the
    // others are not hashed. An unknown type is rejected below.
    uint32_t paged = 0;
    for (int best = -1; const auto& [slot, cd] : blobs) {
        if ((slot != 0 && (slot < 0x1000 || slot >= 0x1005)) || cd.size() < 38 || cd[37] < 1 || cd[37] > 4) continue;
        if (rank[cd[37]] > best) { best = rank[cd[37]]; paged = slot; }
    }
    bool duplicate_hash_type = false;
    std::vector<uint8_t> actual_pages;
    for (const auto& [slot, cd] : blobs) {
        if (slot != 0 && (slot < 0x1000 || slot >= 0x1005)) continue;
        auto verified = validate_directory(cd, file.first(offset), blobs, slot, policy, error, decrypted, slot == paged,
                                           actual_pages);
        if (!verified) return {};
        mismatches.insert(mismatches.end(), verified->mismatches.begin(), verified->mismatches.end());
        decrypted_pages.insert(decrypted_pages.end(), verified->decrypted.begin(), verified->decrypted.end());
        if (result && (result->flags != verified->flags || result->end_offset != verified->end_offset ||
                       result->team != verified->team))
            return reject("inconsistent alternate CodeDirectory");
        const auto type = cd[37], hash_size = cd[36];
        std::array<uint8_t, 48> digest;
        if (!PageHash(type).digest(cd, digest)) return reject("CodeDirectory digest calculation failed");
        if (!hashes.emplace(type, std::vector<uint8_t>(digest.begin(), digest.begin() + hash_size)).second)
            duplicate_hash_type = true;
        if (!result || rank[type] > rank[result->hash_type]) {
            result = std::move(verified);
            result->hash_type = type;
            std::copy_n(digest.begin(), result->cdhash.size(), result->cdhash.begin());
        }
    }
    const auto cms = blobs.find(0x10000);
    if (cms != blobs.end() && be32(cms->second, 0) != 0xfade0b01)
        return reject("invalid CMS blob wrapper");
    if (policy == SignaturePolicy::Strict && cms != blobs.end() && cms->second.size() > 8) {
        if (duplicate_hash_type) return reject("duplicate CodeDirectory digest algorithm");
        if (!verify_signer(cms->second.subspan(8), blobs.at(0), hashes, result->team, error)) return {};
        result->cms_signed = true;
    } else if (policy == SignaturePolicy::Strict && (!(result->flags & 2) || !result->team.empty())) {
        return reject("code signature requires a CMS signer");
    }
    if (auto it = blobs.find(7); it != blobs.end())
        result->der_entitlements.assign(it->second.begin(), it->second.end());
    result->has_xml_entitlements = blobs.contains(5);
    result->mismatches = std::move(mismatches);
    result->decrypted = std::move(decrypted_pages);
    if (result->mismatches.empty()) {
        if (!decrypted) {
            result->history_id = result->cdhash;
        } else if (!actual_pages.empty()) {
            std::copy(result->cdhash.begin(), result->cdhash.end(), actual_pages.begin());
            std::array<uint8_t, 48> digest;
            if (PageHash(2).digest(actual_pages, digest))
                std::copy_n(digest.begin(), result->history_id.size(), result->history_id.begin());
        }
    }
    return result;
}

std::optional<VerifiedCode> verify_image_signature(const macho::Image& image, std::string& error, SignaturePolicy policy) {
    auto slice = Bytes(image.file).subspan(image.slice_off, image.slice_size);
    // mach-o/loader.h LC_ENCRYPTION_INFO (0x21) and LC_ENCRYPTION_INFO_64
    // (0x2c): cryptoff, cryptsize and cryptid follow cmd and cmdsize.
    std::optional<DecryptedCopy> copy;
    if (slice.size() >= 32) {
        const uint32_t count = le32(slice, 16), commands = le32(slice, 20);
        uint64_t at = 32;
        for (uint32_t i = 0; i < count && at + 8 <= slice.size() && at + 8 <= 32ull + commands; ++i) {
            const uint32_t cmd = le32(slice, at), length = le32(slice, at + 4);
            if (length < 8 || at + length > slice.size()) break;
            if ((cmd == 0x21 || cmd == 0x2c) && length >= 20 && le32(slice, at + 16) == 0 && le32(slice, at + 12))
                copy = DecryptedCopy{at + 16, le32(slice, at + 8), uint64_t(le32(slice, at + 8)) + le32(slice, at + 12)};
            at += length;
        }
    }
    auto result = verify_code_signature(slice, image.code_signature.off, image.code_signature.size, error, policy,
                                        copy ? &*copy : nullptr);
    if (!result) return {};
    for (const auto& segment : image.segments) {
        if (segment.name == "__LINKEDIT" && !(segment.initprot & 4) && !(segment.maxprot & 4)) continue;
        if (segment.filesize && (segment.fileoff > result->code_limit ||
                                segment.filesize > result->code_limit - segment.fileoff)) {
            error = "segment outside verified code range: " + segment.name;
            return {};
        }
    }
    return result;
}

void report_signature_pages(const std::string& path, const VerifiedCode& sig) {
    for (const auto& range : sig.mismatches)
        std::fprintf(stderr, "[codesign] %s: directory=%#x page hash mismatch first=%u count=%u (development)\n",
                     path.c_str(), range.directory, range.first_page, range.count);
    for (const auto& range : sig.decrypted)
        std::fprintf(stderr, "[codesign] %s: directory=%#x pages %u+%u of the FairPlay range are a decrypted copy "
                     "of the signed ciphertext (development)\n", path.c_str(), range.directory, range.first_page, range.count);
}

bool matches_sha256(Bytes bytes, const std::array<uint8_t, 32>& expected) {
    std::array<uint8_t, 48> actual;
    return PageHash(2).digest(bytes, actual) && std::equal(expected.begin(), expected.end(), actual.begin());
}
std::array<uint8_t, 20> sha1(Bytes bytes) {
    std::array<uint8_t, 48> actual;
    if (!PageHash(1).digest(bytes, actual)) throw std::runtime_error("SHA-1 digest failed");
    std::array<uint8_t, 20> result;
    std::copy_n(actual.begin(), result.size(), result.begin());
    return result;
}
std::array<uint8_t, 32> sha256(Bytes bytes) {
    std::array<uint8_t, 48> actual;
    if (!PageHash(2).digest(bytes, actual)) throw std::runtime_error("SHA-256 digest failed");
    std::array<uint8_t, 32> result;
    std::copy_n(actual.begin(), result.size(), result.begin());
    return result;
}
}
