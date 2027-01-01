#!/usr/bin/env python3
"""Turn an ld64.lld arm64 PIE dynamic executable (LC_MAIN + LC_LOAD_DYLINKER) into a
kernel-entered static executable (LC_UNIXTHREAD, no dyld, fixed base).

Linked with -no_fixup_chains the data pointers are already absolute link-time addresses,
so clearing MH_PIE makes them correct without any dyld rebasing.
"""
import struct
import sys

LC_UNIXTHREAD = 0x5
LC_LOAD_DYLINKER = 0xE
LC_SEGMENT_64 = 0x19
LC_MAIN = 0x80000028
MH_DYLDLINK = 0x4
MH_TWOLEVEL = 0x80
MH_PIE = 0x200000

ARM_THREAD_STATE64 = 6
ARM_THREAD_STATE64_COUNT = 68


def staticize(src, dst):
    data = bytearray(open(src, 'rb').read())
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags = struct.unpack_from('<IiiIIII', data, 0)
    assert magic == 0xfeedfacf, hex(magic)
    off = 32
    cmds = []
    text_vmaddr = None
    entryoff = None
    first_section_off = None
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<II', data, off)
        raw = bytearray(data[off:off + cmdsize])
        cmds.append((cmd, raw))
        if cmd == LC_SEGMENT_64:
            segname = bytes(raw[8:24]).split(b'\0')[0]
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<QQQQ', raw, 24)
            if segname == b'__TEXT':
                text_vmaddr = vmaddr
            nsects = struct.unpack_from('<I', raw, 64)[0]
            for s in range(nsects):
                so = 72 + s * 80
                s_off = struct.unpack_from('<I', raw, so + 48)[0]
                s_size = struct.unpack_from('<Q', raw, so + 40)[0]
                if s_size and s_off and (first_section_off is None or s_off < first_section_off):
                    first_section_off = s_off
        elif cmd == LC_MAIN:
            entryoff = struct.unpack_from('<Q', raw, 8)[0]
        off += cmdsize
    assert text_vmaddr is not None and entryoff is not None
    entry = text_vmaddr + entryoff

    state = bytearray(272)
    struct.pack_into('<Q', state, 29 * 8 + 8 + 8 + 8, entry)  # x[29], fp, lr, sp, pc
    # cpsr at 264, pad at 268 remain zero
    unixthread = struct.pack('<II', LC_UNIXTHREAD, 8 + 8 + len(state)) + \
        struct.pack('<II', ARM_THREAD_STATE64, ARM_THREAD_STATE64_COUNT) + bytes(state)

    kept = []
    for cmd, raw in cmds:
        if cmd in (LC_LOAD_DYLINKER, LC_MAIN):
            continue
        kept.append(raw)
    kept.append(bytearray(unixthread))
    new_sizeofcmds = sum(len(c) for c in kept)
    assert 32 + new_sizeofcmds <= first_section_off, (32 + new_sizeofcmds, first_section_off)
    flags &= ~(MH_DYLDLINK | MH_PIE)
    struct.pack_into('<IIIIII', data, 4, cputype, cpusubtype, filetype, len(kept), new_sizeofcmds, flags)
    out_off = 32
    for c in kept:
        data[out_off:out_off + len(c)] = c
        out_off += len(c)
    data[out_off:32 + sizeofcmds] = b'\0' * (32 + sizeofcmds - out_off) if 32 + sizeofcmds > out_off else b''
    open(dst, 'wb').write(data)
    print(f'{dst}: entry {entry:#x}, ncmds {len(kept)}, sizeofcmds {new_sizeofcmds}, flags {flags:#x}, first section {first_section_off:#x}')


if __name__ == '__main__':
    staticize(sys.argv[1], sys.argv[2])
