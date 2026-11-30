# Workload (f): node 22 (the official build, glibc): fs, child_process, http on loopback, worker_threads, streams, zlib, crypto.
# The script prints only values that do not vary.
export PATH=/usr/bin:/bin:/opt/node22/bin LC_ALL=C TZ=UTC
W=${1:-/tmp/w}
mkdir -p "$W" && cd "$W" || exit 1
exec 2>&1 </dev/null
cat > "$W/w.js" <<'JSEOF'
"use strict";
const fs = require("fs"), path = require("path"), os = require("os"), cp = require("child_process");
const http = require("http"), zlib = require("zlib"), crypto = require("crypto"), assert = require("assert");
const { Worker, isMainThread, parentPort, workerData } = require("worker_threads");

if (!isMainThread) {
  let s = 0;
  for (let i = 1; i <= workerData.n; i++) s += i;
  parentPort.postMessage({ id: workerData.id, sum: s });
  return;
}

const out = [];
const say = (...a) => console.log(...a);
const section = (n) => say("==", n);

async function main() {
  section("basics");
  say(process.version.slice(0, 3), process.platform, process.arch, typeof process.pid);
  say(JSON.stringify({ b: [1, 2.5, null, true], a: { x: "é" } }), [3, 1, 2].sort().join(), 2 ** 40, 0.1 + 0.2);
  say(crypto.createHash("sha256").update("coal").digest("hex").slice(0, 16), Buffer.from("coal").toString("base64"));
  say(zlib.gunzipSync(zlib.gzipSync("a".repeat(10000))).length, zlib.crc32 ? "crc" : "nocrc");

  section("fs");
  fs.mkdirSync("d/sub", { recursive: true });
  for (let i = 0; i < 5; i++) fs.writeFileSync(`d/sub/f${i}.txt`, "line\n".repeat(i + 1));
  say(fs.readdirSync("d/sub").sort().join(), [0, 1, 2, 3, 4].map(i => fs.statSync(`d/sub/f${i}.txt`).size).join());
  fs.renameSync("d/sub/f0.txt", "d/sub/g0.txt");
  fs.symlinkSync("sub/g0.txt", "d/link");
  say(fs.readlinkSync("d/link"), fs.existsSync("d/sub/g0.txt"), fs.readFileSync("d/link", "utf8").length);
  fs.appendFileSync("d/sub/g0.txt", "more\n");
  say(JSON.stringify(fs.readFileSync("d/sub/g0.txt", "utf8")));
  const fd = fs.openSync("d/bin", "w+");
  fs.writeSync(fd, Buffer.from(Array.from({ length: 4096 }, (_, i) => i & 255)));
  const b = Buffer.alloc(4);
  fs.readSync(fd, b, 0, 4, 100);
  say(b.toString("hex"), fs.fstatSync(fd).size);
  fs.ftruncateSync(fd, 10);
  say(fs.fstatSync(fd).size);
  fs.closeSync(fd);
  fs.cpSync("d", "d2", { recursive: true });
  say(fs.readdirSync("d2", { recursive: true }).sort().join());
  fs.rmSync("d2", { recursive: true });
  say(await fs.promises.readFile("d/sub/f1.txt", "utf8").then(s => s.length));
  const lines = [];
  for await (const l of require("readline").createInterface({ input: fs.createReadStream("d/sub/f4.txt") })) lines.push(l);
  say(lines.length);
  await new Promise(r => fs.createReadStream("d/bin").pipe(zlib.createGzip()).pipe(fs.createWriteStream("d/bin.gz")).on("finish", r));
  say(zlib.gunzipSync(fs.readFileSync("d/bin.gz")).length);

  section("child_process");
  say(cp.execSync("echo hello | tr a-z A-Z").toString().trim());
  say(cp.execFileSync("/bin/sh", ["-c", "echo $0 $1", "x", "y"]).toString().trim());
  const r = cp.spawnSync("sh", ["-c", "cat; exit 3"], { input: "piped\n" });
  say(r.status, r.stdout.toString().trim());
  const kid = cp.spawn(process.execPath, ["-e", "process.stdout.write('from child ' + process.argv.length); process.exit(5)"]);
  let o = "";
  kid.stdout.on("data", d => o += d);
  say(await new Promise(r => kid.on("close", (code) => r(o + " " + code))));
  const f = cp.fork(__filename, ["--child"]);
  say(await new Promise(r => { f.on("message", m => { r(JSON.stringify(m)); f.disconnect(); }); f.send({ ping: 1 }); }));

  section("http");
  const srv = http.createServer((req, res) => {
    let body = "";
    req.on("data", d => body += d);
    req.on("end", () => { res.setHeader("content-type", "text/plain"); res.end(req.method + " " + req.url + " " + body.length); });
  });
  await new Promise(r => srv.listen(0, "127.0.0.1", r));
  const port = srv.address().port;
  const get = (m, p, data) => new Promise((ok, bad) => {
    const q = http.request({ host: "127.0.0.1", port, method: m, path: p }, res => {
      let s = ""; res.on("data", d => s += d); res.on("end", () => ok(res.statusCode + " " + s));
    });
    q.on("error", bad); q.end(data);
  });
  say(await get("GET", "/a"));
  say(await get("POST", "/b?x=1", "z".repeat(100000)));
  say((await Promise.all([1, 2, 3, 4].map(i => get("GET", "/p" + i)))).join(" | "));
  srv.close();

  section("worker_threads");
  const ws = [1, 2, 3].map(id => new Promise((ok, bad) => {
    const w = new Worker(__filename, { workerData: { id, n: id * 1000 } });
    w.on("message", ok); w.on("error", bad);
  }));
  say(JSON.stringify((await Promise.all(ws)).sort((a, b) => a.id - b.id)));
  const sab = new SharedArrayBuffer(8);
  const arr = new Int32Array(sab);
  await new Promise(r => { const w = new Worker("const {workerData}=require('worker_threads');Atomics.add(new Int32Array(workerData),0,41);Atomics.add(new Int32Array(workerData),0,1);", { eval: true, workerData: sab }); w.on("exit", r); });
  say(Atomics.load(arr, 0));
  say("timers", await new Promise(r => { let n = 0; const t = setInterval(() => { if (++n == 3) { clearInterval(t); r(n); } }, 5); }));
}

if (process.argv[2] === "--child") {
  process.on("message", m => process.send({ got: m, pid: typeof process.pid }));
} else {
  main().then(() => say("done"), e => { say("FAILED", e && e.stack || e); process.exitCode = 1; });
}
JSEOF
echo "@@BEGIN"
node "$W/w.js"
echo "@@END $?"
