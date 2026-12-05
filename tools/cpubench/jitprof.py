#!/usr/bin/env python3
"""jitprof.py ASMLOG [PERFDATA...]: where the vCPU time goes in generated code
(upper bounds for the CPU-speed plan, see docs/plans/cpu-upper-bounds.md).

Run QEMU (built with capstone) with -d in_asm,out_asm -D ASMLOG and record
the vCPU with perf record -p PID; then jitprof.py ASMLOG run.data. Without
PERFDATA it prints the average host code size of common guest mnemonics.

ASMLOG: QEMU -d in_asm,out_asm log (capstone build) covering every TB the
samples hit. PERFDATA: perf record of that QEMU (vCPU thread samples used).

Each sample in JIT code is mapped to the guest instruction whose host code
holds it (out_asm "-- guest addr" chunks), and classified:
  step 2: the inline softmmu TLB sequence (mov, shr, and mask, add table,
          mov/lea, and, cmp, jne, load addend: 9 host instructions per
          access), the TB's out-of-line slow-path stubs; plus samples in
          QEMU's softmmu slow-path functions (perfcat rules);
  step 3: guest instruction classes: compares (CR field written), CR-reading
          conditional branches, mfcr/mtcrf/mcrf/CR logic, record forms (Rc=1)
          and XER[CA] producers; for record forms and CA producers the extra
          host instructions over the plain form are estimated from the
          average chunk sizes (e.g. add. vs add).
"""
import collections, re, subprocess, sys

asmlog = sys.argv[1]
datas = sys.argv[2:]

HEX = re.compile(r'^0x([0-9a-f]+):\s+(.*)$')
BYTES = re.compile(r'^(?:[0-9a-f]{2} )+\s*')
tlb_addrs = set()                              # host addresses of TLB-sequence instructions
mnem_sizes = collections.defaultdict(lambda: [0, 0])  # mnem -> [chunks, host insns]
tb_info = []                                   # tb id -> [guest start, guest insns]
cur_tb = [-1]
ENV_ST = re.compile(r'^(?:mov[lqwb]?|movzb|add[lq]?|or[lq]?|and[lq]?)\s+[^,]+,\s*(-?0x[0-9a-f]+)?\(%rbp\)$')
ENV_LD = re.compile(r'^(?:mov[a-z]*|add[lq]?|sub[lq]?|cmp[lq]?|and[lq]?|or[lq]?|xor[lq]?|test[lq]?)\s+(-?0x[0-9a-f]+)?\(%rbp\),\s*%\w+$')


def env_field(ofs):
    if ofs < 0:
        return 'tlb/neg'
    if ofs < 0x80:
        return 'GPR'
    if ofs < 0x100:
        return 'GPRh'
    if ofs < 0x108:
        return 'LR/CTR'
    if ofs < 0x128:
        return 'CR'
    if ofs < 0x140:
        return 'XER'
    return 'other env'


def host_cat(t):
    if re.search(r'\(%r\w+, %rdi\)|\(%rdi\)', t):
        return 'guest mem access'
    m = ENV_ST.match(t)
    if m:
        f = env_field(int(m[1] or '0', 16))
        return None if f == 'tlb/neg' else 'store ' + f
    m = ENV_LD.match(t)
    if m:
        f = env_field(int(m[1] or '0', 16))
        return None if f == 'tlb/neg' else 'load ' + f
    return 'compute/other'


def flush_chunk(kind, mnem, ins):
    """ins: list of (addr, text)"""
    if not ins:
        return
    # TLB sequence: 'and -0x..(%rbp), %rdi|%edi' then 'add -0x..(%rbp), %rdi'
    n = len(ins)
    for i in range(n - 1):
        t = ins[i][1]
        if re.match(r'andl?q?\s+-0x[0-9a-f]+\(%rbp\), %[re]di$', t) and re.match(r'addq?\s+-0x[0-9a-f]+\(%rbp\), %rdi$', ins[i + 1][1]):
            lo = max(0, i - 2)
            # forward to the jne, then the addend load after it
            j = i + 2
            while j < n and not ins[j][1].startswith('jne'):
                j += 1
            hi = min(n - 1, j + 1)
            for k in range(lo, hi + 1):
                tlb_addrs.add(ins[k][0])
    for a, t in ins:
        if a in sampled:
            h = 'TLB check' if a in tlb_addrs else (host_cat(t) or 'compute/other')
            imap[a] = (kind, mnem, n, cur_tb[0], h)
    tlb_addrs.clear()
    if kind == 'insn':
        m = mnem_sizes[mnem]
        m[0] += 1
        m[1] += n


def parse_log():
    gmap = {}          # guest addr -> mnemonic for the current TB
    kind = None
    mnem = None
    ins = []
    state = None
    with open(asmlog, errors='replace') as f:
        for line in f:
            if line.startswith('IN:'):
                flush_chunk(kind, mnem, ins); ins = []; kind = None
                gmap = {}
                state = 'in'
                tb_info.append([None, 0])
                cur_tb[0] = len(tb_info) - 1
                continue
            if line.startswith('OUT:'):
                flush_chunk(kind, mnem, ins); ins = []; kind = None
                state = 'out'
                continue
            if state == 'in':
                m = re.match(r'^0x([0-9a-f]+):\s+(?:[0-9a-f]{8}\s+)?([a-z][a-z0-9.+-]*)', line)
                if m:
                    gmap[int(m[1], 16)] = m[2]
                    if tb_info[-1][0] is None:
                        tb_info[-1][0] = int(m[1], 16)
                    tb_info[-1][1] += 1
                continue
            if state == 'out':
                if line.startswith('  -- guest addr'):
                    flush_chunk(kind, mnem, ins); ins = []
                    g = int(line.split()[3], 16)
                    kind = 'prologue' if 'prologue' in line else 'insn'
                    mnem = gmap.get(g, '?')
                    if kind == 'prologue':
                        kind = 'insn'  # the first instruction's code follows the prologue in the same chunk
                    continue
                if line.startswith('  -- tb slow paths'):
                    flush_chunk(kind, mnem, ins); ins = []
                    kind, mnem = 'slow', None
                    continue
                if line.startswith('  data:') or not line.strip():
                    flush_chunk(kind, mnem, ins); ins = []; kind = None
                    if not line.strip():
                        state = None
                    continue
                m = HEX.match(line)
                if m and kind:
                    ins.append((int(m[1], 16), BYTES.sub('', m[2]).strip()))
    flush_chunk(kind, mnem, ins)


# perf samples first: only sampled host addresses are kept from the (large) log
scripts = {}
sampled = set()
imap = {}
SAMPLE = re.compile(r'\s*(.*?/TCG|\S+)\s+([0-9a-f]+)\s+(.*?)\s+\((.*)\)\s*$')
for data in datas:
    out = subprocess.run(['sudo', 'perf', 'script', '-f', '-i', data, '-F', 'comm,ip,sym,dso', '--no-inline'],
                         capture_output=True, text=True).stdout
    scripts[data] = out
    for l in out.splitlines():
        m = SAMPLE.match(l)
        if m and 'TCG' in m[1]:
            sampled.add(int(m[2], 16))
parse_log()
sys.stderr.write(f"{len(sampled)} sampled addresses, {len(imap)} found in the log, {len(tb_info)} TBs\n")

SLOW_RE = re.compile(r'probe_access|_mmu$|_mmu\b|mmu_lookup|tlb_|victim_tlb|address_space_|flatview|memory_region_|ppc_hash32|ppc_xlate|ppc_radix|qemu_ram_|io_readx|io_writex|do_ld|do_st|cpu_ld|cpu_st|helper_ld|helper_st|helper_ret|subpage_|unassigned_|ram_block|helper_dcbz|helper_lmw|helper_stmw|helper_lsw|helper_stsw|notdirty|cpu_physical_memory|mmu6xx|get_bat|ppc6xx|get_physical_address|ppc_cpu_tlb_fill|hash32')
MMIO_RE = re.compile(r'io_readx|io_writex|do_ld_mmio|do_st_mmio|memory_region_dispatch|memory_region_|subpage_|unassigned_|flatview|address_space_')


def gclass(m):
    if m is None:
        return 'slow stub'
    if m in ('?',):
        return 'unknown'
    base = m.rstrip('.')
    cls = []
    if re.match(r'^(cmpw|cmplw|cmpwi|cmplwi|cmp|cmpl|cmpi|cmpli|cmpd|cmpld|cmpdi|cmpldi)$', base):
        cls.append('compare')
    elif re.match(r'^b(eq|ne|lt|ge|le|gt|so|ns|un|nu|dnzt|dnzf|dzt|dzf|c|t|f)(l|a|la|lr|lrl|ctr|ctrl)?[+-]?$', m):
        cls.append('cond branch')
    elif re.match(r'^(mfcr|mtcrf|mtcr|mtocrf|mfocrf|mcrf|mcrxr|crand|crandc|creqv|crnand|crnor|cror|crorc|crxor|crset|crclr|crnot|crmove|isel.*)$', m):
        cls.append('CR move/logic')
    if m.endswith('.') and 'compare' not in cls:
        cls.append('record form')
    if re.match(r'^(addc|adde|subfc|subfe|addze|addme|subfze|subfme|addic|subfic|srawi|sraw|addco|addeo|subfco|subfeo|subc|addzeo|addmeo|subfzeo|subfmeo)\.?$', m):
        cls.append('CA producer')
    if re.match(r'^(mfxer|mtxer)$', m):
        cls.append('XER move')
    return '+'.join(cls) or 'other guest insn'


PLAIN = {'addc': 'add', 'adde': 'add', 'subfc': 'subf', 'subfe': 'subf', 'addze': 'addi', 'addme': 'addi',
         'subfze': 'neg', 'subfme': 'neg', 'addic': 'addi', 'subfic': 'subf', 'srawi': 'srwi', 'sraw': 'srw'}


def avg(m):
    c, n = mnem_sizes.get(m, (0, 0))
    return n / c if c else None


def extra_fraction(m):
    """share of a record form's / CA producer's host code that the CR0 or CA work adds"""
    a = avg(m)
    if not a:
        return 0
    base = m.rstrip('.')
    if m.endswith('.'):
        b = avg(base)
        if base in PLAIN:  # addc. : count only the CR0 part here
            pass
    else:
        b = avg(PLAIN.get(base, base))
    if b is None or b >= a:
        return 0
    return (a - b) / a


for data in datas:
    out = scripts[data]
    tot = 0
    cat = collections.Counter()
    g = collections.Counter()
    gm = collections.Counter()
    extra_rec = extra_ca = 0.0
    hc = collections.Counter()
    tbs = collections.Counter()
    tbh = collections.defaultdict(collections.Counter)
    for l in out.splitlines():
        m = re.match(r'\s*(.*?/TCG|\S+)\s+([0-9a-f]+)\s+(.*?)\s+\((.*)\)\s*$', l)
        if not m or 'TCG' not in m[1]:
            continue
        tot += 1
        ip = int(m[2], 16)
        sym = re.sub(r'\+0x[0-9a-f]+$', '', m[3].strip())
        if ip in imap:
            kind, mnem, n, tbid, h = imap[ip]
            tbs[tbid] += 1
            if kind == 'slow':
                cat['JIT: slow-path stubs'] += 1
                hc['slow-path stub'] += 1
                tbh[tbid]['slow-path stub'] += 1
                continue
            hc[h] += 1
            tbh[tbid][h] += 1
            if ip in tlb_addrs:
                cat['JIT: inline TLB sequence'] += 1
            else:
                cat['JIT: other'] += 1
            c = gclass(mnem)
            g[c] += 1
            gm[mnem] += 1
            if 'record form' in c:
                extra_rec += extra_fraction(mnem)
            if 'CA producer' in c and not mnem.endswith('.'):
                extra_ca += extra_fraction(mnem)
            elif 'CA producer' in c:
                extra_ca += extra_fraction(mnem.rstrip('.'))
            continue
        if 'JIT' in m[4] or m[4].startswith('/tmp/perf-') or sym == '[unknown]':
            cat['JIT: not in log / other unknown'] += 1
        elif MMIO_RE.search(sym):
            cat['slow path: MMIO / memory dispatch'] += 1
        elif SLOW_RE.search(sym):
            cat['slow path: TLB fill, MMU, ld/st helpers'] += 1
        elif 'kallsyms' in m[4]:
            cat['host kernel'] += 1
        elif re.search(r'disas|cs_|capstone|qemu_log|fprintf|vfprintf|__printf|_IO_|printer|X86_|Mapping|SStream|printInstruction|printOperand|_printf', sym) or 'capstone' in m[4]:
            cat['logging (measurement only)'] += 1
        else:
            cat['other QEMU'] += 1
    log_n = cat['logging (measurement only)']
    base = tot - log_n
    print(f"== {data.split('/')[-1]}: {tot} vCPU samples, {log_n} in logging (excluded), {base} counted")
    for c, v in cat.most_common():
        if c != 'logging (measurement only)':
            print(f"   {100 * v / base:5.1f}%  {c}")
    print("   guest instruction classes (% of counted samples):")
    for c, v in g.most_common(12):
        print(f"   {100 * v / base:5.1f}%  {c}")
    print(f"   record-form extra (CR0 part, est.): {100 * extra_rec / base:4.1f}%   CA extra (est.): {100 * extra_ca / base:4.1f}%")
    print("   top guest mnemonics:", ', '.join(f"{k} {100 * v / base:.1f}" for k, v in gm.most_common(15)))
    jt = sum(hc.values())
    print(f"   JIT host instructions by kind (% of JIT samples, {jt}):")
    for c, v in hc.most_common():
        print(f"   {100 * v / jt:5.1f}%  {c}")
    print("   hottest TBs (guest start, insns, % of counted samples, split):")
    for tbid, v in tbs.most_common(6):
        gs, ng = tb_info[tbid] if 0 <= tbid < len(tb_info) else (0, 0)
        split = ', '.join(f"{c} {100 * x / v:.0f}%" for c, x in tbh[tbid].most_common(6))
        print(f"   0x{gs or 0:08x} {ng:3d} insns {100 * v / base:4.1f}%: {split}")
if not datas:
    for m in ['cmpwi', 'cmpw', 'cmplwi', 'cmplw', 'beq', 'bne', 'blt', 'bgt', 'bge', 'ble', 'beq-', 'bne+', 'andi.', 'add.', 'add', 'addi', 'mr', 'mr.', 'rlwinm', 'rlwinm.', 'addc', 'adde', 'addze', 'subfic', 'srawi', 'srwi', 'lwz', 'stw', 'mfcr', 'mtcrf', 'bdnz', 'b', 'blr']:
        c, n = mnem_sizes.get(m, (0, 0))
        if c:
            print(f"avg {m:8s} {n / c:5.1f} host insns ({c} chunks)")
