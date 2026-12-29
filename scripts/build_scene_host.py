"""Builds the guest scene host App (arm64, ad-hoc signed) from native/guest/scenehost/.

Output: .build/native-guest/SceneHost.app. Its Info.plist declares the
FrontBoard service domain the same way SpringBoard.app/Info.plist does
(BSServiceDomains), so the real BoardServices in the host vends the
application-support and workspace services on
com.apple.frontboard.systemappservices. Run it as the job of a pair launch:

    ipa-runner SceneHost.app --client-app <App> --dyld-cache ... --dyld-start \
        --launchd-service com.apple.frontboard.systemappservices --shim IPAShim.dylib -- <App bundle id>
"""
from __future__ import annotations

import plistlib
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from build_native_samples import ROOT, THEOS, VARIANTS, clang, run  # noqa: E402

SOURCES = ROOT / "native" / "guest" / "scenehost"
APP = ROOT / ".build" / "native-guest" / "SceneHost.app"
MACH_NAME = "com.apple.frontboard.systemappservices"
INPUT_UI = "com.apple.inputservice.input-ui-host"


# A client of assetsd like the Photos App: +[PLSecurity isEntitledForPhotoKit] 0x19facbf30, and tccd lets it in.
# assetsd lets only a client with a name like this one delete for good, which is the Photos App on a device
PHOTO_FOLDER = "com.apple.ipaworkbench.photofolder"
PHOTO_FOLDER_ENTITLEMENTS = {
    "application-identifier": PHOTO_FOLDER,
    "com.apple.photos.bourgeoisie": True,
    "com.apple.private.photos.allowassetexpunge": True,
    "com.apple.private.tcc.allow": ["kTCCServicePhotos", "kTCCServicePhotosAdd"],
}


def build_photo_folder(program: Path) -> None:
    """The job that keeps the photo library and a folder of the PC alike (native/src/photo_library.h starts it)."""
    run(clang(VARIANTS["legacy"], "-fobjc-arc", "-Wl,-no_fixup_chains", "-Wl,-adhoc_codesign", "-framework", "Foundation",
              "-framework", "Photos", "-framework", "ImageIO", "-framework", "AVFoundation",
              "-framework", "UniformTypeIdentifiers", "-lobjc", str(ROOT / "native/guest/photofolder/PhotoFolder.m"), "-o", str(program)))
    with tempfile.TemporaryDirectory(prefix="photo-folder-") as directory:
        file = Path(directory) / "entitlements.plist"
        file.write_bytes(plistlib.dumps(PHOTO_FOLDER_ENTITLEMENTS))
        run([str(THEOS / "bin/ldid.exe"), "-Hsha256", f"-I{PHOTO_FOLDER}", f"-S{file}", str(program)])


def build_camera_driver(program: Path) -> None:
    """The runner mounts this image in the system volume only for an enabled camera."""
    run(clang({"target": "arm64e-apple-ios14.0"}, "-dynamiclib", "-fobjc-arc", "-Wl,-fixup_chains",
              "-Wl,-adhoc_codesign", "-install_name", "/System/Library/MediaCapture/H13ISP.mediacapture",
              "-framework", "Foundation", "-framework", "CoreMedia", "-framework", "CoreGraphics",
              "-framework", "CoreVideo", "-lobjc", str(ROOT / "native/guest/capture/Capture.m"),
              "-o", str(program)))


def build(app: Path = APP, *, scene_source: Path | None = None) -> Path:
    app.mkdir(parents=True, exist_ok=True)
    sources = sorted(str(scene_source if scene_source and p.name == "SceneHost.m" else p) for p in SOURCES.glob("*.m"))
    run(clang(VARIANTS["legacy"], "-fobjc-arc", "-Wl,-no_fixup_chains", "-Wl,-adhoc_codesign",
              "-framework", "Foundation", "-framework", "CoreGraphics", "-lobjc",
              *sources, "-o", str(app / "SceneHost")))
    build_photo_folder(app / "PhotoFolder")
    build_camera_driver(app / "IPACaptureV1.mediacapture")
    info = {
        "CFBundleExecutable": "SceneHost",
        "CFBundleIdentifier": "dev.ipaworkbench.scenehost",
        "CFBundleName": "SceneHost",
        "CFBundleVersion": "1",
        "CFBundleShortVersionString": "1.0",
        "MinimumOSVersion": "14.0",
        "BSServiceDomains": {
            "com.apple.frontboard": {
                "MachName": MACH_NAME,
                "Services": {
                    "com.apple.frontboard.workspace-service": {},
                    "com.apple.frontboard.layout-monitor": {},
                    "com.apple.uis.applicationSupportService": {},
                },
            },
            # InputUI.app, /System/Library/LaunchAngels/com.apple.InputUI.plist
            INPUT_UI: {"MachName": INPUT_UI, "Services": {"com.apple.inputservice.ui": {}, "com.apple.rti-autofill": {}}},
        },
        # runningboardd's name (/System/Library/LaunchDaemons/com.apple.runningboardd.plist): RunningBoard.m
        # lsd (com.apple.lsd.plist): OpenLinks.m, Identifiers.m; locationd (com.apple.locationd.plist): Location.m;
        # tccd (com.apple.tccd.plist): Privacy.m; SpringBoard: Alerts.m; sharingd (com.apple.sharingd.plist): ShareSheet.m;
        # promotedcontentd (com.apple.ap.promotedcontentd.plist): Attribution.m
        "IPAMachServices": [INPUT_UI, "com.apple.UIKit.KeyboardManagement", "com.apple.UIKit.KeyboardManagement.hosted",
                            "com.apple.runningboard", "com.apple.lsd.open", "com.apple.lsd.advertisingidentifiers",
                            "com.apple.locationd.registration",
                            "com.apple.locationd.synchronous", "com.apple.tccd", "com.apple.SBUserNotification",
                            "com.apple.sharing.sharesheet", "com.apple.ap.promotedcontent.attributionservice"],
        # lsd's name: LaunchServices.m, only with the database of the firmware (native/src/exec.cpp)
        "IPALaunchServices": ["com.apple.lsd.mapdb"],
        # containermanagerd's names: Containers.m, only with an App (exec.cpp)
        "IPAContainerServices": ["com.apple.containermanagerd", "com.apple.containermanagerd.system"],
    }
    (app / "Info.plist").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_XML))
    return app


if __name__ == "__main__":
    print(build())
