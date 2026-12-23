#!/usr/bin/env python3
"""A SIMH .tap tape image from a tape's files, for the A3000's SCSI tape
drive (amiga_tape_insert(), sdlami's CD0: on the A3000).

  python3 tools/mktap.py out.tap file1 [file2 ...]

Each file becomes one tape file: records of 512 bytes (a QIC cartridge's
fixed blocks; a last short record padded with zeros), then a filemark; two
filemarks and the end-of-medium marker close the tape. A name ending in
.gz is unpacked first (archive.org's Amix tapes: i_01.cpio.gz ...).
"""
import gzip
import struct
import sys

BLOCK = 512


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    out = open(sys.argv[1], 'wb')
    total = 0
    for name in sys.argv[2:]:
        data = gzip.open(name).read() if name.endswith('.gz') else open(name, 'rb').read()
        if len(data) % BLOCK:
            data += bytes(BLOCK - len(data) % BLOCK)
        rec = struct.pack('<I', BLOCK)
        for i in range(0, len(data), BLOCK):
            out.write(rec + data[i:i + BLOCK] + rec)
        out.write(struct.pack('<I', 0))         # the filemark
        total += len(data)
        print('%-24s %9d bytes, %6d blocks' % (name.split('/')[-1], len(data), len(data) // BLOCK))
    out.write(struct.pack('<II', 0, 0xFFFFFFFF))  # (a second mark: the end of the data)
    out.close()
    print('%d files, %.1f MB' % (len(sys.argv) - 2, total / 1048576))


if __name__ == '__main__':
    main()
