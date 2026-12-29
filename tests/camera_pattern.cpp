// Standalone, no camera APIs. Supply a path to pass one frame to camera_probe.m.
#include "camera_frame.h"
#include <cassert>
#include <fstream>
#include <iostream>

int main(int argc, char** argv) {
    ipa::CameraPattern source(100);
    ipa::CameraFrame frame;
    assert(!source.read(99, frame));
    assert(source.read(100, frame));
    assert(frame.width == 640 && frame.height == 480 && frame.bgra.size() == 640*480*4);
    assert(frame.number == 0 && frame.duration == 333333 && frame.pts == 100);
    auto data = frame.video_range();
    assert(data.size() == 640*480*3/2);
    assert(data[0] == 235 && data[639] == 16 && data[640*480] == 128 && data[640*480+1] == 128);
    assert(data[400] == 82 && data[640*480+400] == 90 && data[640*480+401] == 240);
    auto first = frame.bgra;
    for (int i = 1; i <= 30; ++i) {
        auto due = frame.pts + frame.duration;
        assert(!source.read(due-1, frame));
        assert(source.read(due, frame));
        assert(frame.number == i && frame.pts == due);
    }
    assert(frame.pts == 10000100 && frame.bgra != first);
    assert(source.read(12345678900100LL, frame) && frame.number == 37037036);
    assert(!source.read(12345678900100LL, frame));
    assert(!source.read(100, frame));
    if (argc == 2) {
        std::ofstream output(argv[1], std::ios::binary);
        output.write(reinterpret_cast<const char*>(frame.bgra.data()), frame.bgra.size());
        if (!output) return 1;
    }
    std::cout << "BGRA/420v 640x480 30 fps, frame " << frame.number << " at " << frame.pts << '\n';
}
