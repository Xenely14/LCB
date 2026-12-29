#!/bin/sh
set -eu

backend=build/lcb
directory=build/bsd-link
cc=${CC:-cc}
test "$(uname -m)" = amd64 || test "$(uname -m)" = x86_64
mkdir -p "$directory"

case "$(uname -s)" in
    NetBSD)
        libc=$($cc -print-file-name=libc.so)
        start='/usr/lib/crt0.o /usr/lib/crti.o /usr/lib/crtbegin.o'
        static_start='/usr/lib/crt0.o /usr/lib/crti.o /usr/lib/crtbeginT.o'
        end='/usr/lib/crtend.o /usr/lib/crtn.o'
        runtime=$($cc -print-file-name=libgcc.a)
        unwind=$($cc -print-file-name=libgcc_eh.a)
        loader=/usr/libexec/ld.elf_so
        ;;
    OpenBSD)
        printf 'int main(void) { return 0; }\n' | $cc -x c - -o "$directory/reference"
        libc=$(ldd "$directory/reference" | awk '$NF ~ /^\/usr\/lib\/libc\.so\./ {print $NF; exit}')
        start='/usr/lib/crt0.o /usr/lib/crtbegin.o'
        static_start=$start
        end=/usr/lib/crtend.o
        runtime=$($cc -print-file-name=libcompiler_rt.a)
        unwind=
        loader=/usr/libexec/ld.so
        ;;
    *) printf 'Run this test on NetBSD or OpenBSD amd64.\n' >&2; exit 1 ;;
esac
test -f "$libc"
test -f "$runtime"

cat > "$directory/probe.ir" <<'IR'
extern data tls i32 $native_count
export data tls i32 $ir_count = 41

export fn i32 $bump() {
@entry:
  %native = tlsaddr $native_count
  %ir = tlsaddr $ir_count
  %before = load i32 %native
  %next = add i32 %before, 1
  store i32 %next, %native
  %value = load i32 %ir
  %answer = add i32 %value, 1
  store i32 %answer, %ir
  ret %answer
}
IR
printf '_Thread_local int native_count = 5;\n' > "$directory/native.c"
cat > "$directory/client.c" <<'C'
#include <pthread.h>
extern _Thread_local int ir_count, native_count;
extern int bump(void);

static void *check(void *unused) {
    static int failure;
    (void)unused;
    if (ir_count != 41 || native_count != 5 || bump() != 42 ||
        ir_count != 42 || native_count != 6)
        return &failure;
    return 0;
}

int main(void) {
    pthread_t thread;
    void *result;
    return check(0) || pthread_create(&thread, 0, check, 0) ||
           pthread_join(thread, &result) || result || ir_count != 42 || native_count != 6;
}
C
$cc -fPIC -ftls-model=initial-exec -c "$directory/native.c" -o "$directory/native.o"

for opt in -O0 -O1; do
    "$backend" --link "$opt" $start examples/hello.ir "$libc" "$runtime" $end -o "$directory/dynamic"
    test "$("$directory/dynamic")" = 'hello, world'
    readelf -l "$directory/dynamic" | grep -q "$loader"
    "$backend" --link "$opt" $static_start examples/hello.ir "$runtime" /usr/lib/libc.a \
        "$runtime" $unwind $end -o "$directory/static"
    test "$("$directory/static")" = 'hello, world'

    "$backend" --link --shared "$opt" "$directory/probe.ir" "$directory/native.o" "$runtime" "$libc" \
        -o "$directory/libprobe.so.1.0"
    $cc -pthread "$directory/client.c" "./$directory/libprobe.so.1.0" -o "$directory/client"
    LD_LIBRARY_PATH="$PWD/$directory" "$directory/client"
    printf 'BSD static and dynamic links and threaded C/IR TLS at %s passed\n' "$opt"
done
