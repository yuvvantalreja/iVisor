#!/bin/sh
# Runs all the test guests and checks exit code + one line of output.
#
#   tests/run.sh               (uses ./rootfs for the busybox tests if it exists)
#   ROOTFS=/some/dir tests/run.sh
#
# Every test runs with a 60s watchdog: when I break something in the kernel
# the usual result is a hang, not a crash.

cd "$(dirname "$0")/.."
ROOTFS=${ROOTFS:-rootfs}
OUT=build/test.out
npass=0
nfail=0

# t <name> <expected exit code> <string that must be in the output, or ""> <cmd...>
t() {
    name=$1
    want=$2
    text=$3
    shift 3

    "$@" > "$OUT" 2>&1 < /dev/null &
    pid=$!
    ( sleep 60; kill -9 $pid 2>/dev/null ) &
    dog=$!
    wait $pid 2>/dev/null
    got=$?
    kill $dog 2>/dev/null
    wait $dog 2>/dev/null

    if [ "$got" = "$want" ] && { [ -z "$text" ] || grep -qF -- "$text" "$OUT"; }; then
        npass=$((npass + 1))
        echo "  ok    $name"
    else
        nfail=$((nfail + 1))
        echo "  FAIL  $name (exit code $got, expected $want)"
        sed 's/^/        | /' "$OUT"
    fi
}

echo "static test guests:"
t "hello"                       2 "hello from Linux/aarch64"  ./ivisor build/guests/hello a b
t "mem (paging, mprotect)"      0 "brk: ok"                   ./ivisor build/guests/mem
t "threads (clone, futex)"      0 "= 80000"                   ./ivisor build/guests/threads
t "fork (fork, exec, wait)"     0 "reaped 8 children"         ./ivisor build/guests/fork
t "epoll (+eventfd, pipe)"      0 "writer hung up"            ./ivisor build/guests/epoll
t "signal (async, restart)"     0 "terminated by signal 15"   ./ivisor build/guests/signal
t "vdso"                        0 "via the vDSO"              ./ivisor build/guests/vdso
t "hello with -m 16"            0 "hello"                     ./ivisor -m 16 build/guests/hello
t "nonexistent binary"          1 "cannot run"                ./ivisor build/guests/nonexistent

if [ -e "$ROOTFS/bin/busybox" ]; then
    echo "busybox from $ROOTFS (dynamically linked):"
    t "echo"                    0 "dynamic"     ./ivisor -r "$ROOTFS" /bin/busybox echo dynamic
    t "pipeline"                0 "HELLO"       ./ivisor -r "$ROOTFS" /bin/sh -c 'echo hello | busybox tr a-z A-Z'
    t "exit code"               7 ""            ./ivisor -r "$ROOTFS" /bin/sh -c 'exit 7'
    t "create/read/rm file"     0 "round trip"  ./ivisor -r "$ROOTFS" /bin/sh -c 'echo "round trip" > /tmp/ivisor-test && busybox cat /tmp/ivisor-test && busybox rm /tmp/ivisor-test'
    t "background jobs"         0 "3"           ./ivisor -r "$ROOTFS" /bin/sh -c 'for i in 1 2 3; do (busybox sleep 0.1; echo x) & done | busybox wc -l'
    t "kill + trap"             0 "caught"      ./ivisor -r "$ROOTFS" /bin/sh -c 'trap "echo caught; exit 0" USR1; (busybox sleep 0.2; kill -USR1 $$) & while :; do busybox sleep 0.05; done'
    t "#! script"               0 "shebang"     ./ivisor -r "$ROOTFS" /bin/sh -c 'printf "#!/bin/sh\necho shebang\n" > /tmp/ivisor-s && busybox chmod +x /tmp/ivisor-s && /tmp/ivisor-s; busybox rm /tmp/ivisor-s'
else
    echo "(no $ROOTFS/bin/busybox, skipping the busybox tests. run scripts/fetch-rootfs.sh)"
fi

echo "$npass passed, $nfail failed"
[ "$nfail" = 0 ]
