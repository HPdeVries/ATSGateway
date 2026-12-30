#!/bin/sh
# Prints the sanitizer flags for the fuzz build on stdout; warnings go to
# stderr so make passes them straight to the terminal.
#
# ASAN is the sanitizer you actually want over a frame parser: it is the one
# that catches a read or write a byte past the reassembly buffer. But the
# runtime shipping with Apple clang 17 on macOS 26 deadlocks inside its own
# shadow-memory init -- before main(), spinning at 100% CPU, with no output and
# no exit. Even an empty main() hangs. A fuzz run that never terminates is
# indistinguishable from a slow one, so it hides both itself and whatever it
# was supposed to find; that is worse than running with less coverage. Probe
# whether ASAN can start, and drop to UBSAN alone when it cannot.
#
# Always prints a usable set and exits 0: a probe that fails the build would
# trade one silent failure for another.

cc=${1:-cc}
base='-fno-omit-frame-pointer -fsanitize=undefined'

dir=$(mktemp -d 2>/dev/null) || { echo "$base"; exit 0; }
trap 'rm -rf "$dir"' EXIT

printf 'int main(void){return 0;}\n' > "$dir/probe.c" 2>/dev/null || {
    echo "$base"; exit 0; }

if ! "$cc" -fsanitize=address -o "$dir/probe" "$dir/probe.c" \
        >/dev/null 2>&1; then
    echo "$base"
    echo "fuzz: $cc cannot build with -fsanitize=address; UBSAN only." >&2
    exit 0
fi

# The hang is before main(), so a plain run would never come back. Bound it.
if perl -e '
        my $pid = fork();
        if (!defined $pid) { exit 1; }
        if ($pid == 0) { exec @ARGV; exit 127; }
        $SIG{ALRM} = sub { kill 9, $pid; exit 1 };
        alarm 15;
        waitpid($pid, 0);
        exit(($? >> 8) == 0 ? 0 : 1);
    ' "$dir/probe" >/dev/null 2>&1; then
    echo "$base -fsanitize=address"
else
    echo "$base"
    echo "fuzz: the ASAN runtime for $cc does not start on this host" >&2
    echo "fuzz: (known: Apple clang on macOS 26 deadlocks in ASAN init)" >&2
    echo "fuzz: running with UBSAN only -- no heap-overflow coverage." >&2
    echo "fuzz: for full coverage: brew install llvm, then" >&2
    echo "fuzz:   make fuzz CC=\$(brew --prefix llvm)/bin/clang" >&2
fi
