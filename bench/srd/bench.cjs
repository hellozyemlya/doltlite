"use strict"
// Benchmarks DoltLite the way srd uses it: one connection per worker thread, an
// entity table with a UUID key and a secondary index, branches, tags and GC.
//
//   DL=/path/to/doltlite-node node bench/srd/bench.cjs <disk|ram|conc|ops|all> [--rows N] [--dir D]
//
// DL is the Node binding to load (default: @dolthub/doltlite). Prints one JSON
// object per measurement on stdout.

const { Worker, isMainThread, workerData, parentPort } = require("node:worker_threads")
const fs = require("node:fs")
const os = require("node:os")
const path = require("node:path")
const crypto = require("node:crypto")
const { execFileSync } = require("node:child_process")

const DL = process.env.DL || "@dolthub/doltlite"
const { DatabaseSync } = require(DL)

const args = process.argv.slice(2)
const opt = (name, dflt) => {
  const i = args.indexOf(`--${name}`)
  return i >= 0 ? args[i + 1] : dflt
}
const ROWS = Number(opt("rows", 100_000))
const DIR = opt("dir", fs.mkdtempSync(path.join(os.tmpdir(), "srd-bench-")))
const SECONDS = Number(opt("seconds", 3))

const out = (o) => console.log(JSON.stringify(o))
const mib = (b) => +(b / 1048576).toFixed(2)
const dirBytes = (d) =>
  fs.readdirSync(d).reduce((s, f) => {
    const st = fs.statSync(path.join(d, f))
    return s + (st.isFile() ? st.size : 0)
  }, 0)
const rss = () => process.memoryUsage().rss
const q = (db, sql, ...v) => db.prepare(sql).all(...v)
const one = (db, sql, ...v) => db.prepare(sql).get(...v)
const pct = (a, p) => {
  if (!a.length) return null
  const s = [...a].sort((x, y) => x - y)
  return +s[Math.min(s.length - 1, Math.floor(s.length * p))].toFixed(3)
}
const time = (fn) => {
  const t = performance.now()
  const r = fn()
  return [performance.now() - t, r]
}

const SCHEMA = `
  CREATE TABLE e_item (
    id varchar(36) PRIMARY KEY,
    name varchar(255) NOT NULL,
    n integer NOT NULL,
    created_at varchar(27) NOT NULL,
    payload text
  );
  CREATE INDEX ix_e_item_name ON e_item (name);
  CREATE TABLE _srd_settings (setting varchar(255) PRIMARY KEY, value text NOT NULL);
  INSERT INTO dolt_ignore VALUES ('_srd_settings', 1);
`
const row = (i) => [
  crypto.randomUUID(),
  `item-${String(i).padStart(8, "0")}`,
  i,
  new Date(1_700_000_000_000 + i * 1000).toISOString(),
  crypto.randomBytes(75).toString("base64"),
]

function load(file, rows) {
  const db = new DatabaseSync(file)
  db.exec(SCHEMA)
  const ins = db.prepare("INSERT INTO e_item VALUES (?,?,?,?,?)")
  const ids = []
  const [ms] = time(() => {
    for (let k = 0; k < rows; k += 5000) {
      db.exec("BEGIN")
      for (let i = k; i < Math.min(rows, k + 5000); i++) {
        const r = row(i)
        ids.push(r[0])
        ins.run(...r)
      }
      db.exec("COMMIT")
    }
  })
  const [commitMs] = time(() => q(db, "SELECT dolt_commit('-Am','load')"))
  return { db, ids, loadMs: ms, commitMs }
}

function fresh(name) {
  const d = path.join(DIR, name)
  fs.rmSync(d, { recursive: true, force: true })
  fs.mkdirSync(d, { recursive: true })
  return [d, path.join(d, "srd.db")]
}

// ── Disk: what a branch, a tag and a change on a branch cost ────────────────

function disk() {
  const [d, file] = fresh("disk")
  const { db, ids, loadMs, commitMs } = load(file, ROWS)
  const size = () => dirBytes(d)
  // What a step keeps: garbage collected first, so working sets and replaced
  // nodes don't count, and the file is exactly its live chunks.
  const kept = () => { q(db, "SELECT dolt_gc()"); return dirBytes(d) }
  out({ bench: "disk", step: "loaded", rows: ROWS, loadMs: Math.round(loadMs), commitMs: +commitMs.toFixed(1), mib: mib(size()) })
  const base = kept()
  out({ bench: "disk", step: "after gc", mib: mib(base), bytesPerRow: Math.round(base / ROWS) })

  const [brMs] = time(() => { for (let i = 0; i < 100; i++) q(db, "SELECT dolt_branch(?)", `b${i}`) })
  out({ bench: "disk", step: "100 branches", msEach: +(brMs / 100).toFixed(2), keptBytes: kept() - base })
  let at = kept()
  const [tgMs] = time(() => { for (let i = 0; i < 100; i++) q(db, "SELECT dolt_tag(?, 'HEAD', '-m', ?)", `srd/t${i}`, `schema_version=${i}`) })
  out({ bench: "disk", step: "100 tags", msEach: +(tgMs / 100).toFixed(2), keptBytes: kept() - at })

  // Changes on one branch, committed: the delta per change size.
  const b = new DatabaseSync(`${file}/b0`)
  const upd = b.prepare("UPDATE e_item SET n = n + 1, payload = ? WHERE id = ?")
  for (const k of [1, 10, 100, 1000, 10000]) {
    if (k > ROWS) break
    at = kept()
    const raw = size()
    b.exec("BEGIN")
    for (let i = 0; i < k; i++) upd.run(crypto.randomBytes(75).toString("base64"), ids[(i * 7919) % ids.length])
    b.exec("COMMIT")
    const uncommitted = kept() - at
    const [cms] = time(() => q(b, "SELECT dolt_commit('-Am', ?)", `update ${k}`))
    const grew = size() - raw
    const k2 = kept() - at
    out({ bench: "disk", step: `branch commit, ${k} scattered updates`, uncommittedKeptBytes: uncommitted, committedKeptBytes: k2, keptBytesPerRow: Math.round(k2 / k), fileGrewBytes: grew, commitMs: +cms.toFixed(1) })
  }
  // Inserts at the end of the key order, as a branch of new entities.
  at = kept()
  const ins = b.prepare("INSERT INTO e_item VALUES (?,?,?,?,?)")
  b.exec("BEGIN")
  for (let i = 0; i < 1000; i++) ins.run(...row(ROWS + i))
  b.exec("COMMIT")
  q(b, "SELECT dolt_commit('-Am','inserts')")
  out({ bench: "disk", step: "branch commit, 1000 inserts", committedKeptBytes: kept() - at, keptBytesPerRow: Math.round((kept() - at) / 1000) })
  b.close()

  // Ten branches, each with 100 changes: what a set of open projects costs.
  at = kept()
  for (let j = 1; j <= 10; j++) {
    const c = new DatabaseSync(`${file}/b${j}`)
    const u = c.prepare("UPDATE e_item SET n = n + 1 WHERE id = ?")
    c.exec("BEGIN")
    for (let i = 0; i < 100; i++) u.run(ids[(i * 104729 + j * 31) % ids.length])
    c.exec("COMMIT")
    q(c, "SELECT dolt_commit('-Am','work')")
    c.close()
  }
  out({ bench: "disk", step: "10 branches × 100 updates, committed", keptBytes: kept() - at })

  // A branch reset to main, as srd resets the dev branch, then the space back.
  const [rsMs] = time(() => {
    const c = new DatabaseSync(`${file}/b1`)
    q(c, "SELECT dolt_reset('--hard','main')")
    c.close()
  })
  out({ bench: "disk", step: "reset --hard a branch to main", ms: +rsMs.toFixed(1) })
  at = size()
  for (let i = 1; i < 100; i++) q(db, "SELECT dolt_branch('-D', ?)", `b${i}`)
  for (let i = 0; i < 100; i++) q(db, "SELECT dolt_tag('-d', ?)", `srd/t${i}`)
  const [gcMs, r] = time(() => one(db, "SELECT dolt_gc() AS r").r)
  out({ bench: "disk", step: "drop 99 branches and 100 tags, gc", gcMs: Math.round(gcMs), result: r, mibBefore: mib(at), mibAfter: mib(size()) })
  db.close()
}

// ── RAM: connections, worker threads, cache size ────────────────────────────

const WORKER = `
const { parentPort, workerData } = require("node:worker_threads")
const { DatabaseSync } = require(workerData.DL)
const db = new DatabaseSync(workerData.file)
if (workerData.cacheKiB) db.exec("PRAGMA cache_size = -" + workerData.cacheKiB)
db.exec("PRAGMA busy_timeout = 10000")
parentPort.postMessage({ ready: true })
parentPort.on("message", (m) => {
  if (m.scan) {
    db.prepare("SELECT count(*), sum(length(payload)) FROM e_item").get()
    db.prepare("SELECT count(*) FROM e_item WHERE name > 'item-0005'").get()
    parentPort.postMessage({ scanned: true })
  } else if (m.close) {
    db.close()
    parentPort.postMessage({ closed: true })
  }
})
`

async function spawnWorkers(n, file, cacheKiB) {
  const ws = []
  for (let i = 0; i < n; i++) {
    const w = new Worker(WORKER, { eval: true, workerData: { DL: require.resolve(DL), file, cacheKiB } })
    await new Promise((r) => w.once("message", r))
    ws.push(w)
  }
  return ws
}
const ask = (w, m) => new Promise((r) => { w.once("message", r); w.postMessage(m) })

async function ram() {
  const [, file] = fresh("ram")
  const { db } = load(file, ROWS)
  db.close()
  global.gc?.()
  const base = rss()
  out({ bench: "ram", step: "process, no connection", rssMiB: mib(base) })

  // Connections on the main thread: the engine's own cost per connection.
  for (const n of [1, 6, 16, 64]) {
    const before = rss()
    const conns = []
    for (let i = 0; i < n; i++) conns.push(new DatabaseSync(file))
    const opened = rss()
    for (const c of conns.slice(0, Math.min(n, 6))) c.prepare("SELECT count(*), sum(length(payload)) FROM e_item").get()
    const scanned = rss()
    out({ bench: "ram", step: `${n} connections, one thread`, openMiBEach: +((opened - before) / n / 1048576).toFixed(2), afterScanOf6MiB: mib(scanned - before) })
    for (const c of conns) c.close()
  }
  // As srd runs them: one worker thread per connection, then a full scan on each.
  for (const [n, cacheKiB] of [[6, 0], [6, 16384], [6, 4096], [16, 0], [16, 4096]]) {
    global.gc?.()
    const before = rss()
    const ws = await spawnWorkers(n, file, cacheKiB)
    const opened = rss()
    await Promise.all(ws.map((w) => ask(w, { scan: true })))
    const scanned = rss()
    out({ bench: "ram", step: `${n} workers, cache ${cacheKiB ? cacheKiB / 1024 + " MiB" : "64 MiB (default)"}`, openedMiB: mib(opened - before), afterFullScanMiB: mib(scanned - before), perWorkerMiB: +((scanned - before) / n / 1048576).toFixed(1) })
    await Promise.all(ws.map((w) => ask(w, { close: true })))
    await Promise.all(ws.map((w) => w.terminate()))
  }

  // How many connections one process can hold, and what each takes to open.
  const conns = []
  let err = null
  const t = performance.now()
  try {
    for (let i = 0; i < 2000; i++) conns.push(new DatabaseSync(file))
  } catch (e) {
    err = e.message
  }
  const ms = (performance.now() - t) / Math.max(1, conns.length)
  let fds = null
  try {
    fds = execFileSync("lsof", ["-p", String(process.pid)], { maxBuffer: 64 << 20 }).toString().split("\n").filter((l) => l.includes("srd.db")).length
  } catch {}
  out({ bench: "ram", step: "open many connections", opened: conns.length, error: err, msPerOpen: +ms.toFixed(3), fdsOnFile: fds, fdsEach: fds ? +(fds / conns.length).toFixed(2) : null, rssMiB: mib(rss()) })
  for (const c of conns) c.close()
}

// ── Concurrency: readers and writers, each a worker with its own connection ──

const LOAD = `
const { parentPort, workerData } = require("node:worker_threads")
const { DatabaseSync } = require(workerData.DL)
const db = new DatabaseSync(workerData.file)
db.exec("PRAGMA busy_timeout = 10000")
const ids = workerData.ids
const lat = []
let n = 0, busy = 0, errors = 0
const get = db.prepare("SELECT * FROM e_item WHERE id = ?")
const range = db.prepare("SELECT id, name FROM e_item WHERE name >= ? ORDER BY name LIMIT 50")
const agg = db.prepare("SELECT n % 10 AS k, count(*) AS c, max(created_at) FROM e_item GROUP BY 1")
const ins = db.prepare("INSERT INTO e_item VALUES (?,?,?,?,?)")
const upd = db.prepare("UPDATE e_item SET n = n + 1 WHERE id = ?")
let seed = workerData.seed
const rnd = () => (seed = (seed * 1103515245 + 12345) & 0x7fffffff)
const lock = workerData.lock
const acquire = () => { if (lock) while (Atomics.compareExchange(lock, 0, 0, 1) !== 0) Atomics.wait(lock, 0, 1) }
const release = () => { if (lock) { Atomics.store(lock, 0, 0); Atomics.notify(lock, 0, 1) } }
parentPort.once("message", () => {
  const end = Date.now() + workerData.ms
  while (Date.now() < end) {
    const t = performance.now()
    try {
      switch (workerData.kind) {
        case "point": get.get(ids[rnd() % ids.length]); break
        case "range": range.all("item-" + String(rnd() % workerData.rows).padStart(8, "0")); break
        case "agg": agg.all(); break
        case "insert":
          acquire()
          try {
            db.exec("BEGIN IMMEDIATE")
            ins.run(crypto.randomUUID(), "w" + workerData.seed + "-" + n, n, new Date().toISOString(), "x")
            db.exec("COMMIT")
          } finally { release() }
          break
        case "update":
          acquire()
          try {
            db.exec("BEGIN IMMEDIATE")
            for (let i = 0; i < 10; i++) upd.run(ids[rnd() % ids.length])
            db.exec("COMMIT")
          } finally { release() }
          break
      }
      n++
      lat.push(performance.now() - t)
    } catch (e) {
      if (/locked|busy/i.test(e.message)) busy++; else errors++
      try { db.exec("ROLLBACK") } catch {}
    }
  }
  lat.sort((a, b) => a - b)
  const p = (x) => lat.length ? +lat[Math.min(lat.length - 1, Math.floor(lat.length * x))].toFixed(3) : null
  parentPort.postMessage({ n, busy, errors, p50: p(0.5), p99: p(0.99), max: p(1) })
  db.close()
})
parentPort.postMessage("ready")
`

async function runLoad(file, ids, mix, ms, serialize = false) {
  const workers = []
  const lock = serialize ? new Int32Array(new SharedArrayBuffer(4)) : null
  let seed = 1
  for (const [kind, count, branch] of mix) {
    for (let i = 0; i < count; i++) {
      const w = new Worker(`const crypto = require("node:crypto");\n${LOAD}`, {
        eval: true,
        workerData: { DL: require.resolve(DL), file: branch ? `${file}/${branch}${i}` : file, ids, kind, ms, seed: seed++, rows: ROWS, lock },
      })
      await new Promise((r) => w.once("message", r))
      workers.push([kind, w])
    }
  }
  const results = await Promise.all(workers.map(([kind, w]) => new Promise((r) => { w.once("message", (m) => r({ kind, ...m })); w.postMessage("go") })))
  await Promise.all(workers.map(([, w]) => w.terminate()))
  const by = {}
  for (const r of results) {
    const a = (by[r.kind] ??= { workers: 0, ops: 0, busy: 0, errors: 0, p50: [], p99: [], max: 0 })
    a.workers++
    a.ops += r.n
    a.busy += r.busy
    a.errors += r.errors
    if (r.p50 !== null) { a.p50.push(r.p50); a.p99.push(r.p99) }
    a.max = Math.max(a.max, r.max ?? 0)
  }
  return Object.fromEntries(Object.entries(by).map(([k, a]) => [k, {
    workers: a.workers, opsPerSec: Math.round(a.ops / (ms / 1000)), busy: a.busy, errors: a.errors,
    p50ms: +(a.p50.reduce((s, x) => s + x, 0) / Math.max(1, a.p50.length)).toFixed(3),
    p99ms: +Math.max(0, ...a.p99).toFixed(3), maxMs: +a.max.toFixed(1),
  }]))
}

async function conc() {
  const [, file] = fresh("conc")
  const { db, ids } = load(file, ROWS)
  for (let i = 0; i < 8; i++) q(db, "SELECT dolt_branch(?)", `p${i}`)
  db.close()
  const ms = SECONDS * 1000
  const sample = ids.filter((_, i) => i % 7 === 0)
  for (const kind of ["point", "range", "agg"]) {
    for (const n of [1, 2, 4, 8, 16]) {
      out({ bench: "conc", load: `${n} × ${kind} readers`, ...(await runLoad(file, sample, [[kind, n]], ms)) })
    }
  }
  for (const kind of ["insert", "update"]) {
    for (const n of [1, 2, 4, 8]) {
      out({ bench: "conc", load: `${n} × ${kind} writers, busy handler`, ...(await runLoad(file, sample, [[kind, n]], ms)) })
      if (n > 1) out({ bench: "conc", load: `${n} × ${kind} writers, in-process writer queue (srd)`, ...(await runLoad(file, sample, [[kind, n]], ms, true)) })
    }
  }
  out({ bench: "conc", load: "8 point readers + 1 update writer", ...(await runLoad(file, sample, [["point", 8], ["update", 1]], ms)) })
  out({ bench: "conc", load: "4 range + 4 agg readers + 2 insert writers (srd queue)", ...(await runLoad(file, sample, [["range", 4], ["agg", 4], ["insert", 2]], ms, true)) })
  try {
    out({ bench: "conc", load: "4 update writers, each on its own branch (srd queue)", ...(await runLoad(file, sample, [["update", 4, "p"]], ms, true)) })
  } catch (e) {
    out({ bench: "conc", load: "4 update writers, each on its own branch (srd queue)", error: e.message })
  }
}

// ── Version-control operations srd makes ────────────────────────────────────

function ops() {
  const [, file] = fresh("ops")
  const { db, ids } = load(file, ROWS)
  const rep = (label, n, fn) => {
    const xs = []
    for (let i = 0; i < n; i++) xs.push(time(() => fn(i))[0])
    out({ bench: "ops", op: label, n, p50ms: pct(xs, 0.5), maxMs: +Math.max(...xs).toFixed(2) })
  }
  const upd = db.prepare("UPDATE e_item SET n = n + 1 WHERE id = ?")
  rep("dolt_commit after 1 update", 20, (i) => { upd.run(ids[i]); q(db, "SELECT dolt_commit('-Am','c')") })
  rep("dolt_commit after 100 updates", 10, (i) => { db.exec("BEGIN"); for (let k = 0; k < 100; k++) upd.run(ids[(i * 100 + k) * 13 % ids.length]); db.exec("COMMIT"); q(db, "SELECT dolt_commit('-Am','c')") })
  rep("checkpoint: commit + tag", 20, (i) => { upd.run(ids[i + 50]); q(db, "SELECT dolt_commit('-Am','c')"); q(db, "SELECT dolt_tag(?, 'HEAD', '-m', 'schema_version=1')", `srd/c${i}`) })
  rep("dolt_branch", 20, (i) => q(db, "SELECT dolt_branch(?)", `o${i}`))
  rep("open a connection on a branch", 20, (i) => new DatabaseSync(`${file}/o${i}`).close())
  rep("open a tag detached, first read", 20, (i) => { const c = new DatabaseSync(`${file}/srd/c${i}`); c.prepare("SELECT count(*) FROM e_item").get(); c.close() })
  rep("ATTACH a branch, read, DETACH", 20, (i) => { db.exec(`ATTACH '${file}/o${i}' AS x`); db.prepare("SELECT count(*) FROM x.e_item").get(); db.exec("DETACH x") })
  rep("dolt_at_e_item(tag) point read", 20, (i) => db.prepare("SELECT n FROM dolt_at_e_item(?) WHERE id = ?").get(`srd/c${i}`, ids[i]))
  rep("dolt_diff_e_item between tags (summary count)", 10, (i) => db.prepare("SELECT count(*) FROM dolt_diff_e_item(?)").get(`srd/c${i}..srd/c${i + 9}`))
  rep("reset --hard a branch to main", 10, (i) => { const c = new DatabaseSync(`${file}/o${i}`); q(c, "SELECT dolt_reset('--hard','main')"); c.close() })
  rep("dolt_branch -D", 20, (i) => q(db, "SELECT dolt_branch('-D', ?)", `o${i}`))
  const [g1] = time(() => q(db, "SELECT dolt_gc()"))
  const [g2] = time(() => q(db, "SELECT dolt_gc('--concurrent')"))
  out({ bench: "ops", op: "dolt_gc on an idle store", plainMs: Math.round(g1), concurrentMs: Math.round(g2) })
  db.close()
}

async function main() {
  const which = args[0] || "all"
  out({ bench: "env", binding: DL, version: (() => { const d = new DatabaseSync(":memory:"); const v = one(d, "SELECT dolt_version() AS v").v; d.close(); return v })(), rows: ROWS, dir: DIR, node: process.version, cpu: os.cpus()[0].model, cores: os.cpus().length })
  if (which === "disk" || which === "all") disk()
  if (which === "ram" || which === "all") await ram()
  if (which === "conc" || which === "all") await conc()
  if (which === "ops" || which === "all") ops()
}

if (isMainThread) main().catch((e) => { console.error(e); process.exit(1) })
