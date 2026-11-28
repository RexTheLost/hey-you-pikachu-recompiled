# LH5 (LHA -lh5-) decoder for Hey You, Pikachu! stage data (the game's own decoder is func_80049F74).
# A stage block in the ROM is: u32 compressed size, u32 unpacked size (big-endian), then LH5 data.
#   python tools/lh5.py <rom.z64> <rom offset> <out.bin>
import struct, sys

DICBIT = 13
NC = 256 + 256 - 3 + 1      # 510 literal/length codes
NP = DICBIT + 1             # 14 position codes
NT = 19
TBIT, CBIT, PBIT = 5, 9, 4


class Bits:
    def __init__(self, data):
        self.data, self.pos, self.buf, self.n = data, 0, 0, 0

    def fill(self, need):
        while self.n < need:
            b = self.data[self.pos] if self.pos < len(self.data) else 0
            self.pos += 1
            self.buf = (self.buf << 8) | b
            self.n += 8

    def peek(self, k):
        self.fill(k)
        return (self.buf >> (self.n - k)) & ((1 << k) - 1)

    def get(self, k):
        if k == 0:
            return 0
        v = self.peek(k)
        self.n -= k
        self.buf &= (1 << self.n) - 1
        return v


def make_table(lengths):
    """Canonical Huffman: {(length, code): symbol}."""
    table, code = {}, 0
    maxlen = max(lengths) if lengths else 0
    for L in range(1, maxlen + 1):
        for sym, l in enumerate(lengths):
            if l == L:
                table[(L, code)] = sym
                code += 1
        code <<= 1
    return table, maxlen


def decode_sym(bits, table, maxlen, single):
    if single is not None:
        return single
    code = 0
    for L in range(1, maxlen + 1):
        code = (code << 1) | bits.get(1)
        if (L, code) in table:
            return table[(L, code)]
    raise ValueError('bad Huffman code')


def read_pt_len(bits, nn, nbit, special):
    n = bits.get(nbit)
    if n == 0:
        return None, bits.get(nbit)
    lens = [0] * nn
    i = 0
    while i < n:
        c = bits.peek(3)
        if c == 7:
            bits.get(3)
            while bits.get(1) == 1:
                c += 1
        else:
            bits.get(3)
        lens[i] = c
        i += 1
        if i == special:
            k = bits.get(2)
            for _ in range(k):
                lens[i] = 0
                i += 1
    return lens, None


def read_c_len(bits, pt):
    n = bits.get(CBIT)
    if n == 0:
        return None, bits.get(CBIT)
    lens = [0] * NC
    i = 0
    while i < n:
        c = decode_sym(bits, *pt)
        if c <= 2:
            if c == 0:
                c = 1
            elif c == 1:
                c = bits.get(4) + 3
            else:
                c = bits.get(CBIT) + 20
            for _ in range(c):
                lens[i] = 0
                i += 1
        else:
            lens[i] = c - 2
            i += 1
    return lens, None


def decompress(data, size):
    bits = Bits(data)
    out = bytearray()
    remaining = 0
    ctab = ptab = None
    while len(out) < size:
        if remaining == 0:
            remaining = bits.get(16)
            lens, single = read_pt_len(bits, NT, TBIT, 3)
            t = (make_table(lens) + (None,)) if lens else ({}, 0, single)
            clens, csingle = read_c_len(bits, t)
            ctab = (make_table(clens) + (None,)) if clens else ({}, 0, csingle)
            plens, psingle = read_pt_len(bits, NP, PBIT, -1)
            ptab = (make_table(plens) + (None,)) if plens else ({}, 0, psingle)
        remaining -= 1
        c = decode_sym(bits, *ctab)
        if c < 256:
            out.append(c)
        else:
            length = c - 256 + 3
            j = decode_sym(bits, *ptab)
            dist = j if j <= 1 else (1 << (j - 1)) + bits.get(j - 1)
            start = len(out) - dist - 1
            for k in range(length):
                out.append(out[start + k])
    return bytes(out[:size])


def stage_block(rom, offset):
    packed, size = struct.unpack('>II', rom[offset:offset + 8])
    return decompress(rom[offset + 8:offset + 8 + packed], size)


if __name__ == '__main__':
    rom = open(sys.argv[1], 'rb').read()
    data = stage_block(rom, int(sys.argv[2], 16))
    open(sys.argv[3], 'wb').write(data)
    print('%d bytes' % len(data))
