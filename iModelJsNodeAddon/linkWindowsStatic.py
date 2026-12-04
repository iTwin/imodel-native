# Copyright (c) Bentley Systems, Incorporated. All rights reserved.
# See LICENSE.md in the repository root for full copyright notice.

"""Link the WindowsStatic addon with only the exports supplied by its .def file."""

import ctypes
from ctypes import wintypes
import mmap
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile


_BIGOBJ_CLASS_ID = bytes.fromhex("c7a1bad1eebaa94baf20faf66aa4dcb8")
_RESOURCE_HEADER = struct.pack("<IIHHHH16x", 0, 32, 0xFFFF, 0, 0xFFFF, 0)
_DIRECTIVE_TOKEN = re.compile(rb'(?:[^\s\x00"]|"(?:[^"\\]|\\.)*")+')


def export_ranges(data, start, end):
    """Find /EXPORT directives without shifting COFF sections or archive indices."""
    if end - start >= len(_RESOURCE_HEADER) and data[start:start + len(_RESOURCE_HEADER)] == _RESOURCE_HEADER:
        return  # A compiled .res member has no COFF sections.
    if end - start < 20:
        raise ValueError("truncated COFF object header")
    header = data[start:start + 4]
    if header == b"\0\0\xff\xff":
        if data[start + 4:start + 6] == b"\0\0":
            return  # Short import record, not an object file.
        if end - start < 56 or data[start + 12:start + 28] != _BIGOBJ_CLASS_ID:
            raise ValueError("unrecognized COFF archive member")
        count, = struct.unpack_from("<I", data, start + 44)
        table = start + 56
    elif header[:2] == b"\x64\x86":
        count, = struct.unpack_from("<H", data, start + 2)
        optional_size, = struct.unpack_from("<H", data, start + 16)
        table = start + 20 + optional_size
    else:
        raise ValueError("expected an x64 COFF object")

    if table + 40 * count > end:
        raise ValueError("COFF section table extends past the end of the object")
    for section in range(table, table + 40 * count, 40):
        if data[section:section + 8] != b".drectve":
            continue
        size, offset = struct.unpack_from("<II", data, section + 16)
        pos = start + offset
        if size and (pos < table + 40 * count or pos + size > end):
            raise ValueError("COFF directive section extends past the end of the object")
        if data[pos:pos + 3] == b"\xef\xbb\xbf":
            pos += 3
            size -= 3
        for token in _DIRECTIVE_TOKEN.finditer(data, pos, pos + size):
            if token.group().lstrip(b'"').lower().startswith((b"/export:", b"-export:")):
                yield token.span()


def input_export_ranges(data):
    if data[:8] != b"!<arch>\n":
        yield from export_ranges(data, 0, len(data))
        return

    member = 8
    while member < len(data):
        start = member + 60
        if data[start - 2:start] != b"`\n":
            raise ValueError("invalid COFF archive member header")
        size = int(data[member + 48:member + 58])
        end = start + size
        if size < 0 or end > len(data):
            raise ValueError("COFF archive member extends past the end of the archive")
        name = data[member:member + 16].rstrip()
        if name not in (b"/", b"//", b"/SYM64/", b"/<ECSYMBOLS>/"):
            yield from export_ranges(data, start, end)
        member = end + (size & 1)


def filtered_input(source, destination):
    with source.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
        ranges = list(input_export_ranges(data))
    if not ranges:
        return source
    shutil.copyfile(source, destination)
    with destination.open("r+b") as output:
        for start, end in ranges:
            output.seek(start)
            output.write(b" " * (end - start))
    return destination


def response_args(response):
    shell = ctypes.WinDLL("shell32", use_last_error=True)
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    parse = shell.CommandLineToArgvW
    parse.argtypes = (wintypes.LPCWSTR, ctypes.POINTER(ctypes.c_int))
    parse.restype = ctypes.POINTER(wintypes.LPWSTR)
    kernel.LocalFree.argtypes = (wintypes.HLOCAL,)
    kernel.LocalFree.restype = wintypes.HLOCAL
    raw = response.read_bytes()
    encoding = "utf-16" if raw.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig"
    count = ctypes.c_int()
    args = parse("lld-link " + raw.decode(encoding).replace("\r", " ").replace("\n", " "), ctypes.byref(count))
    if not args:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        return args[1:count.value]
    finally:
        kernel.LocalFree(args)


def main(linker, response):
    if not response.startswith("@"):
        raise ValueError("expected the lld-link response file")
    response = Path(response[1:])
    with tempfile.TemporaryDirectory(prefix="exports-", dir=response.resolve().parent) as scratch:
        scratch = Path(scratch)
        args = response_args(response)
        for index, arg in enumerate(args):
            if arg.startswith(("-", "/", "@")) or Path(arg).suffix.lower() not in (".obj", ".o", ".lib"):
                continue
            source = Path(arg)
            if source.is_file():
                try:
                    args[index] = str(filtered_input(source, scratch / f"{index}-{source.name}"))
                except (OSError, ValueError, struct.error) as error:
                    raise ValueError(f"{source}: {error}") from error
        filtered_response = scratch / response.name
        filtered_response.write_text(subprocess.list2cmdline(args), encoding="utf-8")
        return subprocess.call([linker, f"@{filtered_response}"])


if __name__ == "__main__":
    try:
        sys.exit(main(*sys.argv[1:]))
    except (OSError, ValueError) as error:
        sys.exit(f"WindowsStatic addon link: {error}")
