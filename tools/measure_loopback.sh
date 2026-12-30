#!/bin/bash
# Measures the release build over loopback TLS. Usage: measure_loopback.sh BUILD_DIR DATA_DIR
# DATA_DIR must not exist. Put it on the disk to measure. Client files stay in memory.
set -eu
bin=$(realpath "$1")
data=$2
[ ! -e "$data" ] || { echo "$data exists" >&2; exit 1; }
mkdir -p "$data"
data=$(realpath "$data")
work=$(mktemp -d /dev/shm/tcli-bench.XXXXXX)
server=
trap '[ -z "$server" ] || kill "$server" 2>/dev/null; rm -rf "$work" "$data"' EXIT

openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -keyout "$work/key" \
    -subj /CN=localhost -addext subjectAltName=DNS:localhost -days 2 -out "$work/cert" 2>/dev/null
TCLI_TOKEN=$("$bin/tcli-server" user add bench --data "$data" 2>/dev/null)
TCLI_LIST_TOKEN=$("$bin/tcli-server" user add lister --data "$data" 2>/dev/null)
export TCLI_TOKEN TCLI_LIST_TOKEN

echo "| Clients | MiB each | Upload MiB/s | Download MiB/s | LIST p50 ms | p99 ms | max ms | Server idle MiB | Server peak MiB |"
echo "| --- | --- | --- | --- | --- | --- | --- | --- | --- |"
memory() { awk -v key="$1:" '$1 == key { printf "%.1f", $2 / 1024 }' "/proc/$server/status"; }
while read -r clients size; do
    # A new server each time, so that its peak memory belongs to one row.
    : >"$work/log" # Otherwise the loop below can find the port of the previous server.
    "$bin/tcli-server" serve --data "$data" --cert "$work/cert" --key "$work/key" \
        --listen 127.0.0.1 --port 0 --transfers-per-user 16 >"$work/log" 2>&1 &
    server=$!
    until grep -q '^Listening' "$work/log"; do sleep 0.05; done
    port=$(sed -n 's/^Listening on port //p' "$work/log")
    idle=$(memory VmRSS)
    row=$("$bin/tcli-bench" "$work/cert" localhost "$port" "$clients" "$size" "$work")
    echo "$row $idle | $(memory VmHWM) |"
    kill "$server"
    wait "$server"
    server=
done <<'EOF'
1 1024
4 256
16 64
16 1
EOF
