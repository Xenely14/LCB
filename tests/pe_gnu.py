"""Exercise MinGW PE linking on any host with small in-memory COFF fixtures."""
from pathlib import Path
from struct import pack, unpack_from
import subprocess
import tempfile

LCB = Path("build/lcb").resolve()
BIGOBJ = bytes.fromhex("c7a1bad1eebaa94baf20faf66aa4dcb8")
CODE, DATA = 0x60100020, 0x40100040


def obj(sections, symbols, big=False):
    """Make just the records these cases need, with raw relocation indices."""
    strings, raw, headers, table = (bytearray() for _ in range(4))

    def name(text, section=False):
        if len(text) <= 8:
            return text.encode()
        offset = len(strings) + 4
        strings.extend(text.encode() + b"\0")
        return f"/{offset}".encode() if section else pack("<II", 0, offset)

    base = (56 if big else 20) + len(sections) * 40
    for label, flags, data, relocs in sections:
        pos = base + len(raw)
        raw.extend(data)
        headers.extend(pack("<8s8xIIIIH2xI", name(label, True), len(data), pos,
                            pos + len(data), 0, len(relocs), flags))
        for reloc in relocs:
            raw.extend(pack("<IIH", *reloc))
    for label, index, *aux in symbols:
        table.extend(pack("<8sIiHBB" if big else "<8sIhHBB",
                          name(label), 0, index, 0, 3 if aux else 2, len(aux)))
        if aux:
            table.extend(pack("<14xB", aux[0]).ljust(20 if big else 18, b"\0"))
    here = base + len(raw)
    count = len(table) // (20 if big else 18)
    if big:
        head = pack("<HHHH4x16s16xIII", 0, 65535, 2, 0x8664, BIGOBJ, len(sections), here, count)
    else:
        head = pack("<HH4xII4x", 0x8664, len(sections), here, count)
    return head + headers + raw + table + pack("<I", len(strings)+4) + strings


def member(data):
    return b"item.o/         0           0     0     100644  " + f"{len(data):<10}`\n".encode() + data + b"\n"*(len(data)%2)


def sections(image):
    header = unpack_from("<I", image, 60)[0]
    count, opt = unpack_from("<H12xH", image, header+6)
    assert unpack_from("<H", image, header+24+68)[0] == 2  # Windows GUI
    expected = 4096
    for i in range(count):
        name, size, rva, _, raw = unpack_from("<8sIIII", image, header + 24 + opt + i*40)
        assert rva == expected, (name, rva, expected)
        expected += (size+4095) & ~4095
        if name.startswith(b".pdata"):
            assert unpack_from("<II", image, header+24+112+3*8) == (rva, 341*12)
        yield name.rstrip(b"\0"), image[raw:raw+size]


def link(*inputs, error=None):
    cmd = [LCB, "--target", "x86_64-windows", "--link", "--entry", "WinMainCRTStartup"]
    result = subprocess.run([*cmd, *inputs, "-o", "test.exe"], cwd=root, capture_output=True)
    if error:
        assert result.returncode and error in result.stderr, result.stderr
        return
    assert not result.returncode, result.stderr
    return dict(sections((root/"test.exe").read_bytes()))


def duplicate(size):
    return obj([(".rdata$type", DATA | 0x1000, b"t"*size, [])],
               [(".rdata$type", 1, 3), ("type", 1), (".weak.fallback", -1)], big=True)


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    # Removing a zero-length function changes the directory's page count.
    pdata = b"".join(pack("<III", i, i+1, 16) for i in range(1,342)) + pack("<III", 342,342,16)
    entry = obj([(".text.startup.entry", CODE, b"\xc3", []),
                 (".pdata.startup.entry", DATA, pdata, []),
                 (".ctors.65535", DATA, bytes(8), [(0, 0, 1)]),
                 (".data", DATA, bytes(24), [(0, 1, 1), (8, 2, 1), (16, 3, 1)])],
                [("WinMainCRTStartup", 1), ("__CTOR_LIST__", 0), ("__imp_local", 0), ("__imp_alias", 0)], big=True)
    stub = obj([(".idata$5", DATA, bytes(8), []), (".idata$6", DATA, b"\0\0RealName\0", []),
                (".idata$7", DATA, bytes(4), [])], [("__imp_alias", 1), ("_head_example", 0)])
    tail = obj([(".idata$7", DATA, b"example.dll\0", [])], [("__example_iname", 1)])
    head = obj([(".idata$2", DATA, bytes(20), [])], [("_head_example", 1), ("__example_iname", 0)])
    local = obj([(".data", DATA, bytes(8), [])], [("__imp_local", 1)], big=True)
    (root/"inputs.a").write_bytes(b"!<arch>\n"+b"".join(map(member, [stub, tail, entry, local, head])))
    for size in (4, 8):
        (root/f"{size}.o").write_bytes(duplicate(size))
    output = link("inputs.a", "4.o", "4.o")
    assert output[b".rdata"] == b"tttt"
    assert output[b".text"].startswith(b"\xc3")
    marker, ptr, end = unpack_from("<QQQ", output[b".ctors"])
    assert marker == 2**64-1 and ptr and not end
    assert b"RealName\0" in output[b".idata"] and b"example.dll\0" in output[b".idata"]
    link("inputs.a", "4.o", "8.o", error=b"COMDAT size mismatch")
    (root/"short.o").write_bytes(entry[:44])
    link("short.o", error=b"invalid COFF BigObj header")
    # An index of 65537 must not wrap to the first, discarded section.
    padding = [(".debug$S", DATA, b"", [])] * 65536
    wide = obj(padding + [(".text", CODE, b"\xc3", [])], [("WinMainCRTStartup", 65537)], big=True)
    (root/"wide.o").write_bytes(wide)
    assert link("wide.o")[b".text"] == b"\xc3"

    # A local section relocation survives folding, but the paired unwind
    # contributions belong only to the selected function.
    fragment = obj([(".text$f", CODE | 0x1000, b"\xc3", []),
                    (".xdata$f", DATA | 0x1000, b"info", []),
                    (".rdata", DATA, bytes(8), [(0, 0, 1)])],
                   [(".text$f", 1, 2), ("f", 1), (".xdata$f", 2, 2)])
    (root/"part.o").write_bytes(fragment)
    result = link("wide.o", "part.o", "part.o")
    assert result[b".xdata"] == b"info"
    first, second = unpack_from("<QQ", result[b".rdata"])
    assert first and first == second
print("PE BigObj, COMDAT, startup lists and GNU imports passed")
