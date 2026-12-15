#pragma once

namespace ipa {
// Diagnostic snapshot only. Inert unless IPA_TRACE_ULOCK=1 was set at startup.
// Call outside Kernel locks; printing never reads live guest or queue state.
void dump_ulock_trace();
}
