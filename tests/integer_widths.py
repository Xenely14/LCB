#!/usr/bin/env python3
"""Compare i1 through i128 with Python integers at both optimization levels.

Run from the repository root. Supply a target and optionally an emulator,
for example python3 tests/integer_widths.py aarch64-linux qemu-aarch64.
"""
from pathlib import Path
import subprocess
import sys
import tempfile


def cases(bits):
    sign = 1 << (bits - 1)
    mask = 2 * sign - 1
    return [
        (sign, mask, 0),
        (mask, 2 & mask, bits - 1),
        (sign - 1, 1, bits // 2),
        # Subtraction crosses each signed limit by one.
        (sign, 1, bits // 2),
        (sign - 1, mask, bits - 1),
        (0, sign, min(32, bits - 1)),
        # Equal high words with and without a difference in the low word.
        (mask, mask, 0),
        (mask, mask - 1, 0),
        (0xb6ebfd22809f78e317cc7c42def0facb & mask,
         0x236392473bee6f14922406c003ed5459 & mask, min(64, bits - 1)),
    ]


def trunc_div(a, b):
    q = abs(a) // abs(b)
    return -q if (a < 0) != (b < 0) else q


def checks(bits, left, right, shift):
    sign = 1 << (bits - 1)
    mask = 2 * sign - 1
    signed_left, signed_right = (left ^ sign) - sign, (right ^ sign) - sign
    product = signed_left * signed_right
    arithmetic = {
        "add": left + right, "sub": left - right, "mul": left * right,
        "smulh": product >> bits, "umulh": (left * right) >> bits,
        "and": left & right, "or": left | right, "xor": left ^ right,
    }
    if right and not (signed_left == -sign and signed_right == -1):
        quotient = trunc_div(signed_left, signed_right)
        arithmetic.update(sdiv=quotient, srem=signed_left - signed_right * quotient,
                          udiv=left // right, urem=left % right)
    flags = {
        "saddof": not -sign <= signed_left + signed_right < sign,
        "ssubof": not -sign <= signed_left - signed_right < sign,
        "smulof": not -sign <= product < sign,
        "uaddof": left + right > mask, "usubof": left < right, "umulof": left * right > mask,
        "slt": signed_left < signed_right, "sle": signed_left <= signed_right,
        "sgt": signed_left > signed_right, "sge": signed_left >= signed_right,
        "ult": left < right, "ule": left <= right, "ugt": left > right, "uge": left >= right,
        "eq": left == right, "ne": left != right,
    }
    for opcode, value in arithmetic.items():
        yield f"{opcode} i{bits} %left, %right", bits, value & mask
    # Keep a nonconstant dividend. Cover both reciprocal roundings, the top
    # unsigned bit, exact negative quotients and signed powers of two.
    if bits in (4, 7, 8, 15, 16, 24, 31, 32, 33, 48, 63, 64):
        unsigned = mask - 4 if right == mask else 7
        signed = {1: -3, 2: 4}.get(right, 7)
        for prefix, dividend, divisor in (("u", left, unsigned), ("s", signed_left, signed)):
            quotient = trunc_div(dividend, divisor)
            yield f"{prefix}div i{bits} %left, {divisor}", bits, quotient & mask
            yield f"{prefix}rem i{bits} %left, {divisor}", bits, (dividend - quotient * divisor) & mask
    for opcode, flag in flags.items():
        yield f"{opcode} i{bits} %left, %right", 1, int(flag)
    for opcode, value in (("shl", left << shift), ("lshr", left >> shift), ("ashr", signed_left >> shift)):
        yield f"{opcode} i{bits} %left, %shift", bits, value & mask
        yield f"{opcode} i{bits} %left, {shift}", bits, value & mask
    yield f"ctz i{bits} %left", bits, (left & -left).bit_length() - 1 if left else bits
    yield f"clz i{bits} %left", bits, bits - left.bit_length()
    yield f"popcount i{bits} %left", bits, left.bit_count()
    if bits % 16 == 0:
        yield f"bswap i{bits} %left", bits, int.from_bytes(left.to_bytes(bits // 8, "little"), "big")
    if bits < 128:
        wider = 32 if bits < 32 else 64 if bits < 64 else 128
        yield f"zext i{bits} %left to i{wider}", wider, left
        yield f"sext i{bits} %left to i{wider}", wider, signed_left & ((1 << wider) - 1)
    if bits > 1:
        yield f"trunc i{bits} %left to i{bits // 2}", bits // 2, left & ((1 << (bits // 2)) - 1)


def program(widths, sample):
    lines, labels = [], ["success"]
    main = ["export fn i32 $main() {", "@entry:"]
    previous = "0"
    for bits in widths:
        values = cases(bits)[sample]
        inputs = list(zip(("left", "right", "shift"), values))
        for name, value in inputs:
            lines.append(f"data i{bits} ${name}{bits} = {value}")
        lines.extend([f"fn i32 $check{bits}() noinline {{", "@entry:"])
        for name, _ in inputs:
            lines.append(f"  %{name} = load volatile i{bits} ${name}{bits}")
        # On alternate samples keep the results live together, including
        # adjacent quotient/remainder pairs. Otherwise test each operation alone.
        delayed = []
        verify = lines if sample % 2 else delayed
        last = "0"
        for expression, width, answer in checks(bits, *values):
            index = len(labels)
            labels.append(f"{expression} expected {answer} for {values}")
            lines.append(f"  %value{index} = {expression}")
            verify.extend([f"  %ok{index} = eq i{width} %value{index}, {answer}",
                           f"  %status{index} = select i32 %ok{index}, {last}, {index}"])
            last = f"%status{index}"
        lines.extend(delayed)
        lines.extend(["  ret " + last, "}"])
        main.extend([f"  %result{bits} = call i32 $check{bits}()",
                     f"  %good{bits} = eq i32 %result{bits}, 0",
                     f"  %status{bits} = select i32 %good{bits}, {previous}, %result{bits}"])
        previous = f"%status{bits}"
    # A POSIX process has only eight exit bits. Reserve zero for success.
    assert len(labels) <= 256
    return "\n".join(lines + main + ["  ret " + previous, "}", ""]), labels


def main(target, *runner):
    backend = Path("build/lcb").resolve()
    total = 0
    with tempfile.TemporaryDirectory(dir="build") as directory:
        source = Path(directory) / "widths.ir"
        image = source.with_suffix(".exe")
        for level in ("-O0", "-O1"):
            for sample in range(len(cases(1))):
                for first in range(1, 129, 6):
                    text, labels = program(range(first, min(first + 6, 129)), sample)
                    source.write_text(text)
                    subprocess.run([backend, "--target", target, level, "--link", "--standalone",
                                    source, "-o", image], check=True, timeout=60)
                    status = subprocess.run([*runner, image.resolve()], timeout=15).returncode
                    if status:
                        failure = labels[status] if 0 < status < len(labels) else f"exit {status}"
                        raise SystemExit(f"{target} {level} i{first} sample {sample}: {failure}")
                    total += len(labels) - 1
    print(f"{target}: {total} integer checks passed")


if __name__ == "__main__":
    main(*sys.argv[1:])
