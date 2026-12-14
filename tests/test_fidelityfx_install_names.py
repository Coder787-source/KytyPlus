#!/usr/bin/env python3
"""Exercise the real packaging block with Mach-O install-name output fixtures."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOL = """#!/usr/bin/env python3
import json, pathlib, sys
path = pathlib.Path(sys.argv[-1])
data = json.loads(path.read_text())
if pathlib.Path(sys.argv[0]).name == "otool":
    print(str(path) + ":")
    if "-D" in sys.argv:
        print(data["id"])
    else:
        for name in [data["id"]] + data.get("deps", []):
            print("\\t" + name + " (compatibility version 1.0.0, current version 1.0.0)")
else:
    if "-change" in sys.argv:
        old, new = sys.argv[2:4]
        assert old in data["deps"]
        data["deps"] = [new if name == old else name for name in data["deps"]]
    elif "-id" in sys.argv:
        data["id"] = sys.argv[2]
    else:
        raise SystemExit("unexpected install_name_tool arguments")
    path.write_text(json.dumps(data))
"""

class InstallNames(unittest.TestCase):
    def run_block(self, backend, loader_id, dependencies=None):
        source = (ROOT / "tools/native-fidelityfx.sh").read_text()
        start = source.index('            loader_name="$(basename "$loader")"')
        end = source.index('            calls="$(nm ', start)
        block = source[start:end]
        with tempfile.TemporaryDirectory(prefix="kyty ffx install names ") as temp:
            root = Path(temp)
            tools = root / "bin"
            tools.mkdir()
            for name in ("otool", "install_name_tool"):
                tool = tools / name
                tool.write_text(TOOL)
                tool.chmod(0o755)
            loader_name = "libMoltenVK.dylib" if backend == "moltenvk" else "libvulkan.dylib"
            loader = root / loader_name
            loader.write_text(json.dumps({"id": loader_id}))
            lib = root / "provider.dylib"
            lib.write_text(json.dumps({"id": "provider.dylib",
                                       "deps": dependencies if dependencies is not None else [loader_id]}))
            env = dict(os.environ, PATH=str(tools) + os.pathsep + os.environ["PATH"],
                       loader=str(loader), lib=str(lib), backend=backend,
                       name="installed_provider.dylib")
            result = subprocess.run(["bash", "-euo", "pipefail", "-c", block],
                                    env=env, text=True, capture_output=True)
            return result, json.loads(lib.read_text()), loader_name

    def test_moltenvk(self):
        result, data, name = self.run_block("moltenvk", "@rpath/libMoltenVK.dylib")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(data["deps"], ["@rpath/" + name])

    def test_versioned_loader(self):
        result, data, name = self.run_block("kosmickrisp", "@rpath/libvulkan.1.dylib")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(data["deps"], ["@rpath/" + name])
        self.assertEqual(data["id"], "@rpath/installed_provider.dylib")

    def test_unversioned_loader(self):
        result, data, name = self.run_block("kosmickrisp", "@rpath/libvulkan.dylib")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(data["deps"], ["@rpath/" + name])

    def test_absolute_install_id_with_spaces(self):
        result, data, name = self.run_block("kosmickrisp", "/SDK With Spaces/libvulkan.1.dylib")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(data["deps"], ["@rpath/" + name])

    def test_mismatched_dependency_is_rejected(self):
        result, _, _ = self.run_block("kosmickrisp", "@rpath/libvulkan.1.dylib",
                                      ["@rpath/unrelated.dylib"])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("does not reference the selected loader", result.stderr)

    def test_mixed_drivers_are_rejected(self):
        result, _, _ = self.run_block("kosmickrisp", "@rpath/libvulkan.1.dylib",
                                      ["@rpath/libvulkan.1.dylib", "@rpath/libMoltenVK.dylib"])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("unexpectedly links MoltenVK", result.stderr)

if __name__ == "__main__":
    unittest.main()
