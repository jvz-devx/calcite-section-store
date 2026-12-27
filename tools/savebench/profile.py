#!/usr/bin/env python3
"""Where a full save's time goes: savebench's round with perf or strace on during the saves only.
  profile.py perf|strace OUTDIR NAME=CALCITE[,PLUGIN]     PERF and STRACE name the tools. Timings under strace are inflated."""
import os, subprocess, sys, types, signal, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import savebench as b
tool, out, spec = sys.argv[1:4]; name, rest = spec.split("=", 1); binary, _, plugin = rest.partition(",")
a = types.SimpleNamespace(base=os.environ["SAVEBENCH_DIR"], place="disk", edit=os.environ.get("EDIT", "one"), keep=False)
if os.environ.get("PLACE") == "memory": a.base = "/dev/shm/savebench"; os.makedirs(a.base, exist_ok=True)
v = dict(name=name, binary=os.path.realpath(binary), plugin=os.path.realpath(plugin) if plugin else None, extra=[], key=b.digest(*[os.path.realpath(f) for f in (binary, plugin) if f]))
os.makedirs(out, exist_ok=True)
if tool == "perf":
    fifo = f"{out}/ctl"
    if os.path.exists(fifo): os.remove(fifo)
    os.mkfifo(fifo); ctl = os.open(fifo, os.O_RDWR)
    pre = [os.environ["PERF"], "record", "-q", "-e", "task-clock:u", "-F", "5000", "-D", "-1", "--control", "fifo:" + fifo, "-o", f"{out}/{name}.data", "--"]
    during = lambda on: (os.write(ctl, b"enable\n" if on else b"disable\n"), time.sleep(.2 if on else 0))
else:
    # As the server's parent, so it needs no privileges. Only the calls named stop, and spans.py keeps those during the saves.
    pre = [os.environ["STRACE"], "-f", "--seccomp-bpf", "-ttt", "-T", "-Y", "-y", "-s", "0", "-e", "trace=fsync,fdatasync,sync_file_range,write,pwrite64,writev,pwritev,pread64,read,openat,rename,ftruncate,fallocate,unlink", "-o", f"{out}/{name}.strace"]
    spans = open(f"{out}/{name}.spans", "w"); during = lambda on: (spans.write(f"{time.time():.6f}\n"), spans.flush())
r = b.one_round(v, a, 25905, pre, during); print(name, [round(x * 1000) for x in r["saves"]], "ms", r["bad"])
