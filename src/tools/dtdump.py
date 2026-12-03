#!/usr/bin/env python3
"""Read a dt-port crash dump (dt_port --crash-dump FILE): a PowerPC ELF core file of the guest, zstd-compressed.

  dtdump.py info DUMP [--elf dt.elf]      why dt-port stopped; each guest thread's registers and last functions
  dtdump.py objects DUMP [--top N]         live UE3 objects counted by class
  dtdump.py packages DUMP [--top N]        live UE3 objects counted by outermost package (which levels are loaded)
  dtdump.py find DUMP TEXT                 objects whose path contains TEXT (case ignored)
  dtdump.py heaps DUMP                     each heap: used and free bytes, and the block sizes holding the most
  dtdump.py blocks DUMP [--min BYTES]      the largest blocks of the game's heaps, with what points at each
  dtdump.py refs DUMP ADDR                 where in memory the word ADDR is stored (and in which object)
  dtdump.py read DUMP ADDR [COUNT]         words of guest memory (hex)
  dtdump.py extract DUMP                   write the decompressed core next to DUMP (other tools open that)

A .zst dump is decompressed once to the same name without .zst, which later runs (and gdb-multiarch, Ghidra, ...) use.
gdb-multiarch: `gdb-multiarch game/dt.elf DUMP.core` then `info threads`, `thread N`, `info registers`, `x/16wx ADDR`.
Needs Python 3.14 (compression.zstd).
"""
import argparse
import bisect
import mmap
import struct
import sys
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))  # also works under python -I

from rpx_report import REPO_ROOT, parse_sections, parse_symbols  # noqa: E402

# UE3 globals and layouts of this game (Devil's Third, Wii U).
GOBJOBJECTS = 0x104E4D2C  # TArray<UObject*> (FObjectIterator::operator++)
GNAMES = 0x104E4CFC       # TArray<FNameEntry*> (FName::ToString)
OBJECT_OUTER, OBJECT_NAME, OBJECT_CLASS = 0x28, 0x2C, 0x34

NT_PRSTATUS, NT_DT_REASON, NT_DT_THREAD, NT_DT_HEAP = 1, 0x44540000, 0x44540001, 0x44540002


def core_path(dump):
    dump = Path(dump)
    if dump.suffix != '.zst':
        return dump
    out = dump.with_suffix('')
    if not out.exists() or out.stat().st_mtime < dump.stat().st_mtime:
        from compression import zstd
        print(f'decompressing {dump} -> {out}', file=sys.stderr)
        with zstd.open(dump, 'rb') as src, open(out, 'wb') as dst:
            while chunk := src.read(1 << 24):
                dst.write(chunk)
    return out


class Core:
    def __init__(self, dump):
        self.file = open(core_path(dump), 'rb')
        self.data = mmap.mmap(self.file.fileno(), 0, access=mmap.ACCESS_READ)
        d = self.data
        if d[:4] != b'\x7fELF' or d[4] != 1 or d[5] != 2:
            sys.exit('not a 32-bit big-endian ELF core file')
        phoff, = struct.unpack_from('>I', d, 0x1C)
        phnum, = struct.unpack_from('>H', d, 0x2C)
        self.segments, self.notes = [], []
        for i in range(phnum):
            ptype, off, vaddr, _, filesz, _, _, _ = struct.unpack_from('>8I', d, phoff + 32 * i)
            if ptype == 1:
                self.segments.append((vaddr, off, filesz))
            elif ptype == 4:
                self.notes += list(self._notes(off, filesz))
        self.segments.sort()
        self.starts = [s[0] for s in self.segments]

    def _notes(self, off, size):
        d, end = self.data, off + size
        while off + 12 <= end:
            namesz, descsz, ntype = struct.unpack_from('>3I', d, off)
            off += 12
            name = bytes(d[off:off + namesz]).rstrip(b'\0').decode()
            off += (namesz + 3) & ~3
            yield name, ntype, bytes(d[off:off + descsz])
            off += (descsz + 3) & ~3

    def bytes(self, addr, n):
        i = bisect.bisect_right(self.starts, addr) - 1
        if i >= 0:
            vaddr, off, size = self.segments[i]
            if addr + n <= vaddr + size:
                return self.data[off + addr - vaddr:off + addr - vaddr + n]
        return bytes(n)  # (left out of the dump: all zero)

    def u32(self, addr):
        return struct.unpack('>I', self.bytes(addr, 4))[0]

    def array(self, addr):
        data, num = self.u32(addr), self.u32(addr + 4)
        return struct.unpack(f'>{num}I', self.bytes(data, 4 * num)) if num < 10_000_000 else ()


class Symbols:
    def __init__(self, elf):
        self.addrs, self.names = [], []
        if not elf or not Path(elf).exists():
            return
        data = Path(elf).read_bytes()
        sections = parse_sections(data)
        symtab = next(s for s in sections if s.type == 2)
        syms = sorted((s['value'], s['size'], s['name']) for s in parse_symbols(data, symtab, sections[symtab.link])
                      if s['type'] == 2 and s['name'] and s['value'])
        self.addrs = [s[0] for s in syms]
        self.sizes = [s[1] for s in syms]
        self.names = [s[2] for s in syms]

    def describe(self, addr):
        i = bisect.bisect_right(self.addrs, addr) - 1
        if i >= 0 and addr < self.addrs[i] + max(self.sizes[i], 4):
            off = addr - self.addrs[i]
            return f'0x{addr:08X} {self.names[i]}' + (f'+0x{off:X}' if off else '')
        return f'0x{addr:08X}'


class UE3:
    def __init__(self, core):
        self.core = core
        self.names = core.array(GNAMES)
        self.name_offset = self._name_offset()
        self.cache = {}

    def _name_offset(self):
        entry = self.names[0] if self.names else 0  # name 0 is "None"
        for off in range(0, 0x20, 4):
            if self.core.bytes(entry + off, 5) == b'None\0':
                return off
        return 0x10

    def name(self, index, number=0):
        if index >= len(self.names) or not self.names[index]:
            return f'<name {index}>'
        s = self.cache.get(index)
        if s is None:
            raw = self.core.bytes(self.names[index] + self.name_offset, 256)
            s = raw.split(b'\0', 1)[0].decode('latin-1')
            self.cache[index] = s
        return f'{s}_{number - 1}' if number else s

    def object_name(self, obj):
        return self.name(self.core.u32(obj + OBJECT_NAME), self.core.u32(obj + OBJECT_NAME + 4))

    def class_name(self, obj):
        cls = self.core.u32(obj + OBJECT_CLASS)
        return self.object_name(cls) if cls else '?'

    def path(self, obj):
        parts = []
        while obj and len(parts) < 32:
            parts.append(self.object_name(obj))
            obj = self.core.u32(obj + OBJECT_OUTER)
        return '.'.join(reversed(parts))

    def outermost(self, obj):
        for _ in range(32):
            outer = self.core.u32(obj + OBJECT_OUTER)
            if not outer:
                return obj
            obj = outer
        return obj

    def objects(self):
        return [o for o in self.core.array(GOBJOBJECTS) if o]


def cmd_info(core, args):
    syms = Symbols(args.elf)
    regs = {}
    for name, ntype, desc in core.notes:
        if name == 'DTPORT' and ntype == NT_DT_REASON:
            print('stopped:', desc.decode(errors='replace'))
        elif name == 'CORE' and ntype == NT_PRSTATUS:
            pid, = struct.unpack_from('>I', desc, 24)
            regs[pid] = struct.unpack_from('>48I', desc, 72)
    mem = sum(s[2] for s in core.segments)
    print(f'{len(core.segments)} memory segments, {mem >> 20} MB')
    for name, ntype, desc in core.notes:
        if name != 'DTPORT' or ntype != NT_DT_THREAD:
            continue
        info, entries = {}, []
        for line in desc.decode(errors='replace').splitlines():
            key, _, value = line.partition(' ')
            if key == 'entry':
                entries.append(int(value, 16))
            else:
                info.setdefault(key, value)
        pid = int(info['pid'])
        r = regs.get(pid)
        print(f"\n--- thread {pid} {info['name']}" + (' (stopped here)' if 'stopping' in info else '') +
              (f" in {info['import']}" if 'import' in info else ''))
        if r:
            print(f'    pc {syms.describe(r[32])}\n    lr {syms.describe(r[36])}')
            print('    ' + ' '.join(f'r{i}={r[i]:08X}' for i in range(0, 32)))
            # The stack's back chain: each frame's saved LR is the word after the caller's back-chain pointer.
            sp, chain = r[1], []
            for _ in range(24):
                nxt = core.u32(sp)
                if not nxt or nxt <= sp:
                    break
                chain.append(core.u32(nxt + 4))
                sp = nxt
            if chain:
                print('    return addresses:')
                for a in chain:
                    print('      ' + syms.describe(a))
        if entries:
            print(f'    last {min(len(entries), args.entries)} function entries, newest last:')
            for a in entries[-args.entries:]:
                print('      ' + syms.describe(a))


def cmd_objects(core, args):
    ue = UE3(core)
    objs = ue.objects()
    counts = Counter(ue.class_name(o) for o in objs)
    print(f'{len(objs)} objects, {len(counts)} classes')
    for cls, n in counts.most_common(args.top):
        print(f'{n:8} {cls}')


def cmd_packages(core, args):
    ue = UE3(core)
    objs = ue.objects()
    counts = Counter(ue.object_name(ue.outermost(o)) for o in objs)
    print(f'{len(objs)} objects in {len(counts)} packages')
    for pkg, n in counts.most_common(args.top):
        print(f'{n:8} {pkg}')


def cmd_find(core, args):
    ue = UE3(core)
    want = args.text.lower()
    for o in ue.objects():
        p = ue.path(o)
        if want in p.lower():
            print(f'0x{o:08X} {ue.class_name(o)} {p}')


def heaps(core):
    """(handle, tag, start, end, complete, [(addr, size), ...]) for each heap in the dump."""
    out = []
    for name, ntype, desc in core.notes:
        if name == 'DTPORT' and ntype == NT_DT_HEAP:
            handle, tag, start, end, complete, count = struct.unpack_from('>6I', desc, 0)
            words = struct.unpack_from(f'>{2 * count}I', desc, 24)
            out.append((handle, tag.to_bytes(4, 'big').decode(errors='replace'), start, end, complete,
                        list(zip(words[0::2], words[1::2]))))
    if not out:
        sys.exit('this dump has no heap lists (made before dt-port wrote them)')
    return out


def size_text(n):
    return f'{n / (1 << 20):.1f} MB' if n >= 1 << 20 else f'{n / 1024:.1f} KB'


def cmd_heaps(core, args):
    for handle, tag, start, end, complete, blocks in heaps(core):
        used = sum(s for _, s in blocks)
        print(f'\n{tag} 0x{handle:08X} [0x{start:08X}, 0x{end:08X}): {size_text(end - start)}, {len(blocks)} blocks, '
              f'{size_text(used)} used, {size_text(end - start - used)} free' + ('' if complete else ' (busy: no blocks)'))
        by_size = Counter()
        for _, s in blocks:
            if s:
                by_size[s] += s
        for s, total in by_size.most_common(args.top):
            print(f'    {total // s:7} x {size_text(s):>10} = {size_text(total)}')


class Owners:
    """Which live UE3 object an address falls in (the nearest object at or below it, within its class's size)."""

    def __init__(self, core, ue):
        self.core, self.ue = core, ue
        self.objs = sorted(ue.objects())

    def find(self, addr):
        i = bisect.bisect_right(self.objs, addr) - 1
        if i < 0:
            return None
        obj = self.objs[i]
        cls = self.core.u32(obj + OBJECT_CLASS)
        size = self.core.u32(cls + STRUCT_PROPERTIES_SIZE) if cls else 0
        return obj if addr < obj + max(size, 0x40) and size < 0x100000 else None


STRUCT_PROPERTIES_SIZE = 0x50  # UStruct::PropertiesSize (the object's size, for a class)


def refs(core, addr, limit=8):
    """Addresses of aligned words in memory equal to addr."""
    needle, out = struct.pack('>I', addr), []
    for vaddr, off, size in core.segments:
        pos = off
        while len(out) < limit:
            pos = core.data.find(needle, pos, off + size)
            if pos < 0:
                break
            if (pos - off) % 4 == 0:
                out.append(vaddr + pos - off)
            pos += 1
    return out


def describe_ref(core, ue, owners, ref):
    obj = owners.find(ref)
    if obj:
        return f'0x{ref:08X} in {ue.class_name(obj)} {ue.path(obj)} +0x{ref - obj:X}'
    return f'0x{ref:08X}'


def cmd_blocks(core, args):
    ue = UE3(core)
    owners = Owners(core, ue)
    objs = set(owners.objs)
    blocks = [(s, a) for handle, tag, *_, blocks in heaps(core) if handle for a, s in blocks if s >= args.min]
    blocks.sort(reverse=True)
    print(f'{len(blocks)} blocks of at least {size_text(args.min)}, {size_text(sum(s for s, _ in blocks))} in all')
    for size, addr in blocks[:args.top]:
        what = f'{ue.class_name(addr)} {ue.path(addr)}' if addr in objs else \
            ' '.join(f'{core.u32(addr + 4 * i):08X}' for i in range(4))
        print(f'0x{addr:08X} {size_text(size):>10}  {what}')
        for r in refs(core, addr, 3):
            print('        <- ' + describe_ref(core, ue, owners, r))


def cmd_refs(core, args):
    ue = UE3(core)
    owners = Owners(core, ue)
    for r in refs(core, int(args.addr, 0), 64):
        print(describe_ref(core, ue, owners, r))


def cmd_read(core, args):
    addr = int(args.addr, 0)
    for row in range(0, args.count, 4):
        words = [core.u32(addr + 4 * (row + i)) for i in range(min(4, args.count - row))]
        print(f'{addr + 4 * row:08X}: ' + ' '.join(f'{w:08X}' for w in words))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='command', required=True)
    s = sub.add_parser('info')
    s.add_argument('dump')
    s.add_argument('--elf', default=str(REPO_ROOT / 'game' / 'dt.elf'), help='for function names (default game/dt.elf)')
    s.add_argument('--entries', type=int, default=16)
    for name in ('objects', 'packages'):
        s = sub.add_parser(name)
        s.add_argument('dump')
        s.add_argument('--top', type=int, default=40)
    s = sub.add_parser('find')
    s.add_argument('dump')
    s.add_argument('text')
    s = sub.add_parser('heaps')
    s.add_argument('dump')
    s.add_argument('--top', type=int, default=8, help='block sizes shown per heap')
    s = sub.add_parser('blocks')
    s.add_argument('dump')
    s.add_argument('--min', type=lambda v: int(v, 0), default=1 << 20)
    s.add_argument('--top', type=int, default=40)
    s = sub.add_parser('refs')
    s.add_argument('dump')
    s.add_argument('addr')
    s = sub.add_parser('read')
    s.add_argument('dump')
    s.add_argument('addr')
    s.add_argument('count', type=int, nargs='?', default=16)
    s = sub.add_parser('extract')
    s.add_argument('dump')
    args = p.parse_args()
    if args.command == 'extract':
        print(core_path(args.dump))
        return
    core = Core(args.dump)
    commands = {'info': cmd_info, 'objects': cmd_objects, 'packages': cmd_packages, 'find': cmd_find, 'heaps': cmd_heaps,
                'blocks': cmd_blocks, 'refs': cmd_refs, 'read': cmd_read}
    commands[args.command](core, args)


if __name__ == '__main__':
    main()
