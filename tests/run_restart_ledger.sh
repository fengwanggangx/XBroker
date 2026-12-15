#!/usr/bin/env bash
# Run on the Linux project host with its Release libraries and schemas.
# Usage: bash run_restart_ledger.sh [XBroker_binary [XEngine_binary]]
set -euo pipefail
if [[ ${1:-} != --isolated ]]; then
    exec unshare --net bash "$0" --isolated "$@"
fi
shift
[[ $(ip -o link show | cut -d: -f2) == " lo" ]]
ip link set lo up
umask 077
work=$(mktemp -d /tmp/m4-ledger.XXXXXXXX)
dbpid=
cleanup() {
    if [[ -n $dbpid ]]; then
        kill -TERM "$dbpid" 2>/dev/null || true
        wait "$dbpid" || true
    fi
    rm -rf -- "$work"
}
trap cleanup EXIT
chown mysql "$work"
db=(mysqld --no-defaults --user=mysql --datadir="$work/data" --log-error="$work/mysql.log"
    --socket="$work/mysql.sock" --pid-file="$work/mysql.pid" --port=43767
    --bind-address=127.0.0.1 --mysqlx=OFF --skip-log-bin --innodb-buffer-pool-size=64M)
"${db[@]}" --initialize-insecure
"${db[@]}" &
dbpid=$!
for i in {1..150}; do
    kill -0 "$dbpid"
    if mysqladmin --no-defaults --socket="$work/mysql.sock" -uroot ping 2>/dev/null; then
        exec_dir=$(dirname "$0")
        python3 -Bu "$exec_dir/restart_ledger.py" "$work/mysql.sock" "$@"
        if [[ -n ${M4_ENGINE_BUILD:-} ]]; then
            export XENGINE_TEST_MYSQL_HOST=127.0.0.1 XENGINE_TEST_MYSQL_PORT=43767
            export XENGINE_TEST_MYSQL_USER=root XENGINE_TEST_MYSQL_PASSWORD=
            export LD_LIBRARY_PATH=/root/projects/XEngine/libs/release:/opt/xengine-ai-312/lib64
            ctest --test-dir "$M4_ENGINE_BUILD" --output-on-failure --no-tests=error \
                -R '^(market_subscription|indicator|strategy_behavior|strategy_execution)_tests$' | tee "$work/results"
            grep -q '100% tests passed, 0 tests failed out of 4' "$work/results"
            ! grep -q 'Skipped' "$work/results" || exit 1
        fi
        exit 0
    fi
    sleep .1
done
echo "Temporary MySQL startup timed out" >&2
exit 1
