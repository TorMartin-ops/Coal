# Workload (e): the start-up of many short-lived processes in pipelines, repeated; every output must be whole.
export PATH=/usr/bin:/bin LC_ALL=C TZ=UTC
W=${1:-/tmp/w}
mkdir -p "$W" && cd "$W" || exit 1
exec 2>/dev/null
echo "@@BEGIN"
bad=0
i=0
while [ $i -lt 100 ]; do
    i=$((i + 1))
    seq $i $((i * 3)) | awk -v k=$i '{ printf "line %d of file %d: %s\n", NR, k, ($1 % 3 ? "odd" : "three") }' > f.txt
    [ "$(wc -l < f.txt)" -eq $((i * 2 + 1)) ] || { bad=$((bad + 1)); echo "short output at round $i"; }
    sort -r f.txt | head -1 | grep -q "^line" || { bad=$((bad + 1)); echo "sort/grep failed at round $i"; }
    cp f.txt g.txt && cmp -s f.txt g.txt || { bad=$((bad + 1)); echo "cp failed at round $i"; }
    sed 's/odd/ODD/' g.txt | tr a-z A-Z | gzip -c | gzip -dc | wc -l > h.txt
    [ "$(cat h.txt)" -eq $((i * 2 + 1)) ] || { bad=$((bad + 1)); echo "pipeline failed at round $i"; }
done
echo "rounds $i bad $bad"
echo "@@END $i"
