# SPDX-License-Identifier: GPL-3.0-or-later
"""What a build gives a new disk, kept beside a disk so that an update can tell what a newer build changed.
defaults.py save IMAGE DIR     the build's registry and the names of its Windows files, into DIR
defaults.py changes OLD NEW    two such folders: registry.txt and removed.txt, into NEW"""
import os, shutil, struct, sys

HIVES = ('software', 'system', 'default')
# of the SYSTEM hive only what a build decides: the rest is this machine's (Setup, devices, profiles)
SYSTEM = ('controlset001\\services', 'controlset001\\control')
SKIP_UNDER = ('windows/system32/config/', 'windows/syswow64/config/', 'windows/system32/drivers/etc/')
SKIP = {'windows/win.ini', 'windows/system.ini'}


def files(lst):
    """the Windows files the build lists (Windows/path=Mac path) that an update looks after: name -> Mac path"""
    out = {}
    for line in open(lst, encoding='utf-8'):
        if '=' not in line:
            continue
        name, path = (s.strip().strip('"') for s in line.split('=', 1))
        low = name.lower()
        if low.startswith('windows/') and not low.startswith(SKIP_UNDER) and low not in SKIP and not os.path.isdir(path):
            out[name] = path
    return out


def hive(path):
    """a registry hive as {key path: {value name: (type, data)}}"""
    h = open(path, 'rb').read()
    u16 = lambda o: struct.unpack_from('<H', h, o)[0]
    u32 = lambda o: struct.unpack_from('<I', h, o)[0]
    cell = lambda off: 0x1000 + off + 4
    name = lambda o, n, short: h[o:o + n].decode('latin-1' if short else 'utf-16-le')

    def data(vk):
        size, off, kind = u32(vk + 4), u32(vk + 8), u32(vk + 12)
        if size & 0x80000000:
            return kind, h[vk + 8:vk + 8 + (size & 0x7fffffff)]
        if not size:
            return kind, b''
        at = cell(off)
        if size > 16344 and h[at:at + 2] == b'db':
            parts, table = u16(at + 2), cell(u32(at + 4))
            whole = b''.join(h[cell(u32(table + 4 * i)):cell(u32(table + 4 * i)) + 16344] for i in range(parts))
            return kind, whole[:size]
        return kind, h[at:at + size]

    def subkeys(off):
        at = cell(off)
        tag, count = h[at:at + 2], u16(at + 2)
        for i in range(count):
            if tag in (b'lf', b'lh'):
                yield u32(at + 4 + 8 * i)
            elif tag == b'li':
                yield u32(at + 4 + 4 * i)
            elif tag == b'ri':
                yield from subkeys(u32(at + 4 + 4 * i))

    out = {}

    def key(off, path):
        nk = cell(off)
        assert h[nk:nk + 2] == b'nk'
        values = {}
        if u32(nk + 0x24):
            table = cell(u32(nk + 0x28))
            for i in range(u32(nk + 0x24)):
                vk = cell(u32(table + 4 * i))
                values[name(vk + 0x14, u16(vk + 2), u16(vk + 0x10) & 1)] = data(vk)
        out[path] = values
        if u32(nk + 0x14):
            for child in subkeys(u32(nk + 0x1c)):
                c = cell(child)
                n = name(c + 0x4c, u16(c + 0x48), u16(c + 2) & 0x20)
                key(child, path + '\\' + n if path else n)

    key(u32(0x24), '')
    return out


def registry_changes(old, new):
    """lines: hive, key, value name, what it was (type:hex, or -), what it is now (or -); a key alone: name is '*'"""
    lines = []
    for which in HIVES:
        a, b = hive(os.path.join(old, which)), hive(os.path.join(new, which))
        fold = {k.lower(): k for k in a}
        for path, values in b.items():
            if which == 'system' and not path.lower().startswith(SYSTEM):
                continue
            was = a.get(fold.get(path.lower()))
            if was is None:
                lines.append((which, path, '*', '-', '+'))
                was = {}
            for n in sorted(set(was) | set(values), key=str.lower):
                x, y = was.get(n), values.get(n)
                if x != y:
                    text = lambda v: '-' if v is None else '%d:%s' % (v[0], v[1].hex())
                    lines.append((which, path, n, text(x), text(y)))
    return [l for l in lines if not any(c in f for f in l for c in '\t\r\n')]


def save(image, out):
    out_new = out + '.new'
    shutil.rmtree(out_new, ignore_errors=True)
    os.makedirs(out_new)
    boot = os.path.join(os.path.dirname(image), 'boot')
    for which in HIVES:
        shutil.copyfile(os.path.join(boot, 'bootdata/preinstall', which), os.path.join(out_new, which))
    with open(os.path.join(out_new, 'files'), 'w', encoding='utf-8') as f:
        f.write(''.join(n + '\n' for n in sorted(files(os.path.join(boot, 'preinstall.effective.lst')))))
    shutil.rmtree(out, ignore_errors=True)
    os.rename(out_new, out)


def changes(old, new):
    with open(os.path.join(new, 'registry.txt'), 'w', encoding='utf-8', newline='') as f:
        f.write(''.join('\t'.join(l) + '\r\n' for l in registry_changes(old, new)))
    have = {n.lower() for n in open(os.path.join(new, 'files'), encoding='utf-8').read().split('\n')}
    gone = [n for n in open(os.path.join(old, 'files'), encoding='utf-8').read().split('\n') if n and n.lower() not in have]
    with open(os.path.join(new, 'removed.txt'), 'w', encoding='utf-8', newline='') as f:
        f.write(''.join(n.replace('/', '\\') + '\r\n' for n in gone))


if __name__ == '__main__':
    if len(sys.argv) != 4 or sys.argv[1] not in ('save', 'changes'):
        sys.exit(__doc__)
    {'save': save, 'changes': changes}[sys.argv[1]](sys.argv[2], sys.argv[3])
