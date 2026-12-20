#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make the Celeritas source tree from an unpacked upstream QEMU release.

    trim.py <upstream-dir> <keep-list> <out-dir>

1. Copies every path named in <keep-list> (one path per line, relative to
   the upstream tree; a line ending in "/" copies that whole directory)
   from <upstream-dir> to <out-dir>.
2. Edits the copied meson.build files so that they no longer name files or
   directories that were left out: a string in files(...), subdir(...) or
   a [...] list is dropped when it names a path that exists upstream but
   not in <out-dir>; a subdir() of a missing directory and an .add() whose
   files() became empty are dropped as a whole.
3. Drops Kconfig "source" lines for Kconfig files that were left out.
4. Puts a dated change notice at the top of every file it edited
   (GPL-2.0 section 2a) and lists the edits in <out-dir>/TRIM.log.
"""
import datetime
import os
import re
import shutil
import sys

up, keep_list, out = sys.argv[1:4]
up = os.path.realpath(up)
out = os.path.realpath(out)
today = datetime.date.today().isoformat()
log = []

# 1. copy
for line in open(keep_list):
    p = line.strip()
    if not p or p.startswith('#'):
        continue
    src = os.path.join(up, p)
    dst = os.path.join(out, p)
    if p.endswith('/'):
        shutil.copytree(src, dst, symlinks=True, dirs_exist_ok=True)
    elif os.path.lexists(src):
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy2(src, dst, follow_symlinks=False)
    else:
        sys.exit('keep-list names a missing path: ' + p)


def left_out(base, s):
    """True when string s names a path (relative to base) that exists
    upstream but was not copied."""
    if not s or s.startswith(('-', '@')) or ' ' in s or '%' in s:
        return False
    rel = os.path.normpath(os.path.join(base, s))
    if rel.startswith('..'):
        return False
    return os.path.lexists(os.path.join(up, rel)) and \
        not os.path.lexists(os.path.join(out, rel))


STR = re.compile(r"'''.*?'''|'(?:\\.|[^'\\\n])*'", re.S)


def statements(text):
    """Split meson source into (start, end) spans of top-level statements:
    a statement ends at a newline outside brackets and strings."""
    spans, depth, i, start, n = [], 0, 0, 0, len(text)
    while i < n:
        c = text[i]
        if c == '#':
            while i < n and text[i] != '\n':
                i += 1
            continue
        if c == "'":
            m = STR.match(text, i)
            i = m.end() if m else i + 1
            continue
        if c in '([{':
            depth += 1
        elif c in ')]}':
            depth -= 1
        elif c == '\n' and depth == 0:
            spans.append((start, i + 1))
            start = i + 1
        i += 1
    if start < n:
        spans.append((start, n))
    return spans


def string_context(stmt, pos):
    """Name of the innermost bracket that encloses pos: 'files', 'subdir',
    '[' or None."""
    depth_stack = []
    i = 0
    while i < pos:
        c = stmt[i]
        if c == '#':
            while i < pos and stmt[i] != '\n':
                i += 1
            continue
        if c == "'":
            m = STR.match(stmt, i)
            i = m.end() if m else i + 1
            continue
        if c == '(':
            m = re.search(r'(\w+)\s*$', stmt[:i])
            depth_stack.append(m.group(1) if m else '(')
        elif c == '[':
            depth_stack.append('[')
        elif c in ')]':
            if depth_stack:
                depth_stack.pop()
        i += 1
    return depth_stack[-1] if depth_stack else None


def drop_string(stmt, m):
    """Remove string match m and one neighbouring comma from stmt."""
    a, b = m.start(), m.end()
    after = re.match(r'\s*,[ \t]*(#[^\n]*)?', stmt[b:])
    if after:
        b += after.end()
    else:
        before = re.search(r',\s*$', stmt[:a])
        if before:
            a = before.start()
    # whole line gone: remove its indentation and newline too
    ls = stmt.rfind('\n', 0, a) + 1
    le = stmt.find('\n', b)
    if stmt[ls:a].strip() == '' and (le == -1 or stmt[b:le].strip() == ''):
        a, b = ls, (le + 1 if le != -1 else len(stmt))
    return stmt[:a] + stmt[b:]


def prune_meson(path):
    base = os.path.relpath(os.path.dirname(path), out)
    base = '' if base == '.' else base
    text = open(path).read()
    new = []
    changed = False
    for a, b in statements(text):
        stmt = text[a:b]
        code = stmt.lstrip()
        m = re.match(r"subdir\(\s*'([^']+)'\s*\)", code)
        if m and not os.path.exists(os.path.join(out, base, m.group(1), 'meson.build')):
            log.append(f'{path[len(out)+1:]}: dropped subdir({m.group(1)})')
            changed = True
            continue
        orig = stmt
        dropped_any = False
        while True:
            for m in STR.finditer(stmt):
                s = m.group(0)
                if s.startswith("'''"):
                    continue
                val = s[1:-1]
                ctx = string_context(stmt, m.start())
                gone = left_out(base, val) and ctx in ('files', '[')
                # trace_events_subdirs: a directory without trace-events
                if not gone and ctx == '[' and base == '' and 'trace_events_subdirs' in stmt \
                        and os.path.isdir(os.path.join(up, base, val)) \
                        and not os.path.exists(os.path.join(out, base, val, 'trace-events')):
                    gone = True
                if gone:
                    stmt = drop_string(stmt, m)
                    log.append(f'{path[len(out)+1:]}: dropped {s}')
                    dropped_any = True
                    break
            else:
                break
        if dropped_any:
            changed = True
            # an .add()/+= whose only files() list became empty goes away
            if re.search(r'files\(\s*\)', stmt) and \
                    not STR.search(re.sub(r"when:\s*('[^']*'|\[[^\]]*\])", '', stmt)) and \
                    re.match(r'\s*\w+(\.add\(|\s*\+=)', stmt):
                log.append(f'{path[len(out)+1:]}: dropped empty statement')
                continue
            if re.match(r'\s*\w+\.add\([^()]*files\(\s*\)\s*\)\s*$', stmt):
                continue
        new.append(stmt)
    if changed:
        open(path, 'w').write(''.join(new))
    return changed


dropped_kconfigs = []


def prune_kconfig(path):
    base = os.path.dirname(path)
    lines = open(path).read().splitlines(True)
    keep = []
    changed = False
    for line in lines:
        m = re.match(r'\s*source\s+(\S+)', line)
        if m:
            target = os.path.join(out, m.group(1))
            if not os.path.exists(target):
                target = os.path.join(base, m.group(1))
            if not os.path.exists(target):
                log.append(f'{path[len(out)+1:]}: dropped source {m.group(1)}')
                src = os.path.join(up, m.group(1))
                if not os.path.exists(src):
                    src = os.path.join(up, os.path.relpath(base, out), m.group(1))
                dropped_kconfigs.append(src)
                changed = True
                continue
        keep.append(line)
    if changed:
        open(path, 'w').write(''.join(keep))
    return changed


NOTICE = {
    'meson': f'# Celeritas: entries for files that are not part of Celeritas were\n'
             f'# removed by tools/trim.py ({today}); see TRIM.log.\n',
}

edited = []
# deepest directories first, so an emptied subdirectory is gone before its
# parent is looked at
VENDORED = ('roms/', 'subprojects/')

# Hand-made edits for what the rules above cannot see: (file, old, new).
FIXUPS = [
    # hw/xenpv (its source set) is not part of Celeritas
    ('hw/i386/meson.build', 'i386_ss.add_all(xenpv_ss)\n', ''),
    # docs/ (and with it sphinx_build) is not part of Celeritas
    ('meson.build', "summary_info += {'sphinx-build':      sphinx_build}\n", ''),
    ('meson.build', "subdir('pc-bios')\n",
     "subdir('pc-bios')\nbuild_docs = false  # Celeritas: docs/ is not part of Celeritas\n"),
    # tests/ is not part of Celeritas: its make fragments become optional
    ('Makefile', 'include $(SRC_PATH)/tests/Makefile.include\n',
     '-include $(SRC_PATH)/tests/Makefile.include\n'),
    ('Makefile', 'include $(SRC_PATH)/tests/lcitool/Makefile.include\n',
     '-include $(SRC_PATH)/tests/lcitool/Makefile.include\n'),
    ('Makefile', 'include $(SRC_PATH)/tests/docker/Makefile.include\n',
     '-include $(SRC_PATH)/tests/docker/Makefile.include\n'),
    ('Makefile', 'include $(SRC_PATH)/tests/vm/Makefile.include\n',
     '-include $(SRC_PATH)/tests/vm/Makefile.include\n'),
    # target info files exist only for the Arm targets
    ('configs/targets/meson.build', "      'arm-softmmu', 'aarch64-softmmu',\n", ''),
]
for d, _, fs in sorted(os.walk(out), key=lambda x: -x[0].count('/')):
    if (os.path.relpath(d, out) + '/').startswith(VENDORED):
        continue
    for f in fs:
        p = os.path.join(d, f)
        if f == 'meson.build' and prune_meson(p):
            edited.append(p)
        elif f == 'Kconfig' or f.startswith('Kconfig.'):
            if prune_kconfig(p):
                edited.append(p)

for rel, old, new in FIXUPS:
    p = os.path.join(out, rel)
    if not os.path.exists(p):
        log.append(f'{rel}: fixup skipped, file not in this release')
        continue
    text = open(p).read()
    if old not in text:
        sys.exit(f'fixup does not apply: {rel}: {old!r}')
    open(p, 'w').write(text.replace(old, new, 1))
    log.append(f'{rel}: fixup {old.strip()!r} -> {new.strip()!r}')
    if p not in edited:
        edited.append(p)

# Symbols of dropped Kconfig files that kept Kconfig files still name
# (in depends on / select / imply) are declared once more, without
# defaults or selects, so they read as "n".
def symbols(path, seen):
    if path in seen or not os.path.exists(path):
        return []
    seen.add(path)
    syms = []
    for line in open(path):
        m = re.match(r'\s*config\s+(\w+)', line)
        if m:
            syms.append(m.group(1))
        m = re.match(r'\s*source\s+(\S+)', line)
        if m:
            for b in (up, os.path.dirname(path)):
                syms += symbols(os.path.join(b, m.group(1)), seen)
    return syms


kept_defs = set()
for d, _, fs in os.walk(out):
    if (os.path.relpath(d, out) + '/').startswith(VENDORED):
        continue
    for f in fs:
        if f == 'Kconfig' or f.startswith('Kconfig.'):
            for line in open(os.path.join(d, f)):
                m = re.match(r'\s*config\s+(\w+)', line)
                if m:
                    kept_defs.add(m.group(1))
seen = set()
stubs = sorted({s for k in dropped_kconfigs for s in symbols(k, seen)} - kept_defs)
if stubs:
    with open(os.path.join(out, 'Kconfig.trimmed'), 'w') as f:
        f.write(f'# Celeritas: symbols of Kconfig files that are not part of Celeritas\n'
                f'# (written by tools/trim.py, {today}). Declared here without defaults\n'
                f'# so that the remaining Kconfig files still resolve; all are "n".\n\n')
        for s in stubs:
            f.write(f'config {s}\n    bool\n\n')
    with open(os.path.join(out, 'Kconfig'), 'a') as f:
        f.write('source Kconfig.trimmed\n')
    log.append(f'Kconfig.trimmed: {len(stubs)} symbols declared')

for p in edited:
    text = open(p).read()
    if 'Celeritas:' not in text.split('\n', 3)[0:3].__str__():
        open(p, 'w').write(NOTICE['meson'] + text)

with open(os.path.join(out, 'TRIM.log'), 'w') as f:
    f.write(f'# tools/trim.py, {today}: edits made to upstream files\n')
    f.write('\n'.join(log) + '\n')
print(f'{len(edited)} files edited, {len(log)} edits')
