#!/bin/sh
# Tests for the coalbox applets (test [ tee cut tr seq ln xxd find diff du df stat chmod cmp nl rev fold printf expr
# grep ls head tail dd).
# Runs under Coal's sh as /usr/bin/applet_test.sh; the expected values match GNU coreutils output
# (xxd, diff, stat, df and du are only checked for what is common).

T=/tmp/applet_test.$$
fails=0
total=0

t() {   # t NAME EXPECTED COMMAND   (newlines in the output are shown as '|')
    total=$((total + 1))
    out=$(eval "$3" 2>&1 | tr '\n' '|')
    if [ "$out" != "$2" ]; then
        fails=$((fails + 1))
        echo "FAIL $1: expected [$2] got [$out]"
    fi
}

rm -rf "$T"
mkdir -p "$T" && cd "$T" || exit 1
printf 'a:b:c\nd:e\nfoo\n' > in1
printf 'one\ntwo\n\nfour\n' > in2
printf 'a\nb\nc\nd\n' > d1
printf 'a\nc\nd\ne\n' > d2

t cut-f       'a:c|d|foo|'      'cut -d: -f1,3 in1'
t cut-open    'b:c|e|foo|'      'cut -d: -f2- in1'
t cut-s       'a|d|'            'cut -s -d: -f1 in1'
t cut-c       ':b|:e|oo|'       'cut -c2-3 in1'
t cut-stdin   'a|d|f|'          'cut -c1 < in1'
t tr-range    'A:B:C|D:E|FOO|'  'tr a-z A-Z < in1'
t tr-delete   'abc|de|foo|'     "tr -d ':' < in1"
t tr-squeeze  'a:b:c|d:e|fo|'   'tr -s o < in1'
t tr-class    'A:B:C|D:E|FOO|'  "tr '[:lower:]' '[:upper:]' < in1"
t tr-comp     'abc|||'           "tr -cd 'a-c\\n' < in1"
t tr-escape   'a b|'            "echo a:b | tr ':' ' '"
t rev         'c:b:a|e:d|oof|'  'rev in1'
t nl          '     1	one|     2	two|       |     3	four|' 'nl in2'
t nl-ba       '     1	one|     2	two|     3	|     4	four|' 'nl -ba in2'
t fold        'a:b|:c|d:e|foo|' 'fold -w3 in1'
t fold-s      'ab |cd|'         'echo "ab cd" | fold -s -w4'
t seq1        '1|2|3|'          'seq 3'
t seq2        '2|5|8|11|'       'seq 2 3 12'
t seq-down    '5|3|1|'          'seq 5 -2 1'
t printf-s    'a=1|b=2|'        "printf '%s=%d\\n' a 1 b 2"
t printf-w    '   ab|cd   |00042|ff|x|' "printf '%5s|%-5s|%05d|%x|%c\\n' ab cd 42 255 xyz | tr '|' '|'"
t printf-esc  'A=A|'            "printf '\\x41=\\101\\n'"
t printf-b    'x	y|'           "printf '%b\\n' 'x\\ty'"
t expr-prec   '14|'             "expr 2 + 3 '*' 4"
t expr-paren  '20|'             "expr '(' 2 + 3 ')' '*' 4"
t expr-mod    '1|'              'expr 7 % 3'
t expr-cmp    '1|1|0|'          "expr 3 '<' 5; expr abc = abc; expr 3 '>' 5"
t expr-or     '1|0|'            "expr 1 '|' 2; expr 0 '&' 2"
t expr-len    '5|'              'expr length hello'
t expr-rc     '0|rc=1|'         'expr 0; echo rc=$?'
t expr-div0   'expr: division by zero|rc=2|' 'expr 1 / 0; echo rc=$?'
t test-s      'y|'              'test -f in1 && echo y'
t test-br     'y|'              '[ -d . ] && [ "a" = a ] && [ 2 -lt 10 ] && echo y'
t test-not    'n|'              '[ ! -e nothing ] && echo n'
t cmp-same    'rc=0|'           'cmp in1 in1; echo rc=$?'
t cmp-diff    'rc=1|'           'cmp -s in1 in2; echo rc=$?'
t cmp-msg     'in1 in2 differ: byte 1, line 1|' 'cmp in1 in2'
t tee         'a:b:c|d:e|foo|a:b:c|d:e|foo|' 'tee o1 < in1; cat o1'
t tee-append  'x|y|'            'echo x | tee o2 > /dev/null; echo y | tee -a o2 > /dev/null; cat o2'
t xxd         '00000000: 613a 623a 630a 643a 650a 666f 6f0a       a:b:c.d:e.foo.|' 'xxd in1'
t xxd-p       '613a623a630a643a650a666f6f0a|' 'xxd -p in1'
t diff-same   'rc=0|'           'diff d1 d1; echo rc=$?'
t diff        '2d1|< b|4a4|> e|' 'diff d1 d2'
t diff-rc     'rc=1|'           'diff d1 d2 > /dev/null; echo rc=$?'

mkdir -p tree/sub
echo 1 > tree/a.txt
echo 2 > tree/sub/b.txt
echo 3 > tree/sub/c.c
t find-name   'tree/sub/b.txt|tree/a.txt|' 'find tree -name "*.txt" | sort -r'
t find-type   'tree|tree/sub|'  'find tree -type d | sort'
t find-depth  'tree|tree/a.txt|tree/sub|' 'find tree -maxdepth 1 | sort'
t du-s        'tree|'           'du -s tree | cut -f2'
t df          'y|'              '[ -n "$(df / 2>&1)" ] && echo y'
t stat        '  File: in1|  Size: 14|' 'stat in1 | head -2 | cut -d"	" -f1'
t chmod-bad   "chmod: invalid mode 'z'|" 'chmod z in1'
t ln-note     'y|'              'ln -s in1 l1 2>/dev/null; echo y'
t basename    'file.c|file|'    'basename /a/b/file.c; basename /a/b/file.c .c'
t nc-timeout  'rc=1|'           'nc -l -w 1 -p 9999; echo rc=$?'


# --- grep -r and friends, ls -R, head/tail -c, dd: what an agent types without thinking
mkdir -p g/sub g/.hid
printf 'alpha\nBeta\ngamma\n' > g/a.txt
printf 'beta\nalpha beta\n' > g/sub/b.txt
printf 'nothing\n' > g/sub/c.txt
t grep-r      'g/a.txt:alpha|g/sub/b.txt:alpha beta|' 'grep -r alpha g | sort'
t grep-rl     'g/a.txt|g/sub/b.txt|' 'grep -rl alpha g | sort'
t grep-rn     'g/sub/b.txt:1:beta|g/sub/b.txt:2:alpha beta|' 'grep -rn beta g'
t grep-ri     'g/a.txt:Beta|g/sub/b.txt:alpha beta|g/sub/b.txt:beta|' 'grep -r -i beta g | sort'
t grep-rc     'g/a.txt:1|g/sub/b.txt:1|g/sub/c.txt:0|' 'grep -rc alpha g | sort'
t grep-rv     'g/sub/c.txt:nothing|' 'grep -rv a g'
t grep-rq     'rc=0|rc=1|'      'grep -rq gamma g; echo rc=$?; grep -rq zzz g; echo rc=$?'
t grep-rli    'g/a.txt|g/sub/b.txt|' 'grep -rli BETA g | sort'
t grep-rh     'alpha|alpha beta|' 'grep -rh alpha g | sort'
t grep-R      'g/a.txt:gamma|'  'grep -R gamma g'
t grep-r-file 'gamma|'          'grep -r gamma g/a.txt'
t grep-r-cwd  'a.txt:gamma|'    'cd g && grep -r gamma'
t grep-l      'g/a.txt|'        'grep -l alpha g/a.txt g/sub/c.txt'
t grep-lc     'in1|'            'grep -l -e a -n in1'
t grep-H      'in1:foo|'        'grep -H foo in1'
t grep-dir    'grep: g: Is a directory|rc=2|' 'grep alpha g; echo rc=$?'
t grep-rs     'g/a.txt:alpha|rc=2|' 'grep -rs alpha g/missing g/a.txt; echo rc=$?'
t grep-plain  'd:e|rc=0|rc=1|'  'grep -n e in1 | cut -d: -f2-; grep -q foo in1; echo rc=$?; grep zzz in1; echo rc=$?'
t grep-bad    "grep: invalid option -- 'j'|Usage: grep [OPTION]... PATTERNS [FILE]...|Try 'grep --help' for more information.|rc=2|" 'grep -j x in1; echo rc=$?'
t grep-E      'g/a.txt:gamma|g/sub/b.txt:beta|' 'grep -rE "^(gamma|beta)$" g | sort'
t grep-incl   'g/sub/b.txt:alpha beta|' 'grep -r alpha g --include="b*"'
t grep-xdir   'g/a.txt:alpha|'  'grep -r --exclude-dir=sub alpha g'
t grep-ow     'beta|beta|'      'grep -rhow beta g'
t grep-ctx    '1-beta|2:alpha beta|' 'grep -n -B1 alpha g/sub/b.txt'
t grep-perl   'rc=2|'           'grep -P x in1 2>/dev/null; echo rc=$?'
t ls-R        'g:|a.txt|sub||g/sub:|b.txt|c.txt|' 'ls -R g'
t ls-aR       'g:|.|..|.hid|a.txt|sub||g/.hid:|.|..||g/sub:|.|..|b.txt|c.txt|' 'ls -aR g'
t ls-R-cwd    '.:|a.txt|sub||./sub:|b.txt|c.txt|' 'cd g && ls -R'
t ls-lR       'g:|g/sub:|3|'    'ls -lR g | grep ":$"; ls -lR g | grep -c "^-rw"'
t ls-la       '5|'              'ls -la g | grep -c "^[d-]"'
t ls-d        'g|g/sub|d|.|'    'ls -d g g/sub; ls -ld g | cut -c1; ls -d'
printf '%2048s' x > k2
t ls-lh       '1|1|'            'ls -lh k2 | grep -c " 2.0K "; ls -l k2 | grep -c " 2048 "'
t sed-np      'd:e|'            "sed -n '2p' in1"
t sed-s       'a-b-c|d-e|foo|'  "sed 's/:/-/g' in1"
t sed-i       'X:b:c|d:e|foo|'  "cp in1 sedf; sed -i 's/^a/X/' sedf; cat sedf"
t sed-d       'a:b:c|foo|'      "sed '/^d/d' in1"
t sed-grp     'c:b:a|'          "sed -n -E '1s/(.):(.):(.)/\\3:\\2:\\1/p' in1"
t sed-bad     "sed: -e expression #1, char 1: unknown command: \`k'|rc=1|" "sed k in1; echo rc=\$?"
t ls-bad      "ls: invalid option -- 'Z'|Try 'ls --help' for more information.|rc=2|" 'ls -Z; echo rc=$?'
t ls-A        '.hid|a.txt|sub|' 'ls -A g'
t ls-t        'new|old|old|new|' 'touch -d "2020-01-01 00:00" old; touch -d "2021-01-01 00:00" new; ls -t old new; ls -tr old new'
t ls-S        'k2|in1|'         'ls -S k2 in1'
t ls-total    'total|'          'ls -l g | cut -d" " -f1 | head -1'
t head-c      'a:b:c'           'head -c 5 in1'
t head-c-att  'a:b:c|d'         'head -c7 in1'
t head-c-in   'a:b'             'head -c 3 < in1'
t head-c-k    '1024|'           'yes | head -c 2k | grep -c y'
t head-n      'a:b:c|a:b:c|d:e|' 'head -n 1 in1; head -2 in1'
t head-bad    "head: invalid option or number of lines: '-x'|rc=1|" 'head -x in1; echo rc=$?'
t head-c-bad  "head: invalid option or number of bytes: 'x'|rc=1|" 'head -c x in1; echo rc=$?'
t tail-c      'foo|'            'tail -c 4 in1'
t tail-c-all  'a:b:c|d:e|foo|'  'tail -c 100 in1'
t tail-c-plus 'foo|'            'tail -c +11 in1'
t tail-n-plus 'd:e|foo|'        'tail -n +2 in1'
t tail-n      'foo|d:e|foo|'    'tail -n 1 in1; tail -2 in1'
t tail-bad    "tail: invalid option or number of lines: '-x'|rc=1|" 'tail -x in1; echo rc=$?'
t dd-copy     'rc=0|'           'dd if=in1 of=o3 2>/dev/null; cmp in1 o3; echo rc=$?'
t dd-status   '3+1 records in|3+1 records out|14 bytes copied|' 'dd if=in1 of=o3 bs=4'
t dd-window   'd:e|'            'dd if=in1 bs=2 skip=3 count=2 2>/dev/null'
t dd-notrunc  '012AB56789'      'printf 0123456789 > o4; printf AB | dd of=o4 bs=1 seek=3 conv=notrunc 2>/dev/null; cat o4'
t dd-seek     '012AB'           'printf 0123456789 > o5; printf AB | dd of=o5 bs=1 seek=3 2>/dev/null; cat o5'
t dd-trunc    'AB'              'printf 0123456789 > o6; printf AB | dd of=o6 2>/dev/null; cat o6'
t dd-zero     '3072|'           'dd if=/dev/zero bs=1k count=3 status=none | wc -c'
t wc-stdin    '4|3|14|      2       3      14|14 in1|' 'wc -l < in2; wc -w < in1; cat in1 | wc -c; printf "one two\\nthree\\n" | wc; wc -c in1'
t dd-full     '2+0 records in|2+0 records out|2000 bytes copied|' 'yes | dd of=o7 bs=1000 count=2 iflag=fullblock'
t dd-pipe-skip 'foo|'           'cat in1 | dd bs=5 skip=2 status=none'
t dd-bad      "dd: unrecognized operand 'foo=1'|rc=1|" 'dd foo=1; echo rc=$?'
t dd-bad-bs   "dd: invalid number '0'|rc=1|" 'dd bs=0; echo rc=$?'
t dd-bad-conv "dd: invalid argument 'wat' for 'conv'|rc=1|" 'dd conv=wat; echo rc=$?'
t dd-missing  "dd: cannot open '/nonexistent': No such file or directory|rc=1|" 'dd if=/nonexistent; echo rc=$?'

cd /
rm -rf "$T"
echo "applet_test: $total checks, $fails failed"
[ "$fails" -eq 0 ]
