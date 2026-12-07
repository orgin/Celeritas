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

Host interference: every workload runs as its own guest command, and the
steal time of the machine running QEMU (a virtual machine's /proc/stat,
or the config's "steal" hook) is read around it. A workload whose steal
is above steal_limit (default 2.5% of one CPU) is not counted; the
variant is booted once more for those workloads at the end. --steal-limit 0
turns the reruns off (steal is still recorded).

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


def steal_ticks(cfg):
    """cumulative steal time of the machine running QEMU, in clock ticks, or None.
    Config "steal": local (default: this machine's /proc/stat, for QEMU running
    in this virtual machine), off, or a shell command printing the ticks."""
    how = cfg.get("steal", "local").strip()
    try:
        if how == "off":
            return None
        if how == "local":
            with open("/proc/stat") as f:
                return int(f.readline().split()[8])
        return int(sh(how, None, 30)[1].split()[0])
    except (OSError, ValueError, IndexError, subprocess.TimeoutExpired):
        return None


class Steal:
    """steal time over one step, as % of one CPU (all CPUs summed)"""
    hz = os.sysconf("SC_CLK_TCK") if hasattr(os, "sysconf") else 100

    def __init__(self, cfg):
        self.cfg = cfg
        self.t0, self.s0 = datetime.datetime.now(), steal_ticks(cfg)

    def pct(self):
        s1 = steal_ticks(self.cfg)
        dt = (datetime.datetime.now() - self.t0).total_seconds()
        if self.s0 is None or s1 is None or dt <= 0:
            return None
        return 100.0 * (s1 - self.s0) / self.hz / dt


# a repeat needs its first run right before it in the same boot
FIRST = {"gcc2": "gcc", "drawers2": "drawers", "odyssey2": "odyssey"}


def run_boot(cfg, out, rnd, name, qemu, workloads, record=None, limit=0.0):
    """one boot of a variant; returns (ok, workloads whose steal was above limit).
    record: the workloads to log (default: all); the others only run (a repeat's first run)."""
    st = Steal(cfg)
    rc, o = sh(cfg["boot"], {"QEMU": qemu, "VARIANT": name}, 900)
    m = re.search(r"^boot ([0-9.]+)", o, re.M)
    if rc != 0:
        log(out, f"# round {rnd} {name}: boot failed rc={rc}: {o.strip()[-300:]}")
        return False, []
    runs, over = [], []
    rec = (lambda w: True) if record is None else (lambda w: w in record)

    def result(w, val, pct):
        """a measurement with its steal; above the limit it is not counted (boot: reported only)"""
        if pct is not None:
            if limit > 0 and pct > limit and w != "boot":
                log(out, f"# round {rnd} {name} {w}: {val}, steal {pct:.1f}% > {limit:g}% (not counted, rerun)")
                over.append(w)
                return
            runs.append(f"STEAL {rnd} {name} {w} {pct:.2f}")
        runs.append(f"RUN {rnd} {name} {w} {val}")

    if m and rec("boot"):
        result("boot", m.group(1), st.pct())
    s0 = setup_line(cfg)
    if s0:
        log(out, f"# setup {rnd} {name}: {s0}")
    drawer = cfg["drawer"]
    if cfg.get("guest_putdir"):
        rc, o = sh(cfg["guest_putdir"], {"SRC": drawer, "DST": "RAM:cpubench"}, 600)
        if rc != 0:
            log(out, f"# round {rnd} {name}: copy of the drawer failed: {o.strip()[-200:]}")
            return False, []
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
    if record is not None:
        wl = [w for w in wl if w in record or w in [FIRST.get(r) for r in record]]

    def workload(w):
        """one workload as its own guest command, timed for steal; results from
        T:cpubench.log (a program started with Run, like Odyssey, can take the
        console over)"""
        st = Steal(cfg)
        guest(cfg, "Execute CPUBENCH:cpubench " + w, test_timeout(cfg))
        pct = st.pct()
        rc, o = guest(cfg, "Type T:cpubench.log")
        for m in re.finditer(r"CPUBENCH (\S+) secs=([0-9.]+) rc=(-?\d+)( timeout)?", o):
            r, secs, wrc, to = m.groups()
            # results that come with a workload (altivec-scalar, av-*) follow it
            if not (rec(r) if r in WORKLOADS else rec(w)):
                continue
            if wrc != "0" or to:
                log(out, f"# round {rnd} {name} {r}: rc={wrc}{to or ''} (not counted)")
                continue
            if r != "coremark":
                result(r, secs, pct)
        m = re.search(r"Iterations/Sec\s*:\s*([0-9.]+)", o)
        if m and w == "coremark" and rec("coremark"):
            if "coremark-invalid" in o:
                log(out, f"# round {rnd} {name} coremark: not validated")
            else:
                result("coremark", m.group(1), pct)

    # Odyssey stays running: it goes last, after the kit scripts
    ody = [w for w in wl if w.startswith("odyssey")]
    for w in wl:
        if w not in ody:
            workload(w)
    kit = [l.split(":", 1) for l in cfg.get("kit", "").splitlines() if ":" in l]
    for kname, kcmd in kit:
        kname = kname.strip()
        if "kit" not in workloads and kname not in workloads:
            continue
        if not rec(kname):
            continue
        st = Steal(cfg)
        rc, ko = guest(cfg, kcmd.strip(), test_timeout(cfg))
        km = re.search(r"([0-9]+\.[0-9]+) s\b", ko)
        if km and "failed" not in ko:
            result(kname, km.group(1), st.pct())
        else:
            log(out, f"# round {rnd} {name} {kname}: no time: {ko.strip()[-200:]}")
    for w in ody:
        workload(w)
    # the same QEMU process (pid in the setup line) before and after, or the boot is not counted
    s1 = setup_line(cfg)
    if s1:
        log(out, f"# setup {rnd} {name} after: {s1}")
        p0, p1 = re.search(r"pid (\d+)", s0), re.search(r"pid (\d+)", s1)
        if p0 and p1 and p0.group(1) != p1.group(1):
            log(out, f"# round {rnd} {name}: INVALID, the guest's QEMU changed (pid {p0.group(1)} -> {p1.group(1)})")
            return False, []
    for r in runs:
        log(out, r)
    return True, over


def table(results, variants, native):
    data = {}
    order = []
    steal = {}
    for line in open(results):
        p = line.split()
        if len(p) == 5 and p[0] == "STEAL":
            k = (p[2], p[3])
            steal[k] = max(steal.get(k, 0.0), float(p[4]))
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
            c += f" n={len(xs)}"
            if (v, w) in steal:
                # the highest steal of the counted runs
                c += f" st≤{steal[(v, w)]:.1f}%"
            cells.append(c)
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
    ap.add_argument("--steal-limit", type=float, metavar="PCT",
                    help="rerun workloads whose steal was above PCT%% of one CPU (default: config steal_limit, 2.5); 0 = no reruns")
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
    limit = a.steal_limit if a.steal_limit is not None else float(cfg.get("steal_limit", "2.5"))
    out = cfg.get("results", "cpubench-results.txt")
    log(out, f"# cpubench {datetime.datetime.now():%Y-%m-%d %H:%M} variants {' '.join(variants)} rounds {rounds}")
    if cfg.get("setup"):
        log(out, "# setup before: " + setup_line(cfg))
    names = list(variants)

    def one(r, n, record=None, lim=limit):
        ok, over = False, []
        try:
            ok, over = run_boot(cfg, out, r, n, variants[n], workloads, record, lim)
        except subprocess.TimeoutExpired as e:
            # a hung guest command: this boot is not counted, the next one starts fresh
            log(out, f"# round {r} {n}: INVALID, a hook timed out after {e.timeout:.0f} s: {str(e.cmd)[-120:]}")
        if cfg.get("stop"):
            sh(cfg["stop"], {"QEMU": variants[n], "VARIANT": n}, 300)
        return ok, over

    failed, stolen = [], []
    for r in range(1, rounds + 1):
        for n in (names if r % 2 else names[::-1]):
            ok, over = one(r, n)
            if not ok:
                failed.append((r, n))
            elif over:
                stolen.append((r, n, over))
    # an invalid boot is run again (once), not left out: every variant gets its rounds
    for r, n in failed:
        log(out, f"# round {r} {n}: rerun")
        ok, over = one(r, n)
        if over:
            stolen.append((r, n, over))
    # workloads with too much steal: one more boot for just those (counted whatever the steal then)
    for r, n, over in stolen:
        log(out, f"# round {r} {n}: steal rerun of {' '.join(over)}")
        one(r, n, set(over), 0.0)
    if cfg.get("setup"):
        log(out, "# setup after: " + setup_line(cfg))
    print(table(out, list(variants), native))


if __name__ == "__main__":
    main()
