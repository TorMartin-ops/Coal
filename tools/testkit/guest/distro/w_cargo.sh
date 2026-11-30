# Workload (g): cargo build --offline of a small crate (a library module, a path dependency, threads, integration with cc as the
# linker), run, and cargo test. The toolchain is the host's rustup toolchain at its own path.
R=/root/.rustup/toolchains/stable-x86_64-unknown-linux-gnu
export PATH=$R/bin:/usr/bin:/bin LC_ALL=C TZ=UTC HOME=/tmp/home CARGO_HOME=/tmp/home/.cargo CARGO_TERM_COLOR=never CARGO_INCREMENTAL=0
export CARGO_BUILD_JOBS=2 RUSTUP_TOOLCHAIN= RUST_BACKTRACE=0 RUSTFLAGS="-Clink-arg=-fuse-ld=bfd"
W=${1:-/tmp/w}
mkdir -p "$W" /tmp/home && cd "$W" || exit 1
exec 2>&1 </dev/null
mkdir -p app/src dep/src
cat > dep/Cargo.toml <<'EOF2'
[package]
name = "dep"
version = "0.2.0"
edition = "2021"
EOF2
cat > dep/src/lib.rs <<'EOF2'
pub fn fib(n: u64) -> u64 { if n < 2 { n } else { fib(n - 1) + fib(n - 2) } }
#[cfg(test)]
mod tests { #[test] fn small() { assert_eq!(super::fib(10), 55); } }
EOF2
cat > app/Cargo.toml <<'EOF2'
[package]
name = "app"
version = "0.1.0"
edition = "2021"

[dependencies]
dep = { path = "../dep" }
EOF2
cat > app/src/util.rs <<'EOF2'
use std::collections::BTreeMap;
pub fn histogram(s: &str) -> BTreeMap<char, usize> {
    let mut m = BTreeMap::new();
    for c in s.chars().filter(|c| c.is_alphabetic()) { *m.entry(c).or_insert(0) += 1; }
    m
}
EOF2
cat > app/src/main.rs <<'EOF2'
mod util;
use std::sync::{Arc, Mutex};
use std::thread;

fn main() {
    println!("fib(20) = {}", dep::fib(20));
    println!("{:?}", util::histogram("mississippi"));
    let total = Arc::new(Mutex::new(0u64));
    let hs: Vec<_> = (1..=4u64).map(|i| { let t = Arc::clone(&total); thread::spawn(move || { *t.lock().unwrap() += i * 100; }) }).collect();
    for h in hs { h.join().unwrap(); }
    println!("threads: {}", total.lock().unwrap());
    let v: Vec<String> = std::env::args().skip(1).collect();
    println!("args: {:?}", v);
    std::fs::write("out.txt", "written\n").unwrap();
    println!("file: {:?}", std::fs::read_to_string("out.txt").unwrap());
}

#[cfg(test)]
mod tests {
    #[test] fn hist() { assert_eq!(super::util::histogram("aab")[&'a'], 2); }
}
EOF2
echo "@@BEGIN"
cd app
cargo build --offline -q 2>&1
echo "build $?"
./target/debug/app one two
cargo test --offline -q 2>&1 | grep -E "^test result|running" | sed 's/finished in [0-9.]*s/finished/'
echo "@@END $?"
