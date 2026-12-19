#!/usr/bin/env python3
# Writes vectors.h for the Celeritas bsdsocket.library: the "main" interface's
# vector table in the order of the SDK's bsdsocket.xml, with an error stub for
# every method that bsdsocket.c does not implement.
#
#   gen_vectors.py bsdsocket.xml bsdsocket.c vectors.h
#
# SPDX-License-Identifier: GPL-2.0-or-later
import re
import sys
import xml.etree.ElementTree as ET

xml, src, out = sys.argv[1:4]
implemented = set(re.findall(r'\b_Socket_(\w+)\s*\(', open(src).read()))
methods = [m for m in ET.parse(xml).getroot().iter('method')]

lines = ['/* written by gen_vectors.py from bsdsocket.xml: do not edit */', '']
for m in methods:
    name, res = m.get('name'), m.get('result')
    if name in implemented or name in ('Obtain', 'Release', 'Expunge', 'Clone'):
        continue
    if res in ('void', 'VOID'):
        body = f'notimpl(Self, "{name}"); '
        rtype = 'void'
    elif '*' in res or res == 'STRPTR':
        body = f'notimpl(Self, "{name}"); return 0; '
        rtype = 'APTR'
    elif res in ('BOOL',):
        body = f'notimpl(Self, "{name}"); return FALSE; '
        rtype = 'BOOL'
    else:
        body = f'notimpl(Self, "{name}"); return -1; '
        rtype = 'int32'
    lines.append(f'static {rtype} APICALL stub_{name}(struct SocketIFace *Self) {{ {body}}}')
lines += ['', 'static const APTR main_vectors[] = {']
for m in methods:
    name = m.get('name')
    if name == 'Obtain':
        lines.append('    (APTR)_Socket_Obtain,')
    elif name == 'Release':
        lines.append('    (APTR)_Socket_Release,')
    elif name in ('Expunge', 'Clone'):
        lines.append('    NULL,')
    elif name in implemented:
        lines.append(f'    (APTR)_Socket_{name},')
    else:
        lines.append(f'    (APTR)stub_{name},')
lines += ['    (APTR)-1', '};', '']
open(out, 'w').write('\n'.join(lines))
print(f'{len(methods)} methods, {len(implemented & {m.get("name") for m in methods})} implemented')
