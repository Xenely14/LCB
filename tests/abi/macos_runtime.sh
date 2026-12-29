#!/bin/sh
set -eu

target=${TEST_TARGET:-x86_64-macos}
case "$target" in
    x86_64-macos) arch=x86_64; return_instruction=retq; arm64_fixture= ;;
    aarch64-macos) arch=arm64; return_instruction=ret; arm64_fixture=macos_arm64 ;;
    *) printf 'Unsupported macOS test target %s\n' "$target" >&2; exit 1 ;;
esac
directory=build/macos-link-$arch
sdk_libraries="$(xcrun --sdk macosx --show-sdk-path)/usr/lib"
mkdir -p "$directory"

clang() {
    xcrun --sdk macosx clang -arch "$arch" -mmacosx-version-min=13.0 "$@"
}

backend() {
    build/lcb --target "$target" "$@"
}

link() {
    backend --link -L "$sdk_libraries" -L "$directory" "$@"
}

run() {
    printf 'Running %s\n' "$1"
    "$@"
}

for fixture in x86_64_macos macos_tlv macos_import_client macos_shared macos_dlopen macos_sections macos_lifecycle $arm64_fixture; do
    clang -std=c11 -O2 -c "tests/abi/$fixture.c" -o "$directory/$fixture.o"
done
clang -std=c11 -O2 -dynamiclib -install_name @loader_path/libimportcheck.dylib \
    tests/abi/macos_import_library.c -o "$directory/libimportcheck.dylib"
link "$directory/macos_dlopen.o" -lSystem -o "$directory/dlopen-client"
link "$directory/macos_lifecycle.o" -lSystem -o "$directory/lifecycle-client"
cat > "$directory/terminator.s" <<ASM
.text
Llegacy_terminate:
    $return_instruction
.section __DATA,__mod_term_func,mod_term_funcs
.p2align 3
.quad Llegacy_terminate
ASM
clang -c "$directory/terminator.s" -o "$directory/terminator.o"
cat > "$directory/dependency.ir" <<'IR'
export fn i32 $dependency_add(i32 %value) {
@entry:
    %result = add i32 %value, 11
    ret %result
}
IR

for option in -O0 -O1; do
    printf 'Checking %s %s\n' "$target" "$option"
    link "$option" examples/hello.ir -lSystem -o "$directory/hello"
    test "$("$directory/hello")" = 'hello, world'
    link "$option" tests/run/wide_abi.ir -o "$directory/wide-abi"
    run "$directory/wide-abi"

    for fixture in x86_64_macos macos_tlv $arm64_fixture; do
        link "$option" "tests/abi/$fixture.ir" "$directory/$fixture.o" -lSystem \
            -o "$directory/$fixture"
        run "$directory/$fixture"
        backend "$option" "tests/abi/$fixture.ir" -o "$directory/generated.s"
        clang -c "$directory/generated.s" -o "$directory/generated.o"
        link "$directory/generated.o" "$directory/$fixture.o" -lSystem \
            -o "$directory/$fixture"
        run "$directory/$fixture"
    done

    if [ "$arch" = arm64 ]; then
        backend --archive "$option" tests/abi/macos_arm64.ir -o "$directory/libabi.a"
        link "$directory/macos_arm64.o" -labi -lSystem -o "$directory/archive-client"
        run "$directory/archive-client"
        codesign --verify "$directory/hello"
    fi

    link "$directory/macos_import_client.o" -limportcheck -lSystem -o "$directory/import-client"
    run "$directory/import-client"

    link --shared "$option" "$directory/dependency.ir" -o "$directory/libdependencycheck.dylib"
    link --shared "$option" tests/abi/macos_shared.ir -l:libdependencycheck.dylib -lSystem \
        -o "$directory/libsharedcheck.dylib"
    link "$directory/macos_shared.o" -lsharedcheck -lSystem -o "$directory/shared-client"
    run "$directory/shared-client"
    clang "$directory/macos_shared.o" "$directory/libsharedcheck.dylib" "$directory/libdependencycheck.dylib" \
        -o "$directory/shared-external"
    run "$directory/shared-external"
    run "$directory/dlopen-client" "$directory/libsharedcheck.dylib"
    if [ "$arch" = arm64 ]; then codesign --verify "$directory/libsharedcheck.dylib"; fi

    for emitter in object assembly; do
        if [ "$emitter" = object ]; then
            backend --object "$option" tests/abi/macos_sections.ir -o "$directory/sections.o"
        else
            backend "$option" tests/abi/macos_sections.ir -o "$directory/sections.s"
            clang -c "$directory/sections.s" -o "$directory/sections.o"
        fi
        link --shared "$directory/sections.o" -lSystem -o "$directory/libsections.dylib"
        link "$directory/macos_sections.o" -lsections -lSystem -o "$directory/sections"
        run "$directory/sections"
    done
    clang "$directory/macos_sections.o" "$directory/libsections.dylib" -o "$directory/sections-external"
    run "$directory/sections-external"

    clang -std=c11 "$option" -DLIFECYCLE_LIBRARY -c tests/abi/macos_lifecycle.c -o "$directory/lifecycle.o"
    link --shared "$directory/lifecycle.o" "$directory/terminator.o" -lSystem -o "$directory/liblifecycle.dylib"
    xcrun otool -l "$directory/liblifecycle.dylib" | awk '
        $1 == "sectname" { terminator = $2 == "__mod_term_func" }
        terminator && $1 == "flags" && $2 == "0x0000000a" { found = 1 }
        END { exit !found }
    '
    run "$directory/lifecycle-client" "$directory/liblifecycle.dylib"
    clang -std=c11 "$option" -DLIFECYCLE_EXECUTABLE -c tests/abi/macos_lifecycle.c -o "$directory/lifecycle.o"
    link "$directory/lifecycle.o" -lSystem -o "$directory/lifecycle"
    test "$("$directory/lifecycle")" = 'ready
closed'
done
