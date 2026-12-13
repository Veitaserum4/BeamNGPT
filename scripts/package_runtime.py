"""Packages the current OpenRemix build (its scripts/windows/package-runtime.py)
into a runtime folder for BeamPT. Source files the packager wants but that
are missing on this machine (license notices of some packman packages) are
skipped and listed instead of failing the package.

  python scripts/package_runtime.py [--openremix DIR] [--output DIR]
"""
import argparse
import importlib.util
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--openremix", type=Path, default=Path.home() / "Desktop/UnityRTX/OpenRemix")
parser.add_argument("--output", type=Path, default=Path(__file__).resolve().parent.parent / "_work/runtime")
args = parser.parse_args()
root = args.openremix.resolve()
spec = importlib.util.spec_from_file_location("package_runtime", root / "scripts/windows/package-runtime.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
skipped = []
for value in list(vars(module).values()):
    if isinstance(value, type) and hasattr(value, "copy"):
        original = value.copy

        def copy(self, source, relative=None, _original=original):
            if not Path(source).exists():
                skipped.append(str(source))
                return None
            return _original(self, source, relative)

        value.copy = copy
manifest = module.package((root / "_work/build/windows").resolve(strict=True),
                          (root / "_work/deps/windows/prefix/bin/SDL3.dll").resolve(strict=True), args.output.resolve())
print(f"packaged {len(manifest['files'])} files from {root / '_work/build/windows'} into {args.output}")
for s in skipped:
    print(f"  skipped missing {s}")
