#!/bin/sh
# A verdict that somebody else can compute again, and what flips it. Needs a build of Coal, QEMU, git and e2fsprogs.
#   sh tools/coal-gateway/examples/verdict_demo.sh [BUILD_DIR]
set -eu
[ $# -eq 0 ] || export COAL_BUILD_DIR="$1"
coal="$(cd "$(dirname "$0")/../../.." && pwd)/tools/coal"
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
say() { printf '\n== %s\n' "$*"; }
save() { git -C "$1" add -A && git -C "$1" -c user.name=demo -c user.email=demo@example.org commit -qm "$2"; }

export COAL_RECEIPT_DIR="$d/receipts"
test='python3 -m unittest -v'
git init -q "$d/shop"
cat >"$d/shop/price.py" <<'EOF'
def total(items):
    return sum(items)


def shipping(weight):
    return 5 if weight < 10 else 9


def with_vat(amount):
    return amount * 125 // 100
EOF
printf 'def label(name):\n    return name.title()\n' >"$d/shop/label.py"
cat >"$d/shop/test_price.py" <<'EOF'
import unittest

import price


class Price(unittest.TestCase):
    def test_vat(self):
        self.assertEqual(price.with_vat(200), 250)
EOF
save "$d/shop" "works"
sed -i 's/return sum(items)/return sum(list(items))/; s/weight < 10/weight <= 9/; s/125/120/' "$d/shop/price.py"
sed -i 's/title/capitalize/' "$d/shop/label.py"
save "$d/shop" "a refactoring that also breaks something"

say "1. The author: one verdict on two commits, and a receipt of about 1.5 KB"
"$coal" verdict --base "$d/shop@HEAD" --tree "$d/shop@HEAD~1" -o "$d/receipt.json" "$test"

say "2. Somebody else, with a clone of their own"
git clone -q "$d/shop" "$d/clone"
"$coal" verify "$d/receipt.json" --base "$d/clone@HEAD" --tree "$d/clone@HEAD~1"

say "3. The same receipt with one exit code edited"
sed 's/"exit_code": 1/"exit_code": 0/' "$d/receipt.json" >"$d/edited.json"
if "$coal" verify "$d/edited.json" --base "$d/clone@HEAD" --tree "$d/clone@HEAD~1"; then echo "NOT NOTICED"; exit 1; fi

say "4. Two files changed in four places. Which change broke it?"
"$coal" why --quiet --fails "$d/clone@HEAD" --passes "$d/clone@HEAD~1" "$test"
