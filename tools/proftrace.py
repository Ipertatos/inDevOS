#!/usr/bin/env python3
"""Turn a "prof dump" / "prof cap" serial log into profile files.

  tools/proftrace.py serial.log --sym kernel_final.bin --app doom=doom/doom.exe -o out/doom

--sym takes the kernel ELF or kernel.sym; --app maps a thread/process name (part
of it is enough) to the program's ELF file. Written:
  PREFIX.speedscope.json  open at https://www.speedscope.app
  PREFIX.trace.json       open at https://ui.perfetto.dev (frame spans, CPU load)
  PREFIX.folded           collapsed stacks for flamegraph.pl
  PREFIX.flame.svg        flame graph
  PREFIX.hot.txt          hot spots, CPU load, frame times
With several captures in one log, -n picks one (1 = first; default: last).
"""
import argparse, bisect, html, json, os, re, subprocess, zlib
from collections import Counter, defaultdict

KBASE = 0xffffffff80000000


class Syms:
    def __init__(self, path):
        with open(path, "rb") as f:
            elf = f.read(4) == b"\x7fELF"
        text = subprocess.run(["nm", "-n", path], capture_output=True, text=True).stdout if elf else open(path).read()
        self.a, self.n = [], []
        for ln in text.splitlines():
            p = ln.split()
            if len(p) >= 3 and p[1] in "tTwW":
                self.a.append(int(p[0], 16))
                self.n.append(p[2])

    def get(self, addr):
        i = bisect.bisect_right(self.a, addr) - 1
        return self.n[i] if i >= 0 and addr - self.a[i] < 0x40000 else None


def captures(path):
    cur, done = None, []
    for raw in open(path, "rb").read().decode("latin-1").splitlines():
        i = raw.find("P2,")
        if i < 0:
            continue
        f = raw[i:].strip().split(",")
        if f[1] == "H":
            cur = {"us": int(f[2]), "bms": int(f[3]), "lost": int(f[4]), "cpu": {}, "thr": {}, "st": [], "span": [], "lat": [], "load": defaultdict(dict)}
        elif cur is None:
            continue
        elif f[1] == "T":
            cur["thr"][int(f[2])] = (int(f[3]), ",".join(f[4:]))
        elif f[1] == "C":
            cur["cpu"][int(f[2])] = tuple(map(int, f[3:8]))
        elif f[1] == "S":
            pcs = [KBASE + int(x[1:], 16) if x[0] == "k" else int(x, 16) for x in f[6].split(";")]
            cur["st"].append((int(f[2]), int(f[3]), int(f[4]), int(f[5]), pcs))
        elif f[1] == "B":
            for k in range(0, len(f[4]), 2):
                v = int(f[4][k:k + 2], 16)
                if v != 255:
                    cur["load"][int(f[2])][int(f[3]) + k // 2] = v
        elif f[1] == "F":
            cur["span"].append((f[2], int(f[3]), int(f[4]), int(f[5]), int(f[6])))
        elif f[1] == "L":
            cur["lat"].append(tuple(map(int, f[2:6])))
        elif f[1] == "E":
            done.append(cur)
            cur = None
    return done


def svg(folded, path, title):
    root = [0, {}]
    for st, n in folded.items():
        node = root
        node[0] += n
        for fr in st:
            node = node[1].setdefault(fr, [0, {}])
            node[0] += n
    width, rh, tot = 1600, 17, max(root[0], 1)
    boxes, deep = [], [0]

    def go(name, node, x, d):
        w = node[0] * width / tot
        if w < 1:
            return
        deep[0] = max(deep[0], d)
        boxes.append((name, x, d, w, node[0]))
        for k, c in sorted(node[1].items()):
            go(k, c, x, d + 1)
            x += c[0] * width / tot
    go("all busy samples", root, 0, 0)
    height = (deep[0] + 1) * rh + 40
    o = ['<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="%d" font-family="monospace" font-size="11">' % (width, height),
         '<rect width="100%%" height="100%%" fill="#fff"/><text x="8" y="18" font-size="14">%s</text>' % html.escape(title)]
    for name, x, d, w, n in boxes:
        h = zlib.crc32(name.encode())
        col = "rgb(%d,%d,%d)" % ((90 + h % 60, 150 + h // 64 % 60, 215 + h // 4096 % 35) if name.startswith("app:") else (215 + h % 40, 90 + h // 64 % 120, 50 + h // 8192 % 50))
        y = height - (d + 1) * rh - 4
        o.append('<g><title>%s: %d samples, %.1f%%</title><rect x="%.1f" y="%d" width="%.1f" height="%d" fill="%s" stroke="#fff" stroke-width=".5"/>' % (html.escape(name), n, 100 * n / tot, x, y, w, rh - 1, col))
        if w > 30:
            o.append('<text x="%.1f" y="%d">%s</text>' % (x + 3, y + 12, html.escape(name[:int(w / 6.8)])))
        o.append("</g>")
    open(path, "w").write("\n".join(o) + "\n</svg>\n")


def pct(v, q):
    return v[min(len(v) - 1, int(len(v) * q))]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log")
    ap.add_argument("--sym", required=True)
    ap.add_argument("--app", action="append", default=[], metavar="NAME=ELF")
    ap.add_argument("-n", type=int, default=0)
    ap.add_argument("-o", default="prof")
    a = ap.parse_args()
    caps = captures(a.log)
    if not caps:
        raise SystemExit("no complete capture (P2,H ... P2,E) in " + a.log)
    c = caps[a.n - 1]
    ks = Syms(a.sym)
    apps = [(x.split("=", 1)[0], Syms(x.split("=", 1)[1])) for x in a.app]
    if os.path.dirname(a.o):
        os.makedirs(os.path.dirname(a.o), exist_ok=True)

    def thread(tid):
        return c["thr"].get(tid, (0, "tid%d" % tid))[1] or "tid%d" % tid

    def name(pc, tid):
        if pc < 16:
            return "[interrupts off]"
        if pc >= KBASE:
            return ks.get(pc) or "k+0x%x" % (pc - KBASE)
        for key, s in apps:
            if key in thread(tid):
                n = s.get(pc)
                if n:
                    return "app:" + n
        return "app:%s+0x%x" % (thread(tid), pc & ~0xfff)

    irqoff = Counter()
    folded, self_, incl, per_thr = Counter(), Counter(), Counter(), Counter()
    thr_cpu, line = defaultdict(Counter), Counter()
    for cpu, pid, tid, n, pcs in c["st"]:
        fr = [name(p if i == 0 else p - 1, tid) for i, p in enumerate(pcs)]
        lab = "%s [%d]" % (thread(tid), pid)
        folded[(lab,) + tuple(reversed(fr))] += n
        self_[fr[0]] += n
        if fr[0] == "[interrupts off]":
            irqoff[" < ".join(fr[1:5])] += n
        line[(fr[0], pcs[0])] += n
        for x in set(fr):
            incl[x] += n
        per_thr[lab] += n
        thr_cpu[lab][cpu] += n
    tot = max(sum(per_thr.values()), 1)
    allsmp = max(sum(v[0] + v[4] for v in c["cpu"].values()), 1)
    ncpu = max(len(c["cpu"]), 1)

    with open(a.o + ".folded", "w") as f:
        for st, n in sorted(folded.items()):
            f.write(";".join(st) + " %d\n" % n)
    frames, idx, samples, weights = [], {}, [], []
    for st, n in sorted(folded.items()):
        samples.append([idx.setdefault(x, len(idx)) for x in st])
        weights.append(n)
    frames = [{"name": k} for k in idx]
    json.dump({"$schema": "https://www.speedscope.app/file-format-schema.json", "exporter": "inDevOS proftrace.py", "name": os.path.basename(a.o),
               "shared": {"frames": frames}, "profiles": [{"type": "sampled", "name": os.path.basename(a.o), "unit": "none", "startValue": 0, "endValue": sum(weights), "samples": samples, "weights": weights}]},
              open(a.o + ".speedscope.json", "w"))
    svg(folded, a.o + ".flame.svg", "%s: %.1f s, %d CPUs, %d busy samples" % (os.path.basename(a.o), c["us"] / 1e6, ncpu, tot))

    ev = [{"ph": "M", "name": "process_name", "pid": 1, "args": {"name": "inDevOS frames"}}, {"ph": "M", "name": "process_name", "pid": 2, "args": {"name": "CPU load"}}]
    names = sorted({(s[0], s[2]) for s in c["span"]})
    procs = {p: n for p, n in c["thr"].values()}
    for i, (n, pid) in enumerate(names):
        ev.append({"ph": "M", "name": "thread_name", "pid": 1, "tid": i + 1, "args": {"name": n + (" (%s)" % procs.get(pid, "pid %d" % pid) if pid else "")}})
    for n, cpu, pid, t, d in c["span"]:
        ev.append({"ph": "X", "name": n, "pid": 1, "tid": names.index((n, pid)) + 1, "ts": t, "dur": max(d, 1), "args": {"cpu": cpu}})
    for cpu, b in c["load"].items():
        for k, v in sorted(b.items()):
            ev.append({"ph": "C", "name": "cpu%d busy %%" % cpu, "pid": 2, "ts": k * c["bms"] * 1000, "args": {"busy": v}})
    json.dump({"traceEvents": ev, "displayTimeUnit": "ms"}, open(a.o + ".trace.json", "w"))

    o = ["%s: %.1f s capture, %d samples, %d busy (%.1f%% of %d CPUs)" % (os.path.basename(a.o), c["us"] / 1e6, allsmp, tot, 100 * tot / allsmp, ncpu), "", "CPU load"]
    for i, (s, idle, user, drop, off) in sorted(c["cpu"].items()):
        w = max(s + off, 1)
        o.append("  cpu%d busy %5.1f%%  user %5.1f%%  interrupts off %5.1f%%  samples %d  lost %d" % (i, 100 * (w - idle) / w, 100 * user / w, 100 * off / w, s, drop))
    persec = c["us"] / 1e6
    o += ["", "Threads (% of one CPU; share per CPU)"]
    cs = {i: v[0] + v[4] for i, v in c["cpu"].items()}
    for lab, n in per_thr.most_common(12):
        o.append("  %6.1f%%  %-30s %s" % (sum(100 * k / max(cs.get(q, 1), 1) for q, k in thr_cpu[lab].items()), lab, " ".join("cpu%d:%d%%" % (q, 100 * k / n) for q, k in sorted(thr_cpu[lab].items()))))
    o += ["", "Hot functions, own time (% of busy time)"]
    for x, n in self_.most_common(30):
        o.append("  %5.1f%%  %s" % (100 * n / tot, x))
    o += ["", "Including callees (% of busy time)"]
    for x, n in incl.most_common(40):
        o.append("  %5.1f%%  %s" % (100 * n / tot, x))
    if irqoff:
        o += ["", "Interrupts off for several ticks: code right after it (% of busy time)"]
        for x, n in irqoff.most_common(8):
            o.append("  %5.1f%%  %s" % (100 * n / tot, x))
    o += ["", "Hottest 16-byte code blocks (% of busy time)"]
    for (x, pc), n in line.most_common(12):
        o.append("  %5.1f%%  %s  0x%x" % (100 * n / tot, x, pc))
    o += ["", "Spans                 count    per s   avg ms   p50 ms   p95 ms   max ms   % of time"]
    by = defaultdict(list)
    for n, cpu, pid, t, d in c["span"]:
        by[n].append((t, d))
    for n, v in sorted(by.items()):
        d = sorted(x[1] for x in v)
        o.append("  %-18s %6d %8.1f %8.2f %8.2f %8.2f %8.2f   %5.1f%%" % (n, len(d), len(d) / persec, sum(d) / len(d) / 1e3, pct(d, .5) / 1e3, pct(d, .95) / 1e3, d[-1] / 1e3, sum(d) / c["us"] * 100))
    for n in ("app_present", "composite_frame", "wm_present"):
        t = sorted(x[0] for x in by.get(n, []))
        g = sorted(y - x for x, y in zip(t, t[1:]))
        if len(g) > 5:
            o.append("  %s interval ms: p50 %.1f  p95 %.1f  max %.1f" % (n, pct(g, .5) / 1e3, pct(g, .95) / 1e3, g[-1] / 1e3))
    if c["lat"]:
        n = sum(x[1] for x in c["lat"])
        t = max(sum(x[2] for x in c["lat"]), 1)
        o += ["", "Desktop passes of the main loop: %.0f per s, longest gap %.1f ms; share of time in gaps:" % (n / persec, c["lat"][0][3] / 1e3)]
        o.append("  " + "  ".join("%s %.1f%% (%d)" % ("<%g ms" % (b / 1e3) if b < 4e9 else "longer", 100 * u / t, k) for b, k, u, m in c["lat"] if k))
    if c["lost"]:
        o.append("  (%d spans did not fit)" % c["lost"])
    open(a.o + ".hot.txt", "w").write("\n".join(o) + "\n")
    print("\n".join(o))


if __name__ == "__main__":
    main()
