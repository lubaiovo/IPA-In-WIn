"""Offline 21D61 media probes. Build under the project's compiler lock.
Example: python tests/probe_codecs.py --system F:/... build
         python tests/probe_codecs.py --system F:/... caps web read play:avc-1080
"""
import argparse
import base64
import csv
import ctypes
import json
import os
from pathlib import Path
import plistlib
import statistics
import struct
import subprocess
import sys
import time
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from fixture_hevc10 import CLIPS
from fixture_video60 import movie, stream, simple_profile, vp9, av1_config
from fixture_codec_audio import streams
from fixture_hevc_gray import clip as gray_clip

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / ".build/codec-probe"
APP = OUT / "CodecMatrix.app"
sys.path.insert(0, str(ROOT / "scripts"))


def rows():
    for h, level, hevc, av1, vp in [(1080, "2A", "123", "09", "42"), (2160, "34", "153", "13", "52")]:
        for name, value, codec in [
                ("baseline", "avc1.42C0"+level, "avc1"), ("main", "avc1.4D00"+level, "avc1"),
                ("high", "avc1.6400"+level, "avc1"), ("high10", "avc1.6E00"+level, "avc1"),
                ("high422", "avc1.7A00"+level, "avc1"), ("high444", "avc1.F400"+level, "avc1"),
                ("hevc", f"hvc1.1.6.L{hevc}.B0", "hvc1"), ("main10", f"hvc1.2.4.L{hevc}.B0", "hvc1"),
                ("hev1", f"hev1.1.6.L{hevc}.B0", "hev1"), ("dv", "dvh1.08.09", "dvh1"),
                ("av1", f"av01.0.{av1}M.08", "av01"), ("av110", f"av01.0.{av1}M.10", "av01"),
                ("vp9", f"vp09.00.{vp}.08", "vp09"), ("mpeg4", "mp4v.20.9", "mp4v"),
                ("prores", "apcn", "apcn")]:
            kind = "video/quicktime" if name == "prores" else "video/mp4"
            yield [f"{name}-{h}", f'{kind}; codecs="{value}"', int.from_bytes(codec.encode(), "big"), h]
        yield [f"vp9-webm-{h}", f'video/webm; codecs="vp09.00.{vp}.08"', int.from_bytes(b"vp09","big"), h]
    for name, value in [("lc", "mp4a.40.2"), ("he", "mp4a.40.5"), ("hev2", "mp4a.40.29"),
                        ("alac", "alac"), ("flac", "flac"), ("opus", "opus"), ("mp3", "mp4a.6B"),
                        ("ac3", "ac-3"), ("eac3", "ec-3")]:
        yield [name, f'audio/mp4; codecs="{value}"', 0, 0]
    for name, mime in [("mp3-file", "audio/mpeg"), ("flac-file", "audio/flac"),
                       ("opus-webm", 'audio/webm; codecs="opus"'), ("hls", "application/vnd.apple.mpegurl")]:
        yield [name, mime, 0, 0]


WEB = """<!doctype html><video playsinline muted></video><script>
const send=s=>window.webkit.messageHandlers.result.postMessage(s), v=document.querySelector('video');
(async()=>{
for (const [name,mime,codec,h] of ROWS) {
 let config=h ? {video:{contentType:mime,width:h*16/9,height:h,bitrate:h*8000,framerate:60}}
              : {audio:{contentType:mime,channels:'2',bitrate:128000,samplerate:48000}};
 let line=[name,v.canPlayType(mime)||'-',...['MediaSource','ManagedMediaSource'].map(
    k=>window[k]?+window[k].isTypeSupported(mime):'-')];
 for (let type of ['file','media-source']) {
   try {const r=await navigator.mediaCapabilities.decodingInfo({type,...config});
        line.push([+r.supported,+r.smooth,+r.powerEfficient].join(''));}
   catch(e){line.push(e.name);}
 }
 send(line.join(' '));
}
send('done');
})().catch(e=>send('error '+e));
</script>"""

WEB_PLAY = """<!doctype html><body><script>
const send=s=>window.webkit.messageHandlers.result.postMessage(s);
const bytes=s=>Uint8Array.from(atob(s),c=>c.charCodeAt(0));
async function play(input,tag='video',attach) {
    const v=document.createElement(tag);
    v.muted=true;
    v.playsInline=true;
    v.disableRemotePlayback=true;
    v.setAttribute('disableremoteplayback','');
    document.body.appendChild(v);
    let timer;
    try {
        await new Promise((resolve,reject)=>{
            timer=setTimeout(()=>reject(Error('timeout '+v.readyState+' t='+v.currentTime)),12000);
            v.onended=resolve;
            v.onerror=()=>reject(Error('media '+v.error.code+' '+v.error.message));
            if(attach) attach(reject);
            if(typeof input==='string') v.src=input;
            else v.srcObject=input;
            v.play().catch(reject);
        });
        if(tag==='audio') return String(v.currentTime);
        return v.videoWidth+'x'+v.videoHeight+' '+v.currentTime+' frames='+
            (v.getVideoPlaybackQuality?.().totalVideoFrames??'?');
    } finally {
        clearTimeout(timer);
        if(typeof input!=='string') v.srcObject=null;
        v.removeAttribute('src');
        v.load();
        v.remove();
        if(typeof input==='string') URL.revokeObjectURL(input);
    }
}
(async()=>{
    const file=new Blob([bytes('FILE_DATA')],{type:'video/mp4'});
    for(const tag of file.type.startsWith('audio/') ? ['video','audio'] : ['video']){
        try {send(tag+' '+await play(URL.createObjectURL(file),tag));} catch(e){send(tag+' '+e);}
    }
    for(const key of ['MediaSource','ManagedMediaSource']){
        if(!window[key]){send(key+' absent');continue;}
        let step='create';
        try {
            const source=new window[key]();
            source.onstartstreaming=()=>send(key+' startstreaming');
            const attach=reject=>source.addEventListener('sourceopen',()=>{
                send(key+' sourceopen');
                try {
                    step='addSourceBuffer';
                    const sb=source.addSourceBuffer('video/mp4; codecs="avc1.6400LEVEL"');
                    step='appendBuffer';
                    sb.onupdateend=()=>{
                        step='endOfStream';
                        try {source.endOfStream();} catch(e){reject(e);}
                    };
                    sb.onerror=()=>{sb.onupdateend=null;reject(Error('buffer error'));};
                    sb.appendBuffer(bytes('SEGMENT_DATA'));
                } catch(e){reject(e);}
            },{once:true});
            // Attach the managed source directly after disabling remote playback.
            step='attach';
            const input=key==='ManagedMediaSource' ? source : URL.createObjectURL(source);
            send(key+' ended '+await play(input,'video',attach));
        } catch(e){send(key+' '+step+' '+e);}
    }
    send('done');
})().catch(e=>send('error '+e));
</script>"""


# Separate srcObject probe. Do not reuse the file player: a crashed GPU
# process can cause WebKit to reload the entire page.
WEB_STREAM = """<!doctype html><video playsinline muted disableremoteplayback></video><script>
const send=s=>window.webkit.messageHandlers.result.postMessage(s);
const v=document.querySelector('video');
let source=new ManagedMediaSource(), sb;
function log(e){send(e+' '+[source.readyState,v.readyState,v.currentTime,v.duration,sb?.updating,sb?.buffered.length]);}
for(const t of ['loadedmetadata','error','canplay','playing','ended','abort'])v.addEventListener(t,()=>{log(t);if(t==='ended'||t==='error')send('done');});
source.addEventListener("sourceopen",()=>{
 log("open");
 sb=source.addSourceBuffer('video/mp4; codecs="avc1.64002A"');
 const parts=PARTS;
 sb.addEventListener('updateend',step);
 sb.addEventListener('error',()=>log("buffererror"));
 function step(){
   log("step");
   if(parts.length) sb.appendBuffer(Uint8Array.from(atob(parts.shift()),c=>c.charCodeAt(0)));
   else {source.endOfStream(); v.play().catch(e=>send('play '+e));}
 }
 step();
},{once:true});
v.disableRemotePlayback=true;
v.srcObject=source;
setTimeout(()=>{log("timeout");send("done");},8000);
</script>"""


AUDIO = {"lc": ("silent.m4a", "mp4a.40.2", 1.024), "alac": ("pulse.m4a", "alac", 1.024),
         "opus": ("silent-opus.mp4", "opus", 1), "ac3": ("silent-ac3.mp4", "ac-3", 1.024),
         "eac3": ("silent-eac3.mp4", "ec-3", 1.024)}


def audio_pages():
    parts = dict(streams(True))
    for filename, data in streams():
        (APP / filename).write_bytes(data)
    for name, (filename, codec, _) in AUDIO.items():
        page = WEB_PLAY.replace("avc1.6400LEVEL", codec).replace("video/mp4", "audio/mp4")
        page = page.replace("FILE_DATA", base64.b64encode((APP / filename).read_bytes()).decode())
        page = page.replace("SEGMENT_DATA", base64.b64encode(b"".join(parts[filename])).decode())
        (APP / (name+".html")).write_text(page, encoding="utf8")
    for name, filename, mime in [("mp3","silent.mp3","audio/mpeg"), ("flac","pulse.flac","audio/flac")]:
        page = WEB_PLAY.replace('video/mp4; codecs="avc1.6400LEVEL"', mime).replace("video/mp4", mime)
        (APP / (name+".html")).write_text(page.replace("FILE_DATA", base64.b64encode(parts[filename]).decode())
                                              .replace("SEGMENT_DATA", base64.b64encode(parts[filename]).decode()), encoding="utf8")


def hls(args, spec):
    # Local VOD only, immutable init segment and one-second fMP4 fragments.
    codec, _, size = spec.rpartition("-")
    duration = 1
    if spec.removesuffix("-long") in AUDIO:
        spec = spec.removesuffix("-long")
        filename, _, duration = AUDIO[spec]
        parts = dict(streams(4 if size == "long" else 1))[filename]
    elif codec in ("main10", "main8"):
        height = int(size)
        parts = gray_clip(height, codec == "main10", fragments=True)
    elif codec == "vp9":
        parts = vp9(int(size), fragments=True)
    else:
        height = int(size)
        profile = {"baseline": 66, "main": 77, "hi10": 110, "": 100}[codec]
        parts = movie(height*16//9, height, profile, seconds=1 if codec else 6, fragments=True)
    playlist = '#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-TARGETDURATION:1\n#EXT-X-MEDIA-SEQUENCE:0\n'
    playlist += '#EXT-X-PLAYLIST-TYPE:VOD\n#EXT-X-MAP:URI="0.mp4"\n'
    playlist += ''.join(f'#EXTINF:{duration:.3f},\n{i}.mp4\n' for i in range(1, len(parts))) + '#EXT-X-ENDLIST\n'
    files = {f'/{i}.mp4': data for i, data in enumerate(parts)}
    files['/vod.m3u8'] = playlist.encode()

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path not in files:
                return self.send_error(404)
            data = files[self.path]
            self.send_response(200)
            mime = "audio/mp4" if spec in AUDIO else "video/mp4"
            self.send_header("Content-Type", "application/vnd.apple.mpegurl" if self.path.endswith("m3u8") else mime)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            if self.command == "GET":
                self.wfile.write(data)
        do_HEAD = do_GET

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            expected = duration * (len(parts) - 1) if spec in AUDIO else None
            return run(args, f"play:http://127.0.0.1:{server.server_port}/vod.m3u8", audio_seconds=expected)
        finally:
            server.shutdown()


def build():
    from build_native_dyld_sample import build_system_sample
    frameworks = "UIKit Foundation QuartzCore AVFoundation CoreMedia CoreVideo CoreFoundation VideoToolbox WebKit"
    build_system_sample(APP.stem, "codec_matrix.m", "-fobjc-arc", "-lobjc",
                        *(v for f in frameworks.split() for v in ("-framework", f)), output_dir=APP.parent)


def uncommon():
    for h in (1080, 2160):
        level = "42" if h == 1080 else "52"
        avc = "avc1.6E00" + ("2A" if h == 1080 else "34")
        webm = vp9(h, webm=True)
        for name, codec, file, segment in [
                ("vp9", f"vp09.00.{level}.08", vp9(h), b"".join(vp9(h, fragments=True))),
                ("vp9-webm", f"vp09.00.{level}.08", webm, webm),
                ("hi10", avc, movie(h*16//9, h, 110, 1), b"".join(movie(h*16//9, h, 110, 1, True)))]:
            ext = "webm" if name == "vp9-webm" else "mp4"
            (APP / f"{name}-{h}.{ext}").write_bytes(file)
            page = WEB_PLAY.replace("avc1.6400LEVEL", codec).replace("video/mp4", "video/"+ext)
            page = page.replace("FILE_DATA", base64.b64encode(file).decode())
            page = page.replace("SEGMENT_DATA", base64.b64encode(segment).decode())
            (APP / f"{name}-{h}.html").write_text(page, encoding="utf8")


def extra_fixtures():
    uncommon()
    for h in (1080, 2160):
        for depth in (8, 10):
            (APP / f"config-av1-{depth}-{h}.mp4").write_bytes(av1_config(h, depth == 10))
            clip = gray_clip(h, depth == 10)
            (APP / f"main{depth}-{h}.mp4").write_bytes(clip)
    audio_pages()


def pages():
    data = list(rows())
    (APP / "matrix.plist").write_bytes(plistlib.dumps(data))
    (APP / "web.html").write_text(WEB.replace("ROWS", json.dumps(data)), encoding="utf8")
    for h in (1080, 2160):
        width = h*16//9
        level = "2A" if h == 1080 else "34"
        hevc = 123 if h == 1080 else 153
        for name, codec, profile in [("play", "avc1.6400"+level, 100), ("baseline", "avc1.42C0"+level, 66),
                                      ("main", "avc1.4D00"+level, 77), ("main8", f"hvc1.1.6.L{hevc}.B0", 8),
                                      ("main10", f"hvc1.2.4.L{hevc}.B0", 10)]:
            if profile in (8, 10):
                file = (APP / f"{name}-{h}.mp4").read_bytes()
                parts = gray_clip(h, profile == 10, fragments=True)
            else:
                seconds = 2 if profile == 100 else 1
                file = movie(width, h, profile, seconds)
                parts = movie(width, h, profile, seconds, fragments=True)
                if profile == 100:
                    fragments = [base64.b64encode(part).decode() for part in parts]
                    stream_page = WEB_STREAM.replace("64002A", "6400"+level).replace("PARTS", json.dumps(fragments))
                    (APP / f"stream-{h}.html").write_text(stream_page, encoding="utf8")
                    (APP / f"avc-short-{h}.mp4").write_bytes(file)
            page = WEB_PLAY.replace("avc1.6400LEVEL", codec)
            page = page.replace("FILE_DATA", base64.b64encode(file).decode())
            page = page.replace("SEGMENT_DATA", base64.b64encode(b"".join(parts)).decode())
            (APP / f"{name}-{h}.html").write_text(page, encoding="utf8")


def fixtures():
    for name, clip in CLIPS.items():
        (APP / (name + ".mp4")).write_bytes(clip)
    extra_fixtures()
    pages()
    (APP / "simple.mp4").write_bytes(simple_profile())
    for h in (1080, 2160):
        width = h*16//9
        config, samples = stream(width, h, seconds=4)
        with (OUT / f"{h}.bin").open("wb") as f:
            f.write(struct.pack("<III", width, h, len(samples)))
            for data in [config, *samples]:
                f.write(struct.pack("<I", len(data)))
                f.write(data)
        for p in (66, 77, 100):
            name = f"avc-{h}" + ("" if p == 100 else f"-{p}")
            (APP / (name+".mp4")).write_bytes(movie(h*16//9, h, p, 20 if p == 100 else 1))


def process_cpu(p):
    times = [ctypes.c_ulonglong() for _ in range(4)]
    if not ctypes.windll.kernel32.GetProcessTimes(ctypes.c_void_p(int(p._handle)), *map(ctypes.byref, times)):
        raise ctypes.WinError()
    return (times[2].value + times[3].value) * 1e-7


def run(args, test, *, audio_seconds=None):
    system = args.system.resolve() / ".build"
    mode, _, path = test.partition(":")
    folder = OUT / (args.stage + "-" + test.replace(":", "-").replace("/", "-")[:36] + "-" + str(time.time_ns()))
    folder.mkdir()
    runner = (system if args.stage == args.base else ROOT / ".build") / f"native/Release/ipa-runner-{args.stage}.exe"
    seconds = 20 if path in ("avc-1080", "avc-2160") else 6
    if mode == "web":
        path = (path or "web") + ".html"
    elif mode == "read":
        path = path or ",".join(sorted(p.name for p in APP.iterdir() if p.suffix in (".mp4", ".mp3", ".m4a", ".flac")))
    elif mode in ("play", "display") and not path.startswith("http://") and "." not in path:
        path += ".mp4"
    cmd = [runner, system / f"native-guest/{args.base}/SceneHost.app", "--client-app", APP,
           "--dyld-cache", system / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e", "--dyld-start",
           "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state", folder / "device",
           "--shim", args.shim or system / f"native-guest/IPAShim-{args.base}.dylib", "--hidden-window", "--mute-audio",
           "--static-trust-cache", system / "native/Release/StaticTrustCache.img4",
           "--cryptex-trust-cache", system / "native/Release/cryptex.trustcache",
           "--fast-faults", "--host-cache", OUT / "host-cache", "--report", folder / "run.json",
           "--exec-timeout-ms", "80000", "--diag-env", "CODEC_MODE="+mode,
           "--diag-env", "CODEC_PATH="+path, "--diag-env", f"CODEC_SECONDS={seconds}"]
    if mode in ("play", "display"):
        cmd += ["--frame-timings", folder / "time.csv"]
        if path in ("hlg.mp4", "pq.mp4", "sdr.mp4"):
            cmd += ["--capture-frame", folder / "f.bmp", "--capture-frame-count", "22", "--capture-frame-interval-ms", "400"]
    # A runner-only build need not have a sidecar. Use the system's
    # verified tree and its matching panel for standalone audio tests.
    raw_audio = mode == "play" and Path(path).suffix.lower() in (".mp3", ".flac")
    if args.audio_device or ((raw_audio or audio_seconds is not None) and not (runner.parent / "DeviceTree.d84ap").is_file()):
        settings = folder / "display.json"
        settings.write_text(json.dumps({"profile": "iphone_max", "orientation": "portrait"}))
        cmd += ["--display-settings", settings, "--device-tree", system / "native/Release/DeviceTree.d84ap"]
    if mode == "web" or path.startswith("http://"):
        cmd += ["--network"]
    cmd += ["--", "dev.ipaworkbench.native.codecmatrix"]
    print(folder, flush=True)
    start = time.perf_counter()
    with (folder / "log").open("wb") as output:
        p = subprocess.Popen(cmd, stdout=output, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW)
        p.wait()
        cpu = process_cpu(p)
    wall = time.perf_counter()-start
    print(f"rc={p.returncode} wall={wall:.2f} cpu={cpu:.2f} cores={cpu/wall:.2f}")
    (folder / "cpu.json").write_text(json.dumps(dict(cpu=cpu, wall=wall)))
    report = {}
    if (folder / "run.json").exists():
        report = json.loads((folder / "run.json").read_bytes())
        client = report.get("client") or {}
        print(client.get("stdout"), client.get("fault"))
    if p.returncode:
        print((folder / "log").read_bytes()[-1000:].decode(errors="replace"))
    elif raw_audio or audio_seconds is not None:
        # Pure audio has no readyForDisplay signal. Check actual HAL
        # delivery and progress, allowing for AAC priming and end trim.
        speaker = next((d for d in report.get("audio_devices", []) if d["uid"] == "Speaker"), {})
        frames = speaker.get("delivered_frames", 0)
        lines = ((report.get("client") or {}).get("stdout") or "").splitlines()
        player = next((line for line in lines if line.startswith("player status=")), "")
        fields = dict(word.split("=", 1) for word in player.split() if "=" in word)
        played = float(fields.get("time", 0))
        # A file can signal ended with almost no progress. Compare against
        # the duration reported by the item, or the playlist for HLS.
        expected = float(fields.get("duration", 0)) if raw_audio else audio_seconds
        if not (fields.get("status") == "1" and fields.get("error") == "0" and frames
                and expected > 0 and played >= expected - min(0.1, expected / 2)):
            print(f"audio failed: expected={expected:.3f} speaker_frames={frames}")
            return 1
        print(f"audio expected={expected:.3f} speaker_frames={frames}")
    if (folder / "time.csv").exists():
        entries = list(csv.DictReader((folder / "time.csv").read_text().splitlines()))
        if entries:
            print(len(entries), {k: statistics.median(int(e[k]) for e in entries) for k in
                                 ("host_work_us", "schedule_us", "complete_us", "resources_us", "upload_bytes")})
    colors = []
    for frame in sorted(folder.glob("f*.bmp"), key=lambda p:int(p.stem.partition("-")[2] or 1)):
        with frame.open("rb") as f:
            header = f.read(54)
            offset, w, h = struct.unpack_from("<I4xii", header, 10)
            f.seek(offset + (abs(h)//2*w+w//2)*4)
            colors.append(tuple(f.read(3)[::-1]))
    if colors:
        print(colors)
    return p.returncode


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--audio-device", action="store_true", help="use the system D84AP tree and matching display")
    parser.add_argument("--system", type=Path, default=ROOT)
    parser.add_argument("--base", default="s596")
    parser.add_argument("--stage", default="s596")
    parser.add_argument("--shim", type=Path, help="test a staged shim with the baseline scene host")
    parser.add_argument("--variant", choices=["audio"], help="use a separate sample bundle for audio checks")
    parser.add_argument("tests", nargs="+")
    args = parser.parse_args()
    if args.variant:
        APP = OUT / args.variant / APP.name
    failed = False
    for test in args.tests:
        if test == "build":
            build()
        elif test == "fixtures":
            fixtures()
        elif test == "pages":
            pages()
        elif test == "audio":
            audio_pages()
        elif test == "uncommon":
            uncommon()
        elif test == "extra":
            extra_fixtures()
        elif test.startswith("hls:"):
            failed |= bool(hls(args, test.split(":")[1]))
        else:
            failed |= bool(run(args, test))
    sys.exit(failed)
