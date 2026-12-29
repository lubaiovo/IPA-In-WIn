#include "camera_frame.h"
#include <algorithm>
#include <array>
#include <utility>

namespace ipa {
namespace {
// QR version 1-L, byte mode "CAMERA-2220", mask 0. MSB at the left.
constexpr unsigned qr[] = {
    0x1fcb7f, 0x104e41, 0x175b5d, 0x174a5d, 0x17455d, 0x104141,
    0x1fd57f, 0x001b00, 0x1dfec4, 0x1e289a, 0x0a551f, 0x071481,
    0x0b4da5, 0x001eb6, 0x1fda1f, 0x105b81, 0x175a94, 0x1742a2,
    0x175d3d, 0x105eb2, 0x1fd19f
};
constexpr uint16_t digits[] = { // 3 by 5, top row first
    075557, 026227, 071747, 071717, 055711, 074717, 074757, 071111, 075757, 075717
};
constexpr int64_t second = 10000000;
constexpr int64_t time_of(uint64_t n) { return int64_t(n / 30) * second + int64_t(n % 30) * second / 30; }
}

bool CameraPattern::read(int64_t now, CameraFrame& frame) {
    if (now < start_ || now - start_ < time_of(next_)) return false;
    const auto elapsed = now - start_;
    const uint64_t due = elapsed / second * 30 + ((elapsed % second + 1) * 30 - 1) / second;
    // Keep up to three capture instants (generated lazily). Short scheduling
    // stalls should not discard images. After a long stall return live video.
    const uint64_t n = due - next_ < 3 ? next_ : due;
    const int width = hd_ ? 1280 : 640, height = hd_ ? 720 : 480;
    CameraFrame out{unsigned(width), unsigned(height), start_ + time_of(n), time_of(n+1) - time_of(n), n};
    out.bgra.resize(out.width * out.height * 4);
    auto pixel = out.bgra.data();
    std::array<uint16_t, 10> label;
    uint64_t value = n;
    for (auto it = label.rbegin(); it != label.rend(); ++it, value /= 10) *it = digits[value % 10];
    for (int row = 0; row < height; ++row) {
        for (int col = 0; col < width; ++col) {
            unsigned color = 7 - ((col + (n % (width/2)) * 2) % width) / (width/8);
            const int x = col - (width-640)/2, y = row - (height-480)/2;
            if (x >= 175 && x < 465 && y >= 65 && y < 355) {
                const int u = (x - 175) / 10 - 4, v = (y - 65) / 10 - 4;
                color = u >= 0 && v >= 0 && u < 21 && v < 21 && (qr[v] >> (20-u) & 1) ? 0 : 7;
            } else if (y >= 380 && y < 460) {
                const int u = x / 12 - 6, v = (y - 390) / 12;
                color = y >= 390 && u >= 0 && u < 40 && v < 5 && u % 4 < 3 &&
                        (label[u/4] >> (14 - 3*v - u%4) & 1) ? 7 : 0;
            }
            *pixel++ = (color & 1) ? 255 : 0;
            *pixel++ = (color & 4) ? 255 : 0;
            *pixel++ = (color & 2) ? 255 : 0;
            *pixel++ = 255;
        }
    }
    next_ = n + 1;
    frame = std::move(out);
    return true;
}

std::vector<uint8_t> CameraFrame::nv12(bool full_range) const {
    if (!width || !height || ((width | height) & 1) || bgra.size() % 4 || bgra.size()/4 != size_t(width)*height) return {};
    const size_t count = bgra.size()/4;
    std::vector<uint8_t> bytes(count + count/2);
    auto uv = bytes.data() + count;
    // BT.601 video or full levels, one interleaved CbCr pair per 2x2 box.
    for (size_t y = 0; y < height; y += 2) {
        for (size_t x = 0; x < width; x += 2) {
            int r = 0, g = 0, b = 0;
            for (size_t i : {y*width+x, y*width+x+1, (y+1)*width+x, (y+1)*width+x+1}) {
                auto p = bgra.data() + 4*i;
                bytes[i] = full_range ? uint8_t((77*p[2] + 150*p[1] + 29*p[0] + 128) >> 8)
                                      : uint8_t(16 + ((66*p[2] + 129*p[1] + 25*p[0] + 128) >> 8));
                r += p[2];
                g += p[1];
                b += p[0];
            }
            const int cb = full_range ? 128*b - 85*g - 43*r : 112*b - 74*g - 38*r;
            const int cr = full_range ? 128*r - 107*g - 21*b : 112*r - 94*g - 18*b;
            *uv++ = uint8_t(std::clamp(128 + ((cb + 512) >> 10), 0, 255));
            *uv++ = uint8_t(std::clamp(128 + ((cr + 512) >> 10), 0, 255));
        }
    }
    return bytes;
}
} // namespace ipa
