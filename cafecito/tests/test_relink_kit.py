"""Unit tests for Relink Kit packaging order and its architecture guard."""

from __future__ import annotations

import json
import posixpath
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from cafecito_build.apple_libgodot import APPLE_LIBGODOT_SLICES, build_apple_libgodot_slices
from cafecito_build.cli import build_argument_parser
from cafecito_build.relink_kit import package_relink_kit, read_thin_archive_members


def _lipo_result(architectures: str) -> subprocess.CompletedProcess[str]:
    return subprocess.CompletedProcess(args=["lipo", "-archs"], returncode=0, stdout=f"{architectures}\n", stderr="")


class RelinkKitArchitectureGuardTest(unittest.TestCase):
    """The guard that fails a kit whose inputs are not the architecture it names."""

    def _write_kit_inputs(self, root: Path, platform: str, architecture: str) -> Path:
        object_relative = "bin/obj/platform/macos/os_macos.os"
        library_relative = f"bin/obj/main/libmain.macos.template_release.{architecture}.a"
        for relative in (object_relative, library_relative):
            path = root / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"\xcf\xfa\xed\xfe")

        manifest = {
            "platform": platform,
            "arch": architecture,
            "target": "template_release",
            "library_type": "shared_library",
            "target_kind": "shared_library",
            "output_filename": f"libgodot.macos.template_release.{architecture}.dylib",
            "compile": {"defines": ["-DLIBGODOT_ENABLED"]},
            "link": {"linker": "clang++"},
            "object_files": [object_relative],
            "static_libraries": [library_relative],
            "headers": [],
        }
        manifest_path = root / "bin" / "libgodot.relink.json"
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        return manifest_path

    def test_packaging_refuses_an_object_built_for_another_architecture(self) -> None:
        """The exact failure that shipped an engine-free libgodot: x86_64 objects in an arm64 kit.

        The linker only warns about a wrong-architecture object and pulls archive
        members lazily, so the relink produced a valid, nearly empty dylib and
        exited zero. Nothing downstream could tell, which is why packaging has to
        refuse the input.
        """
        with tempfile.TemporaryDirectory() as root_name:
            root = Path(root_name)
            manifest_path = self._write_kit_inputs(root, "macos", "arm64")
            with patch("cafecito_build.relink_kit.subprocess.run", return_value=_lipo_result("x86_64")):
                with self.assertRaises(ValueError) as raised:
                    package_relink_kit(root, manifest_path, root / "out", create_archive=False)
        message = str(raised.exception)
        self.assertIn("x86_64", message)
        self.assertIn("arm64", message)

    def test_packaging_accepts_inputs_matching_the_manifest_architecture(self) -> None:
        with tempfile.TemporaryDirectory() as root_name:
            root = Path(root_name)
            manifest_path = self._write_kit_inputs(root, "macos", "arm64")
            with patch("cafecito_build.relink_kit.subprocess.run", return_value=_lipo_result("arm64")):
                kit_directory = package_relink_kit(root, manifest_path, root / "out", create_archive=False)
            self.assertTrue((kit_directory / "bin/obj/platform/macos/os_macos.os").is_file())
            self.assertTrue((kit_directory / "bin/obj/main/libmain.macos.template_release.arm64.a").is_file())
            self.assertTrue((kit_directory / "relink_manifest.json").is_file())

    def test_non_apple_kits_are_not_inspected_with_lipo(self) -> None:
        """`lipo` reads Mach-O only, so a Linux or Android kit must not be passed to it."""
        with tempfile.TemporaryDirectory() as root_name:
            root = Path(root_name)
            manifest_path = self._write_kit_inputs(root, "linuxbsd", "x86_64")
            with patch("cafecito_build.relink_kit.subprocess.run") as run_mock:
                package_relink_kit(root, manifest_path, root / "out", create_archive=False)
        run_mock.assert_not_called()


def _write_thin_archive(archive_path: Path, member_paths: list[str]) -> None:
    """Write a thin archive laid out the way GNU `ar --thin` lays one out.

    Member names go in the long-name table even when they are short, the symbol
    index and that table carry their bytes, and the members themselves carry
    none. The MinGW archives in a real Windows Relink Kit have exactly this
    shape.
    """
    long_name_table = b"".join(member_path.encode("utf-8") + b"/\n" for member_path in member_paths)
    name_offsets: list[int] = []
    running_offset = 0
    for member_path in member_paths:
        name_offsets.append(running_offset)
        running_offset += len(member_path.encode("utf-8")) + 2

    def header(name: str, size: int) -> bytes:
        return (
            name.ljust(16).encode("ascii")
            + b"0".ljust(12)
            + b"0".ljust(6)
            + b"0".ljust(6)
            + b"644".ljust(8)
            + str(size).ljust(10).encode("ascii")
            + b"`\n"
        )

    symbol_index = b"\x00\x00\x00\x00"
    archive_bytes = b"!<thin>\n"
    archive_bytes += header("/", len(symbol_index)) + symbol_index
    archive_bytes += header("//", len(long_name_table)) + long_name_table
    archive_bytes += b"" if len(long_name_table) % 2 == 0 else b"\n"
    for name_offset in name_offsets:
        archive_bytes += header(f"/{name_offset}", 4096)

    archive_path.parent.mkdir(parents=True, exist_ok=True)
    archive_path.write_bytes(archive_bytes)


class ThinArchivePackagingTest(unittest.TestCase):
    """A thin archive holds paths, not code, so its objects have to travel with it."""

    LIBRARY_RELATIVE = "bin/obj/scene/libscene.windows.template_release.x86_64.a"
    MEMBER_RELATIVE_PATHS = [
        "property_utils.windows.template_release.x86_64.o",
        "main/.scu/scu_scene_main.gen.windows.template_release.x86_64.o",
        "../thirdparty/misc/fastlz.windows.template_release.x86_64.o",
    ]

    def _member_kit_path(self, member_relative: str) -> str:
        return posixpath.normpath((Path(self.LIBRARY_RELATIVE).parent / member_relative).as_posix())

    def _write_kit_inputs(self, root: Path, *, write_members: bool = True) -> Path:
        object_relative = "bin/obj/platform/windows/os_windows.windows.template_release.x86_64.o"
        object_path = root / object_relative
        object_path.parent.mkdir(parents=True, exist_ok=True)
        object_path.write_bytes(b"\x64\x86")

        _write_thin_archive(root / self.LIBRARY_RELATIVE, self.MEMBER_RELATIVE_PATHS)
        if write_members:
            for member_relative in self.MEMBER_RELATIVE_PATHS:
                member_path = root / self._member_kit_path(member_relative)
                member_path.parent.mkdir(parents=True, exist_ok=True)
                member_path.write_bytes(b"\x64\x86" + member_relative.encode("utf-8"))

        manifest = {
            "platform": "windows",
            "arch": "x86_64",
            "target": "template_release",
            "library_type": "executable",
            "target_kind": "executable",
            "output_filename": "godot.windows.template_release.x86_64.exe",
            "compile": {"defines": []},
            "link": {"linker": "x86_64-w64-mingw32-g++"},
            "object_files": [object_relative],
            "static_libraries": [self.LIBRARY_RELATIVE],
            "headers": [],
        }
        manifest_path = root / "bin" / "godot.windows.template_release.x86_64.exe.relink.json"
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        return manifest_path

    def test_members_are_read_back_in_order(self) -> None:
        with tempfile.TemporaryDirectory() as root_name:
            root = Path(root_name)
            archive_path = root / self.LIBRARY_RELATIVE
            _write_thin_archive(archive_path, self.MEMBER_RELATIVE_PATHS)
            self.assertEqual(read_thin_archive_members(archive_path), self.MEMBER_RELATIVE_PATHS)

    def test_a_regular_archive_reports_no_thin_members(self) -> None:
        with tempfile.TemporaryDirectory() as root_name:
            archive_path = Path(root_name) / "libregular.a"
            archive_path.write_bytes(b"!<arch>\n" + b"\x00" * 64)
            self.assertEqual(read_thin_archive_members(archive_path), [])

    def test_packaging_copies_the_objects_a_thin_archive_points_at(self) -> None:
        """The exact failure that broke the first hardened Windows relink.

        The kit carried all 54 MinGW archives and none of the 1643 objects they
        name, so it weighed 1 MiB against the 35 MiB of the comparable Linux kit
        and the relink died on `error opening thin archive member`. Members land
        beside their archive because that is where the linker resolves them from.
        """
        with tempfile.TemporaryDirectory() as root_name:
            root = Path(root_name)
            manifest_path = self._write_kit_inputs(root)
            kit_directory = package_relink_kit(root, manifest_path, root / "out", create_archive=False)

            self.assertTrue((kit_directory / self.LIBRARY_RELATIVE).is_file())
            for member_relative in self.MEMBER_RELATIVE_PATHS:
                member_path = kit_directory / self._member_kit_path(member_relative)
                self.assertTrue(member_path.is_file(), f"{member_relative} did not travel with its archive")
                self.assertEqual(member_path.read_bytes(), b"\x64\x86" + member_relative.encode("utf-8"))

    def test_packaging_fails_when_a_member_object_is_missing(self) -> None:
        with tempfile.TemporaryDirectory() as root_name:
            root = Path(root_name)
            manifest_path = self._write_kit_inputs(root, write_members=False)
            with self.assertRaises(FileNotFoundError) as raised:
                package_relink_kit(root, manifest_path, root / "out", create_archive=False)
        self.assertIn(self.MEMBER_RELATIVE_PATHS[0], str(raised.exception))

    def test_packaging_refuses_a_member_resolving_outside_the_build_tree(self) -> None:
        with tempfile.TemporaryDirectory() as root_name:
            root = Path(root_name)
            manifest_path = self._write_kit_inputs(root)
            _write_thin_archive(root / self.LIBRARY_RELATIVE, ["../../../../elsewhere/stray.o"])
            with self.assertRaises(ValueError) as raised:
                package_relink_kit(root, manifest_path, root / "out", create_archive=False)
        self.assertIn("outside the build tree", str(raised.exception))

    def test_packaging_refuses_a_member_named_by_absolute_path(self) -> None:
        """An absolute member path resolves only on the machine that built it."""
        with tempfile.TemporaryDirectory() as root_name:
            root = Path(root_name)
            manifest_path = self._write_kit_inputs(root)
            _write_thin_archive(root / self.LIBRARY_RELATIVE, ["/build/obj/scene/property_utils.o"])
            with self.assertRaises(ValueError) as raised:
                package_relink_kit(root, manifest_path, root / "out", create_archive=False)
        self.assertIn("/build/obj/scene/property_utils.o", str(raised.exception))


class AppleLibGodotKitPackagingOrderTest(unittest.TestCase):
    """Each slice's kit must be packaged before the next slice overwrites its objects."""

    def test_each_kit_is_packaged_immediately_after_its_own_slice_builds(self) -> None:
        target, slices = APPLE_LIBGODOT_SLICES["release"]
        events: list[tuple[str, str]] = []

        def record_build(request: object) -> None:
            events.append(("build", f"{request.godot_platform}-{request.architecture}"))  # type: ignore[attr-defined]

        def record_package(repository_root: Path, manifest_path: Path, output_directory: Path) -> Path:
            events.append(("package", manifest_path.name))
            return output_directory / "kit.tar.zst"

        with tempfile.TemporaryDirectory() as root_name:
            root = Path(root_name)
            with (
                patch("cafecito_build.apple_libgodot.run_scons_build", side_effect=record_build),
                patch("cafecito_build.apple_libgodot.package_relink_kit", side_effect=record_package),
            ):
                build_apple_libgodot_slices(root, "release", kit_output_directory=root / "release-out")

        self.assertEqual(len(events), 2 * len(slices))
        for index, slice_specification in enumerate(slices):
            build_event, package_event = events[2 * index], events[2 * index + 1]
            self.assertEqual(build_event[0], "build")
            self.assertEqual(package_event[0], "package")
            self.assertEqual(package_event[1], f"{slice_specification.output_filename}.relink.json")
        self.assertEqual(target, "template_release")

    def test_no_kits_are_packaged_without_an_output_directory(self) -> None:
        with tempfile.TemporaryDirectory() as root_name:
            root = Path(root_name)
            with (
                patch("cafecito_build.apple_libgodot.run_scons_build"),
                patch("cafecito_build.apple_libgodot.package_relink_kit") as package_mock,
            ):
                build_apple_libgodot_slices(root, "release")
        package_mock.assert_not_called()


class AppleLibGodotKitCliTest(unittest.TestCase):
    def test_build_apple_libgodot_accepts_a_kit_output_directory(self) -> None:
        parser = build_argument_parser()
        arguments = parser.parse_args([
            "build-apple-libgodot",
            "--configuration",
            "release",
            "--kit-output-dir",
            "release-out",
        ])
        self.assertEqual(arguments.kit_output_dir, "release-out")
        self.assertIsNone(
            parser.parse_args(["build-apple-libgodot"]).kit_output_dir,
            "packaging must stay opt-in so a plain build does not write kits",
        )


if __name__ == "__main__":
    unittest.main()
