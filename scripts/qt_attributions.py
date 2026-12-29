"""Extract attribution records for the Studio modules from Qt Base's SPDX 2.3 file."""
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
SBOM = ROOT / ".build/native-deps/qt/sbom/qtbase-6.8.3.spdx"
NOTICE = ROOT / "LICENSES/qtbase-6.8.3.txt"
MODULES = {"Core", "Gui", "Widgets", "Concurrent", "QWindowsIntegrationPlugin"}


def notices(path: Path = SBOM) -> str:
    text = path.read_text(encoding="utf8")
    packages = {}
    queue = []
    for block in text.split("\nPackageName: ")[1:]:
        name = block.splitlines()[0]
        key = re.search(r"^SPDXID: (\S+)", block, re.M)[1]
        version = re.search(r"^PackageVersion: (.+)", block, re.M)[1]
        expression = re.search(r"^PackageLicenseConcluded: (.+)", block, re.M)[1]
        copyright_text = re.search(r"^PackageCopyrightText: (?:<text>([\s\S]*?)</text>|(.+))", block, re.M)
        packages[key] = (name, version, expression, copyright_text[1] if copyright_text[1] is not None else copyright_text[2])
        if name in MODULES:
            queue.append(key)
    if {packages[key][0] for key in queue} != MODULES or any(packages[key][1] != "6.8.3" for key in queue):
        raise ValueError("expected Qt Base 6.8.3 and all five Studio modules")
    edges = {}
    for owner, dependency in re.findall(r"^Relationship: (\S+) DEPENDS_ON (\S+)", text, re.M):
        edges.setdefault(owner, []).append(dependency)
    seen = set()
    while queue:
        key = queue.pop()
        if key not in seen:
            seen.add(key)
            queue.extend(edges.get(key, ()))

    records = ["Qt Base 6.8.3 / Studio\n"
               "来源为 qtbase-6.8.3.spdx 的模块和 DEPENDS_ON 依赖，含构建依赖。\n"
               "保留版本、许可表达式、版权和 SPDX 内嵌许可文本。unknown 和 NOASSERTION 沿用上游记录。\n"
               "未内嵌的许可全文和发行条件请对照该版本源码，见 THIRD_PARTY.md。"]
    for name, version, expression, credit in sorted(packages[key] for key in seen):
        records.append(f"{name} / {version}\n{expression}\n{credit}")
    for ref, body in re.findall(r"^LicenseID: (\S+)\nExtractedText: <text>([\s\S]*?)</text>", text, re.M):
        if any(ref in packages[key][2] for key in seen):
            records.append(f"{ref}\n{body}")
    return "\n".join(line.rstrip() for line in "\n\n".join(records).splitlines()) + "\n"


if __name__ == "__main__":
    NOTICE.write_text(notices(), encoding="utf8", newline="\n")
