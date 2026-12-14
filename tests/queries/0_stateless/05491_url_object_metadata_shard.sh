#!/usr/bin/env bash
# Tags: no-fasttest
# Tag no-fasttest: serves two local HTTP shards so url() can list the same path on each.

# Two url() shards expose the same relative path with different sizes. Metadata for each listed
# file must be read from that file's shard. Losing the shard index HEADs the first shard for both
# and uses its size as the read bound, so the larger file is truncated.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

fail()
{
    echo "FAIL: $*" >&2
    exit 1
}

PORTS_FILE="${CLICKHOUSE_TMP}/${CLICKHOUSE_TEST_UNIQUE_NAME}.ports"
rm -f "$PORTS_FILE"

# The servers bind port 0 themselves and report the ports that they got, so no port is picked first and
# bound later.
python3 -c "
from http.server import HTTPServer, BaseHTTPRequestHandler
import os
import threading

SMALL = b'1\n'
LARGE = b'10\n20\n30\n'
INDEX = b'<a href=\"file.tsv\">file.tsv</a>\n'

def make_handler(body):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def respond(self, with_body):
            path = self.path.split('?')[0]
            if path == '/data/':
                data, content_type = INDEX, 'text/html'
            elif path == '/data/file.tsv':
                data, content_type = body, 'text/plain'
            else:
                self.send_response(404)
                self.end_headers()
                return
            # A known size makes url() send Range: bytes=0-(size-1). A 200 for that request is logged
            # as a warning, and the stateless runner fails the test on any client stderr.
            total = len(data)
            start, end, ranged = 0, total - 1, False
            range_header = self.headers.get('Range') if path == '/data/file.tsv' else None
            if range_header and total:
                spec = range_header.split('=', 1)[-1].split(',')[0].strip()
                left, _, right = spec.partition('-')
                if left:
                    start = int(left)
                if right:
                    end = int(right)
                if start < 0 or end < start or start >= total:
                    self.send_response(416)
                    self.send_header('Content-Range', 'bytes */' + str(total))
                    self.end_headers()
                    return
                end = min(end, total - 1)
                data = data[start:end + 1]
                ranged = True
            self.send_response(206 if ranged else 200)
            self.send_header('Content-Type', content_type)
            self.send_header('Accept-Ranges', 'bytes')
            self.send_header('Content-Length', str(len(data)))
            if ranged:
                self.send_header('Content-Range', 'bytes ' + str(start) + '-' + str(end) + '/' + str(total))
            self.end_headers()
            if with_body:
                self.wfile.write(data)

        def do_HEAD(self):
            self.respond(False)

        def do_GET(self):
            self.respond(True)
    return Handler

server_a = HTTPServer(('127.0.0.1', 0), make_handler(SMALL))
server_b = HTTPServer(('127.0.0.1', 0), make_handler(LARGE))
with open('${PORTS_FILE}.tmp', 'w') as f:
    f.write(str(server_a.server_address[1]) + ' ' + str(server_b.server_address[1]) + '\\n')
os.rename('${PORTS_FILE}.tmp', '${PORTS_FILE}')
threading.Thread(target=server_a.serve_forever, daemon=True).start()
server_b.serve_forever()
" &
HTTP_PID=$!
trap 'kill $HTTP_PID 2>/dev/null; wait $HTTP_PID 2>/dev/null; rm -f "$PORTS_FILE" "$PORTS_FILE.tmp"' EXIT

for _ in $(seq 1 100); do
    [[ -s $PORTS_FILE ]] && break
    sleep 0.1
done
read -r PORT_A PORT_B < "$PORTS_FILE"
[[ -n $PORT_A && -n $PORT_B && $PORT_A != "$PORT_B" ]] || fail "the shards did not report two ports"

for _ in $(seq 1 50); do
    curl -sf "http://127.0.0.1:${PORT_A}/data/" >/dev/null && curl -sf "http://127.0.0.1:${PORT_B}/data/" >/dev/null && break
    sleep 0.1
done
curl -sf "http://127.0.0.1:${PORT_A}/data/" >/dev/null || fail "shard A did not start"
curl -sf "http://127.0.0.1:${PORT_B}/data/" >/dev/null || fail "shard B did not start"

URL="http://127.0.0.1:{${PORT_A},${PORT_B}}/data/*.tsv"
data=$(${CLICKHOUSE_CLIENT} -q "
    SET allow_experimental_url_wildcard_from_index_pages = 1;
    SELECT n
    FROM url('${URL}', 'TSV', 'n UInt64')
    ORDER BY n
    SETTINGS max_threads = 1, http_max_tries = 1
    FORMAT TabSeparated") || fail "select failed"

expected=$'1\n10\n20\n30'
[[ $data == "$expected" ]] || fail "data '${data}', expected '${expected}'"

echo OK
