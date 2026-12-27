#!/usr/bin/env python3
"""Times full world saves on a real Calcite server and measures what they leave on disk.

  savebench.py [--rounds 10] [--place disk|memory] [--edit one|many] [--out FILE] NAME=CALCITE[,PLUGIN]...

Each NAME is a server binary, with a storage plugin or, without one, the built-in region files.
Every variant gets its own world: 9,216 chunks of seed 4242, generated once and copied for each round.
The rounds alternate between the variants, in an order that turns around each time. In one round a server
  1. starts, loads 1,024 chunks and stands still (`tick freeze`, `save-off`),
  2. three times changes all 1,024 chunks and runs `save-all flush`, timed from the command to "Saved the game",
  3. stops, and the chunk storage left is measured,
  4. starts again with the files out of the page cache, loads the same chunks, timed, and has each edit checked.
One JSON line per round goes to --out. `savebench.py --table FILE...` prints medians.
SAVEBENCH_EULA and SAVEBENCH_CACHE name the eula.txt and server cache to copy; SAVEBENCH_DIR where worlds go.
"""
import argparse, hashlib, json, os, re, shutil, statistics, subprocess, sys, threading, time

SEED, RADIUS, EDITS, SIDE = 4242, 768, 3, 32
E = os.environ

def digest(*paths):
    h = hashlib.sha256()
    for p in paths:
        with open(p, "rb") as f:
            for part in iter(lambda: f.read(1 << 20), b""): h.update(part)
    return h.hexdigest()[:12]

def copy_tree(a, b): subprocess.run(["cp", "-a", "--reflink=auto", a, b], check=True)

class Server:
    def __init__(self, root, binary, pre=()):
        self.lines, self.root = [], root
        self.p = subprocess.Popen([*pre, binary], cwd=root, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        threading.Thread(target=self.read, daemon=True).start()
        self.wait(r"Done \(", 90)
    def read(self):
        for l in self.p.stdout: self.lines.append((time.perf_counter(), l.rstrip()))
    def say(self, *commands):
        self.p.stdin.write("".join(c + "\n" for c in commands)); self.p.stdin.flush()
    def wait(self, pattern, limit, since=0):
        """When a line matching came in: the reader's own clock, so polling here costs no precision."""
        end, i, rx = time.time() + limit, since, re.compile(pattern)
        while time.time() < end:
            while i < len(self.lines):
                if rx.search(self.lines[i][1]): return self.lines[i][0]
                i += 1
            if self.p.poll() is not None: break
            time.sleep(.005)
        raise RuntimeError(f"no {pattern!r}; last lines: " + " / ".join(l for _, l in self.lines[-5:]))
    def timed(self, pattern, limit, *commands):
        n, t = len(self.lines), time.perf_counter()
        self.say(*commands)
        return self.wait(pattern, limit, n) - t
    def stop(self):
        t = time.perf_counter(); self.say("stop"); self.p.wait(120)
        if self.p.returncode: raise RuntimeError(f"stopped with {self.p.returncode}: {self.lines[-3:]}")
        return time.perf_counter() - t

def settings(root, plugin, port, extra):
    os.makedirs(root + "/plugins")
    shutil.copy(E["SAVEBENCH_EULA"], root + "/eula.txt"); copy_tree(E["SAVEBENCH_CACHE"], root + "/cache")
    with open(root + "/server.properties", "w") as f:
        f.write(f"server-port={port}\nserver-ip=127.0.0.1\nonline-mode=false\nlevel-seed={SEED}\nlevel-name=world\npause-when-empty-seconds=0\nview-distance=12\nsimulation-distance=6\n")
    with open(root + "/calcite.properties", "w") as f:
        f.write("heartbeat=false\nauto-update=off\nseed-protection=false\n" + "".join(x + "\n" for x in extra))
    if plugin:
        shutil.copy(plugin, root + "/plugins/")
        with open(root + "/plugins/capabilities.toml", "w") as f: f.write('[plugins.section_store]\ngrant = ["providers", "dynamic_worlds"]\n')
        os.makedirs(root + "/world/storage")
        with open(root + "/world/storage/pin.txt", "w") as f: f.write("calcite storage pin\nformat=1\nprovider=section_store\nprovider-format=3\nworld=" + "5a" * 16 + "\n")

def sizes(root):
    """Chunk storage (chunks, entities, points of interest; what region folders or the provider hold), and all of world/."""
    chunks = chunks_disk = total = 0
    for a, _, fs in os.walk(root + "/world"):
        for f in fs:
            st = os.stat(os.path.join(a, f)); total += st.st_size
            if re.search(r"/(region|entities|poi|section_store)(/|$)", a): chunks += st.st_size; chunks_disk += st.st_blocks * 512
    return dict(chunks_mb=chunks / 1e6, chunks_disk_mb=chunks_disk / 1e6, world_mb=total / 1e6)

def cold(root):
    os.sync()
    for a, _, fs in os.walk(root + "/world"):
        for f in fs:
            fd = os.open(os.path.join(a, f), os.O_RDONLY); os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED); os.close(fd)

def forced():
    half = SIDE // 2
    return [f"forceload add {x*16} {z*16} {x*16+127} {z*16+127}" for x in range(-half, half, 8) for z in range(-half, half, 8)]

def places(r):
    half = SIDE // 2
    for x in range(-half, half):
        for z in range(-half, half): yield x * 16 + 3 + r, 40 + r, z * 16 + 5

def edits(kind, r):
    for x, y, z in places(r):
        yield f"setblock {x} {y} {z} minecraft:gold_block"
        if kind == "many":  # what building and digging leave: a wall, a hole and a chest, in three sections
            yield f"fill {x-1} {60+4*r} {z-2} {x+3} {62+4*r} {z-2} minecraft:oak_planks"
            yield f"fill {x-2} {20+4*r} {z} {x+2} {22+4*r} {z+4} minecraft:air"
            yield f'setblock {x+4} {44+r} {z+3} minecraft:chest{{Items:[{{Slot:0b,id:"minecraft:bread",count:{(x*31+z*17+r)%64+1}}}]}}'

def template(v, base, port):
    at = f"{E.get('SAVEBENCH_DIR', base)}/worlds/{v['key']}"
    if os.path.exists(at + "/ok"): return at
    shutil.rmtree(at, ignore_errors=True); os.makedirs(os.path.dirname(at), exist_ok=True); os.makedirs(at)
    settings(at, v["plugin"], port, v["extra"]); s = Server(at, v["binary"])
    try:
        n = len(s.lines); s.say("pregen shape square", f"pregen radius {RADIUS}", "pregen start")
        s.wait(r"(?i)pregen.*(finished|complete|done)|generated in", 400, n)
        s.timed(r"Saved the game", 120, "save-all flush"); time.sleep(3); s.stop()
    finally: s.p.kill()
    shutil.rmtree(at + "/logs", ignore_errors=True)
    json.dump(sizes(at), open(at + "/ok", "w")); os.sync()
    return at

def one_round(v, a, port, pre=(), during=None):
    root = f"{a.base}/run-{port}"; shutil.rmtree(root, ignore_errors=True)
    copy_tree(template(v, a.base, port), root); os.sync()
    out = dict(name=v["name"], key=v["key"], place=a.place, edit=a.edit, saves=[])
    s = Server(root, v["binary"], pre)
    try:
        s.say("save-off", "gamerule max_block_modifications 200000")
        s.timed("LOADED", 120, *forced(), "say LOADED"); time.sleep(3)
        s.say("tick freeze"); s.timed("Saved the game", 60, "save-all flush")
        for r in range(EDITS):
            s.timed(f"EDITED{r}", 60, *edits(a.edit, r), f"say EDITED{r}")
            os.sync(); time.sleep(1)
            if during: during(True)
            out["saves"].append(s.timed("Saved the game", 60, "save-all flush"))
            if during: during(False)
        time.sleep(3); out["stop"] = s.stop()
    finally: s.p.kill(); out["bad"] = [l[:200] for _, l in s.lines if re.search(r"ERROR|failed|refused|corrupt", l)][:5]
    os.sync(); out.update(sizes(root)); cold(root)
    s = Server(root, v["binary"])
    try:
        # the start itself loads forced chunks, so what counts is start to all loaded
        checks = [f"execute if block {x} {y} {z} minecraft:gold_block run say OK" for r in range(EDITS) for x, y, z in places(r)]
        t = s.lines[0][0]; n = len(s.lines); s.say(*forced(), "say LOADED"); out["load"] = s.wait("LOADED", 120, n) - t
        n = len(s.lines); s.timed("CHECKED", 60, *checks, "say CHECKED")
        out["edits_back"] = sum(1 for _, l in s.lines[n:] if l.endswith("OK")); s.stop()
    finally: s.p.kill()
    out["ok"] = out["edits_back"] == EDITS * SIDE * SIDE
    if not a.keep: shutil.rmtree(root, ignore_errors=True)
    return out

def table(rows):
    med = statistics.median; names = list(dict.fromkeys(r["name"] for r in rows)); base = None
    print("| variant | rounds | save (ms) | middle half | vs first | chunk storage (MB) | vs first | load (s) | stop (s) | edits back |\n|---|---|---|---|---|---|---|---|---|---|")
    for n in names:
        rs = [r for r in rows if r["name"] == n]; saves = sorted(x * 1000 for r in rs for x in r["saves"]); m = med(saves); mb = med(r["chunks_mb"] for r in rs)
        base = base or (m, mb); q = statistics.quantiles(saves, n=4)
        print(f"| {n} | {len(rs)} | {m:.0f} | {q[0]:.0f}–{q[2]:.0f} | {base[0]/m:.2f}x faster | {mb:.1f} | {base[1]/mb:.2f}x smaller | {med(r['load'] for r in rs):.2f} | {med(r['stop'] for r in rs):.2f} | {'all' if all(r['ok'] for r in rs) else 'MISSING'} |")

def main():
    p = argparse.ArgumentParser(); p.add_argument("--rounds", type=int, default=10); p.add_argument("--place", choices=["disk", "memory"], default="disk")
    p.add_argument("--edit", choices=["one", "many"], default="one"); p.add_argument("--out"); p.add_argument("--port", type=int, default=25901)
    p.add_argument("--keep", action="store_true"); p.add_argument("--set", action="append", default=[], help="NAME:key=value for calcite.properties")
    p.add_argument("--table", nargs="+"); p.add_argument("variants", nargs="*"); a = p.parse_args()
    if a.table: return table([json.loads(l) for f in a.table for l in open(f)])
    a.base = "/dev/shm/savebench" if a.place == "memory" else E["SAVEBENCH_DIR"]; os.makedirs(a.base, exist_ok=True)
    vs = []
    for x in a.variants:
        name, rest = x.split("=", 1); binary, _, plugin = rest.partition(","); extra = [s.split(":", 1)[1] for s in a.set if s.startswith(name + ":")]
        key = digest(*[os.path.realpath(f) for f in (binary, plugin) if f]) + ("-" + hashlib.sha256("\n".join(extra).encode()).hexdigest()[:6] if extra else "")
        vs.append(dict(name=name, binary=os.path.realpath(binary), plugin=os.path.realpath(plugin) if plugin else None, extra=extra, key=key))
    for v in vs: template(v, a.base, a.port)
    rows = []
    for i in range(a.rounds):
        for v in (vs if i % 2 == 0 else vs[::-1]):
            r = one_round(v, a, a.port); rows.append(r)
            print(f"round {i+1} {v['name']}: saves {[round(x*1000) for x in r['saves']]} ms, {r['chunks_mb']:.1f} MB, load {r['load']:.2f} s, edits {r['edits_back']}, {r['bad'] or 'clean'}", flush=True)
            if a.out: open(a.out, "a").write(json.dumps(r) + "\n")
    rows.sort(key=lambda r: [v["name"] for v in vs].index(r["name"])); table(rows)

if __name__ == "__main__": main()
