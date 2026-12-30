#!/usr/bin/env bash
# test-docker-image.sh <image> -- check what the ngPost container image promises,
# on the image itself.
#
# docker.yml runs it on every change and every week; release.yml runs it on the
# image it is about to publish, so the tag users pull has passed exactly this:
#
#   1. It starts with no display and no locale warning, TLS included, and its
#      entry point, volumes, environment and source label are the documented ones.
#   2. The two tools it ships are there, and nothing graphical is linked.
#   3. ngPost.docker.conf, as shipped, is read without a single diagnostic.
#   4. A real post, as the wiki documents it: a folder packed by 7-Zip with a
#      password, par2cmdline recovery files, articles to an NNTP server that
#      checks the credentials, and an nzb that lists every one of them -- run as
#      an unprivileged user on a read-only root filesystem.
#   5. A container killed while it posts loses nothing: with a fixed host name
#      and the host's PIDs, as the wiki documents, another one takes its queue
#      over and sends only what is missing. Where the end of the first one
#      cannot be told, the queue is said, kept, and nothing of it is sent.
#
# Run it locally with DOCKER=podman; the NNTP server is the mock of the test
# suite, so python3 is needed on the host.
set -euo pipefail

image=${1:?usage: test-docker-image.sh <image>}
docker=${DOCKER:-docker}
repo=$(cd "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
mock_pid=
slow_pid=
killed="ngpost-restart-$$"
cleanup() {
    "$docker" rm -f "$killed" >/dev/null 2>&1 || true
    for pid in $mock_pid $slow_pid; do
        kill "$pid" 2>/dev/null || true
    done
    rm -rf "$work"
}
trap cleanup EXIT

fail() {
    echo "::error::$*"
    exit 1
}
step() { printf '\n== %s\n' "$*"; }

# The same uid inside and out: the files the container writes are the user's.
# Rootless podman needs its user namespace told so, SELinux relabelling off, and
# none of the tmpfs it adds to a read-only container on its own, which docker
# does not: the run must see the filesystem a docker user gets.
user=(--user "$(id -u):$(id -g)")
if [ "$(basename "$docker")" = podman ]; then
    user+=(--userns=keep-id --security-opt label=disable --read-only-tmpfs=false)
fi
# A diagnostic of ngPost, as opposed to the output a command asked for.
stamped='^\[[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3}\]'

step "starts with no display, no locale warning, and TLS"
out=$("$docker" run --rm "$image" --version 2>&1)
echo "$out"
grep -q "SSL support: yes" <<<"$out" || fail "the image has no TLS support"
if grep -qi "locale" <<<"$out"; then
    fail "Qt complains about the locale"
fi
"$docker" run --rm "$image" >/dev/null || fail "the default command, --help, fails"

step "keeps its documented interface"
inspect() { "$docker" image inspect --format "$1" "$image"; }
[ "$(inspect '{{json .Config.Entrypoint}}')" = '["ngPost"]' ] || fail "the entry point is not ngPost"
env=$(inspect '{{range .Config.Env}}{{println .}}{{end}}')
grep -qx 'XDG_CONFIG_HOME=/config' <<<"$env" || fail "XDG_CONFIG_HOME is not /config"
grep -qx 'LANG=C.UTF-8' <<<"$env" || fail "LANG is not C.UTF-8"
# shellcheck disable=SC2016 # template variables, for docker inspect to expand
volumes=$(inspect '{{range $path, $v := .Config.Volumes}}{{println $path}}{{end}}')
for volume in /config /data; do
    grep -qx "$volume" <<<"$volumes" || fail "$volume is not a volume"
done
source=$(inspect '{{index .Config.Labels "org.opencontainers.image.source"}}')
[ "$source" = "https://github.com/Hydro74000/ngPost" ] \
    || fail "org.opencontainers.image.source is '$source': ghcr.io links the package to its repository with it"

step "ships its tools, and nothing graphical"
"$docker" run --rm --entrypoint sh "$image" -c '
    set -e
    command -v par2 >/dev/null || { echo "par2cmdline missing"; exit 1; }
    command -v 7z >/dev/null || { echo "7-Zip missing"; exit 1; }
    if ldd /usr/local/bin/ngPost | grep -E "libQt6Widgets|libQt6Gui|libX11|libGL"; then
        echo "the graphical stack is linked"
        exit 1
    fi
' || fail "the image does not hold what it promises"

mkdir -p "$work/config/ngPost" "$work/data/input/show" "$work/data/nzb" "$work/data/tmp"
chmod 700 "$work/config/ngPost"
run() {
    "$docker" run --rm "${user[@]}" --read-only --tmpfs /tmp \
        -v "$work/config:/config" -v "$work/data:/data" "$@"
}

step "reads the shipped configuration without a diagnostic"
cp "$repo/ngPost.docker.conf" "$work/config/ngPost/ngPost.conf"
chmod 600 "$work/config/ngPost/ngPost.conf"
out=$(run "$image" --history 2>&1)
echo "$out"
grep -q "Using default config file: /config/ngPost/ngPost.conf" <<<"$out" \
    || fail "the configuration was not read"
if grep -E "$stamped" <<<"$out"; then
    fail "ngPost.docker.conf is not read cleanly"
fi

step "posts a folder: 7-Zip, par2cmdline, NNTP, nzb"
python3 "$repo/tests/fixtures/mock_nntp/server.py" --port 0 --port-file "$work/port" \
    --dump-dir "$work/dump" --log-file "$work/mock.log" --require-auth myUser:myPass &
mock_pid=$!
for _ in $(seq 150); do
    [ -s "$work/port" ] && break
    sleep 0.1
done
[ -s "$work/port" ] || fail "the mock NNTP server did not start"
port=$(cat "$work/port")
# The shipped configuration, pointed at the mock server; the credentials are
# the placeholders it ships with, which the server checks.
sed -e 's/^host *=.*/host = 127.0.0.1/' -e "s/^port *=.*/port = $port/" \
    -e 's/^ssl *=.*/ssl = false/' -e 's/^connection *=.*/connection = 2/' \
    "$repo/ngPost.docker.conf" >"$work/config/ngPost/ngPost.conf"
head -c 3000000 /dev/urandom >"$work/data/input/show/episode.mkv"
head -c 700000 /dev/urandom >"$work/data/input/show/episode.nfo"
# The host network: the mock server listens on the runner's loopback.
out=$(run --network host "$image" -i /data/input/show -o /data/nzb/show.nzb \
    --compress --gen_par2 --gen_name --gen_pass 2>&1) || {
    echo "$out"
    cat "$work/mock.log" || true
    fail "the post failed"
}
echo "$out"

nzb="$work/data/nzb/show.nzb"
[ -f "$nzb" ] || fail "no nzb was written"
files=$(grep -c '<file ' "$nzb" || true)
segments=$(grep -c '<segment ' "$nzb" || true)
articles=$(find "$work/dump" -name '*.eml' | wc -l)
echo "nzb: $files files, $segments segments; server: $articles articles"
if [ "$segments" -eq 0 ] || [ "$segments" -ne "$articles" ]; then
    fail "the nzb lists $segments segments, the server received $articles articles"
fi
grep -q '\.7z' "$nzb" || fail "no 7-Zip volume in the nzb"
grep -q '\.par2' "$nzb" || fail "no par2 file in the nzb"
grep -q '<meta type="password">' "$nzb" || fail "the archive password is not in the nzb"
plain=$(find "$work/dump" -name '*.eml' -exec grep -L '=ybegin' {} + || true)
[ -z "$plain" ] || fail "articles not yEnc encoded: $plain"
leftovers=$(find "$work/data/tmp" -type f | wc -l)
[ "$leftovers" -eq 0 ] || fail "$leftovers temporary files left in /data/tmp"
if [ "$(find "$work/data" "$work/config" ! -user "$(id -u)" | wc -l)" -ne 0 ]; then
    fail "the container wrote files the user does not own"
fi

step "a killed container: its queue goes on in the next one"
python3 "$repo/tests/fixtures/mock_nntp/server.py" --port 0 --port-file "$work/slow-port" \
    --dump-dir "$work/slow-dump" --log-file "$work/slow.log" --require-auth myUser:myPass \
    --slow-mode-ms 100 &
slow_pid=$!
for _ in $(seq 150); do
    [ -s "$work/slow-port" ] && break
    sleep 0.1
done
[ -s "$work/slow-port" ] || fail "the slow mock NNTP server did not start"
# Its own history: only the two posts of this step.
sed -i -e "s/^port *=.*/port = $(cat "$work/slow-port")/" -e 's/^connection *=.*/connection = 1/' \
    -e 's|^POST_DB *=.*|POST_DB = /data/restart.sqlite\nARTICLE_SIZE = 65536|' \
    "$work/config/ngPost/ngPost.conf"
mkdir -p "$work/data/auto"
head -c 2000000 /dev/urandom >"$work/data/auto/first.mkv"
head -c 2000000 /dev/urandom >"$work/data/auto/second.mkv"

# One value, or a column, of the history, read without changing it.
history() {
    python3 -I - "$work/data/restart.sqlite" "$1" <<'PY'
import sqlite3
import sys

try:
    with sqlite3.connect(f"file:{sys.argv[1]}?mode=ro", uri=True, timeout=5) as db:
        for row in db.execute(sys.argv[2]):
            print(row[0])
except sqlite3.OperationalError:
    pass  # not created yet, or busy: asked again
PY
}
confirmed="SELECT msg_id FROM post_articles WHERE status='posted'"
# Whether a process still runs is told by its PID and its machine's name: kept
# the same from one container to the next, both can be.
same=(--network host --hostname ngpost-ci --pid host)
"$docker" run -d --name "$killed" "${user[@]}" --read-only --tmpfs /tmp \
    -v "$work/config:/config" -v "$work/data:/data" "${same[@]}" \
    "$image" --auto /data/auto --compress >/dev/null
for _ in $(seq 300); do
    queued=$(history "SELECT COUNT(*) FROM post_queue")
    sent=$(history "$confirmed" | wc -l)
    [ "${queued:-0}" -eq 2 ] && [ "$sent" -gt 0 ] && break
    sleep 0.1
done
"$docker" kill -s KILL "$killed" >/dev/null || fail "the container ended before it was killed"
"$docker" wait "$killed" >/dev/null
"$docker" logs "$killed" 2>&1 | tail -20
# The server may still be writing what it had read: until its last connection closes.
for _ in $(seq 100); do
    opened=$(grep -c '] connect (' "$work/slow.log" || true)
    closed=$(grep -c '] disconnect (' "$work/slow.log" || true)
    [ "$opened" -eq "$closed" ] && break
    sleep 0.1
done
[ "$opened" -eq "$closed" ] || fail "the killed container still has a connection to the server"
# What the server was still confirming is counted once the container is gone.
history "$confirmed" >"$work/confirmed"
sent=$(wc -l <"$work/confirmed")
[ "$(history "SELECT COUNT(*) FROM post_queue")" -eq 2 ] || fail "two posts should be queued"
[ "$sent" -gt 0 ] || fail "no article was confirmed before the kill"
cp "$work/slow.log" "$work/slow-killed.log"

owners() {
    run "${same[@]}" "$image" --queue_list --json \
        | python3 -I -c 'import json, sys
print(" ".join(sorted(q["owner"] for q in json.load(sys.stdin)["queues"] for _ in q["entries"])))'
}
state=$(owners)
[ "$state" = "ended ended" ] || fail "the killed container's posts read '$state', not ended"

# Another machine's name: nothing tells whether that container still runs.
code=0
out=$(run --network host --hostname elsewhere --pid host "$image" --queue_restore 2>&1) || code=$?
echo "$out"
[ "$code" -ne 0 ] || fail "a queue left as it is should not read as a success"
grep -q "is left as it is" <<<"$out" || fail "the queue left as it is was not said"
[ "$(history "SELECT COUNT(*) FROM post_queue")" -eq 2 ] || fail "a queue nobody could tell was taken"
cmp -s "$work/slow.log" "$work/slow-killed.log" \
    || fail "the server was reached for a queue nobody could tell"

out=$(run "${same[@]}" "$image" --queue_restore 2>&1) || {
    echo "$out"
    fail "the restoration failed"
}
echo "$out"
[ "$(history "SELECT COUNT(*) FROM post_queue")" -eq 0 ] || fail "posts are still queued"
for name in first second; do
    nzb=$(find "$work/data/nzb" -name "$name*.nzb")
    [ -f "$nzb" ] || fail "no nzb for $name"
    python3 -I - "$nzb" "$work/slow-dump" <<'PY' || fail "the nzb of $name is not whole"
import pathlib
import re
import sys
import xml.etree.ElementTree as ET

safe = {p.stem for p in pathlib.Path(sys.argv[2]).glob("*.eml")}
files = [e for e in ET.parse(sys.argv[1]).iter() if e.tag.endswith("}file")]
for file in files:
    ids = [e.text for e in file.iter() if e.tag.endswith("}segment")]
    total = int(re.search(r"\(1/(\d+)\) \d+$", file.get("subject")).group(1))
    gone = [i for i in ids if "".join(c if c.isalnum() or c in "-_." else "_" for c in i) not in safe]
    if len(ids) != total or gone:
        sys.exit(f"{file.get('subject')}: {len(ids)}/{total} segments, not received: {gone}")
sys.exit(0 if files else "no file")
PY
done
while read -r id; do
    file="$work/slow-dump/$(tr -c 'A-Za-z0-9._\n-' _ <<<"$id").eml"
    [ -f "$file" ] || fail "$id is confirmed, and was never received"
    # Sent again under another Message-ID, it would no longer be in the nzb.
    grep -qF -- ">${id//[<>]/}</segment>" "$work"/data/nzb/{first,second}*.nzb \
        || fail "$id was confirmed before the kill, and is not in its nzb"
    if grep -q '^=== RESEND ===$' "$file"; then
        fail "$id was confirmed before the kill, and sent again"
    fi
done <"$work/confirmed"

step "all good"
