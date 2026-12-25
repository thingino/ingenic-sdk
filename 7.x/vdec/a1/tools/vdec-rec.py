#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Read the A1 decoder's records (debugfs a1-vdec/records).

  vdec-rec.py FILE                 one line a record
  vdec-rec.py FILE regs [N]        the registers job N writes (default: every job)
  vdec-rec.py FILE cmds [N]        its commands
  vdec-rec.py FILE table REG [N]   the table register REG points to, hex
  vdec-rec.py FILE diff FILE2      jobs whose registers differ, addresses left out
"""
import struct
import sys

HEAD = struct.Struct('<IHHIIQII')
MAGIC = 0x43455256
BLOCKS = ((0x2000, 'cache'), (0x1000, 'core'), (0, 'vcmd'))
# core registers that hold an address: low words, the high ones are before them
ADDRESSES = set(range(64, 176)) | set(range(190, 258)) | \
    {326, 328, 334, 336, 339, 341, 348, 350, 356, 358, 443}


def records(name):
    with open(name, 'rb') as f:
        data = f.read()
    at = 0
    while at + HEAD.size <= len(data):
        magic, kind, buf, seq, arg, time, size, _ = HEAD.unpack_from(data, at)
        if magic != MAGIC:
            sys.exit(f'{name}: no record at {at}')
        at += HEAD.size
        if at + size > len(data):
            break
        yield kind, buf, seq, arg, time, struct.unpack_from(f'<{size // 4}I', data, at)
        at += size


def commands(words):
    i = 0
    while i < len(words):
        w = words[i]
        op, count, reg = w >> 27, (w >> 16) & 0x7ff, w & 0xffff
        if op == 0x01:
            yield 'write', reg, words[i + 1:i + 1 + count]
            i += (1 + count + 1) & ~1
        elif op == 0x16:
            yield 'read', reg, (count, words[i + 1])
            i += 4
        elif op == 0x19:
            yield 'jump', w, words[i + 1:i + 4]
            i += 4
        else:
            yield {0x03: 'nop', 0x09: 'stall', 0x18: 'int', 0x1a: 'clear'}.get(op, f'op {op:#x}'), \
                w & 0x7ffffff, words[i + 1:i + 2]
            i += 2


def place(reg):
    for base, name in BLOCKS:
        if reg >= base:
            return name, (reg - base) // 4


def image(words):
    regs = {}
    for op, reg, data in commands(words):
        if op == 'write':
            for k, v in enumerate(data):
                regs[place(reg + 4 * k)] = v
    return regs


def jobs(name):
    return [r[5] for r in records(name) if r[0] == 1]


def main(argv):
    if len(argv) < 2:
        sys.exit(__doc__)
    name, what = argv[1], argv[2] if len(argv) > 2 else ''
    pick = None
    if what in ('regs', 'cmds') and len(argv) > 3:
        pick = int(argv[3])
    if what == '':
        for kind, buf, seq, arg, time, words in records(name):
            text = {1: 'commands', 2: f'table of core {arg}', 3: f'done, {arg}'}.get(kind, kind)
            print(f'{seq} {time / 1e6:.3f} ms buffer {buf} {text} {len(words) * 4} bytes')
    elif what in ('regs', 'cmds'):
        for n, words in enumerate(jobs(name)):
            if pick not in (None, n):
                continue
            print(f'job {n}')
            if what == 'regs':
                for (block, reg), v in sorted(image(words).items()):
                    print(f'  {block} {reg} {v:08x}')
            else:
                for op, reg, data in commands(words):
                    where = '%s %d' % place(reg) if op in ('write', 'read') else f'{reg:#x}'
                    print(f'  {op} {where}', *(f'{x:x}' for x in data))
    elif what == 'table':
        n = -1
        for kind, buf, seq, arg, time, words in records(name):
            n += kind == 1
            if kind == 2 and arg == int(argv[3]) and (len(argv) < 5 or n == int(argv[4])):
                print(f'job {n}')
                for i in range(0, len(words), 8):
                    print(f'  {i * 4:4x}', *(f'{x:08x}' for x in words[i:i + 8]))
    elif what == 'diff':
        a, b = jobs(name), jobs(argv[3])
        differ = 0
        for n, (x, y) in enumerate(zip(a, b)):
            x, y = image(x), image(y)
            d = [k for k in sorted(set(x) | set(y)) if x.get(k) != y.get(k) and
                 not (k[0] == 'core' and k[1] in ADDRESSES)]
            differ += bool(d)
            for k in d:
                print(f'job {n} {k[0]} {k[1]}', *('-' if v is None else f'{v:08x}'
                                                  for v in (x.get(k), y.get(k))))
        print(f'{len(a)} and {len(b)} jobs, {differ} of {min(len(a), len(b))} differ')
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main(sys.argv)
