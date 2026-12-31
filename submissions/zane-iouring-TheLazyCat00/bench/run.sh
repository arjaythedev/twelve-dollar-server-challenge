#!/usr/bin/env bash
# Puts the challenge's load on the server, which runs on one core of its own.
#   bench/run.sh CHALLENGE_CHECKOUT USERS SECONDS [SPEED] [RAMP_SECONDS]
# SPEED divides every pause of a user, so that few connections make the request
# rate of many. Needs four cores and the seed that seed/make-seed.sh builds.
#   BINARY=FILE    runs another build than bin/feed
#   PROFILE=FILE   samples the server for five seconds with perf
#   MEMORY=1700M   limits the server's memory, the kernel's part included (cgroup v1, root)
set -euo pipefail
cd "$(dirname "$0")/.."
CHALLENGE=$1 USERS=$2 SECONDS_=$3 SPEED=${4:-1} RAMP=${5:-5}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
cc -O2 -o "$WORK/load" bench/load.c
cp "$CHALLENGE/seed/feed.db" "$WORK/feed.db"
export JWT_SECRET=twelve-dollar-challenge HOST=127.0.0.1 PORT=${PORT:-3000} SQLITE_PATH=$WORK/feed.db
GROUP=/sys/fs/cgroup/memory/feed-bench
if [ -n "${MEMORY:-}" ]; then mkdir -p $GROUP; echo "$MEMORY" > $GROUP/memory.limit_in_bytes; fi
(
	[ -z "${MEMORY:-}" ] || echo $BASHPID > $GROUP/tasks
	exec taskset -c 0 "${BINARY:-bin/feed}"
) > "$WORK/log" 2>&1 &
SERVER=$!
until curl -s "localhost:$PORT/health" > /dev/null; do sleep 0.1; done
ticks() { cut -d' ' -f14,15 /proc/$SERVER/stat; }
(
	sleep $((RAMP + 3))
	SPAN=$((SECONDS_ > 7 ? SECONDS_ - 2 : 5)) FROM=$(ticks)
	[ -z "${PROFILE:-}" ] || perf record -e cpu-clock -F 5000 -g -o "$PROFILE" -p $SERVER sleep 5 > /dev/null 2>&1 &
	sleep $SPAN
	echo "$FROM $(ticks) $SPAN" > "$WORK/ticks"
	wait
	echo "resident $(awk '/VmRSS/{print int($2/1024)}' /proc/$SERVER/status) MB, log $(($(stat -c %s "$WORK/feed.db-wal") >> 20)) MB${MEMORY:+, group $(($(cat $GROUP/memory.usage_in_bytes) >> 20)) MB}"
) &
WATCH=$!
# One client address has some 28,000 ports.
taskset -c 1-3 "$WORK/load" $PORT $USERS $SECONDS_ $SPEED "$CHALLENGE/seed/tokens.json" $((USERS / 4500 + 1)) $RAMP | tee "$WORK/out"
wait $WATCH
kill $SERVER
wait $SERVER 2> /dev/null || true
awk -v rate="$(tail -1 "$WORK/out" | cut -d' ' -f1)" '{
	printf "a request costs %.2f us in the server and %.2f us in the kernel; the core is %.0f%% busy\n",
		($3 - $1) * 10000 / $5 / rate, ($4 - $2) * 10000 / $5 / rate, ($3 - $1 + $4 - $2) / $5 }' "$WORK/ticks"
tail -n +2 "$WORK/log"
