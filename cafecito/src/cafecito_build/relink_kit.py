"""Packages SCons relink manifests and static archives into portable Relink Kits."""

from __future__ import annotations

import json
import posixpath
import shutil
import subprocess
import tarfile
from pathlib import Path
from typing import Any

APPLE_PLATFORMS = frozenset({"macos", "ios"})

THIN_ARCHIVE_MAGIC = b"!<thin>\n"
_ARCHIVE_MEMBER_HEADER_SIZE = 60
_ARCHIVE_MEMBER_HEADER_TERMINATOR = b"`\n"


def is_thin_archive(archive_path: Path) -> bool:
    """Report whether an archive stores member paths instead of member bytes."""
    with archive_path.open("rb") as archive_handle:
        return archive_handle.read(len(THIN_ARCHIVE_MAGIC)) == THIN_ARCHIVE_MAGIC


def _read_long_member_name(long_name_table: bytes, start_offset: int, archive_path: Path) -> str:
    if start_offset >= len(long_name_table):
        raise ValueError(
            f"Thin archive {archive_path} names a member at byte {start_offset} of its long-name "
            f"table, which holds only {len(long_name_table)} bytes."
        )
    end_offset = long_name_table.find(b"\n", start_offset)
    if end_offset == -1:
        end_offset = len(long_name_table)
    return long_name_table[start_offset:end_offset].decode("utf-8").rstrip("/")


def read_thin_archive_members(archive_path: Path) -> list[str]:
    """Return the object paths a thin archive references, relative to its own directory.

    The archive format is parsed here rather than shelled out to `ar` because the
    kit is packaged on the build machine but consumed on another one, and the
    only `ar` that can read a COFF archive's symbol index is the cross toolchain
    that produced it. Reading the member headers needs no toolchain at all.

    GNU `ar` writes every member header the same way in a thin archive, but omits
    the member payloads -- that is what makes it thin. The symbol index (`/`) and
    the long-name table (`//`) are the exceptions: they are archive metadata, not
    members, and still carry their bytes.
    """
    archive_bytes = archive_path.read_bytes()
    if not archive_bytes.startswith(THIN_ARCHIVE_MAGIC):
        return []

    long_name_table = b""
    member_paths: list[str] = []
    offset = len(THIN_ARCHIVE_MAGIC)
    while offset + _ARCHIVE_MEMBER_HEADER_SIZE <= len(archive_bytes):
        header = archive_bytes[offset : offset + _ARCHIVE_MEMBER_HEADER_SIZE]
        if header[58:60] != _ARCHIVE_MEMBER_HEADER_TERMINATOR:
            raise ValueError(
                f"Thin archive {archive_path} is malformed: the member header at byte {offset} "
                f"does not end with the archive header terminator."
            )
        raw_name = header[0:16].decode("ascii", errors="replace").strip()
        raw_size = header[48:58].decode("ascii", errors="replace").strip()
        if not raw_size.isdigit():
            raise ValueError(
                f"Thin archive {archive_path} is malformed: the member header at byte {offset} "
                f"carries the unreadable size {raw_size!r}."
            )
        payload_offset = offset + _ARCHIVE_MEMBER_HEADER_SIZE
        payload_size = int(raw_size)

        if raw_name in ("/", "/SYM64/", "//"):
            if raw_name == "//":
                long_name_table = archive_bytes[payload_offset : payload_offset + payload_size]
            # Only these carry data, and it is padded to an even boundary.
            offset = payload_offset + payload_size + (payload_size % 2)
            continue

        offset = payload_offset
        if raw_name.startswith("/") and raw_name[1:].isdigit():
            member_paths.append(_read_long_member_name(long_name_table, int(raw_name[1:]), archive_path))
        else:
            member_paths.append(raw_name.rstrip("/"))

    return member_paths


def _verify_apple_architecture(source_path: Path, expected_architecture: str) -> None:
    """Refuse a kit input that was not built for the architecture the manifest names.

    SCons qualifies the per-module archives by architecture but writes a platform
    directory's loose objects to unqualified paths, so building a second
    architecture into the same workspace overwrites the first one's objects. A
    relink that links the wrong architecture does not fail: the linker only warns
    about the files it ignores, and because it pulls archive members lazily, the
    ignored objects take the whole engine out of the link. The result is a valid,
    nearly empty library produced with a zero exit status, which is why this has
    to be caught where the inputs are gathered.
    """
    result = subprocess.run(["lipo", "-archs", str(source_path)], capture_output=True, text=True, check=False)
    if result.returncode != 0:
        detail = result.stderr.strip() or result.stdout.strip() or f"exit code {result.returncode}"
        raise ValueError(f"Could not read architectures from {source_path}: {detail}")
    architectures = result.stdout.split()
    if expected_architecture not in architectures:
        raise ValueError(
            f"Relink kit input {source_path} holds [{' '.join(architectures) or 'no architecture'}], "
            f"but the manifest names arch {expected_architecture}. The workspace most likely built "
            f"another architecture after this one, overwriting its objects."
        )


def _copy_relative_file(
    repository_root: Path,
    relative_path: str,
    destination_root: Path,
    *,
    expected_architecture: str | None = None,
) -> Path:
    source_path = repository_root / relative_path
    if not source_path.is_file():
        raise FileNotFoundError(f"Relink kit input missing: {source_path}")
    if expected_architecture is not None:
        _verify_apple_architecture(source_path, expected_architecture)
    destination_path = destination_root / relative_path
    destination_path.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source_path, destination_path)
    return destination_path


def _copy_thin_archive_members(
    repository_root: Path,
    library_relative: str,
    kit_directory: Path,
    *,
    expected_architecture: str | None = None,
) -> None:
    """Copy the objects a thin archive points at into the kit beside it.

    MinGW builds every engine archive thin -- `platform/windows/detect.py` appends
    `--thin` to `ARFLAGS` whenever `ar` supports it -- so copying the `.a` alone
    ships an index of paths and none of the code. The link then fails on the
    other machine with `error opening thin archive member`, naming an object that
    was never packaged. Member paths are stored relative to the archive's own
    directory, so reproducing that layout inside the kit is what makes the thin
    archive resolvable wherever the kit is unpacked.

    Most members are reached by a path that climbs out of the archive's own
    directory -- 1310 of the 1643 objects a Windows template kit needs are
    thirdparty ones that `libcore.a` and friends name as `../thirdparty/...` --
    so each path is normalized before it is copied and refused if it leaves the
    build tree entirely.
    """
    archive_directory = Path(library_relative).parent
    for member_path in read_thin_archive_members(repository_root / library_relative):
        if Path(member_path).is_absolute():
            raise ValueError(
                f"Thin archive {library_relative} references {member_path} by absolute path, "
                f"which no other machine can resolve. The archive has to be rebuilt with object "
                f"paths relative to it."
            )
        member_relative = posixpath.normpath((archive_directory / member_path).as_posix())
        if member_relative.startswith(".."):
            raise ValueError(
                f"Thin archive {library_relative} references {member_path}, which resolves to "
                f"{member_relative} outside the build tree. A kit cannot carry it."
            )
        _copy_relative_file(
            repository_root,
            member_relative,
            kit_directory,
            expected_architecture=expected_architecture,
        )


def derive_kit_name(manifest: dict[str, Any]) -> str:
    compile_section = manifest.get("compile", {})
    defines = set(compile_section.get("defines", []))
    parts = [
        "relink-kit",
        str(manifest["platform"]),
        str(manifest["target"]),
        str(manifest["arch"]),
    ]
    if compile_section.get("ios_simulator") or ".simulator." in str(manifest.get("output_filename", "")):
        parts.append("simulator")
    if "-DLIBGODOT_ENABLED" in defines:
        parts.append("libgodot")
    parts.append(str(manifest["library_type"]))
    return "-".join(parts)


def package_relink_kit(
    repository_root: Path,
    manifest_path: Path,
    output_directory: Path,
    *,
    create_archive: bool = True,
) -> Path:
    """Create a self-contained Relink Kit directory (and optional .tar.zst archive)."""
    manifest: dict[str, Any] = json.loads(manifest_path.read_text(encoding="utf-8"))
    kit_name = derive_kit_name(manifest)
    kit_directory = output_directory / kit_name
    if kit_directory.exists():
        shutil.rmtree(kit_directory)
    kit_directory.mkdir(parents=True, exist_ok=True)

    # `lipo` reads Mach-O only, so the architecture guard applies to the Apple kits —
    # which is also where unqualified object paths are shared between architectures.
    expected_architecture = str(manifest["arch"]) if str(manifest.get("platform")) in APPLE_PLATFORMS else None

    for header_relative in manifest.get("headers", []):
        _copy_relative_file(repository_root, header_relative, kit_directory / "include")

    for object_relative in manifest.get("object_files", []):
        if Path(object_relative).is_absolute():
            continue
        _copy_relative_file(
            repository_root, object_relative, kit_directory, expected_architecture=expected_architecture
        )

    for library_relative in manifest.get("static_libraries", []):
        if Path(library_relative).is_absolute():
            continue
        copied_library = _copy_relative_file(
            repository_root, library_relative, kit_directory, expected_architecture=expected_architecture
        )
        if is_thin_archive(copied_library):
            _copy_thin_archive_members(
                repository_root,
                library_relative,
                kit_directory,
                expected_architecture=expected_architecture,
            )

    (kit_directory / "relink_manifest.json").write_text(
        json.dumps(manifest, indent=2) + "\n",
        encoding="utf-8",
    )

    if not create_archive:
        return kit_directory

    zstd_binary = shutil.which("zstd")
    if zstd_binary is not None:
        tar_path = output_directory / f"{kit_name}.tar"
        archive_path = output_directory / f"{kit_name}.tar.zst"
        with tarfile.open(tar_path, "w") as tar_handle:
            tar_handle.add(kit_directory, arcname=kit_name)
        subprocess.run([zstd_binary, "-T0", "-9", "--rm", "-f", str(tar_path), "-o", str(archive_path)], check=True)
        shutil.rmtree(kit_directory)
        return archive_path

    archive_path = output_directory / f"{kit_name}.tar.gz"
    with tarfile.open(archive_path, "w:gz") as tar_handle:
        tar_handle.add(kit_directory, arcname=kit_name)
    shutil.rmtree(kit_directory)
    return archive_path
