"""Stages the private Python that runs Auto Mix (Autopilot, Copilot) into the plug-in folder.

  python stage-python.py <vendor-dir> <dest-dir>

<vendor-dir> holds the official files, checked against the hashes below:
  python-3.12.10-embed-amd64.zip       https://www.python.org/ftp/python/3.12.10/
  wheels/numpy-*.whl, wheels/scipy-*.whl  from PyPI (pip download numpy scipy --only-binary=:all:
                                        --platform win_amd64 --python-version 3.12 -d wheels)
<dest-dir> becomes a self-contained Python (python.exe, the standard library, numpy and scipy). The desk
finds it at data/python/python.exe before any Python on the PATH. Each package keeps its own licence files.
"""
import hashlib, pathlib, shutil, sys, zipfile

PINNED = {
    "python-3.12.10-embed-amd64.zip": "4acbed6dd1c744b0376e3b1cf57ce906f9dc9e95e68824584c8099a63025a3c3",
    "wheels/numpy-2.5.5-cp312-cp312-win_amd64.whl": "919eb420662b0b4ba34889df503f3d5329775b0c1d5f7e5f5af4fba8315b1e30",
    "wheels/scipy-1.18.1-cp312-cp312-win_amd64.whl": "5e4d44984abc0020154ea81b247adeddcc3ac5527b975ff798bd1ba0adc513c2",
}


def sha256(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def main() -> None:
    vendor, dest = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    for name, want in PINNED.items():
        got = sha256(vendor / name)
        if got != want:
            sys.exit(f"{name}: SHA-256 {got} is not the pinned {want}")
    if dest.exists():
        shutil.rmtree(dest)
    site = dest / "Lib" / "site-packages"
    site.mkdir(parents=True)
    zipfile.ZipFile(vendor / "python-3.12.10-embed-amd64.zip").extractall(dest)
    for name in PINNED:
        if name.endswith(".whl"):
            zipfile.ZipFile(vendor / name).extractall(site)
    # The search path: the standard library and site-packages. Python adds a script's own folder itself,
    # so the tools in data/automix still import each other.
    (dest / "python312._pth").write_text("python312.zip\nLib\\site-packages\nimport site\n", encoding="ascii")
    for junk in site.rglob("__pycache__"):
        shutil.rmtree(junk, ignore_errors=True)
    for tests in list(site.glob("numpy/**/tests")) + list(site.glob("scipy/**/tests")):
        shutil.rmtree(tests, ignore_errors=True)
    print(f"staged Python 3.12.10 with numpy and scipy in {dest}")


if __name__ == "__main__":
    main()
