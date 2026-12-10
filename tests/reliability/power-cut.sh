#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Sweep++ contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# A power cut, as near as software gets to one: the node process is killed
# with SIGKILL in the middle of a sweep, several times over, and each time
#
#   - what it had recorded up to then must still open and give its lines back,
#   - started again the way the service starts it, it must come back sweeping
#     the same range without being told to,
#   - and a viewer must get passes from it.
#
# Runs against the synthetic radio, so it needs no hardware. On a node, the
# same thing with a real radio and a real plug is in docs/testing.md.
#
#   power-cut.sh <sweeppp-cli> <sweeps> [rounds]

set -u

cli=${1:?usage: power-cut.sh <sweeppp-cli> <sweeps> [rounds]}
sweeps=${2:?usage: power-cut.sh <sweeppp-cli> <sweeps> [rounds]}
rounds=${3:-${SWEEPPP_POWER_CUT_ROUNDS:-4}}

work=$(mktemp -d "${TMPDIR:-/tmp}/sweeppp-power-cut.XXXXXX")
port=$((20000 + ($$ % 9000)))
token=power-cut
node=
failures=0

cleanup() {
    [[ -n "$node" ]] && kill -KILL "$node" 2>/dev/null
    wait 2>/dev/null
    if [[ $failures -eq 0 ]]; then
        rm -rf "$work"
    else
        echo "kept for a look: $work" >&2
    fi
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    failures=$((failures + 1))
}

# The settings directory is redirected so the test never touches the user's.
export XDG_CONFIG_HOME="$work/config" XDG_STATE_HOME="$work/state" XDG_CACHE_HOME="$work/cache"

serve() {
    "$cli" serve --device synthetic --listen 127.0.0.1 --port "$port" --token "$token" --autostart \
        --record-dir "$work/recordings" --record-bins 2048 \
        --state-file "$work/run.toml" "$@" >>"$work/node.log" 2>&1 &
    node=$!
}

# Passes seen by a viewer in a few seconds; the node must be up within them.
passes() {
    local out
    out=$("$cli" watch "$token@127.0.0.1:$port" --duration 4 2>>"$work/watch.log")
    grep -c . <<<"$out"
}

wait_for_node() {
    local tries=0
    while ((tries < 50)); do
        if "$cli" watch "$token@127.0.0.1:$port" --duration 1 >/dev/null 2>>"$work/watch.log"; then
            return 0
        fi
        kill -0 "$node" 2>/dev/null || return 1
        sleep 0.2
        tries=$((tries + 1))
    done
    return 1
}

# Opens, and holds spectrum lines: "lines  <n>" with n above zero.
readable() {
    local lines
    lines=$("$sweeps" info "$1" 2>>"$work/verify.log" | awk '$1 == "lines" { print $2; exit }')
    [[ -n "$lines" && "$lines" -gt 0 ]]
}

# First start: told its range on the command line, as a fresh install is.
serve --start 88M --stop 108M --rbw 50k
wait_for_node || fail "the node did not come up the first time (see $work/node.log)"

for round in $(seq 1 "$rounds"); do
    # Mid-sweep, mid-write, at a different moment each round.
    sleep "$(awk -v r="$round" 'BEGIN { printf "%.2f", 1.0 + (r * 0.37) % 1.3 }')"
    kill -KILL "$node" 2>/dev/null || fail "round $round: the node had already died"
    wait "$node" 2>/dev/null
    node=

    # Everything on disk, including the file it was in the middle of. A file
    # cut off mid-record has no index and a torn last record, so the strict
    # `verify` refuses it by design; what matters is that the reader recovers
    # what was written before the cut, which `info` reports.
    count=0
    for file in "$work"/recordings/*.sweeps; do
        [[ -e "$file" ]] || continue
        count=$((count + 1))
        readable "$file" || fail "round $round: $(basename "$file") does not read back after the kill"
    done
    ((count >= round)) || fail "round $round: $count recordings on disk, expected at least $round"

    # The state file is whole or absent, never half-written.
    if [[ -e "$work/run.toml" ]] && ! grep -q "88" "$work/run.toml"; then
        fail "round $round: the state file lost the run"
    fi

    # Back the way the service starts it: no range given, only the state file.
    serve
    if ! wait_for_node; then
        fail "round $round: the node did not come back (see $work/node.log)"
        break
    fi
    seen=$(passes)
    ((seen > 0)) || fail "round $round: restarted, and a viewer got no passes"
    if ! grep -q "resuming the run kept in" "$work/node.log"; then
        fail "round $round: the node did not resume its kept run"
    fi
done

# And a clean stop at the end still closes its recording properly.
if [[ -n "$node" ]]; then
    kill -INT "$node" 2>/dev/null
    wait "$node" 2>/dev/null
    node=
    # The newest file is the one the clean stop closed: that one must pass
    # the strict check, index and every checksum.
    newest=$(ls -1 "$work"/recordings/*.sweeps 2>/dev/null | tail -1)
    if [[ -z "$newest" ]]; then
        fail "no recording after a clean stop"
    elif ! "$sweeps" verify "$newest" --quiet >>"$work/verify.log" 2>&1; then
        fail "$(basename "$newest") was closed cleanly and does not verify"
    fi
fi

if [[ $failures -eq 0 ]]; then
    echo "power cut x$rounds: every recording read back, every restart resumed the sweep"
    exit 0
fi
echo "$failures failure(s)" >&2
exit 1
