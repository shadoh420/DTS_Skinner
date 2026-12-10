#!/bin/sh
# Raise the PE SizeOfStackReserve of an APE binary from 64 KiB to 8 MiB.
# Cosmopolitan's ape.S hard-codes 64 KiB; Windows uses it as the default stack for threads the
# OpenGL driver creates, which overflow it on the first SwapBuffers (crash in KiUserExceptionDispatcher).
set -e
f=${1:?usage: pe-stack.sh BINARY}
lfanew=$(od -An -tu4 -j60 -N4 "$f" | tr -d ' ')
[ "$(od -An -c -j"$lfanew" -N2 "$f" | tr -d ' ')" = PE ] || { echo "$f: no PE header" >&2; exit 1; }
[ "$(od -An -tx2 -j$((lfanew + 24)) -N2 "$f" | tr -d ' ')" = 020b ] || { echo "$f: not PE32+" >&2; exit 1; }
# OptionalHeader (lfanew+24) + 72 = SizeOfStackReserve (u64): 0x800000
printf '\000\000\200\000\000\000\000\000' | dd of="$f" bs=1 seek=$((lfanew + 96)) conv=notrunc 2>/dev/null
echo "$f: stack reserve $(od -An -tu8 -j$((lfanew + 96)) -N8 "$f" | tr -d ' ') bytes"
