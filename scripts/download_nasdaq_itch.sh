#!/usr/bin/env bash
set -eu
cd "$(dirname "$0")/.."
mkdir -p data
.venv/bin/python - <<'PY'
import pathlib
import urllib.request
import zlib

url = "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/01302019.NASDAQ_ITCH50.gz"
limit = 10 * 1024 * 1024
request = urllib.request.Request(url, headers={"Range": f"bytes=0-{limit - 1}"})
decoder = zlib.decompressobj(16 + zlib.MAX_WBITS)
with urllib.request.urlopen(request, timeout=60) as response:
    offset = 0
    output = bytearray()
    while offset < limit:
        chunk = response.read(min(65536, limit - offset))
        if not chunk:
            break
        offset += len(chunk)
        output.extend(decoder.decompress(chunk))
if not output or (offset != limit and not decoder.eof):
    raise SystemExit(f"Incomplete download: {offset} compressed bytes")
pathlib.Path("data/nasdaq_01302019_slice.itch").write_bytes(output)
print(f"{offset} compressed bytes, {len(output)} ITCH bytes")
PY
