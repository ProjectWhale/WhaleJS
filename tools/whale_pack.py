"""Create two distinct archives from exactly one xmake configuration."""

from pathlib import Path
import sys
from zipfile import ZIP_DEFLATED, ZipFile


ROOT = Path(__file__).resolve().parents[1]


def pack(build, plat, arch, mode, version):
    directory = Path(build) / plat / arch / mode
    output = Path(build) / "package"
    output.mkdir(parents=True, exist_ok=True)
    windows = plat in ("windows", "mingw")
    ext = ".exe" if windows else ""
    licenses = {
        "licenses/QuickJS.txt": ROOT / "src/LICENSE",
        "licenses/TinyCC.txt": ROOT / "src/tcc/COPYING",
        "licenses/wasm3.txt": ROOT / "thirdparty/wasm3/LICENSE",
    }
    devel = dict(licenses)
    for name in ("quickjs.h", "quickjs-libc.h", "whalejs.h", "whale_ts.h", "whale_aot.h"):
        devel["include/" + name] = ROOT / "src" / name
    for suffix in ("", "-wasm", "-ts", "-aot"):
        name = f"libwhalejs{suffix}.a"
        devel["lib/" + name] = directory / name
    if windows:
        devel["lib/whalejs.dll"] = directory / "whalejs.dll"
        devel["lib/whalejs.dll.a"] = directory / "whalejs.dll.a"
    else:
        name = "libwhalejs.dylib" if plat == "macosx" else "libwhalejs.so"
        devel["lib/" + name] = directory / name
    for name in ("whalec", "whale-tcc-x86_64", "whale-tcc-arm64", "whale-tcc-i386-pe"):
        devel[f"bin/{name}{ext}"] = directory / (name + ext)
    if (windows or plat == "linux") and arch in ("x86_64", "arm64", "aarch64"):
        devel["bin/whale-link" + ext] = directory / ("whale-link" + ext)
    devel["bin/whale_ts.cjs"] = ROOT / "tools/whale_ts.cjs"
    preview = dict(licenses)
    for name in ("whalejs", "whale_demo", "whale_wasm_demo"):
        preview[f"bin/{name}{ext}"] = directory / (name + ext)

    # Validate everything before opening either archive. A missing extension
    # must not silently turn a partial build into a development package.
    for path in (*devel.values(), *preview.values()):
        if not path.is_file() or not path.stat().st_size:
            raise SystemExit(f"Missing or empty build output: {path}")
    for kind, files in (("devel", devel), ("preview", preview)):
        base = f"whalejs-{version}-{plat}-{arch}-{kind}"
        archive = output / (base + ".zip")
        with ZipFile(archive, "w", compression=ZIP_DEFLATED) as package:
            for name, path in sorted(files.items()):
                package.write(path, f"{base}/{name}")
        print(f"pack: {archive}")


if __name__ == "__main__":
    pack(*sys.argv[1:])
