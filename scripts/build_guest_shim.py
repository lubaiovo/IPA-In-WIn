"""Builds the guest-side IPAShim.dylib (arm64 + arm64e, ad-hoc signed) from native/guest/shim/.

Output: .build/native-guest/IPAShim.dylib, install name
/usr/lib/ipaworkbench/IPAShim.dylib (the runner serves it at that path and
sets DYLD_INSERT_LIBRARIES; see `ipa-runner --shim`).

The image is universal. dyld picks the arm64 slice in App processes and the
arm64e slice in arm64e system processes (WebKit's GPU process loads it as the
Metal driver bundle); an arm64e process with pointer authentication enabled
rejects a plain arm64 image as an incompatible architecture.
"""
from __future__ import annotations

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from build_native_samples import BIN, ROOT, VARIANTS, clang, run  # noqa: E402

SOURCES = ROOT / "native" / "guest" / "shim"
OUT = ROOT / ".build" / "native-guest" / "IPAShim.dylib"

# arm64e images use chained fixups: authenticated pointers are only
# expressible as DYLD_CHAINED_PTR_ARM64E fixups.
SLICES = {
    "arm64": (VARIANTS["legacy"], ["-Wl,-no_fixup_chains"]),
    "arm64e": ({"target": "arm64e-apple-ios14.0"}, ["-Wl,-fixup_chains"]),
}


def build() -> Path:
    OUT.parent.mkdir(parents=True, exist_ok=True)
    sources = sorted(str(p) for p in SOURCES.glob("*.m"))
    slices = []
    for arch, (variant, fixups) in SLICES.items():
        out = OUT.with_name(f"{OUT.stem}.{arch}{OUT.suffix}")
        run(clang(variant, "-dynamiclib", "-fobjc-arc", *fixups, "-Wl,-adhoc_codesign",
                  "-install_name", "/usr/lib/ipaworkbench/IPAShim.dylib", "-framework", "Foundation",
                  "-framework", "CoreFoundation", "-framework", "CoreGraphics",
                  "-framework", "QuartzCore", "-framework", "Metal", "-framework", "IOSurface", "-framework", "AudioToolbox",
                  "-framework", "AVFAudio", "-weak_framework", "OpenAL", "-framework", "Security", "-lobjc", "-lMobileGestalt",
                  "-F/System/Library/PrivateFrameworks", "-framework", "MobileKeyBag",
                  *sources, "-o", str(out)))
        slices.append(str(out))
    run([str(BIN / "lipo.exe"), "-create", *slices, "-output", str(OUT)])
    for path in slices:
        Path(path).unlink()
    return OUT


if __name__ == "__main__":
    # Run alone, it writes only where it is told: the default output is the
    # formal shim, which only an explicit --formal may replace. Candidates
    # are built with scripts/dev/shim_staged.py.
    if sys.argv[1:] != ["--formal"]:
        sys.exit("usage: build_guest_shim.py --formal  (replaces the formal IPAShim.dylib; "
                 "candidates: scripts/dev/shim_staged.py)")
    print(build())
