# Workload (c): git init/add/commit/log/diff/branch/merge, a bare repository and a local clone, with fixed identities and dates so
# that every object name equals the host's.
export PATH=/usr/bin:/bin LC_ALL=C TZ=UTC
export GIT_EXEC_PATH=/usr/lib/git-core GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null GIT_TERMINAL_PROMPT=0 GIT_PAGER=cat PAGER=cat
export GIT_AUTHOR_NAME=Ann GIT_AUTHOR_EMAIL=ann@example.org GIT_COMMITTER_NAME=Ann GIT_COMMITTER_EMAIL=ann@example.org
W=${1:-/tmp/w}
mkdir -p "$W" && cd "$W" || exit 1
exec 2>&1 </dev/null
n=0
echo "@@BEGIN"
t() { n=$((n + 1)); printf '== %s\n' "$*"; }
tick=1600000000
dated() { tick=$((tick + 60)); GIT_AUTHOR_DATE="$tick +0000" GIT_COMMITTER_DATE="$tick +0000" "$@"; }
commit() { dated git commit -q "$@"; }

git() { command git -c init.defaultBranch=main -c core.fileMode=false -c core.symlinks=false -c gc.auto=0 -c advice.detachedHead=false -c user.useConfigOnly=false "$@"; }

t init
git init -q --template= repo && cd repo
git config user.name Ann; git config user.email ann@example.org
mkdir -p src docs
printf 'int main(void) { return 0; }\n' > src/main.c
printf '# Project\n\nA tiny test.\n' > README.md
seq 1 40 > docs/numbers.txt
git add -A && commit -m "first commit"
git log --format='%H %an %s'
git ls-files | sort
git cat-file -p HEAD | sed -n 1,3p

t "second commit, diff, status"
sed -i 's/return 0/return 1/' src/main.c
echo "more" >> README.md
git status --short
git diff --stat
git diff src/main.c
git add -A && commit -m "second"
git show --stat --format='%h %s' HEAD | sed 's/^[0-9a-f]\{7\}/H/'
git log --oneline | cat

t "branches and merge"
git branch feature
git checkout -q feature
seq 41 60 >> docs/numbers.txt
printf 'feature file\n' > docs/feature.txt
git add -A && commit -m "feature work"
git checkout -q main
printf 'main only\n' > src/extra.c
git add -A && commit -m "main work"
dated git merge -q --no-edit feature 2>&1 | head -3
git log --graph --format='%s' | cat
git branch --list | sed 's/^ *//'
wc -l docs/numbers.txt docs/feature.txt | tail -3
git rev-parse HEAD^{tree}

t "conflict"
git checkout -q -b c1 HEAD~1 2>&1 | head -1
echo c1-line > conflict.txt; git add conflict.txt; commit -m c1
git checkout -q main
echo main-line > conflict.txt; git add conflict.txt; commit -m cm
dated git merge c1 2>&1 | sed -n 1,3p
git status --short
git merge --abort; git status --short | wc -l

t "tags, blame, grep, rev-list"
dated git tag -a v1 -m "release one" HEAD~1
git describe --tags
git rev-list --count HEAD
git grep -n "feature" -- docs | head -3
git blame -s -L1,2 README.md | sed 's/^[0-9a-f]* //'
git log -p --format=%s -- README.md | head -12
git shortlog -s | cat
git stash list | wc -l

t "gc, fsck, pack"
git gc -q 2>&1 | head -2
git fsck 2>&1 | head -3
git count-objects | sed 's/[0-9]\+/N/g'
git rev-list --objects --all | wc -l
git verify-pack -v .git/objects/pack/*.idx | tail -1 | sed 's/[0-9]\+/N/g'

t "bare repository and clone"
cd ..
git init -q --bare --template= bare.git
cd repo && git remote add origin ../bare.git && git push -q origin main c1 v1 2>&1 | head -3
cd ..
git clone -q --template= bare.git clone1 2>&1 | head -3
cd clone1
git log --oneline | cat
git branch -r | sed 's/^ *//'
echo "from clone" > cl.txt && git add cl.txt && commit -m "clone commit"
git push -q origin main 2>&1 | head -2
cd ../repo && git fetch -q origin && git log --oneline origin/main | head -2
dated git pull -q --no-rebase --no-edit origin main 2>&1 | head -2
ls | sort | tr '\n' ' '; echo

echo "@@END $n"
