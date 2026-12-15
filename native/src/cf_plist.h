#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ipa {

// A property-list value as guest CoreFoundation exchanges it with
// CFPropertyListCreateData(kCFPropertyListBinaryFormat_v1_0) and
// CFPropertyListCreateWithData (CoreFoundation CFBinaryPList.c "bplist00").
struct CfValue {
    enum class Type { Null, Bool, Integer, Real, Date, Data, String, Array, Dictionary };
    Type type = Type::Null;
    bool boolean = false;
    int64_t integer = 0;
    double real = 0;           // Real; Date is seconds since 2001-01-01
    std::string string;        // UTF-8
    std::vector<uint8_t> data;
    std::vector<CfValue> items;                        // Array
    std::vector<std::pair<CfValue, CfValue>> entries;  // Dictionary, in order

    static CfValue number(int64_t value);
    static CfValue flag(bool value);
    static CfValue text(std::string value);
    static CfValue array(std::vector<CfValue> values = {});
    static CfValue dictionary();
    CfValue& set(std::string key, CfValue value); // dictionary insert or replace
    const CfValue* find(std::string_view key) const;
    std::string describe() const; // short diagnostic form
};

// The encoder writes the minimal forms CFBinaryPList.c writes (ASCII or
// UTF-16BE strings, 1/2/4/8-byte integers, no object sharing). The decoder
// accepts any well-formed bplist00 of the supported types and rejects sets,
// UIDs and malformed offsets, sizes or reference cycles.
std::vector<uint8_t> encode_bplist(const CfValue& value);
bool decode_bplist(const uint8_t* data, size_t size, CfValue& out, std::string& error);
// The XML form (CFPropertyList.c, "-//Apple//DTD PLIST 1.0//EN"): dict,
// array, string, integer, real, true, false, data, date; the five XML
// predefined entities and numeric character references.
bool decode_xml_plist(const uint8_t* data, size_t size, CfValue& out, std::string& error);
// Either form, chosen by the "bplist00" signature.
bool decode_plist(const uint8_t* data, size_t size, CfValue& out, std::string& error);
// The kernel's binary OSSerialize form (libkern OSSerializeBinary.cpp, not
// the indexed one) that IOKit uses for matching dictionaries and properties.
// Sets become arrays and symbols strings; number widths are not kept.
bool decode_osserialize_binary(const uint8_t* data, size_t size, CfValue& out, std::string& error);
// The same form as the kernel writes it (OSSerialize::binarySerializeInternal):
// dictionary keys are OSSymbols, and a symbol written before is a reference
// to its tag; strings are OSStrings, integers OSNumbers of 32 bits when the
// value fits and 64 otherwise, Data is OSData. Null, Real and Date have no
// kernel object.
bool encode_osserialize_binary(const CfValue& value, std::vector<uint8_t>& out);

} // namespace ipa
