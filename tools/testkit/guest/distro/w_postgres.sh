# Workload: a PostgreSQL server as an unprivileged user: initdb, start, queries, stop, start again on the same data, a crash and the
# recovery. The server takes a System V segment at every start, and looks at its attach count to see whether an old server lives.
export PATH=/usr/lib/postgresql/16/bin:/usr/bin:/bin:/usr/sbin:/sbin LC_ALL=C TZ=UTC PGTZ=UTC
W=${1:-/tmp/w}
mkdir -p "$W" && cd "$W" || exit 1
exec 2>&1 </dev/null
grep -q '^worker:' /etc/passwd || printf 'worker:x:1500:1500:worker:/tmp:/usr/bin/bash\n' >> /etc/passwd
grep -q '^worker:' /etc/group || printf 'worker:x:1500:\n' >> /etc/group
mkdir -p db && chown 1500:1500 db && chmod 700 db && chmod 755 "$W"
cat > run.sh <<'SEOF'
cd "$1"; D=$PWD/db/data
start() { pg_ctl -D "$D" -l db/log -w -t 300 -o "-k $PWD/db -c listen_addresses=127.0.0.1 -c port=5499 -c shared_buffers=16MB" start | tail -1; }
sql() { psql -h "$1" -p 5499 -d postgres -XAtc "$2"; }
echo "== initdb"
initdb -D "$D" -A trust --no-sync -U worker > db/init.log 2>&1; rc=$?; echo "rc $rc"; [ $rc = 0 ] || tail -5 db/init.log
echo "== start"
start
sql "$PWD/db" "select 6 * 7"
sql 127.0.0.1 "create table t as select g as id, md5(g::text) as m from generate_series(1, 2000) g; select count(*), min(m), max(m) from t"
sql 127.0.0.1 "create index on t (m); select id from t where m = md5('1234')"
echo "== a second server on the same data is refused"
postgres -D "$D" -k "$PWD/db" -c port=5498 2>&1 | grep -c "already exists"
echo "== stop and start"
pg_ctl -D "$D" -w -m fast stop | tail -1
start
sql 127.0.0.1 "select count(*) from t"
echo "== crash"
ipcs -m | awk '$3 == "worker" { print "segments with " ($6 > 0 ? "someone" : "nobody") " attached" }'
kill -9 "$(head -1 "$D/postmaster.pid")"
while ipcs -m | awk '$3 == "worker" && $6 > 0 { busy = 1 } END { exit !busy }'; do sleep 0.1; done     # the server's children notice and exit
start | sed 's/.*\(server started\)/\1/'
sql 127.0.0.1 "select sum(id) from t"
pg_ctl -D "$D" -w -m fast stop | tail -1
[ "$(ipcs -m | grep -c worker)" = 0 ] && echo "no segment left"
SEOF
echo "@@BEGIN"
runuser -u worker -- bash run.sh "$W"
echo "@@END 6"
[ -n "$2" ] && cat db/init.log db/log
exit 0
