# Copyright 2026 Mickie Zhou. All Rights Reserved.
"""Validate the distributable layout independently of UnrealBuildTool."""
import json
from pathlib import Path
import shutil
import struct
import subprocess
from tempfile import TemporaryDirectory
import unittest
import uuid
from zipfile import ZipFile


ROOT = Path(__file__).resolve().parents[1]
SHELL = shutil.which("pwsh") or shutil.which("powershell")
PLUGIN = "RepMultiThreads"


@unittest.skipUnless(SHELL, "PowerShell is required for package tests")
class FabPackageTests(unittest.TestCase):
    def package(self, destination, *args, success=True):
        result = subprocess.run(
            [SHELL, "-NoProfile", "-File", str(ROOT / "Tools/Package-Fab.ps1"),
             "-OutputDir", destination, *args],
            cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120,
        )
        self.assertEqual(result.returncode == 0, success, result.stdout[-1600:])
        return sorted(Path(destination).glob("*.zip"))

    def inspect_tree(self, archive, root):
        names = archive.namelist()
        self.assertEqual(len(names), len(set(name.casefold() for name in names)))
        self.assertIsNone(archive.testzip())
        for entry in archive.infolist():
            name = entry.filename
            self.assertTrue(name.startswith(root + "/"), name)
            self.assertLessEqual(len(name), 170, name)
            self.assertNotRegex(name, r"\\|:|//|/\.\.?/|/(Binaries|Build|Saved|Intermediate|Plugins)/")
            self.assertNotIn(Path(name).suffix.lower(), {".dll", ".exe", ".pdb", ".msi", ".lib"})
            if entry.create_system == 3:
                self.assertEqual((entry.external_attr >> 16) & 0o777, 0o755 if entry.is_dir() else 0o644, name)
            self.assertFalse(entry.flag_bits & 1, name)
        return set(names)

    def test_preflight(self):
        for version in ("5.8", "5.9"):
            with self.subTest(version=version), TemporaryDirectory() as temp:
                files = self.package(temp, "-EngineVersion", version, "-Preflight")
                self.assertEqual(len(files), 2)
                plugin, example = files
                self.assertIn("PREFLIGHT", plugin.name)
                with ZipFile(plugin) as z:
                    names = self.inspect_tree(z, PLUGIN)
                    self.assertEqual({name.split("/")[1] for name in names},
                                     {"Config", "Docs", "Resources", "Source", "RepMultiThreads.uplugin"})
                    self.assertEqual(sum(name.endswith(".uplugin") for name in names), 1)
                    self.assertFalse(any(name.endswith((".uproject", ".umap", ".uasset", ".py")) for name in names))
                    descriptor = json.loads(z.read(f"{PLUGIN}/{PLUGIN}.uplugin"))
                    self.assertEqual(descriptor["EngineVersion"], version + ".0")
                    self.assertEqual(descriptor["FabURL"], "")
                    modules = {m["Name"]: m for m in descriptor["Modules"]}
                    self.assertEqual(modules[PLUGIN]["Type"], "Runtime")
                    self.assertEqual(modules[PLUGIN + "Editor"]["Type"], "Editor")
                    for name, module in modules.items():
                        self.assertEqual(module["PlatformAllowList"], ["Win64"])
                        self.assertIn(f"{PLUGIN}/Source/{name}/{name}.Build.cs", names)
                        for folder in ("Public", "Private"):
                            prefix = f"{PLUGIN}/Source/{name}/{folder}/"
                            self.assertTrue(
                                any(entry.startswith(prefix) for entry in names),
                                f"Missing {prefix}",
                            )
                    self.assertIn(f"{PLUGIN}/Docs/GettingStarted.md", names)
                    self.assertIn(b"/Docs/...", z.read(f"{PLUGIN}/Config/FilterPlugin.ini"))
                    png = z.read(f"{PLUGIN}/Resources/Icon128.png")
                    self.assertEqual(struct.unpack(">II", png[16:24]), (128, 128))
                    nova = f"{PLUGIN}/Source/ThirdParty/NovaCore/"
                    for filename in ("TsRepReliableRpcTracker.h", "TsRepReliableRpcReceiver.h",
                                     "TsRepReliableRpcTracker.inl"):
                        self.assertIn(b"Copyright Nova Core.", z.read(nova + filename))
                    for source in (ROOT / "Source").rglob("*"):
                        if source.is_file() and source.suffix in {".cpp", ".cs", ".h", ".inl"}:
                            data = z.read(f"{PLUGIN}/{source.relative_to(ROOT).as_posix()}")
                            self.assertIn(b"Copyright 2026 Mickie Zhou.", data[:100])
                            self.assertEqual(data, source.read_bytes(), source)
                            if b"Copyright Nova Core." in data:
                                self.assertEqual(source.parent, ROOT / "Source/ThirdParty/NovaCore")
                with ZipFile(example) as z:
                    names = self.inspect_tree(z, "RmtHost")
                    self.assertIn("RmtHost/Content/", names)
                    self.assertEqual(sum(name.endswith(".uproject") for name in names), 1)
                    project = json.loads(z.read("RmtHost/RmtHost.uproject"))
                    self.assertEqual(project["EngineAssociation"], version)
                    self.assertIn({"Name": PLUGIN, "Enabled": True}, project["Plugins"])
                    for bundled in ("ACLPlugin", "OnlineSubsystemNull"):
                        self.assertIn({"Name": bundled, "Enabled": True}, project["Plugins"])
                    self.assertEqual({"Name": "Cascade", "Enabled": True} in project["Plugins"], version == "5.9")
                    self.assertIn("RmtHost/README.md", names)
                    self.assertFalse(any(n.endswith(".uplugin") for n in names))

    def test_product_id(self):
        with TemporaryDirectory() as temp:
            self.assertFalse(self.package(temp, success=False))
            self.assertFalse(self.package(temp, "-FabProductId", "invalid", success=False))
            self.assertFalse(self.package(temp, "-FabProductId", "0" * 32, success=False))
            # This ID exists only inside a disposable, offline test fixture.
            fixture = uuid.uuid4().hex
            plugin, _ = self.package(temp, "-FabProductId", fixture)
            with ZipFile(plugin) as z:
                descriptor = json.loads(z.read(f"{PLUGIN}/{PLUGIN}.uplugin"))
                self.assertEqual(descriptor["FabURL"], "com.epicgames.launcher://ue/Fab/product/" + fixture)


if __name__ == "__main__":
    unittest.main()
