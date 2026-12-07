#!/usr/bin/env python3
"""cpubench.py CONFIG [--rounds N] [--only a,b] [--variant NAME=QEMU] [--table RESULTS]

Runs the Celeritas CPU benchmark set (amigaos/bench/cpubench) on one or
more QEMU builds ("variants") and prints a table.

Every round boots each variant once, in alternating order (round 1 in the
configured order, round 2 reversed, ...), so slow drifts of the host hit
all variants alike. Per boot: the time to boot (printed by the boot hook),
then the guest-side workloads (CoreMark, gcc building Lua, MP3 decoding,
Workbench drawers, Odyssey loading a page), timed inside the guest by
benchtime.

The machine-specific parts are shell hooks in an INI file (see
tools/cpubench/README.md and example.ini). Raw results go to the results
file (one line per measurement), so --table can print the table again.

SPDX-License-Identifier: GPL-2.0-or-later
"""
import argparse, configparser, datetime, os, re, signal, statistics, subprocess, sys

# gcc2, drawers2, odyssey2: the same work again in the same boot (the repeat:
# translations made, steady state) next to the first run (translation-heavy)
WORKLOADS = ["boot", "coremark", "gcc", "gcc2", "mp3", "drawers", "drawers2", "altivec", "odyssey", "odyssey2"]
# results that come with a workload: avbench (altivec, G4 guests only) also
# gives its scalar versions' time and each kernel's time (av-*)
EXTRA = ["altivec-scalar"]
# the real-hardware kit's own scripts (config "kit"), shown next to the harness's numbers
KIT = ["kit-gcc", "kit-mp3", "kit-drawers"]
HIGHER_BETTER = {"coremark"}
UNITS = {"coremark": "iter/s"}


def sh(cmd, env=None, timeout=3600):
    """runs a hook; after timeout s the hook and everything it started
    (its own process group) is killed and TimeoutExpired raised, so a hung
    guest command can never hold a round"""
    e = dict(os.environ)
    e.update(env or {})
    p = subprocess.Popen(["sh", "-c", cmd], env=e, stdin=subprocess.DEVNULL,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                         start_new_session=True)
    try:
        o, _ = p.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        try:
            p.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            pass
        raise subprocess.TimeoutExpired(cmd, timeout)
    return p.returncode, o


def log(out, line):
    print(line, flush=True)
    with open(out, "a") as f:
        f.write(line + "\n")


def guest(cfg, cmd, timeout=None):
    """a guest command; plain commands get hook_timeout s (default 120)"""
    return sh(cfg["guest_cmd"], {"CMD": cmd}, timeout or float(cfg.get("hook_timeout", "120")))


def test_timeout(cfg, n=1):
    """the hard limit for n workloads in one guest command (test_timeout s each, default 600)"""
    return float(cfg.get("test_timeout", "600")) * n


def put_tree(cfg, drawer):
    """copies the drawer file by file with the guest_put hook"""
    guest(cfg, "MakeDir RAM:cpubench")
    for root, dirs, files in os.walk(drawer):
        dirs[:] = sorted(d for d in dirs if d not in ("coremark-src", "pkg"))
        rel = os.path.relpath(root, drawer)
        dst = "RAM:cpubench" + ("" if rel == "." else "/" + rel.replace(os.sep, "/"))
        if rel != ".":
            guest(cfg, f'MakeDir "{dst}"')
        for f in sorted(files):
            if f.endswith(".lha"):
                continue
            rc, o = sh(cfg["guest_put"], {"SRC": os.path.join(root, f), "DST": dst + "/" + f}, 300)
            if rc != 0:
                raise SystemExit(f"copy of {f} failed: {o.strip()[-200:]}")


def setup_line(cfg):
    return sh(cfg["setup"])[1].strip().replace("\n", " / ") if cfg.get("setup") else ""


def run_boot(cfg, out, rnd, name, qemu, workloads):
    rc, o = sh(cfg["boot"], {"QEMU": qemu, "VARIANT": name}, 900)
    m = re.search(r"^boot ([0-9.]+)", o, re.M)
    if rc != 0:
        log(out, f"# round {rnd} {name}: boot failed rc={rc}: {o.strip()[-300:]}")
        return False
    runs = []
    if m:
        runs.append(f"RUN {rnd} {name} boot {m.group(1)}")
    s0 = setup_line(cfg)
    if s0:
        log(out, f"# setup {rnd} {name}: {s0}")
    drawer = cfg["drawer"]
    if cfg.get("guest_putdir"):
        rc, o = sh(cfg["guest_putdir"], {"SRC": drawer, "DST": "RAM:cpubench"}, 600)
        if rc != 0:
            log(out, f"# round {rnd} {name}: copy of the drawer failed: {o.strip()[-200:]}")
            return False
    else:
        put_tree(cfg, drawer)
    if cfg.get("kit_drawer"):
        # the kit's scripts only (its bench.mp3 is the drawer's bench.mp3)
        guest(cfg, "MakeDir RAM:bench")
        for f in sorted(os.listdir(cfg["kit_drawer"])):
            if f.endswith(".rexx"):
                sh(cfg["guest_put"], {"SRC": os.path.join(cfg["kit_drawer"], f), "DST": "RAM:bench/" + f}, 300)
    prep = ["Protect RAM:cpubench/#? +rwed", "Assign CPUBENCH: RAM:cpubench"] + [
        l.strip() for l in cfg.get("guest_prepare", "").splitlines() if l.strip()]
    for c in prep:
        guest(cfg, c)
    wl = [w for w in workloads if w in WORKLOADS and w != "boot"]
    # Odyssey stays running: it goes last, after the kit scripts
    ody = [w for w in wl if w.startswith("odyssey")]
    if [w for w in wl if w not in ody]:
        rest = [w for w in wl if w not in ody]
        guest(cfg, "Execute CPUBENCH:cpubench " + " ".join(rest), test_timeout(cfg, len(rest)))
    kit = [l.split(":", 1) for l in cfg.get("kit", "").splitlines() if ":" in l]
    for kname, kcmd in kit:
        kname = kname.strip()
        if "kit" not in workloads and kname not in workloads:
            continue
        rc, ko = guest(cfg, kcmd.strip(), test_timeout(cfg))
        km = re.search(r"([0-9]+\.[0-9]+) s\b", ko)
        if km and "failed" not in ko:
            runs.append(f"RUN {rnd} {name} {kname} {km.group(1)}")
        else:
            log(out, f"# round {rnd} {name} {kname}: no time: {ko.strip()[-200:]}")
    if ody:
        guest(cfg, "Copy T:cpubench.log T:cpubench.log1 >NIL:")
        guest(cfg, "Execute CPUBENCH:cpubench " + " ".join(ody), test_timeout(cfg, len(ody)))
        guest(cfg, "Join T:cpubench.log1 T:cpubench.log AS T:cpubench.log2 >NIL:")
        guest(cfg, "Copy T:cpubench.log2 T:cpubench.log >NIL:")
    # the results from the log file: a program started with Run (Odyssey)
    # can take the console over
    rc, o = guest(cfg, "Type T:cpubench.log")
    for m in re.finditer(r"CPUBENCH (\S+) secs=([0-9.]+) rc=(-?\d+)( timeout)?", o):
        w, secs, wrc, to = m.groups()
        if wrc != "0" or to:
            log(out, f"# round {rnd} {name} {w}: rc={wrc}{to or ''} (not counted)")
            continue
        if w != "coremark":
            runs.append(f"RUN {rnd} {name} {w} {secs}")
    m = re.search(r"Iterations/Sec\s*:\s*([0-9.]+)", o)
    if m and "coremark" in workloads:
        if "coremark-invalid" in o:
            log(out, f"# round {rnd} {name} coremark: not validated")
        else:
            runs.append(f"RUN {rnd} {name} coremark {m.group(1)}")
    # the same QEMU process (pid in the setup line) before and after, or the boot is not counted
    s1 = setup_line(cfg)
    if s1:
        log(out, f"# setup {rnd} {name} after: {s1}")
        p0, p1 = re.search(r"pid (\d+)", s0), re.search(r"pid (\d+)", s1)
        if p0 and p1 and p0.group(1) != p1.group(1):
            log(out, f"# round {rnd} {name}: INVALID, the guest's QEMU changed (pid {p0.group(1)} -> {p1.group(1)})")
            return False
    for r in runs:
        log(out, r)
    return True


def table(results, variants, native):
    data = {}
    order = []
    for line in open(results):
        p = line.split()
        if len(p) == 5 and p[0] == "RUN":
            _, rnd, v, w, val = p
            data.setdefault((v, w), []).append(float(val))
            if v not in order:
                order.append(v)
    names = [v for v in variants if v in order] + [v for v in order if v not in variants]
    if not names:
        return "no results"
    base = names[0]
    head = "| Workload | " + " | ".join(names) + " | native | " + " | ".join(
        f"{n} vs native" for n in names[-1:]) + " |"
    rows = [head, "|" + " --- |" * (len(names) + 3)]
    kernels = sorted({w for (_, w) in data if w.startswith("av-")})
    for w in WORKLOADS + EXTRA + KIT + kernels:
        if not any((v, w) in data for v in names):
            continue
        unit = UNITS.get(w, "s")
        cells = []
        bmean = statistics.mean(data[(base, w)]) if (base, w) in data else None
        for v in names:
            xs = data.get((v, w))
            if not xs:
                cells.append("-")
                continue
            m = statistics.mean(xs)
            sd = statistics.stdev(xs) if len(xs) > 1 else 0
            c = f"{m:.2f} ±{sd:.2f}" if m < 100 else f"{m:.0f} ±{sd:.0f}"
            if v != base and bmean:
                # positive = faster than the first variant
                gain = (m / bmean - 1) if w in HIGHER_BETTER else (bmean / m - 1)
                c += f" ({gain * 100:+.1f}%)"
            cells.append(c + f" n={len(xs)}")
        nat = native.get(w)
        last = data.get((names[-1], w))
        if nat and last:
            lm = statistics.mean(last)
            ratio = (nat / lm) if w in HIGHER_BETTER else (lm / nat)
            rc = f"{ratio:.1f}x slower"
            ncell = f"{nat:g}"
        else:
            rc, ncell = "-", "n/a"
        rows.append(f"| {w} ({unit}) | " + " | ".join(cells) + f" | {ncell} | {rc} |")
    return "\n".join(rows)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("config")
    ap.add_argument("--rounds", type=int)
    ap.add_argument("--only", help="variants to run, comma separated")
    ap.add_argument("--variant", action="append", metavar="NAME=QEMU",
                    help="run this variant instead of the configured ones (repeatable)")
    ap.add_argument("--results", help="results file (default: the configured one)")
    ap.add_argument("--workloads", help="comma separated subset of " + ",".join(WORKLOADS + KIT) + " (kit = all kit scripts)")
    ap.add_argument("--table", metavar="RESULTS", help="only print the table of a results file")
    a = ap.parse_args()
    cp = configparser.ConfigParser(interpolation=None)
    cp.optionxform = str
    cp.read(a.config)
    cfg = cp["cpubench"]
    variants = dict(cp["variants"]) if cp.has_section("variants") else {}
    native = {}
    for kv in cfg.get("native", "").split():
        k, v = kv.split("=")
        native[k] = float(v)
    if a.table:
        print(table(a.table, list(variants), native))
        return
    if a.variant:
        variants = dict(v.split("=", 1) for v in a.variant)
    if a.results:
        cfg["results"] = a.results
    if a.only:
        variants = {k: variants[k] for k in a.only.split(",")}
    workloads = a.workloads.split(",") if a.workloads else WORKLOADS + ["kit"]
    rounds = a.rounds or int(cfg.get("rounds", "3"))
    out = cfg.get("results", "cpubench-results.txt")
    log(out, f"# cpubench {datetime.datetime.now():%Y-%m-%d %H:%M} variants {' '.join(variants)} rounds {rounds}")
    if cfg.get("setup"):
        log(out, "# setup before: " + setup_line(cfg))
    names = list(variants)

    def one(r, n):
        ok = False
        try:
            ok = run_boot(cfg, out, r, n, variants[n], workloads)
        except subprocess.TimeoutExpired as e:
            # a hung guest command: this boot is not counted, the next one starts fresh
            log(out, f"# round {r} {n}: INVALID, a hook timed out after {e.timeout:.0f} s: {str(e.cmd)[-120:]}")
        if cfg.get("stop"):
            sh(cfg["stop"], {"QEMU": variants[n], "VARIANT": n}, 300)
        return ok

    failed = []
    for r in range(1, rounds + 1):
        for n in (names if r % 2 else names[::-1]):
            if not one(r, n):
                failed.append((r, n))
    # an invalid boot is run again (once), not left out: every variant gets its rounds
    for r, n in failed:
        log(out, f"# round {r} {n}: rerun")
        one(r, n)
    if cfg.get("setup"):
        log(out, "# setup after: " + setup_line(cfg))
    print(table(out, list(variants), native))


if __name__ == "__main__":
    main()
