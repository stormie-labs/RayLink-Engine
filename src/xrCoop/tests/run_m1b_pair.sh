#!/bin/sh
# M1-B (NET-02) driver: run TWO SEPARATE OS PROCESSES of the ported xrCoop core against each
# other over ENet loopback and check the outcome.
#
#   host   process: listens on a fixed 127.0.0.1 port
#   client process: handshake (protocol 37) -> application messages both ways
#                   (Chat, PlayerState, TimeRequest / OnlineSetComplete) -> graceful Bye
#                   -> reconnect with the same player key -> handshake and exchange again
#
# Readiness: the driver waits for the host with a REAL connect check (the `probe` role runs a
# full ENet connect + protocol-37 Welcome and leaves), not with a blind sleep.
#
# Usage: run_m1b_pair.sh [port]
#   port defaults to $M1B_PORT or 44197.
#   The binary is taken from $M1B_BIN or found in the standalone build trees (build-coop,
#   build/coop-core) relative to the repository root.
#
# Output: "ok"/"FAIL" per check, a final PASS or FAIL line; exit 0 only on PASS.
set -u

PORT="${1:-${M1B_PORT:-44197}}"
HERE=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(cd "$HERE/../../.." && pwd)

BIN="${M1B_BIN:-}"
if [ -z "$BIN" ]; then
	for candidate in \
		"$REPO_ROOT/build-coop/coop_node_pair" \
		"$REPO_ROOT/build/coop-core/coop_node_pair"; do
		if [ -x "$candidate" ]; then
			BIN="$candidate"
			break
		fi
	done
fi
if [ ! -x "$BIN" ]; then
	echo "FAIL coop_node_pair not found; build it first:"
	echo "  cmake -S $REPO_ROOT/src/xrCoop -B $REPO_ROOT/build-coop -DCMAKE_BUILD_TYPE=Release"
	echo "  cmake --build $REPO_ROOT/build-coop --target coop_node_pair"
	exit 1
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/m1b-pair.XXXXXXXX") || exit 1
HOST_LOG="$WORK/host.log"
CLIENT_LOG="$WORK/client.log"

cleanup() {
	[ -n "${HOST_PID:-}" ] && kill "$HOST_PID" 2>/dev/null
	rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

echo "== M1-B two-process scenario, port $PORT, binary $BIN"

"$BIN" host "$PORT" >"$HOST_LOG" 2>&1 &
HOST_PID=$!

# readiness: a real connect check against the listening host
READY=0
i=0
while [ "$i" -lt 100 ]; do
	if ! kill -0 "$HOST_PID" 2>/dev/null; then
		break
	fi
	if "$BIN" probe "$PORT" >/dev/null 2>&1; then
		READY=1
		break
	fi
	i=$((i + 1))
	sleep 0.1
done
if [ "$READY" -ne 1 ]; then
	echo "FAIL host never became ready on 127.0.0.1:$PORT"
	echo "--- host.log ---"
	cat "$HOST_LOG"
	exit 1
fi
echo "ok   host is listening (probe connect + Welcome succeeded)"

"$BIN" client "$PORT" >"$CLIENT_LOG" 2>&1
CLIENT_RC=$?

wait "$HOST_PID"
HOST_RC=$?

FAIL=0
check() { # <pattern> <file> <name>
	if grep -q "$1" "$2"; then
		echo "ok   $3"
	else
		echo "FAIL $3"
		FAIL=1
	fi
}

if [ "$CLIENT_RC" -eq 0 ]; then
	echo "ok   client process exit code 0"
else
	echo "FAIL client process exit code $CLIENT_RC"
	FAIL=1
fi
if [ "$HOST_RC" -eq 0 ]; then
	echo "ok   host process exit code 0"
else
	echo "FAIL host process exit code $HOST_RC"
	FAIL=1
fi

check "handshake done: protocol 37" "$CLIENT_LOG" "client: protocol-37 handshake"
check "recv Chat ack" "$CLIENT_LOG" "client: received host's Chat reply"
check "recv PlayerState reply" "$CLIENT_LOG" "client: received host's PlayerState reply"
check "recv OnlineSetComplete" "$CLIENT_LOG" "client: received host's OnlineSetComplete"
check "sent TimeRequest" "$CLIENT_LOG" "client: sent TimeRequest to the host"
check "graceful disconnect" "$CLIENT_LOG" "client: graceful Bye"
check "reconnect visit done" "$CLIENT_LOG" "client: reconnected with the same key"
check "the client joined twice" "$HOST_LOG" "host: two joins"
check "received Chat from both visits" "$HOST_LOG" "host: received Chat both ways"
check "received PlayerState seq 1 and 2" "$HOST_LOG" "host: received PlayerState both visits"
check "received TimeRequest from both visits" "$HOST_LOG" "host: received TimeRequest both visits"
check "same player key" "$HOST_LOG" "host: reconnect recognised by player key"
check "M1B-RESULT: PASS" "$CLIENT_LOG" "client summary"
check "M1B-RESULT: PASS" "$HOST_LOG" "host summary"

if [ "$FAIL" -ne 0 ]; then
	echo "--- client.log (tail) ---"
	tail -n 25 "$CLIENT_LOG"
	echo "--- host.log (tail) ---"
	tail -n 25 "$HOST_LOG"
	echo "M1-B: FAIL"
	exit 1
fi

echo "M1-B: PASS (two processes, protocol 37, 3+ message types each way, Bye + reconnect)"
exit 0
