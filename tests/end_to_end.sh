#!/bin/bash
# Drives the two real programs over TLS. Usage: end_to_end.sh BUILD_DIR
set -u -o pipefail
bin=$(realpath "$1")
work=$(mktemp -d)
server=
failures=0

finish() {
    [ -n "$server" ] && kill -KILL "$server" 2>/dev/null
    jobs -p | xargs -r kill -KILL 2>/dev/null
    rm -rf "$work"
}
trap finish EXIT
cd "$work" || exit 1

check() { # check DESCRIPTION COMMAND...
    local what=$1
    shift
    if "$@"; then
        echo "ok: $what"
    else
        echo "FAILED: $what"
        failures=$((failures + 1))
    fi
}
has() { grep -qF -- "$1" "$2"; }
lacks() { ! grep -qF -- "$1" "$2"; }
absent() { [ ! -e "$1" ]; }
eventually() { # Waits up to 10 s for a command to succeed.
    for _ in $(seq 200); do
        "$@" && return 0
        sleep 0.05
    done
    return 1
}

certificate() { # certificate NAME SUBJECT_ALT_NAME
    openssl req -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -keyout "$1.key" \
        -subj "/CN=$1" -out "$1.csr" 2>/dev/null
    openssl x509 -req -in "$1.csr" -CA ca.pem -CAkey ca.key -days 2 -out "$1.pem" \
        -extfile <(echo "subjectAltName=$2") 2>/dev/null
}
for ca in ca other; do
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -keyout $ca.key \
        -subj "/CN=test $ca" -days 2 -out $ca.pem 2>/dev/null
done
certificate good DNS:localhost,IP:127.0.0.1
certificate elsewhere DNS:elsewhere.test

start() { # start CERTIFICATE [OPTIONS...]
    local cert=$1 data=${data:-data}
    shift
    : >server.log
    "$bin/tcli-server" serve --data "$data" --cert "$cert.pem" --key "$cert.key" --listen 127.0.0.1 \
        --port 0 "$@" >server.log 2>&1 &
    server=$!
    eventually has "Listening on port" server.log || { cat server.log; exit 1; }
    port=$(sed -n 's/^Listening on port //p' server.log)
}
stop() { # Sanitizers report leaks and races through the exit status.
    kill -TERM "$server"
    wait "$server"
    check "the server exits cleanly" [ "$? $(tail -1 server.log)" = "0 Stopped" ]
    cat server.log >>every.log
    server=
}
client() { # client USER, with commands on standard input
    TCLI_TOKEN=$(cat "$1.token") timeout 30 "$bin/tcli" --ca ca.pem localhost "$port"
}
tcp_connections() { # Established client connections to the server.
    local hex
    hex=$(printf '%04X' "$port")
    awk -v p=":$hex" '$3 ~ p"$" && $4 == "01"' /proc/net/tcp | wc -l
}

# Users

for name in alice bob carol; do
    "$bin/tcli-server" user add $name --data data >$name.token 2>/dev/null
done
check "a token is 64 hexadecimal digits" grep -qE '^[0-9a-f]{64}$' alice.token
check "a user cannot be added twice" bash -c "! '$bin/tcli-server' user add alice --data data 2>/dev/null"
check "the data directory is private" [ "$(stat -c %a data)" = 700 ]
check "tokens are not stored" bash -c "! grep -rqF \$(cat alice.token) data"

# Transfers

start good
head -c 3000001 /dev/urandom >big.bin
: >empty.bin
printf 'x' >'one byte.txt'
mkdir out
client alice >log 2>&1 <<'EOF'
upload big.bin
upload empty.bin
upload "one byte.txt" 'a name with spaces'
download big.bin out/big.bin
download empty.bin out/empty.bin
download "a name with spaces" out/one
list
quit
EOF
check "a session succeeds" [ $? = 0 ]
check "a large file round-trips" cmp big.bin out/big.bin
check "an empty file round-trips" cmp empty.bin out/empty.bin
check "a one-byte file round-trips" cmp 'one byte.txt' out/one
check "the listing shows sizes" grep -qP '^3000001\t[0-9a-f]+\tbig\.bin$' log
revision=$(sed -n 's/^Uploaded big.bin, revision //p' log)
check "the listing shows the uploaded revision" grep -qP "\t$revision\tbig\.bin$" log

printf 'different' >other.txt
printf 'mine' >out/kept
client alice >log 2>&1 <<'EOF'
upload other.txt big.bin
download big.bin out/kept
download missing
upload other.txt "bad/name"
download big.bin out/again.bin
EOF
check "failed commands give a failing exit status" [ $? = 1 ]
check "an existing name is refused" has ALREADY_EXISTS log
check "a missing file is reported" has NOT_FOUND log
check "a bad name is refused" has INVALID_NAME log
check "an existing destination is refused" has destination_exists log
check "an existing destination is kept" [ "$(cat out/kept)" = mine ]
check "the session survives all of these" cmp big.bin out/again.bin

echo 'list' | client bob >log 2>&1
check "a user sees no file of another" lacks big.bin log
printf 'upload other.txt big.bin\ndownload big.bin out/bob\n' | client bob >log 2>&1
check "the same name in another namespace is separate" cmp other.txt out/bob

# Identity, before any token is sent

deny() { # deny EXPECTED_TEXT ARGUMENTS...
    local text=$1
    shift
    ! TCLI_TOKEN=$(cat alice.token) timeout 20 "$bin/tcli" "$@" <<<list >log 2>&1 && has "$text" log
}
check "an untrusted server is refused" deny "TLS:" --ca other.pem localhost "$port"
check "the system store does not trust a private CA" deny "TLS:" localhost "$port"
printf 'wrong\n' >mallory.token
echo list | client mallory >log 2>&1
check "a wrong token is refused" has FORBIDDEN log
stop
start elsewhere
check "a server with another name is refused" deny "TLS:" --ca ca.pem localhost "$port"
stop

# Plaintext and garbage

start good --login-timeout 1
exec 3<>"/dev/tcp/127.0.0.1/$port"
printf 'TCLI\x01\x01\x00\x00\x00\x00\x00\x0d{"token":"x"}' >&3 # A server owes any AUTH a reply.
timeout 5 cat <&3 >plain 2>/dev/null
exec 3>&-
check "a plaintext login gets no plaintext reply" lacks TCLI plain
exec 3<>"/dev/tcp/127.0.0.1/$port"
check "a silent connection is closed at the login timeout" timeout 5 cat <&3
exec 3>&-
stop

# Interrupted transfers, with a client stopped in the middle

start good --transfers 1
truncate -s 2G sparse.bin
staging() { find data/store/objects -name '*.staging' | grep -q .; }
no_staging() { ! staging; }
grown() { [ "$(find data/store/objects -name '*.staging' -size +1M | wc -l)" = 1 ]; }
mkfifo commands
client carol <commands >carol.log 2>&1 &
exec 4>commands
echo 'upload sparse.bin' >&4
eventually grown
check "a large upload is under way" grown
echo 'upload other.txt second' | client alice >log 2>&1
check "a full server answers busy" has SERVER_BUSY log
echo 'list' | client alice >log 2>&1
check "a full server still lists" has big.bin log
pkill -KILL -f "^$bin/tcli --ca ca.pem localhost $port\$"
exec 4>&-
check "a killed client's staging file is removed" eventually no_staging
echo 'list' | client carol >log 2>&1
check "a killed upload is not visible" lacks sparse.bin log
printf 'upload other.txt sparse.bin\n' | client carol >log 2>&1
check "its name and slot are free again" has "Uploaded sparse.bin" log

client alice <commands >alice.log 2>&1 &
exec 4>commands
echo 'upload sparse.bin' >&4
eventually grown
pkill -INT -f "^$bin/tcli --ca ca.pem localhost $port\$"
check "Ctrl-C cancels an upload" eventually has cancelled alice.log
exec 4>&-
check "a cancelled upload leaves no staging file" eventually no_staging

# Revocation while serving

rm commands
mkfifo commands
client bob <commands >bob.log 2>&1 &
exec 4>commands
echo 'list' >&4
eventually has big.bin bob.log
before=$(tcp_connections)
"$bin/tcli-server" user revoke bob --data data >/dev/null
gone() { [ "$(tcp_connections)" -lt "$before" ]; }
check "a revoked user's idle session is closed" eventually gone
echo 'list' >&4
exec 4>&-
wait %+ 2>/dev/null
echo 'list' | client bob >log 2>&1
check "a revoked user cannot log in" has FORBIDDEN log
check "a revoked name cannot be reused" bash -c "! '$bin/tcli-server' user add bob --data data 2>/dev/null"
echo 'list' | client alice >log 2>&1
check "other users are unaffected" has big.bin log

# Concurrent clients, then restarts

stop
start good
for i in $(seq 8); do
    head -c $((i * 200003)) /dev/urandom >"c$i"
    printf 'upload c%s\ndownload c%s out/c%s\n' "$i" "$i" "$i" | client alice >"c$i.log" 2>&1 &
    clients[i]=$!
done
for i in $(seq 8); do
    wait "${clients[i]}"
    check "concurrent client $i round-trips" cmp "c$i" "out/c$i"
done
timeout 10 "$bin/tcli-server" serve --data data --cert good.pem --key good.key --port 0 >log 2>&1
check "a second server on the same data is refused" [ $? = 1 ]
check "because the store is locked" has "lock the store" log
kill -KILL "$server"
wait "$server" 2>/dev/null
cat server.log >>every.log
start good
printf 'download big.bin out/after\nlist\n' | client alice >log 2>&1
check "files survive a killed server" cmp big.bin out/after
check "every upload is still listed" [ "$(grep -cP '\tc[1-8]$' log)" = 8 ]

object=$(find data/store/objects -type f -size 3000001c)
printf 'damage' | dd of="$object" bs=1 seek=1000 conv=notrunc 2>/dev/null
echo 'download big.bin out/damaged' | client alice >log 2>&1
check "damaged stored bytes are detected" has digest_mismatch log
check "and never saved" absent out/damaged
check "no temporary file is left behind" bash -c '! ls -A out | grep -q "^\.tcli-"'
check "the server has reported no failure so far" lacks "tcli-server:" server.log
rm "$object"
echo 'download big.bin out/gone' | client alice >log 2>&1
check "a lost object is reported with the time" \
    grep -qE '^[0-9-]{10}T[0-9:]{8}Z tcli-server: open object [0-9a-f]{32}: No such file' server.log
stop

# One address and one user cannot take everything

start good --connections-per-address 1 --transfers-per-user 1
exec 3<>"/dev/tcp/127.0.0.1/$port"
one_connection() { [ "$(tcp_connections)" = 1 ]; }
eventually one_connection
check "a second connection from one address is refused" deny "TLS:" --ca ca.pem localhost "$port"
exec 3>&-
no_connection() { [ "$(tcp_connections)" = 0 ]; }
eventually no_connection
echo list | client alice >log 2>&1
check "and accepted once the first is gone" has c1 log
stop
check "no server output holds a token" bash -c '! cat *.token | grep -qFf - every.log'

# Limits for one user. Alice has more than this already.

start good --space-per-user 5000 --min-transfer-rate 1000
printf 'upload other.txt more\nlist\n' | client alice >log 2>&1
check "a user at the limit is refused" has "Failed: NO_SPACE" log
check "and still sees the files" has big.bin log
stop
check "a minimum rate of zero is a usage error" bash -c \
    "'$bin/tcli-server' serve --data data --cert good.pem --key good.key --min-transfer-rate 0 2>/dev/null; [ \$? = 2 ]"

# Signals and broken outputs

start good --transfers 1
printf 'upload sparse.bin\n' | client carol >log 2>&1 &
eventually grown
# Paused, the server cannot finish stopping between the two. It may see either one first.
kill -STOP "$server"
kill -TERM "$server"
kill -INT "$server"
kill -CONT "$server"
wait "$server"
check "a second signal of another kind ends the server at once" grep -qE '^(130|143)$' <<<$?
server=
wait
start good
eventually no_staging
head -c 300000000 /dev/zero >zeros
echo 'upload zeros' | client alice >log 2>&1
(TCLI_TOKEN=$(cat alice.token) exec "$bin/tcli" --ca ca.pem localhost "$port" <<<'download zeros out/zeros' >log 2>&1) &
downloader=$!
eventually bash -c 'ls -A out | grep -q "^\.tcli-"'
kill -TERM $downloader
wait $downloader
check "SIGTERM ends the client" [ $? = 143 ]
check "and removes its temporary file" bash -c '! ls -A out | grep -q "^\.tcli-"'
echo list | TCLI_TOKEN=$(cat alice.token) "$bin/tcli" --ca ca.pem localhost "$port" >/dev/full 2>log
check "a full output is an error" [ $? = 1 ]
"$bin/tcli-server" user add dave --data data >/dev/full 2>log
check "a token that cannot be printed is an error" [ $? = 1 ]
check "which does not hold the token" bash -c '! grep -qE "[0-9a-f]{64}" log'
check "but says how to get another" has "user replace-token dave" log
"$bin/tcli-server" user replace-token dave --data data >&- 2>log
check "a token without an output is an error too" [ $? = 1 ]

# A replaced token. The old and the new session belong to the same user.

"$bin/tcli-server" user replace-token dave --data data >dave.token 2>/dev/null
(printf 'upload other.txt kept\n' | client dave) >log 2>&1
check "the replacement works" has "Uploaded kept" log
for session in old new; do
    rm -f commands.$session
    mkfifo commands.$session
done
client dave <commands.old >old.log 2>&1 &
exec 4>commands.old
echo 'list' >&4
eventually has kept old.log
cp dave.token before.token
"$bin/tcli-server" user replace-token dave --data data >dave.token 2>/dev/null
client dave <commands.new >new.log 2>&1 &
exec 5>commands.new
echo 'list' >&5
check "the new token sees the old files" eventually has kept new.log
only_one() { [ "$(tcp_connections)" = 1 ]; }
check "the session with the old token is closed" eventually only_one
printf 'upload other.txt again\n' >&5
check "the session with the new token goes on" eventually has "Uploaded again" new.log
check "without a new connection" lacks "connection is closed" new.log
exec 4>&- 5>&-
wait %+ %- 2>/dev/null
echo list | client before >log 2>&1
check "the old token is refused" has "login: FORBIDDEN" log
check "a revoked user gets no new token" bash -c "! '$bin/tcli-server' user replace-token bob --data data >/dev/null 2>&1"
no_connections() { [ "$(tcp_connections)" = 0 ]; }
eventually no_connections

# Revocation during a transfer. Pausing the client keeps the upload open meanwhile.

rm commands
mkfifo commands
client carol <commands >idle.log 2>&1 &
exec 4>commands
echo 'list' >&4
eventually has sparse.bin idle.log
(TCLI_TOKEN=$(cat carol.token) exec "$bin/tcli" --ca ca.pem localhost "$port" <<<$'upload zeros admitted\nlist\nlist' >log 2>&1) &
uploader=$!
eventually grown
kill -STOP $uploader
check "the upload is still open" staging
"$bin/tcli-server" user revoke carol --data data >/dev/null
check "revocation closes the idle session and stops the upload" eventually no_connections
check "a stopped upload leaves no staging file" eventually no_staging
check "the server reports it" has "revocation: stopped transfers: 1" server.log
check "without the user's name" lacks carol server.log
kill -CONT $uploader
wait $uploader
check "the client of a stopped upload is told" has "Failed: connection_lost" log
check "and cannot go on" has "login: FORBIDDEN" log
exec 4>&-

# Unknown outcome. A locked database holds publication back until the client gives up.

if command -v sqlite3 >/dev/null; then
    rm commands
    mkfifo commands lock
    (TCLI_TOKEN=$(cat alice.token) exec "$bin/tcli" --ca ca.pem --timeout 2 localhost "$port" <commands >log 2>&1) &
    asker=$!
    exec 4>commands
    echo 'list' >&4
    eventually has big.bin log
    sqlite3 data/store/store.db <lock >locked 2>&1 &
    exec 5>lock
    printf 'BEGIN IMMEDIATE;\nSELECT "locked";\n' >&5
    eventually has locked locked
    echo 'upload other.txt late' >&4
    check "a missing reply is an unknown outcome" eventually has "Unknown outcome (timeout): late" log
    printf 'ROLLBACK;\n' >&5
    exec 5>&-
    published() { echo list | client alice 2>/dev/null | grep -qP '\tlate$'; }
    check "the server still publishes it" eventually published
    printf 'list\nquit\n' >&4
    exec 4>&-
    wait $asker
    check "list confirms it by revision" has "Confirmed: late was published." log

    sqlite3 data/auth.db 'ALTER TABLE users RENAME TO hidden'
    client alice <<<list >log 2>&1
    check "an unusable user database admits nobody" has "login: connection_lost" log
    check "the server logs why" eventually has "read the user database: " server.log
    sqlite3 data/auth.db 'ALTER TABLE hidden RENAME TO users'
else
    echo "SKIPPED: unknown outcomes and database failures need the sqlite3 command"
fi
stop
"$bin/tcli-server" user list --data mistyped >log 2>&1
check "listing users of a missing directory fails" [ $? = 1 ]
"$bin/tcli-server" user add dave --data mistyped --unknown x >log 2>&1
check "an unknown option is a usage error" [ $? = 2 ]
check "neither creates the directory" absent mistyped
check "impossible ports are refused" bash -c "'$bin/tcli' localhost 65537 2>/dev/null; [ \$? = 2 ]"
check "a client cannot use port 0" bash -c "'$bin/tcli' localhost 0 2>/dev/null; [ \$? = 2 ]"
"$bin/tcli-server" serve --port 65537 >log 2>&1
check "a server refuses them too" [ $? = 2 ]
check "and says why" has "--port needs a number from 0 to 65535" log
(umask 0777 && "$bin/tcli-server" user add erin --data strict >/dev/null 2>&1)
check "a strict umask leaves a usable directory" "$bin/tcli-server" user list --data strict

# A lost user database. A new one would forget who was revoked, and a new user would inherit
# the files of an old one with the same name.

add() { "$bin/tcli-server" user add "$1" --data "$2" >"$1.token" 2>log; }
serve_fails() { # serve_fails DATA_DIR
    timeout 10 "$bin/tcli-server" serve --data "$1" --cert good.pem --key good.key \
        --listen 127.0.0.1 --port 0 >log 2>&1
    [ $? = 1 ]
}
unchanged() { [ "$(find "$1" -printf '%p %s %T@\n' | sort)" = "$2" ]; }
refuses_new_users() { # refuses_new_users DESCRIPTION DATA_DIR
    local before
    before=$(find "$2" -printf '%p %s %T@\n' | sort)
    check "$1: the server does not start" serve_fails "$2"
    check "$1: the server says why" has "was in use before" log
    check "$1: no user can be added" bash -c "! '$bin/tcli-server' user add bob --data '$2' >/dev/null 2>&1"
    check "$1: nothing changes" unchanged "$2" "$before"
}
cp -a data lost
rm lost/auth.db
refuses_new_users "a missing user database" lost
: >lost/auth.db
refuses_new_users "an empty user database" lost
check "an empty user database: no users are listed" \
    bash -c "! '$bin/tcli-server' user list --data lost >/dev/null 2>&1"
echo >lost/auth.db # SQLite takes this for an empty database too.
refuses_new_users "a blank user database" lost
cp -a data/auth.db lost/
check "a restored user database works again" \
    bash -c "'$bin/tcli-server' user list --data lost | grep -qP '^bob\trevoked$'"
rm lost/auth.db lost/store/store.db
refuses_new_users "both databases missing" lost

mkdir log_only
echo 'not merged into auth.db yet' >log_only/auth.db-wal
refuses_new_users "a user database lost before the first upload" log_only

mkdir -p first/store
: >first/auth.db
check "an interrupted first start can be repeated" add frank first
mkdir -p mounted/store/lost+found
check "an empty store directory is no lost installation" add frank mounted
data=fresh start good
check "a server can start before the first user" add frank fresh
stop

echo "$failures failed"
[ "$failures" = 0 ]
