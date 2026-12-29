#!/bin/sh
# The base system provides a C compiler and a POSIX shell on all three guests.
set -eu
uname -sm
case "$(uname -s)" in
    FreeBSD) target=x86_64-freebsd; suite=freebsd_runtime ;;
    NetBSD)  target=x86_64-netbsd;  suite=bsd_runtime ;;
    OpenBSD) target=x86_64-openbsd; suite=bsd_runtime ;;
    *) echo "Expected FreeBSD, NetBSD or OpenBSD" >&2; exit 1 ;;
esac
mkdir -p build
cc -std=c11 -O2 -Wall -Wextra -Wpedantic -Wshadow -Isrc src/*.c src/*/*.c src/*/*/*.c -o build/lcb
sh tests/cross.sh "$target"
sh "tests/elf_link/$suite.sh"
