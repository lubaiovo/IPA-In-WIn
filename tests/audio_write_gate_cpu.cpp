#include "audio_write_gate.h"
#include <cstdio>
#include <stdexcept>
#include <string>

namespace {
using ipa::audio_write_gate::submit;
void require(bool yes,const char* what){if(!yes) throw std::runtime_error(what);}

struct Model {
    std::string seen;
    bool stop_requested = false;
    bool cancel_on_prepare = false;
    bool cancel_in_writer = false;
    bool throws_preparing = false;
    bool accepted_by_writer = true;
    unsigned committed=0;
    bool run() {
        const auto ok=submit([&]{ seen+='C'; return stop_requested; },[&]{
            seen+='P';
            if (throws_preparing) throw std::runtime_error("bad synthetic samples");
            if (cancel_on_prepare) stop_requested=true;
        },[&]{
            seen+='W';
            if (cancel_in_writer) stop_requested=true;
            return accepted_by_writer;
        });
        if (ok) {seen+='A'; ++committed;}
        return ok;
    }
};

unsigned grid() {
    unsigned cases=0;
    for (bool before : {false,true}) for (bool stop_at_prepare : {false,true}) for (bool writer_ok : {false,true}) {
        Model m;
        m.stop_requested=before;
        m.cancel_on_prepare=stop_at_prepare;
        m.accepted_by_writer=writer_ok;
        const auto actual=m.run();
        const auto expected=(!before && !stop_at_prepare && writer_ok);
        const auto trace=before?"C":stop_at_prepare?"CPC":writer_ok?"CPCWA":"CPCW";
        require(actual==expected && m.seen==trace && m.committed==unsigned(expected),
                "exact callbacks/counters");
        ++cases;
    }
    return cases;
}
void anchors() {
    Model user_stopped;
    user_stopped.cancel_on_prepare=true;
    require(!user_stopped.run() && user_stopped.seen=="CPC" && !user_stopped.committed,
            "PCM owned staging may be prepared but not sent after stop was observed");
    Model current;
    current.cancel_in_writer=true;
    require(current.run() && current.seen=="CPCWA" && current.committed==1 && current.stop_requested,
            "device call already entered is still accounted once");
    current.seen.clear();
    require(!current.run() && current.seen=="C" && current.committed==1,"following call does not submit");
    Model invalid;
    invalid.throws_preparing=true;
    bool threw=false;
    try { (void)invalid.run(); }
    catch(const std::runtime_error& e) {threw=(std::string(e.what())=="bad synthetic samples");}
    require(threw && invalid.seen=="CP" && !invalid.committed,"existing preparation error propagates");
    Model refused;
    refused.accepted_by_writer=false;
    refused.cancel_in_writer=true;
    require(!refused.run() && refused.seen=="CPCW" && !refused.committed,"failed in-flight writer does not commit");
}
} // namespace

int main() {
    try {
        const auto cases=grid();
        anchors();
        std::printf("audio-write-gate-cpu: cases=%u anchors=5 fake_writer_only=1\n",cases);
        std::puts("audio-write-gate-cpu: stop before write prevents publication; accepted already-started writer accounted; no device or actual memory endpoint");
    } catch(const std::exception& e) {
        std::fprintf(stderr,"audio-write-gate-cpu: %s\n",e.what()); return 1;
    }
}
