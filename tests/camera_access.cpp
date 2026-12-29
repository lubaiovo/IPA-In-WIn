// No interactive answers and no request to start the PC's camera.
#include "camera.h"
#include <cassert>
#include <iostream>
#include <thread>
#include <vector>

using ipa::Camera;
using State = Camera::State;

int main() {
    int prompts = 0, wakes = 0;
    Camera::Answer answer;
    auto prompt = [&](Camera::Answer cb) { ++prompts; answer = std::move(cb); };
    auto wake = [&] { ++wakes; };
    auto input = std::make_shared<Camera>(true, prompt);
    ipa::CameraFrame frame;
    assert(input->state() == State::Unknown && !input->start(0));
    std::vector<std::thread> peers;
    for (int i = 0; i < 12; ++i)
        peers.emplace_back([&] { assert(input->ask(wake) == State::Unknown); });
    for (auto& t : peers) t.join();
    assert(prompts == 1 && !wakes && !input->read(0, frame));
    answer(0, false);
    assert(wakes == 1 && input->ask(wake) == State::Allowed && prompts == 1);
    assert(input->start(100) && input->active() && input->read(100, frame));
    input->suspend(true);
    assert(!input->active() && !input->start(200) && !input->read(400000, frame));
    input->suspend(false);
    assert(!input->active() && input->start(500000, 42, 1));
    assert(!input->read(500000, frame, 42, 2) && !input->read(500000, frame, 41, 1));
    input->stop(42, 2);
    input->disconnect(41);
    assert(input->active() && input->read(500000, frame, 42, 1) && frame.number == 0);
    auto full = frame.nv12(true);
    assert(full.size() == 640*480*3/2 && full[0] == 255 && full[639] == 0);
    assert(full[400] == 77 && full[640*480+400] == 85 && full[640*480+401] == 255);
    // One missed poll can still drain both frames with their original PTS.
    assert(input->read(1200000, frame, 42, 1) && frame.number == 1 && frame.pts == 833333);
    assert(input->read(1200000, frame, 42, 1) && frame.number == 2 && frame.pts == 1166666);
    assert(!input->read(1200000, frame, 42, 1));
    assert(input->read(3500000, frame, 42, 1) && frame.number == 9 && frame.pts == 3500000);
    input->disconnect(42);
    assert(!input->active() && input->start(600000, 43, 1));
    input->stop(42, 1);
    assert(input->read(600000, frame, 43, 1));
    input->suspend(true);
    assert(!input->active() && !input->read(700000, frame, 43, 1));
    input->suspend(false);
    assert(!input->read(800000, frame, 42, 1) && !input->active());
    assert(input->read(800000, frame, 43, 1) && input->active());
    input->suspend(true);
    input->stop(43, 1);
    input->suspend(false);
    assert(!input->read(900000, frame, 43, 1) && !input->active());
    input->end();
    assert(input->state() == State::Denied && !input->active() && !input->start(600000));
    auto closed = std::make_shared<Camera>(true, prompt);
    closed->ask(wake);
    closed->end(true);
    answer(0, false);
    assert(closed->state() == State::Denied && wakes == 2);
    auto gone = std::make_shared<Camera>(true, prompt);
    gone->ask(wake);
    gone->end();
    answer(0, false);
    assert(gone->state() == State::Denied && wakes == 2);
    auto pc = std::make_shared<Camera>(false, prompt);
    pc->ask(wake);
    answer(0, false);
    assert(pc->state() == State::Denied && wakes == 3);
    auto denied = std::make_shared<Camera>(true, [](Camera::Answer cb) { cb(1, true); });
    denied->ask(wake);
    assert(denied->state() == State::Denied && wakes == 4 && !denied->start(0));
    std::cout << "camera permission and pattern lifetime OK\n";
}
