"""Exercise long Windows host paths through normal iOS file and framework APIs."""
from pathlib import Path
import os
import shutil
import tempfile
import zipfile


def verify(execute, check, cache, app, scratch):
    import _winapi
    # Python also runs on hosts where legacy Win32 MAX_PATH is enforced.
    # Keep the extended prefix only on fixture creation and cleanup, never on
    # arguments passed to the runner. The junction target is never deleted.
    root = scratch.resolve()
    root_text = str(root)
    extended = (r"\\?\UNC" + root_text[1:] if root_text.startswith("\\\\") else "\\\\?\\" + root_text)
    with tempfile.TemporaryDirectory(dir=extended) as tmp:
        work = Path(tmp)
        host = root / work.name
        name = "/".join(["子目录 with spaces " + "z"*32]*5 + ["资源.bin"])
        staged = work / app.name
        shutil.copytree(app, staged)
        resource = staged / name
        resource.parent.mkdir(parents=True)
        resource.write_bytes("nested bundle 资源".encode())
        package = work / ("分层 " + "a"*78) / ("b"*82) / ("c"*85 + ".ipa")
        package.parent.mkdir(parents=True)
        with zipfile.ZipFile(package, "x", zipfile.ZIP_DEFLATED) as archive:
            for member in (staged / app.stem, staged / "Info.plist", resource):
                archive.write(member, "Payload/" + member.relative_to(work).as_posix())
        # Keep the link outside the temporary tree, even if cleanup fails.
        link = root / (work.name + " 系统 镜像 " + "v"*62)
        _winapi.CreateJunction(str(cache.resolve().parent), str(link))
        try:
            for tag, target, image in [
                    ("bundle", host / app.name, cache),
                    ("ipa", host / package.relative_to(work), cache),
                    ("system", host / app.name, link / cache.name)]:
                result = execute("host-path-" + tag, target.as_posix(), "--dyld-cache", image.as_posix(),
                                 "--dyld-start", "--", "nested-resource", name)
                check("long-host-path-" + tag + "-read-map-and-localizations",
                      result.returncode == 0 and "nested resource read, mapped and absent sibling verified" in result.stdout
                      and "English and French resources verified" in result.stdout,
                      {"path_length": len(str(target)), "nested_length": len(str(host / app.name / name)),
                       "cache_path_length": len(str(image)), "exit": result.returncode,
                       "output": result.stdout + result.stderr[-650:]})
        finally:
            if os.path.isjunction(link):
                link.rmdir()
