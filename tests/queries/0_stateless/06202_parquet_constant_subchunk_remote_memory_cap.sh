#!/usr/bin/env bash
# Tags: no-fasttest, no-random-settings

# Remote constant-subgroup reads keep a bounded page window, so the Column Index and Offset
# Index are not held together with a full remote read task. Both the decode path and the
# constant-subgroup path must pass the same memory cap. The caps are above the decode peaks
# measured on the stateless server: constant-only decode needs more than 55000000, and the
# alternating file needs more than 26000000.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
CONST_FILE="${WORKING_DIR}/const.parquet"
ALT_FILE="${WORKING_DIR}/alt.parquet"

${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${CONST_FILE}', Parquet)
  SELECT intDiv(number, 100)::Int64 AS a
  FROM numbers(2621440)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 2621440,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 100,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0,
           output_format_parquet_max_dictionary_size = 0
"

${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${ALT_FILE}', Parquet)
  SELECT if(intDiv(number, 100) % 2 = 0, 7, number)::Int64 AS a
  FROM numbers(1600000)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 1600000,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 100,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0,
           output_format_parquet_max_dictionary_size = 0
"

PORT_FILE=$(mktemp "./${CLICKHOUSE_DATABASE}.XXXXXX.port")
python3 -u -c "
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler
FILES = {
    '/const.parquet': open('${CONST_FILE}', 'rb').read(),
    '/alt.parquet': open('${ALT_FILE}', 'rb').read(),
}

class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def respond(self, with_body):
        data = FILES.get(self.path.split('?')[0])
        if data is None:
            self.send_response(404)
            self.end_headers()
            return
        rng = self.headers.get('Range')
        status = 200
        body = data
        content_range = None
        if rng and rng.startswith('bytes='):
            begin_s, end_s = rng.split('=', 1)[1].split('-', 1)
            begin = int(begin_s) if begin_s else 0
            end = int(end_s) if end_s else len(data) - 1
            end = min(end, len(data) - 1)
            body = data[begin:end + 1]
            status = 206
            content_range = 'bytes %d-%d/%d' % (begin, end, len(data))
        self.send_response(status)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Accept-Ranges', 'bytes')
        if content_range:
            self.send_header('Content-Range', content_range)
        self.end_headers()
        if with_body:
            self.wfile.write(body)

    def do_HEAD(self):
        self.respond(False)

    def do_GET(self):
        self.respond(True)

server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
with open('${PORT_FILE}', 'w') as f:
    f.write(str(server.server_address[1]))
server.serve_forever()
" &
HTTP_PID=$!
trap 'kill $HTTP_PID 2>/dev/null; wait $HTTP_PID 2>/dev/null; rm -f "$PORT_FILE"' EXIT

for _ in {1..300}; do
    [[ -s "$PORT_FILE" ]] && break
    sleep 0.1
done
HTTP_PORT=$(cat "$PORT_FILE")

read_sum()
{
    local url="$1"
    local memory_cap="$2"
    local extra_settings="$3"
    ${CLICKHOUSE_CLIENT} -q "
      SELECT sum(a) FROM url('${url}', Parquet, 'a Int64')
      SETTINGS
        max_threads = 1,
        input_format_parquet_max_block_size = 100,
        input_format_parquet_verify_checksums = 0,
        max_memory_usage = ${memory_cap},
        ${extra_settings}
    "
}

check_cap()
{
    local url="$1"
    local memory_cap="$2"
    local decode_sum
    local tier2_sum
    decode_sum=$(read_sum "$url" "$memory_cap" "input_format_parquet_use_constant_column_optimization = 0")
    tier2_sum=$(read_sum "$url" "$memory_cap" "input_format_parquet_use_column_index_for_constant_columns = 1")
    if [ "$decode_sum" != "$tier2_sum" ]; then
        echo "constant subgroups returned $tier2_sum, decode returned $decode_sum"
        exit 1
    fi
    echo "$decode_sum"
    echo "$tier2_sum"
}

echo "-- constant-only pages"
check_cap "http://127.0.0.1:${HTTP_PORT}/const.parquet" 62000000

echo "-- alternating constant and decoded pages"
check_cap "http://127.0.0.1:${HTTP_PORT}/alt.parquet" 30000000
