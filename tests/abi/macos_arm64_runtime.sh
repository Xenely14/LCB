#!/bin/sh
set -eu

test "$(uname -s)-$(uname -m)" = Darwin-arm64
backend=build/lcb
directory=build/macos-arm64-link
mkdir -p "$directory"

for fixture in macos_arm64 x86_64_macos macos_tlv macos_sections; do
    cc -std=c11 -O2 -c "tests/abi/$fixture.c" -o "$directory/host.o"
    for option in -O0 -O1; do
        printf 'Checking macOS ARM64 %s %s\n' "$fixture" "$option"
        "$backend" --object "$option" "tests/abi/$fixture.ir" -o "$directory/native.o"
        "$backend" "$option" "tests/abi/$fixture.ir" -o "$directory/compiled.s"
        cc -c "$directory/compiled.s" -o "$directory/assembly.o"
        for emitter in native assembly; do
            cc "$directory/host.o" "$directory/$emitter.o" -o "$directory/probe"
            "$directory/probe"
        done
    done
done
