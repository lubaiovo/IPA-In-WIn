#include "cf_plist.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>

namespace ipa {

CfValue CfValue::number(int64_t value) { CfValue v; v.type = Type::Integer; v.integer = value; return v; }
CfValue CfValue::flag(bool value) { CfValue v; v.type = Type::Bool; v.boolean = value; return v; }
CfValue CfValue::text(std::string value) { CfValue v; v.type = Type::String; v.string = std::move(value); return v; }
CfValue CfValue::array(std::vector<CfValue> values) { CfValue v; v.type = Type::Array; v.items = std::move(values); return v; }
CfValue CfValue::dictionary() { CfValue v; v.type = Type::Dictionary; return v; }

CfValue& CfValue::set(std::string key, CfValue value) {
    for (auto& [k, v] : entries)
        if (k.type == Type::String && k.string == key) { v = std::move(value); return *this; }
    entries.emplace_back(text(std::move(key)), std::move(value));
    return *this;
}

const CfValue* CfValue::find(std::string_view key) const {
    if (type != Type::Dictionary) return nullptr;
    for (const auto& [k, v] : entries)
        if (k.type == Type::String && k.string == key) return &v;
    return nullptr;
}

std::string CfValue::describe() const {
    switch (type) {
    case Type::Null: return "null";
    case Type::Bool: return boolean ? "true" : "false";
    case Type::Integer: return std::to_string(integer);
    case Type::Real: return std::to_string(real);
    case Type::Date: return "date " + std::to_string(real);
    case Type::Data: return "<" + std::to_string(data.size()) + " bytes>";
    case Type::String: return "\"" + string + "\"";
    case Type::Array: {
        std::string s = "(";
        for (size_t i = 0; i < items.size(); ++i) s += (i ? ", " : "") + items[i].describe();
        return s + ")";
    }
    case Type::Dictionary: {
        std::string s = "{";
        for (size_t i = 0; i < entries.size(); ++i)
            s += (i ? ", " : "") + entries[i].first.describe() + " = " + entries[i].second.describe();
        return s + "}";
    }
    }
    return "?";
}

namespace {

void put_be(std::vector<uint8_t>& out, uint64_t value, unsigned bytes) {
    for (unsigned i = bytes; i-- > 0;) out.push_back(uint8_t(value >> (8 * i)));
}

uint64_t get_be(const uint8_t* p, unsigned bytes) {
    uint64_t v = 0;
    for (unsigned i = 0; i < bytes; ++i) v = (v << 8) | p[i];
    return v;
}

unsigned int_bytes(uint64_t value) {
    if (value <= 0xff) return 1;
    if (value <= 0xffff) return 2;
    if (value <= 0xffffffffu) return 4;
    return 8;
}

// UTF-8 to UTF-16 code units. Invalid sequences become U+FFFD, as
// CFStringCreateWithBytes(kCFStringEncodingUTF8) would reject them instead;
// this encoder only receives host-generated text.
std::u16string utf16(const std::string& text) {
    std::u16string out;
    for (size_t i = 0; i < text.size();) {
        const uint8_t c = uint8_t(text[i]);
        uint32_t cp = 0xfffd;
        unsigned extra = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : 4;
        if (extra == 0) cp = c;
        else if (extra < 4 && i + extra < text.size()) {
            cp = c & (0x3f >> extra);
            for (unsigned k = 1; k <= extra; ++k) cp = (cp << 6) | (uint8_t(text[i + k]) & 0x3f);
        } else extra = 0;
        i += 1 + extra;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(char16_t(0xd800 + (cp >> 10)));
            out.push_back(char16_t(0xdc00 + (cp & 0x3ff)));
        } else out.push_back(char16_t(cp));
    }
    return out;
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out.push_back(char(cp));
    else if (cp < 0x800) { out.push_back(char(0xc0 | (cp >> 6))); out.push_back(char(0x80 | (cp & 0x3f))); }
    else if (cp < 0x10000) {
        out.push_back(char(0xe0 | (cp >> 12))); out.push_back(char(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(char(0x80 | (cp & 0x3f)));
    } else {
        out.push_back(char(0xf0 | (cp >> 18))); out.push_back(char(0x80 | ((cp >> 12) & 0x3f)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3f))); out.push_back(char(0x80 | (cp & 0x3f)));
    }
}

struct Encoder {
    std::vector<const CfValue*> objects;
    void collect(const CfValue& v) {
        objects.push_back(&v);
        if (v.type == CfValue::Type::Array) for (const auto& item : v.items) collect(item);
        if (v.type == CfValue::Type::Dictionary) {
            for (const auto& entry : v.entries) collect(entry.first);
            for (const auto& entry : v.entries) collect(entry.second);
        }
    }
};

void marker(std::vector<uint8_t>& out, uint8_t kind, uint64_t count) {
    if (count < 15) { out.push_back(uint8_t(kind | count)); return; }
    out.push_back(uint8_t(kind | 0xf));
    const unsigned bytes = int_bytes(count);
    out.push_back(uint8_t(0x10 | (bytes == 1 ? 0 : bytes == 2 ? 1 : bytes == 4 ? 2 : 3)));
    put_be(out, count, bytes);
}

} // namespace

std::vector<uint8_t> encode_bplist(const CfValue& root) {
    Encoder enc;
    enc.collect(root);
    const uint64_t count = enc.objects.size();
    const unsigned ref = int_bytes(count);
    std::vector<uint8_t> out = {'b', 'p', 'l', 'i', 's', 't', '0', '0'};
    std::vector<uint64_t> offsets;
    offsets.reserve(count);
    // Object indices follow the preorder walk: a container's first child is
    // the next object, and each later child follows its sibling's subtree.
    std::vector<uint64_t> size(count, 1);
    for (uint64_t i = count; i-- > 0;) {
        const auto& v = *enc.objects[i];
        uint64_t at = i + 1;
        auto child = [&]() { const uint64_t s = size[at]; at += s; return s; };
        if (v.type == CfValue::Type::Array) for (size_t k = 0; k < v.items.size(); ++k) size[i] += child();
        if (v.type == CfValue::Type::Dictionary)
            for (size_t k = 0; k < 2 * v.entries.size(); ++k) size[i] += child();
    }
    for (uint64_t i = 0; i < count; ++i) {
        const auto& v = *enc.objects[i];
        offsets.push_back(out.size());
        switch (v.type) {
        case CfValue::Type::Null: out.push_back(0x00); break;
        case CfValue::Type::Bool: out.push_back(v.boolean ? 0x09 : 0x08); break;
        case CfValue::Type::Integer: {
            const unsigned bytes = v.integer < 0 ? 8 : int_bytes(uint64_t(v.integer));
            out.push_back(uint8_t(0x10 | (bytes == 1 ? 0 : bytes == 2 ? 1 : bytes == 4 ? 2 : 3)));
            put_be(out, uint64_t(v.integer), bytes);
            break;
        }
        case CfValue::Type::Real: case CfValue::Type::Date: {
            uint64_t bits;
            std::memcpy(&bits, &v.real, 8);
            out.push_back(v.type == CfValue::Type::Real ? 0x23 : 0x33);
            put_be(out, bits, 8);
            break;
        }
        case CfValue::Type::Data:
            marker(out, 0x40, v.data.size());
            out.insert(out.end(), v.data.begin(), v.data.end());
            break;
        case CfValue::Type::String: {
            bool ascii = true;
            for (char c : v.string) if (uint8_t(c) >= 0x80) ascii = false;
            if (ascii) {
                marker(out, 0x50, v.string.size());
                out.insert(out.end(), v.string.begin(), v.string.end());
            } else {
                const auto units = utf16(v.string);
                marker(out, 0x60, units.size());
                for (char16_t u : units) put_be(out, u, 2);
            }
            break;
        }
        case CfValue::Type::Array: case CfValue::Type::Dictionary: {
            const bool dict = v.type == CfValue::Type::Dictionary;
            const uint64_t n = dict ? v.entries.size() : v.items.size();
            marker(out, dict ? 0xd0 : 0xa0, n);
            uint64_t at = i + 1;
            for (uint64_t k = 0; k < (dict ? 2 * n : n); ++k) {
                put_be(out, at, ref);
                at += size[at];
            }
            break;
        }
        }
    }
    const uint64_t table = out.size();
    const unsigned offset_bytes = int_bytes(table);
    for (uint64_t o : offsets) put_be(out, o, offset_bytes);
    for (int i = 0; i < 6; ++i) out.push_back(0);
    out.push_back(uint8_t(offset_bytes));
    out.push_back(uint8_t(ref));
    put_be(out, count, 8);
    put_be(out, 0, 8);
    put_be(out, table, 8);
    return out;
}

namespace {

struct Decoder {
    const uint8_t* data;
    size_t size;
    unsigned offset_bytes, ref_bytes;
    uint64_t count, table;
    std::vector<uint8_t> active; // objects on the current path, to reject cycles
    std::string error;

    bool fail(std::string why) { error = std::move(why); return false; }

    bool offset_of(uint64_t index, uint64_t& at) {
        if (index >= count) return fail("object reference out of range");
        at = get_be(data + table + index * offset_bytes, offset_bytes);
        if (at < 8 || at >= table) return fail("object offset out of range");
        return true;
    }

    bool length(uint64_t& at, uint8_t low, uint64_t& n) {
        if (low != 0xf) { n = low; return true; }
        if (at >= table) return fail("truncated count");
        const uint8_t m = data[at++];
        if ((m >> 4) != 1 || (m & 0xf) > 3) return fail("malformed count");
        const unsigned bytes = 1u << (m & 0xf);
        if (table - at < bytes) return fail("truncated count");
        n = get_be(data + at, bytes);
        at += bytes;
        return true;
    }

    bool read(uint64_t index, CfValue& out, unsigned depth) {
        if (depth > 64) return fail("nesting too deep");
        uint64_t at;
        if (!offset_of(index, at)) return false;
        if (active[index]) return fail("reference cycle");
        const uint8_t m = data[at++];
        const uint8_t kind = m >> 4, low = m & 0xf;
        auto need = [&](uint64_t bytes) { return bytes <= table - at; };
        switch (kind) {
        case 0x0:
            if (m == 0x00) { out.type = CfValue::Type::Null; return true; }
            if (m == 0x08 || m == 0x09) { out = CfValue::flag(m == 0x09); return true; }
            return fail("unsupported simple object");
        case 0x1: {
            if (low > 3) return fail("unsupported integer width");
            const unsigned bytes = 1u << low;
            if (!need(bytes)) return fail("truncated integer");
            out = CfValue::number(int64_t(get_be(data + at, bytes)));
            return true;
        }
        case 0x2: case 0x3: {
            if ((kind == 3 && m != 0x33) || (kind == 2 && low != 2 && low != 3)) return fail("unsupported real");
            const unsigned bytes = 1u << low;
            if (!need(bytes)) return fail("truncated real");
            out.type = kind == 2 ? CfValue::Type::Real : CfValue::Type::Date;
            if (bytes == 4) {
                const uint32_t bits = uint32_t(get_be(data + at, 4));
                float f; std::memcpy(&f, &bits, 4); out.real = f;
            } else {
                const uint64_t bits = get_be(data + at, 8);
                std::memcpy(&out.real, &bits, 8);
            }
            return true;
        }
        case 0x4: case 0x5: case 0x6: {
            uint64_t n;
            if (!length(at, low, n)) return false;
            const uint64_t bytes = kind == 6 ? n * 2 : n;
            if (n > table || !need(bytes)) return fail("truncated data or string");
            if (kind == 4) { out.type = CfValue::Type::Data; out.data.assign(data + at, data + at + bytes); }
            else if (kind == 5) out = CfValue::text(std::string(reinterpret_cast<const char*>(data + at), size_t(n)));
            else {
                std::string s;
                for (uint64_t k = 0; k < n; ++k) {
                    uint32_t u = uint32_t(get_be(data + at + 2 * k, 2));
                    if (u >= 0xd800 && u < 0xdc00 && k + 1 < n) {
                        const uint32_t lo = uint32_t(get_be(data + at + 2 * k + 2, 2));
                        if (lo >= 0xdc00 && lo < 0xe000) { u = 0x10000 + ((u - 0xd800) << 10) + (lo - 0xdc00); ++k; }
                    }
                    append_utf8(s, u);
                }
                out = CfValue::text(std::move(s));
            }
            return true;
        }
        case 0xa: case 0xd: {
            uint64_t n;
            if (!length(at, low, n)) return false;
            const uint64_t refs = kind == 0xd ? 2 * n : n;
            if (n > count || !need(refs * ref_bytes)) return fail("truncated collection");
            active[index] = 1;
            if (kind == 0xa) {
                out = CfValue::array();
                out.items.resize(size_t(n));
                for (uint64_t k = 0; k < n; ++k)
                    if (!read(get_be(data + at + k * ref_bytes, ref_bytes), out.items[size_t(k)], depth + 1)) return false;
            } else {
                out = CfValue::dictionary();
                out.entries.resize(size_t(n));
                for (uint64_t k = 0; k < n; ++k) {
                    if (!read(get_be(data + at + k * ref_bytes, ref_bytes), out.entries[size_t(k)].first, depth + 1) ||
                        !read(get_be(data + at + (n + k) * ref_bytes, ref_bytes), out.entries[size_t(k)].second, depth + 1))
                        return false;
                }
            }
            active[index] = 0;
            return true;
        }
        default:
            return fail("unsupported object type " + std::to_string(kind));
        }
    }
};

} // namespace

bool decode_bplist(const uint8_t* data, size_t size, CfValue& out, std::string& error) {
    if (size < 8 + 32 || std::memcmp(data, "bplist00", 8)) { error = "not a bplist00"; return false; }
    const uint8_t* trailer = data + size - 32;
    Decoder d{data, size, trailer[6], trailer[7], get_be(trailer + 8, 8), get_be(trailer + 24, 8), {}, {}};
    const uint64_t top = get_be(trailer + 16, 8);
    if (!d.offset_bytes || d.offset_bytes > 8 || !d.ref_bytes || d.ref_bytes > 8 || !d.count ||
        d.table < 9 || d.table > size - 32 || d.count > (size - 32 - d.table) / d.offset_bytes) {
        error = "malformed bplist trailer";
        return false;
    }
    d.active.assign(size_t(d.count), 0);
    if (!d.read(top, out, 0)) { error = d.error; return false; }
    return true;
}

namespace {

struct XmlReader {
    std::string_view s;
    size_t at = 0;
    std::string error;

    bool fail(std::string why) { if (error.empty()) error = std::move(why); return false; }
    // Skips whitespace, comments, processing instructions and the DOCTYPE.
    void skip() {
        for (;;) {
            while (at < s.size() && (s[at] == ' ' || s[at] == '\t' || s[at] == '\r' || s[at] == '\n')) ++at;
            if (s.compare(at, 4, "<!--") == 0) {
                const auto end = s.find("-->", at + 4);
                at = end == s.npos ? s.size() : end + 3;
            } else if (s.compare(at, 2, "<?") == 0 || s.compare(at, 9, "<!DOCTYPE") == 0) {
                const auto end = s.find('>', at);
                at = end == s.npos ? s.size() : end + 1;
            } else return;
        }
    }
    // Reads "<name ...>" or "<name/>"; attributes are ignored (plist version).
    bool tag(std::string& name, bool& closing, bool& empty) {
        skip();
        if (at >= s.size() || s[at] != '<') return fail("expected an element");
        const auto end = s.find('>', at);
        if (end == s.npos) return fail("unterminated element");
        std::string_view body = s.substr(at + 1, end - at - 1);
        at = end + 1;
        closing = !body.empty() && body.front() == '/';
        if (closing) body.remove_prefix(1);
        empty = !body.empty() && body.back() == '/';
        if (empty) body.remove_suffix(1);
        const auto space = body.find_first_of(" \t\r\n");
        name.assign(body.substr(0, space));
        return !name.empty() || fail("empty element name");
    }
    bool text(std::string_view element, std::string& out) {
        const std::string close = "</" + std::string(element) + ">";
        const auto end = s.find(close, at);
        if (end == s.npos) return fail("unterminated <" + std::string(element) + ">");
        const std::string_view raw = s.substr(at, end - at);
        at = end + close.size();
        out.clear();
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] != '&') { out += raw[i]; continue; }
            const auto semi = raw.find(';', i);
            if (semi == raw.npos) return fail("unterminated character reference");
            const std::string_view entity = raw.substr(i + 1, semi - i - 1);
            if (entity == "lt") out += '<';
            else if (entity == "gt") out += '>';
            else if (entity == "amp") out += '&';
            else if (entity == "quot") out += '"';
            else if (entity == "apos") out += '\'';
            else if (entity.size() > 1 && entity[0] == '#') {
                const bool hex = entity[1] == 'x';
                uint32_t c = 0;
                for (char ch : entity.substr(hex ? 2 : 1)) {
                    const int digit = ch >= '0' && ch <= '9' ? ch - '0'
                                    : hex && ch >= 'a' && ch <= 'f' ? ch - 'a' + 10
                                    : hex && ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
                    if (digit < 0 || c > 0x10ffff) return fail("bad character reference");
                    c = c * (hex ? 16 : 10) + uint32_t(digit);
                }
                if (c > 0x10ffff) return fail("bad character reference");
                append_utf8(out, c);
            } else return fail("unknown entity &" + std::string(entity) + ";");
            i = semi;
        }
        return true;
    }
    bool value(CfValue& out, unsigned depth) {
        if (depth > 64) return fail("plist nesting depth");
        std::string name, body;
        bool closing, empty;
        if (!tag(name, closing, empty)) return false;
        if (closing) return fail("unexpected </" + name + ">");
        if (name == "true" || name == "false") {
            out = CfValue::flag(name == "true");
            return empty || (tag(body, closing, empty) && closing && body == name) || fail("bad <" + name + ">");
        }
        if (name == "dict" || name == "array") {
            out = name == "dict" ? CfValue::dictionary() : CfValue::array();
            if (empty) return true;
            for (;;) {
                skip();
                if (s.compare(at, 2, "</") == 0) {
                    if (!tag(body, closing, empty) || body != name) return fail("mismatched </" + body + ">");
                    return true;
                }
                if (name == "array") {
                    CfValue item;
                    if (!value(item, depth + 1)) return false;
                    out.items.push_back(std::move(item));
                    continue;
                }
                std::string key_name;
                if (!tag(key_name, closing, empty) || closing || key_name != "key") return fail("expected <key>");
                std::string key;
                if (!empty && !text("key", key)) return false;
                CfValue item;
                if (!value(item, depth + 1)) return false;
                if (out.find(key)) return fail("duplicate key " + key);
                out.entries.emplace_back(CfValue::text(std::move(key)), std::move(item));
            }
        }
        if (!empty && !text(name, body)) return false;
        if (name == "string") { out = CfValue::text(std::move(body)); return true; }
        if (name == "integer") {
            size_t used = 0;
            try { out = CfValue::number(std::stoll(body, &used, 0)); } catch (...) { used = 0; }
            return (used && used == body.size()) || fail("bad <integer> " + body);
        }
        if (name == "real") {
            size_t used = 0;
            out = CfValue{};
            out.type = CfValue::Type::Real;
            try { out.real = std::stod(body, &used); } catch (...) { used = 0; }
            return (used && used == body.size()) || fail("bad <real> " + body);
        }
        if (name == "data") {
            out = CfValue{};
            out.type = CfValue::Type::Data;
            uint32_t bits = 0;
            int count = 0;
            for (char ch : body) {
                int v = ch >= 'A' && ch <= 'Z' ? ch - 'A' : ch >= 'a' && ch <= 'z' ? ch - 'a' + 26
                      : ch >= '0' && ch <= '9' ? ch - '0' + 52 : ch == '+' ? 62 : ch == '/' ? 63 : -1;
                if (v < 0) {
                    if (ch == '=' || ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
                    return fail("bad <data>");
                }
                bits = bits << 6 | uint32_t(v);
                if ((count += 6) >= 8) { count -= 8; out.data.push_back(uint8_t(bits >> count)); }
            }
            return true;
        }
        if (name == "date") return fail("XML plist <date> values"); // not needed by any caller yet
        return fail("XML plist element <" + name + ">");
    }
};

} // namespace

bool decode_xml_plist(const uint8_t* data, size_t size, CfValue& out, std::string& error) {
    XmlReader r{std::string_view(reinterpret_cast<const char*>(data), size)};
    std::string name;
    bool closing = false, empty = false;
    if (!r.tag(name, closing, empty) || closing || name != "plist") {
        error = r.error.empty() ? "not an XML property list" : r.error;
        return false;
    }
    if (!r.value(out, 0) || !r.tag(name, closing, empty) || !closing || name != "plist") {
        error = r.error.empty() ? "malformed XML property list" : r.error;
        return false;
    }
    return true;
}

bool decode_plist(const uint8_t* data, size_t size, CfValue& out, std::string& error) {
    if (size >= 8 && std::memcmp(data, "bplist00", 8) == 0) return decode_bplist(data, size, out, error);
    return decode_xml_plist(data, size, out, error);
}

namespace {
// xnu-10002.81.5 libkern/c++/OSSerializeBinary.cpp OSUnserializeBinary, as a
// recursive descent: every token is a u32 key (type, end-of-collection bit,
// 24-bit length) and its padded payload; a collection's elements follow it
// until one carries the end bit, and a nested collection with the end bit
// also closes its parent once its own elements end.
struct OsBinaryReader {
    const uint8_t* data;
    size_t size, pos = 4;
    std::vector<const CfValue*> objects; // kOSSerializeObject references, by index
    std::vector<std::unique_ptr<CfValue>> storage;
    std::string& error;

    bool word(uint32_t& out) {
        if (size - pos < 4) return false;
        std::memcpy(&out, data + pos, 4);
        pos += 4;
        return true;
    }
    // One object and whether it ends its parent collection.
    bool value(CfValue& out, bool& end, unsigned depth) {
        uint32_t key;
        if (depth > 64 || !word(key)) return false;
        const uint32_t length = key & 0x00ffffffu, words = (length + 3) / 4;
        end = key & 0x80000000u;
        const uint32_t type = key & 0x7f000000u;
        if (type == 0x0c000000u) { // kOSSerializeObject
            if (length >= objects.size() || !objects[length]) {
                error = "reference to an unfinished or missing object";
                return false;
            }
            out = *objects[length];
            return true;
        }
        const size_t index = objects.size();
        objects.push_back(nullptr);
        auto bytes = [&](size_t count) -> const uint8_t* {
            if (size_t(words) * 4 > size - pos) return nullptr;
            const auto* at = data + pos;
            pos += size_t(words) * 4;
            return count <= size_t(words) * 4 ? at : nullptr;
        };
        switch (type) {
        case 0x01000000u: case 0x02000000u: case 0x03000000u: { // dictionary, array, set
            const bool dictionary = type == 0x01000000u;
            out = dictionary ? CfValue::dictionary() : CfValue::array();
            for (bool last = !length; !last;) {
                CfValue item;
                if (!value(item, last, depth + 1)) return false;
                if (!dictionary) { out.items.push_back(std::move(item)); continue; }
                if (item.type != CfValue::Type::String) { error = "dictionary key is not a symbol or string"; return false; }
                if (last) { error = "dictionary key without a value"; return false; }
                CfValue entry;
                if (!value(entry, last, depth + 1)) return false;
                out.set(item.string, std::move(entry));
            }
            break;
        }
        case 0x04000000u: { // kOSSerializeNumber: 8 bytes, width in bits
            uint64_t raw;
            if (size - pos < 8) return false;
            std::memcpy(&raw, data + pos, 8);
            pos += 8;
            if (length == 63 || length == 31) {
                double real;
                std::memcpy(&real, &raw, 8);
                out.type = CfValue::Type::Real;
                out.real = length == 31 ? double(float(real)) : real;
            } else if (length == 64 || length == 32 || length == 16 || length == 8) {
                out = CfValue::number(int64_t(length == 64 ? raw : raw & ((uint64_t(1) << length) - 1)));
            } else { error = "number width " + std::to_string(length); return false; }
            break;
        }
        case 0x08000000u: case 0x09000000u: { // symbol (length counts the NUL), string
            const auto* text = bytes(length);
            if (!text) return false;
            if (type == 0x08000000u && (!length || text[length - 1])) { error = "unterminated symbol"; return false; }
            out = CfValue::text(std::string(reinterpret_cast<const char*>(text), length - (type == 0x08000000u)));
            break;
        }
        case 0x0a000000u: { // data
            const auto* raw = bytes(length);
            if (!raw) return false;
            out.type = CfValue::Type::Data;
            out.data.assign(raw, raw + length);
            break;
        }
        case 0x0b000000u: out = CfValue::flag(length != 0); break; // boolean
        default: error = "object type " + std::to_string(type >> 24); return false;
        }
        storage.push_back(std::make_unique<CfValue>(out));
        objects[index] = storage.back().get();
        return true;
    }
};
} // namespace

bool decode_osserialize_binary(const uint8_t* data, size_t size, CfValue& out, std::string& error) {
    // kOSSerializeBinarySignature "\323\0\0" is compared with strcmp; the
    // indexed form (0xd4) is a different encoding.
    if (size < 4 || data[0] != 0xd3 || data[1]) {
        error = size >= 1 && data[0] == 0xd4 ? "indexed binary serialization" : "not a binary serialization";
        return false;
    }
    OsBinaryReader reader{data, size, 4, {}, {}, error};
    bool end = false;
    if (!reader.value(out, end, 0)) {
        if (error.empty()) error = "truncated binary serialization";
        return false;
    }
    // OSUnserializeBinary returns once a collection's last element closes it
    // (anything after it is not read). Any other top-level object must carry
    // the end bit, or the loop reads on and fails at the next token or at
    // the end of the buffer.
    const bool filled = !out.items.empty() || !out.entries.empty();
    if (!filled && !end) { error = "top-level object without the end bit"; return false; }
    return true;
}

bool encode_osserialize_binary(const CfValue& value, std::vector<uint8_t>& out) {
    out.assign({0xd3, 0, 0, 0});
    uint32_t tag = 0;
    std::vector<std::pair<std::string, uint32_t>> symbols;
    bool supported = true;
    auto object = [&](uint32_t key, const void* bytes, size_t size) {
        const auto at = out.size();
        out.resize(at + 4 + ((size + 3) & ~size_t(3)));
        std::memcpy(out.data() + at, &key, 4);
        if (size) std::memcpy(out.data() + at + 4, bytes, size);
        ++tag;
    };
    auto write = [&](auto& self, const CfValue& v, bool last) -> void {
        const uint32_t end = last ? 0x80000000u : 0;
        switch (v.type) {
        case CfValue::Type::Dictionary:
            object(end | 0x01000000u | uint32_t(v.entries.size()), nullptr, 0);
            for (size_t i = 0; i < v.entries.size(); ++i) {
                const auto& name = v.entries[i].first.string;
                const auto known = std::find_if(symbols.begin(), symbols.end(),
                                                [&](const auto& symbol) { return symbol.first == name; });
                if (known != symbols.end()) {
                    const uint32_t reference = 0x0c000000u | known->second;
                    const auto at = out.size();
                    out.resize(at + 4);
                    std::memcpy(out.data() + at, &reference, 4);
                } else {
                    symbols.emplace_back(name, tag);
                    object(0x08000000u | uint32_t(name.size() + 1), name.c_str(), name.size() + 1);
                }
                self(self, v.entries[i].second, i + 1 == v.entries.size());
            }
            break;
        case CfValue::Type::Array:
            object(end | 0x02000000u | uint32_t(v.items.size()), nullptr, 0);
            for (size_t i = 0; i < v.items.size(); ++i) self(self, v.items[i], i + 1 == v.items.size());
            break;
        case CfValue::Type::Integer: {
            const uint32_t bits = v.integer >= 0 && v.integer <= INT64_C(0xffffffff) ? 32 : 64;
            object(end | 0x04000000u | bits, &v.integer, 8);
            break;
        }
        case CfValue::Type::Bool: object(end | 0x0b000000u | (v.boolean ? 1u : 0u), nullptr, 0); break;
        case CfValue::Type::String: object(end | 0x09000000u | uint32_t(v.string.size()), v.string.data(), v.string.size()); break;
        case CfValue::Type::Data: object(end | 0x0a000000u | uint32_t(v.data.size()), v.data.data(), v.data.size()); break;
        default: supported = false; break;
        }
    };
    write(write, value, true);
    return supported;
}
} // namespace ipa
