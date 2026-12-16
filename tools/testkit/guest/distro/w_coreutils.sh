# Workload (b): a batch of coreutils over a generated tree: ls -lR, sort, find, tar, gzip, sed, awk, grep -r, cp, mv, du, stat.
export PATH=/usr/bin:/bin LC_ALL=C TZ=UTC
W=${1:-/tmp/w}
mkdir -p "$W" && cd "$W" || exit 1
exec 2>/dev/null
n=0
echo "@@BEGIN"
t() { n=$((n + 1)); printf '%s\n' "$*"; }

# A deterministic tree: 5 dirs x 4 files, contents from a counter.
mkdir -p tree
i=0
for d in alpha beta gamma delta epsilon; do
    mkdir -p tree/$d/sub
    for f in 1 2 3 4; do
        i=$((i + 1))
        seq $i $((i * 3)) | awk -v k=$i '{ printf "line %d of file %d: %s\n", NR, k, ($1 % 3 ? "odd" : "three") }' > tree/$d/f$f.txt
        touch -d "2020-01-0$f 00:00:00" tree/$d/f$f.txt
    done
    echo "$d data" > tree/$d/sub/note
    touch -d "2020-02-01 00:00:00" tree/$d/sub/note
    chmod 640 tree/$d/f2.txt
done
ln -s alpha tree/link-to-alpha 2>/dev/null || cp -r tree/alpha tree/link-to-alpha
chmod 755 tree/alpha
find tree -type d -exec touch -d '2020-03-01 00:00:00' {} +

t "ls"
ls tree | sort
ls -l tree/alpha | awk '{print $1, ($1 ~ /^d/ ? "-" : $5), $6, $7, $9}' | head -20
ls -lR tree/beta | grep -v '^total' | awk '{print $1, ($1 ~ /^d/ ? "-" : $5), $9}'
ls -a tree/gamma | tr '\n' ' '; echo
ls -S tree/delta/*.txt | head -3
ls -1t tree/alpha | head -2

t "find"
find tree -type f | sort | wc -l
find tree -name 'f1.txt' | sort
find tree -type d | sort | head -4
find tree -type f -size +100c | wc -l
find tree -type f -perm 640 | sort
find tree -name '*.txt' -newer tree/alpha/f1.txt | wc -l
find tree -type f -name 'f*' -exec wc -l {} + | tail -1
find tree -maxdepth 1 -mindepth 1 | sort

t "sort uniq cut"
cat tree/*/f1.txt | sort | uniq -c | sort -k1,1nr -k2 | head -4
cat tree/*/f2.txt | cut -d: -f2 | sort | uniq -c
cat tree/alpha/*.txt | sort -t' ' -k4n -u | head -3
printf '10\n9\n100\n1\n' | sort -n | tr '\n' ' '; echo
printf '10\n9\n100\n1\n' | sort | tr '\n' ' '; echo
printf 'b 2\na 1\nc 3\n' | sort -k2 -r | join -1 1 -2 1 - <(printf 'a x\nb y\nc z\n' | sort) | head -3

t "sed awk"
sed -n '2,4p' tree/alpha/f1.txt
sed 's/line/LINE/; s/odd/ODD/' tree/beta/f2.txt | head -3
sed -e '/three/d' tree/beta/f2.txt | wc -l
sed -n '$=' tree/gamma/f3.txt
sed 's/\([a-z]*\) \([0-9]*\)/\2 \1/' tree/delta/f1.txt | head -2
awk -F: '{ n[$2]++ } END { for (k in n) print k, n[k] }' tree/*/f3.txt | sort
awk '{ s += NF } END { print s, NR }' tree/*/*.txt
awk 'NR % 5 == 0 { print FILENAME ": " $0 }' tree/epsilon/f4.txt
awk 'BEGIN { for (i = 1; i <= 5; i++) printf "%d ", i * i; print "" }'
awk '{ print length($0) }' tree/alpha/f1.txt | sort -n | tail -1

t "grep"
grep -r three tree/alpha | sort | head -3
grep -rc odd tree/beta | sort
grep -rl 'epsilon' tree | sort
grep -rn 'file 7:' tree | sort
grep -rv -e odd -e three tree/gamma/f1.txt | wc -l
grep -E 'line [0-9]+ of file (3|4):' -r tree --include='f1.txt' | sort | head -4
grep -ri DATA tree --include=note | sort
grep -w line tree/delta/f4.txt | wc -l
grep -c . tree/alpha/f1.txt

t "tar and gzip"
tar -cf tree.tar tree && tar -tf tree.tar | sort | wc -l
tar -cf - tree/alpha | wc -c
gzip -c tree.tar > tree.tar.gz
gzip -dc tree.tar.gz | cmp - tree.tar && echo roundtrip-ok
gzip -l tree.tar.gz | awk 'NR == 2 { print ($2 > $1 ? "grew" : "shrank") }'
mkdir -p x && tar -xzf tree.tar.gz -C x 2>/dev/null || (gzip -dc tree.tar.gz | tar -xf - -C x)
diff -r tree x/tree && echo extract-identical
tar -tvf tree.tar | awk '{print $1, $3}' | sort | uniq -c | sort -rn | head -3
gzip -9 -c tree/alpha/f1.txt | gzip -dc | md5sum
zcat tree.tar.gz | wc -c
tar -cf - -C tree alpha beta | tar -tf - | sort | head -3

t "cp mv rm stat"
cp -r tree copy && diff -r tree copy && echo copy-same
cp -p tree/alpha/f1.txt cp1 && stat -c '%a %s %Y' cp1
mv copy moved && ls moved | sort | tr '\n' ' '; echo
rm -r moved && [ ! -e moved ] && echo removed
stat -c '%n %F %a' tree/alpha tree/alpha/f1.txt tree/beta/f2.txt
du -s tree | awk '{ print ($1 > 0 ? "du-ok" : "du-zero") }'
du -b tree/alpha/f1.txt
ln tree/alpha/f1.txt hard1 && stat -c '%h' hard1
touch -d '2021-03-04 05:06:07' stamp && stat -c '%y' stamp | cut -c1-19
install -m 600 tree/alpha/f1.txt inst && stat -c '%a' inst
head -c 1000 /dev/urandom | wc -c
split -l 10 tree/alpha/f1.txt part. && ls part.* | wc -l
md5sum tree/alpha/f1.txt tree/beta/f1.txt | cut -c1-32
sha256sum tree/alpha/f1.txt | cut -c1-64
cksum tree/gamma/f2.txt
wc tree/delta/f3.txt
od -c tree/alpha/sub/note | head -2
xargs -n2 echo < <(seq 1 7)
basename /a/b/c.txt .txt; dirname /a/b/c.txt
expr 7 \* 6; expr length hello
tail -n 2 tree/alpha/f1.txt; head -n 2 tree/alpha/f1.txt
tac tree/alpha/sub/note; nl tree/alpha/sub/note
cmp tree/alpha/f1.txt tree/alpha/f2.txt | sed 's/^.*differ/differ/'
comm -12 <(seq 1 6) <(seq 4 9) | tr '\n' ' '; echo
fold -w 20 tree/alpha/f1.txt | head -3

# Long argument lists: a wildcard over 2000 files, find -exec ... {} +, a 100 KiB word. execve once stopped at 256 arguments
# and 32 KiB, and the pipelines below printed 0.
t "long argument lists"
mkdir many && (cd many && i=0 && while [ $i -lt 2000 ]; do i=$((i + 1)); echo "file $i" > f$i; done)
/usr/bin/true $(seq 1 3000); echo $?
(cd many && cat * | wc -c && grep -l 'file 1' * | wc -l && echo f* | wc -w)
find many -type f -exec stat -c %s {} + | sort -n | uniq -c
ls many | xargs echo | wc -w
x=$(head -c 100000 /dev/zero | tr '\0' a); /usr/bin/printf '%s' "$x" | wc -c
env -i $(seq 1 3000 | sed 's/.*/V&=&/') /usr/bin/env | wc -l
rm -r many && echo removed

echo "@@END $n"
