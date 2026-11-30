# Workload (a): bash with pipes, subshells, redirections, traps, background jobs and wait. Prints only values that do not vary.
export PATH=/usr/bin:/bin LC_ALL=C
W=${1:-/tmp/w}
mkdir -p "$W" && cd "$W" || exit 1
exec 2>/dev/null
n=0
echo "@@BEGIN"
t() { n=$((n + 1)); printf '%s\n' "$*"; }

t "pipes"
printf 'b\na\nc\na\n' | sort | uniq -c | sort -rn | head -2
echo hello | tr a-z A-Z | rev
seq 1 5 | paste -sd+ | bc 2>/dev/null || seq 1 5 | awk '{s+=$1} END {print s}'

t "pipefail and status"
( set -o pipefail; false | true; echo "pf=$?" )
( false | true; echo "plain=$?" )
true && echo and-ok; false || echo or-ok
echo "PIPESTATUS: $(true | false | true; echo ${PIPESTATUS[@]})"

t "subshells and scoping"
x=outer; ( x=inner; echo "in $x" ); echo "out $x"
y=$( x=sub; echo "$x" ); echo "cmdsub $y"
f() { local x=local; echo "fn $x"; }; f; echo "after $x"
{ echo grouped; echo twice; } | wc -l

t "redirections"
echo one > f1; echo two >> f1; cat f1
cat < f1 | wc -l
{ echo to-err >&2; } 2> err.txt; cat err.txt
exec 3> fd3.txt; echo via3 >&3; exec 3>&-; cat fd3.txt
cat <<EOF
heredoc $x
EOF
cat <<'EOF'
literal $x
EOF
wc -c <<< "herestring"
diff <(printf 'a\nb\n') <(printf 'a\nc\n') | head -3; echo "diff=$?"

t "expansions"
a=(one two three); echo "${#a[@]} ${a[1]} ${a[@]:1}"
declare -A m; m[k]=v; m[j]=w; for k in $(printf '%s\n' "${!m[@]}" | sort); do echo "$k=${m[$k]}"; done
s="hello world"; echo "${s^^} ${s%% *} ${s##* } ${s/o/0} ${s//o/0} ${#s}"
echo $((2 ** 10)) $((17 % 5)) $((1 << 4)) $(( 0x1f ))
echo {a,b,c}{1,2} {1..4}
for f in $(ls | sort); do echo "file $f"; done

t "control flow"
i=0; while [ $i -lt 3 ]; do echo "w$i"; i=$((i + 1)); done
for i in 1 2 3; do [ $i = 2 ] && continue; echo "f$i"; done
case "abc" in a*c) echo matched;; *) echo no;; esac
until [ $i -le 0 ]; do i=$((i - 1)); done; echo "u$i"
select_test() { local r; for r in x y; do echo "r=$r"; done; }; select_test

t "traps and signals"
( trap 'echo got-term' TERM; kill -TERM $BASHPID; sleep 0.1; echo after-trap )
( trap 'echo exit-trap' EXIT; echo body )
( trap 'echo usr1' USR1; kill -USR1 $BASHPID; echo done )
bash -c 'kill -9 $$'; echo "killed=$?"

t "background jobs and wait"
sleep 0.2 & p1=$!
( sleep 0.1; exit 3 ) & p2=$!
wait $p2; echo "p2=$?"
wait $p1; echo "p1=$?"
for i in 1 2 3; do ( echo "job$i" > j$i.txt ) & done; wait; cat j1.txt j2.txt j3.txt
set -m
sleep 5 & jp=$!
kill $jp; wait $jp 2>/dev/null; echo "job-killed=$?"
set +m
coproc C { cat; }; echo ping >&"${C[1]}"; read -r -u "${C[0]}" line; echo "coproc $line"; kill $C_PID 2>/dev/null; wait $C_PID 2>/dev/null

t "exec and command"
( exec echo exec-replaced; echo not-here )
command -v ls >/dev/null && echo has-ls
type -t cd; type -t ls
env -i A=1 /usr/bin/env | sort
( cd /; pwd ); pwd | sed "s|$W|WORK|"

t "read, printf, test"
printf '%s %d %05.1f %x %q\n' str 42 3.14159 255 'a b'
printf 'l1\nl2\nl3\n' | while read -r l; do echo "got $l"; done
[ -d . ] && [ -f f1 ] && [ ! -e nonexistent ] && [[ "abc" == a* ]] && [[ 5 -gt 3 ]] && echo tests-ok
[ f1 -nt nonexistent ] ; echo "nt=$?"

t "fifo"
mkfifo ff 2>/dev/null && { echo through-fifo > ff & cat ff; wait; }

t "large pipe"
seq 1 20000 | wc -l
head -c 300000 /dev/zero | tr '\0' x | wc -c
dd if=/dev/zero bs=4096 count=64 2>/dev/null | md5sum

echo "@@END $n"
