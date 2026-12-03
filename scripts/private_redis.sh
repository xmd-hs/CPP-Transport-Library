#!/usr/bin/env bash
# Source from tests. Never contacts or clears an existing Redis instance.
start_private_redis() {
    local task_redis_server
    task_redis_server=$(command -v redis-server || true)
    REDIS_CLI_BIN=$(command -v redis-cli || true)
    if [[ -z "$task_redis_server" && -x "$HOME/redis-bin/redis-server" ]]; then task_redis_server="$HOME/redis-bin/redis-server"; fi
    if [[ -z "$REDIS_CLI_BIN" && -x "$HOME/redis-bin/redis-cli" ]]; then REDIS_CLI_BIN="$HOME/redis-bin/redis-cli"; fi
    [[ -n "$task_redis_server" && -n "$REDIS_CLI_BIN" ]] || return 1
    PRIVATE_REDIS_DIR=$(mktemp -d /tmp/cldt-private-redis-XXXXXX)
    REDIS_PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')
    REDIS_DB=0
    # Unique Unix socket proves readiness of OUR process, even if the TCP port races.
    "$task_redis_server" --bind 127.0.0.1 --port "$REDIS_PORT" --save '' --appendonly no \
        --daemonize no --dir "$PRIVATE_REDIS_DIR" --unixsocket "$PRIVATE_REDIS_DIR/redis.sock" \
        >"$PRIVATE_REDIS_DIR/redis.log" 2>&1 &
    PRIVATE_REDIS_PID=$!
    for _ in $(seq 1 100); do
        if ! kill -0 "$PRIVATE_REDIS_PID" 2>/dev/null; then stop_private_redis; return 1; fi
        if "$REDIS_CLI_BIN" -s "$PRIVATE_REDIS_DIR/redis.sock" ping 2>/dev/null | grep -q PONG; then return 0; fi
        sleep .05
    done
    stop_private_redis; return 1
}
stop_private_redis() {
    if [[ -n "${PRIVATE_REDIS_PID:-}" ]]; then
        kill "$PRIVATE_REDIS_PID" 2>/dev/null || true
        wait "$PRIVATE_REDIS_PID" 2>/dev/null || true
        unset PRIVATE_REDIS_PID
    fi
    if [[ -n "${PRIVATE_REDIS_DIR:-}" ]]; then rm -rf -- "$PRIVATE_REDIS_DIR"; unset PRIVATE_REDIS_DIR; fi
}
