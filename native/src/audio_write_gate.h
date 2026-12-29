#pragma once

namespace ipa::audio_write_gate {
// Cancellation may arrive while the caller finds a free buffer or prepares
// PCM. Return the result of a write already entered, rather than dropping its
// accounting if cancellation arrives during that call.
template<class Stop,class Prepare,class Send>
bool submit(Stop&& stop,Prepare&& prepare,Send&& send) {
    if (stop()) return false;
    prepare();
    if (stop()) return false;
    return send();
}
} // namespace ipa::audio_write_gate
