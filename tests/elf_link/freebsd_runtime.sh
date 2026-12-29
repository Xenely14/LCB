#!/bin/sh
set -eu

test "$(uname -s)-$(uname -m)" = FreeBSD-amd64
backend=build/lcb
directory=build/freebsd-link
cc=${CC:-cc}
startup=$($cc -print-file-name=crt1.o)
library=$(dirname "$startup")
mkdir -p "$directory"

cat > "$directory/library.ir" <<'IR'
data tls i32 $local_count = 41

export fn i32 $next_count() {
@entry:
  %address = tlsaddr $local_count
  %previous = load i32 %address
  %next = add i32 %previous, 1
  store i32 %next, %address
  ret %next
}
IR
cat > "$directory/client.ir" <<'IR'
extern fn i32 $next_count()

export fn i32 $main() {
@entry:
  %first = call i32 $next_count()
  %second = call i32 $next_count()
  %first_ok = eq i32 %first, 42
  %second_ok = eq i32 %second, 43
  %valid = and i1 %first_ok, %second_ok
  %status = select i32 %valid, 0, 1
  ret %status
}
IR

for option in -O0 -O1; do
    printf 'Checking FreeBSD amd64 %s\n' "$option"
    "$backend" --link "$option" "$startup" examples/hello.ir -L "$library" -lc -o "$directory/hello"
    test "$("$directory/hello")" = 'hello, world'
    readelf -l "$directory/hello" | grep -q '/libexec/ld-elf.so.1'
    printf 'Dynamic startup passed\n'

    "$backend" --link --shared "$option" "$directory/library.ir" -o "$directory/libprobe.so"
    "$backend" "$option" "$directory/client.ir" -o "$directory/client.s"
    $cc -c "$directory/client.s" -o "$directory/client.o"
    "$backend" --link "$startup" "$directory/client.o" -L "$directory" -lprobe -L "$library" -lc \
        -o "$directory/client"
    LD_LIBRARY_PATH="$PWD/$directory" "$directory/client"
    $cc "$directory/client.o" -L "$directory" -lprobe -o "$directory/client-cc"
    LD_LIBRARY_PATH="$PWD/$directory" "$directory/client-cc"
    printf 'Shared library and TLS passed with both linkers\n'
done

for option in -O0 -O1; do
    "$backend" --object "$option" examples/hello.ir -o "$directory/static.o"
    "$backend" --link "$startup" "$library/crti.o" "$library/crtbeginT.o" "$directory/static.o" \
        -L "$library" -l:libc.a -l:libgcc.a -l:libgcc_eh.a "$library/crtend.o" "$library/crtn.o" \
        -o "$directory/static"
    test "$("$directory/static")" = 'hello, world'
    printf 'Static startup %s passed\n' "$option"
done
