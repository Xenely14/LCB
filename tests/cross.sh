#!/bin/sh
# No target toolchain or SDK. Pass target names to execute on this host.
set -eu
export MSYS2_ARG_CONV_EXCL='*'
dir=build/cross
mkdir -p "$dir"
cat > "$dir/lib.ir" <<'IR'
export fn i32 $compute(i32 %x) {
@entry:
    %y = mul i32 %x, 7
    ret %y
}
IR
cat > "$dir/main.ir" <<'IR'
extern fn i32 $compute(i32)
export fn i32 $main() {
@entry:
    %y = call i32 $compute(i32 6)
    ret %y
}
IR
# On a second pass the middle member requests finish. The next definition
# wins before the earlier one gets another turn.
cat > "$dir/compute.ir" <<'IR'
extern fn i32 $middle(i32)
export fn i32 $compute(i32 %x) {
@entry:
    %y = call i32 $middle(i32 %x)
    ret %y
}
IR
sed 's/middle/finish/g; s/compute/middle/g' "$dir/compute.ir" > "$dir/middle.ir"
sed 's/compute/finish/' "$dir/lib.ir" > "$dir/finish.ir"
sed 's/, 7/, 3/' "$dir/finish.ir" > "$dir/early.ir"

# PE import descriptors must leave earlier .idata contributions intact.
cat > "$dir/pe-main.ir" <<'IR'
extern fn i32 $compute(i32)
data i32 $argument = 6 section ".idata"
export fn i32 $main() {
@entry:
    %x = load volatile i32 $argument
    %y = call i32 $compute(i32 %x)
    ret %y
}
IR
cat > "$dir/bad.ir" <<'IR'
export fn i32 $main(i32 %x) {
@entry:
    ret %x
}
IR

reject() {
    if build/lcb "$@" -o "$dir/unexpected" 2>"$dir/error"; then
        echo "unexpected success: $*" >&2
        exit 1
    fi
    test -s "$dir/error"
}

echo 'export data i32 $main = 42' > "$dir/data-entry.ir"
echo 'GROUP ( AS_NEEDED ( -lcompute ) -lcompute )' > "$dir/group.ld"
targets=$(build/lcb --list-targets | tr -d '\r')
test -n "$targets"
for target in $targets; do
    echo "cross build $target"
    root=$dir/$target
    mkdir -p "$root/lib" "$root/extra"
    case $target in
        *macos|x86_32-windows*) entry=_main ;;
        *) entry=main ;;
    esac
    build/lcb --target "$target" --archive "$dir/data-entry.ir" -o "$dir/data-entry.a"
    reject --target "$target" --link --entry "$entry" "$dir/data-entry.a"
    grep -q 'executable code' "$dir/error"
    reject --target "$target" --link --standalone "$dir/data-entry.a"
    grep -q 'executable code' "$dir/error"
    main=$dir/main.ir
    case $target in
        *windows*) main=$dir/pe-main.ir; lib=compute.lib; shared=compute.dll ;;
        *macos) lib=libcompute.a; shared=libcompute.dylib ;;
        *) lib=libcompute.a; shared=libcompute.so ;;
    esac
    build/lcb --target "$target" --object "$dir/lib.ir" -o "$root/lib.o"
    build/lcb --target "$target" --archive "$root/lib.o" -o "$root/lib/$lib"
    build/lcb --target "$target" --object "$main" -o "$root/main.o"
    build/lcb --target "$target" --link --shared "$dir/lib.ir" -o "$root/$shared"
    build/lcb --target "$target" --link --standalone --sysroot "$root" \
        =/main.o -lcompute -o "$root/program.exe"
    cp "$root/lib/$lib" "$root/extra/override.a"
    build/lcb --target "$target" --link --standalone -L=/extra --sysroot="$root" \
        "$main" -l:override.a -o "$root/other.exe"
    cmp "$root/program.exe" "$root/other.exe"
    build/lcb --target "$target" --archive "$dir/early.ir" "$dir/middle.ir" \
        "$dir/finish.ir" "$dir/compute.ir" -o "$dir/order.a"
    build/lcb --target "$target" --link --standalone "$root/main.o" "$dir/order.a" -o "$dir/order.exe"
    build/lcb --target "$target" --link --standalone "$root/main.o" \
        "$dir/compute.ir" "$dir/middle.ir" "$dir/finish.ir" -o "$dir/reference.exe"
    cmp "$dir/order.exe" "$dir/reference.exe"
    test -s "$root/$shared"
    build/lcb --target "$target" -O1 --link --standalone \
        "$(dirname "$0")/run/odd_wide_division.ir" -o "$dir/$target-divide.exe"
    build/lcb --target "$target" -O1 --link --standalone \
        "$(dirname "$0")/valid/reachable.ir" -o "$dir/$target-reachable.exe"
    # Read both incoming arguments directly. A generated frame or inlining
    # the assembly into main would violate the entry/return contract.
    case $target in
        x86_32-*) sum='mov eax, [esp+4]; add eax, [esp+8]; ret' ;;
        x86_64-windows) sum='mov eax, ecx; add eax, edx; ret' ;;
        x86_64-*) sum='mov eax, edi; add eax, esi; ret' ;;
        aarch64-*) sum='add w0, w0, w1; ret' ;;
        riscv64-*) sum='addw a0, a0, a1; ret' ;;
    esac
    cat > "$root/naked.ir" <<IR
fn i32 \$add(i32 %a, i32 %b) naked {
@entry:
    asm "$sum" []
    unreachable
}
export fn i32 \$main() {
@entry:
    %answer = call i32 \$add(i32 20, i32 22)
    ret %answer
}
IR
    build/lcb --target "$target" -O1 --link --standalone "$root/naked.ir" -o "$root/naked.exe"
    case $target in
        x86_32-*)
            for test in wide_float wide_moves; do
                build/lcb --target "$target" -O1 --link --standalone \
                    "$(dirname "$0")/run/x86_32_$test.ir" -o "$dir/$target-$test.exe"
            done ;;
    esac
done

# Distinct external names may share hundreds of leading characters.
missing=$(printf 'missing_%0300d_tail' 1)
sed "s/compute/$missing/g" "$dir/main.ir" > "$dir/missing.ir"
reject --target x86_64-linux --link --standalone "$dir/missing.ir"
grep -q "$missing" "$dir/error"

# dllexport alone must work for both the DLL writer and the import reader.
for input in lib bad; do
    sed 's/^export //; s/) {/) dllexport {/' "$dir/$input.ir" > "$dir/$input-export.ir"
done
sed 's/extern fn/extern import fn/' "$dir/main.ir" > "$dir/import.ir"
for target in x86_64-windows x86_32-windows x86_32-windows-gnu aarch64-windows; do
    reject --target "$target" --link --standalone "$dir/bad-export.ir"
    grep -q 'expects export' "$dir/error"
    build/lcb --target "$target" "$(dirname "$0")/windows/memory_imports.ir" -o "$dir/memory.s"
    for helper in memset memcpy memmove; do
        grep -Eq "__imp__?$helper" "$dir/memory.s"
    done
    build/lcb --target "$target" --link --shared "$dir/lib-export.ir" -o "$dir/$target-compute.dll"
    build/lcb --target "$target" --link --standalone \
        "$dir/import.ir" "$dir/$target-compute.dll" -o "$dir/$target-import.exe"
done
# A shared library requested twice must produce just one dependency.
for input in "$dir/main.ir" "$(dirname "$0")/run/odd_wide_division.ir"; do
    build/lcb --target x86_64-linux --link --standalone "$input" \
        "$dir/x86_64-linux/libcompute.so" -o "$dir/elf-client"
    build/lcb --target x86_64-linux --link --standalone "$input" \
        -L "$dir/x86_64-linux" "$dir/group.ld" -o "$dir/elf-group"
    cmp "$dir/elf-client" "$dir/elf-group"
done

cat > "$dir/libcompute.tbd" <<'TBD'
--- !tapi-tbd
tbd-version: 4
targets: [ x86_64-macos, arm64-macos ]
install-name: '/usr/lib/libcompute.dylib'
exports:
  - targets: [ x86_64-macos, arm64-macos ]
    symbols: [ _compute ]
...
TBD
for target in x86_64-macos aarch64-macos; do
    for lib in "$dir/$target/libcompute.dylib" "$dir/libcompute.tbd"; do
        build/lcb --target "$target" --link --standalone \
            "$dir/main.ir" "$lib" -o "$dir/$target-client"
    done
done

# SDK exports can precede their target list. Keep the arm64e macOS
# group for ARM64 and ignore the Catalyst entry on Intel macOS.
cat > "$dir/system.tbd" <<'TBD'
--- !tapi-tbd
tbd-version: 4
targets: [ arm64e-macos, x86_64-macos, x86_64-maccatalyst ]
install-name: '/usr/lib/libSystem.B.dylib'
exports:
  - symbols: [ _puts ]
    targets: [ arm64e-macos, x86_64-maccatalyst ]
...
TBD
hello=$(dirname "$0")/../examples/hello.ir
build/lcb --target aarch64-macos --link "$hello" "$dir/system.tbd" -o "$dir/hello"
reject --target x86_64-macos --link "$hello" "$dir/system.tbd"
grep -q 'unresolved Mach-O symbol _puts' "$dir/error"

run_program() {
    status=0
    "$1" || status=$?
    test "$status" = 42 || { echo "$1 returned $status, expected 42" >&2; exit 1; }
    echo "$2 returned 42"
}

for target in "$@"; do
    run_program "$dir/$target/program.exe" "$target"
    run_program "$dir/$target/naked.exe" "$target naked"
    "$dir/$target-divide.exe"
    for opt in -O0 -O1; do
        for fixture in inline_frame float_pool float_select pointer_arithmetic pointer_data; do
            build/lcb --target "$target" "$opt" --link --standalone \
                "$(dirname "$0")/run/$fixture.ir" -o "$dir/$target-$fixture.exe"
            "$dir/$target-$fixture.exe"
        done
    done
    run_program "$dir/$target-reachable.exe" "$target callback"
    case $target in x86_32-*) "$dir/$target-wide_float.exe"; "$dir/$target-wide_moves.exe" ;; esac
    case $target in
        aarch64-macos) test "$("$dir/hello")" = "hello, world" ;;
        *windows*) run_program "$dir/$target-import.exe" "$target DLL client" ;;
    esac
done

for target in aarch64-linux x86_32-linux x86_64-windows x86_64-macos; do
    reject --target "$target" --archive "$dir/x86_64-linux/lib.o"
done
reject --target x86_64-linux --archive "$dir/riscv64-linux/lib.o"
reject --target x86_32-windows --archive "$dir/x86_64-windows/lib.o"
reject --target aarch64-macos --archive "$dir/x86_64-macos/lib.o"
# ARM64 executables, like DLLs, synthesize their own base relocations.
sed 's/\.idata/\.reloc/' "$dir/pe-main.ir" > "$dir/reserved.ir"
reject --target aarch64-windows --link --standalone "$dir/reserved.ir" "$dir/lib.ir"
grep -q 'reserved loader section' "$dir/error"
reject --check --object "$dir/main.ir"
reject --link --standalone --entry custom "$dir/main.ir"
reject --link --standalone --shared "$dir/main.ir"
reject --link --standalone "$dir/bad.ir"
grep -q 'expects export' "$dir/error"
reject --link --standalone "$dir/lib.ir"
reject --link --standalone -L=/lib "$dir/main.ir"

# A primary definition in a later library outranks an earlier fallback.
# Selecting the fallback must also pull its dependency from the same archive.
pe_link() {
    build/lcb --target x86_64-windows --link --standalone "$dir/alias.ir" "$@"
}
echo 'const [30 x i8] $alias = " /alternatename:compute=backup" section ".drectve"' > "$dir/alias.ir"
cat "$dir/main.ir" >> "$dir/alias.ir"
sed 's/compute/helper/g' "$dir/lib.ir" > "$dir/helper.ir"
cat > "$dir/backup.ir" <<'IR'
extern fn i32 $helper(i32)
export fn i32 $backup(i32 %x) {
@entry:
    %y = call i32 $helper(i32 %x)
    ret %y
}
IR
build/lcb --target x86_64-windows --archive "$dir/helper.ir" "$dir/backup.ir" -o "$dir/fallback.lib"
regular=$dir/x86_64-windows/lib/compute.lib
pe_link "$regular" -o "$dir/direct.exe"
pe_link "$dir/fallback.lib" "$regular" -o "$dir/selected.exe"
cmp "$dir/direct.exe" "$dir/selected.exe"
pe_link "$dir/backup.ir" "$dir/helper.ir" -o "$dir/direct.exe"
pe_link "$dir/fallback.lib" -o "$dir/selected.exe"
cmp "$dir/direct.exe" "$dir/selected.exe"
