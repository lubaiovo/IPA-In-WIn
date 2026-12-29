#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ipa::dns_wire {
inline uint32_t be32(const uint8_t* p) { return uint32_t(p[0])<<24 | uint32_t(p[1])<<16 | uint32_t(p[2])<<8 | p[3]; }
inline uint16_t be16(const uint8_t* p) { return uint16_t(p[0])<<8 | p[1]; }
inline void put32(std::vector<uint8_t>& b,uint32_t n) { for (int s=24;s>=0;s-=8) b.push_back(uint8_t(n>>s)); }
inline void put16(std::vector<uint8_t>& b,uint16_t n) { b.push_back(uint8_t(n>>8)); b.push_back(uint8_t(n)); }
struct Record { std::string name; uint16_t type; uint32_t ttl; std::vector<uint8_t> data; int error=0; };
inline std::string lower(std::string s) {
    if(!s.empty() && s.back()=='.') s.pop_back();
    std::transform(s.begin(),s.end(),s.begin(),[](unsigned char ch){return char(ch>='A'&&ch<='Z'?ch+32:ch);});
    return s;
}
struct Packet {
    std::vector<uint8_t> bytes;
    uint8_t byte(size_t at) const { if(at>=bytes.size()) throw std::out_of_range("DNS answer"); return bytes[at]; }
    uint16_t word(size_t at) const { return uint16_t(byte(at)<<8 | byte(at+1)); }
    // RFC 1035 sec. 4.1.4: a pointer replaces the remaining labels with a
    // prior occurrence. Neither an inline label nor a pointer may borrow
    // bytes from the next RR. Each jump strictly shrinks the readable prefix.
    std::vector<uint8_t> name(size_t& at, size_t end=SIZE_MAX, std::span<uint8_t> labels={}) const {
        std::vector<uint8_t> out;
        size_t next=at, limit=std::min(end,bytes.size());
        unsigned jumps=0;
        for(;;) {
            if(next>=limit) throw std::out_of_range("DNS name");
            // In multicast packets the caller tracks all decoded label
            // boundaries, excluding bytes inside TXT, addresses and headers.
            if(!labels.empty()) labels[next]=1;
            const uint8_t n=bytes[next];
            if((n&0xc0)==0xc0) {
                if(next+1>=limit || ++jumps>64) throw std::out_of_range("DNS pointer");
                if(jumps==1) at=next+2;
                limit=next;
                next=size_t(n&0x3f)<<8 | bytes[next+1];
                if(next<12 || next>=limit || (!labels.empty() && !labels[next]))
                    throw std::out_of_range("DNS pointer target");
                continue;
            }
            if(n>63 || out.size()+n>=255 || n>=limit-next) throw std::out_of_range("DNS label");
            out.insert(out.end(),bytes.begin()+next,bytes.begin()+next+1+n);
            next+=size_t(n)+1;
            if(!n) break;
        }
        if(!jumps) at=next;
        return out;
    }
};
// DNSCommon.c ConvertDomainNameToCString.
inline std::string text_name(std::span<const uint8_t> wire) {
    std::string out;
    for(size_t at=0;at<wire.size() && wire[at];at+=size_t(wire[at])+1) {
        if(wire[at]>63 || wire[at]>=wire.size()-at) throw std::out_of_range("DNS text label");
        for(uint8_t ch:wire.subspan(at+1,wire[at])) {
            if(ch=='.' || ch=='\\') { out+='\\'; out+=char(ch); }
            else if(ch>' ') out+=char(ch);
            else { char digits[8]; std::snprintf(digits,sizeof digits,"\\%03u",ch); out+=digits; }
        }
        out+='.';
    }
    return out.empty()?".":out;
}
inline Record read_record(const Packet& packet,size_t& at,uint16_t& cls,std::span<uint8_t> labels={}) {
    const bool multicast=!labels.empty();
    Record record; record.name=text_name(packet.name(at,SIZE_MAX,labels)); record.type=packet.word(at);
    cls=packet.word(at+2); record.ttl=uint32_t(packet.word(at+4))<<16 | packet.word(at+6);
    const size_t length=packet.word(at+8);
    at+=10;
    const size_t end=at+length;
    if(end>packet.bytes.size()) throw std::out_of_range("DNS answer record");
    // RFC 3597: only the names in the records of RFC 1035 (and SRV) may be compressed.
    const size_t fixed=record.type==15?2:record.type==33?6:0;
    // RFC 6762 sec. 18.14 additionally permits compression in mDNS NSEC.
    const int names=record.type==6?2:record.type==2 || record.type==5 || record.type==12 || record.type==15 ||
                    record.type==33 || (multicast && record.type==47);
    if(names) {
        if(length<fixed) throw std::out_of_range("DNS short record");
        record.data.assign(packet.bytes.begin()+at,packet.bytes.begin()+at+fixed);
        at+=fixed;
        for(int i=0;i<names;++i) {
            const auto part=packet.name(at,end,labels);
            record.data.insert(record.data.end(),part.begin(),part.end());
        }
        if(multicast && record.type!=47 && end-at!=(record.type==6?20:0))
            throw std::out_of_range("DNS trailing RDATA");
    }
    if(multicast) {
        if((record.type==1 && length!=4) || (record.type==28 && length!=16))
            throw std::out_of_range("DNS address");
        if(record.type==16) for(size_t i=at;i<end;) {
            i+=1+packet.bytes[i];
            if(i>end) throw std::out_of_range("DNS TXT");
        }
        if(record.type==47) for(size_t i=at;i<end;) {
            if(end-i<2 || !packet.bytes[i+1] || packet.bytes[i+1]>32 || packet.bytes[i+1]>end-i-2)
                throw std::out_of_range("DNS NSEC");
            i+=2+packet.bytes[i+1];
        }
    }
    record.data.insert(record.data.end(),packet.bytes.begin()+at,packet.bytes.begin()+end);
    at=end;
    return record;
}

constexpr size_t max_packet=9000; // RFC 6762 sec. 17
struct Question {
    std::string name;
    uint16_t type;
    bool matches(const auto& k) const { return (type==255 || k.type==type) && lower(k.name)==lower(name); }
};
struct Message {
    bool answer;
    std::vector<Question> questions;
    std::vector<std::pair<Record,bool>> records;
    std::vector<Record> authority;
};
// Decode the complete datagram before changing any cache state. In a
// query, known answers and proposed records have different roles.
inline Message read_message(const Packet& p) {
    if(p.bytes.size()<12 || p.bytes.size()>max_packet || (p.word(2)&0x780f))
        throw std::out_of_range("mDNS header");
    Message m{(p.word(2)&0x8000)!=0};
    if(m.answer && (p.word(2)&0x0200)) throw std::out_of_range("truncated mDNS answer");
    std::vector<uint8_t> labels(p.bytes.size());
    size_t at=12;
    for(int i=0;i<p.word(4);++i) {
        auto name=text_name(p.name(at,SIZE_MAX,labels));
        const auto type=p.word(at);
        const int cls=p.word(at+2)&0x7fff;
        if(cls==1 || cls==255) m.questions.push_back({std::move(name),type});
        at+=4;
    }
    const int answers=p.word(6), authority=answers+p.word(8);
    for(int i=0;i<authority+p.word(10);++i) {
        uint16_t cls;
        auto r=read_record(p,at,cls,labels);
        if((cls&0x7fff)!=1) continue;
        if(m.answer || i<answers) m.records.emplace_back(std::move(r),(cls&0x8000)!=0);
        else if(i<authority) m.authority.push_back(std::move(r));
    }
    if(at!=p.bytes.size()) throw std::out_of_range("mDNS trailing data");
    return m;
}
}
