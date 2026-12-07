#!/usr/bin/env bash
# Upload a random 5 MB file to a local server, download it back, and compare bytes.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'kill "${server_pid:-}" 2>/dev/null || true; rm -rf "$tmp"' EXIT

mkdir -p "$tmp/server" "$tmp/up" "$tmp/down"
head -c 5000000 /dev/urandom > "$tmp/up/blob.bin"
(cd "$tmp/server" && exec "$root/server") > "$tmp/server.log" 2>&1 &
server_pid=$!
sleep 1

(cd "$tmp/up" && "$root/client" 127.0.0.1 upload blob.bin) > /dev/null
(cd "$tmp/down" && "$root/client" 127.0.0.1 download blob.bin) > /dev/null
cmp "$tmp/up/blob.bin" "$tmp/server/uploads/blob.bin"
cmp "$tmp/up/blob.bin" "$tmp/down/blob.bin"
echo "ok: 5 MB upload and download are byte-identical"

# Exercise a replacement of the same name while downloads are active.
python3 - "$tmp/server" <<'PYTEST'
import socket
import struct
import sys
from pathlib import Path

uploads = Path(sys.argv[1]) / "uploads"
target = uploads / "replacement.bin"
before = b"previous complete contents"
after = b"replacement" * 6000
target.write_bytes(before)

def connect():
    return socket.create_connection(("127.0.0.1", 9090), timeout=5)

def header(command, size=0):
    return struct.pack("@8s256sQ", command, b"replacement.bin", size)

with connect() as upload, upload.makefile("rb") as reply:
    upload.sendall(header(b"UPLOAD", len(after)))
    assert reply.readline() == b"OK ready\n"
    upload.sendall(after[:500])
    with connect() as download, download.makefile("rb") as data:
        download.sendall(header(b"DOWNLOAD"))
        assert data.readline() == f"OK {len(before)}\n".encode()
        assert data.read(len(before)) == before
    upload.shutdown(socket.SHUT_WR)
    assert reply.readline() == b""
assert target.read_bytes() == before
assert not list(uploads.glob(".incoming-*"))

with connect() as upload, upload.makefile("rb") as reply:
    upload.sendall(header(b"UPLOAD", len(after)))
    assert reply.readline() == b"OK ready\n"
    upload.sendall(after)
    assert reply.readline().startswith(b"OK upload complete")
assert target.read_bytes() == after
assert not list(uploads.glob(".incoming-*"))
PYTEST
echo "ok: interrupted overwrite preserves the original and a complete overwrite publishes new bytes"

# A directory cannot be replaced by an uploaded file. The client must report failure.
mkdir "$tmp/server/uploads/blob.bin.dir"
cp "$tmp/up/blob.bin" "$tmp/up/blob.bin.dir"
if (cd "$tmp/up" && "$root/client" 127.0.0.1 upload blob.bin.dir) > /dev/null; then
  echo "FAIL: upload to a directory returned success" >&2
  exit 1
fi
echo "ok: client propagates the server's publish error"
