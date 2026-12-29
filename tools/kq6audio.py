"""Pack KQ6 CD digital audio for the 3DO port.

  <module>.SPK  speech for one module (see src/speech.c for the layout):
                index + original SOL data (8-bit "old" DPCM nibbles or u8 PCM)
                + lip-sync (sync36) streams.  65535.SPK holds the numbered
                sound-effect clips (RESOURCE.SFX) for DoAudio.
  <num>.AUD     sound-effect clips that replace MIDI songs of the same
                number (DoSound), decoded to unsigned 8-bit PCM:
                  "2-byte patch header, "AUD1", u16 rate, u16 flags, u32 samples, then PCM.
                flags 1 = too big to keep in memory: the clip is streamed as
                <num>.MUS (written by gmrender with -pcm) and this file has
                no PCM.
usage: kq6audio.py <KQ6 dir> <out dir>"""
import os, sys, struct
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sci11res as R

DPCM8 = [0, 1, 2, 3, 6, 10, 15, 21]
STREAM_LIMIT = 100000      # decoded bytes; bigger clips are streamed

def decode_sol(data, flags):
    """SOL payload -> unsigned 8-bit mono PCM (old SCI1.1 DPCM8)"""
    if not flags & 1:
        return bytes(data)
    out = bytearray(len(data) * 2); s = 0x80; i = 0
    for b in data:
        for nib in (b >> 4, b & 15):
            last = s
            if nib & 8: s = (s - DPCM8[7 - (nib & 7)]) & 255
            else: s = (s + DPCM8[nib & 7]) & 255
            out[i] = (last + s) >> 1; i += 1
    return bytes(out)

def write_spk(path, entries):
    """entries: list of (key, solbytes, rate, fmt, syncbytes)"""
    entries.sort(key=lambda e: e[0])
    n = len(entries)
    hdr = bytearray(b'SPK1' + struct.pack('<I', n))
    idx = bytearray(); body = bytearray()
    base = 8 + n * 20
    for key, sol, rate, fmt, sync in entries:
        so = 0
        if sync:
            so = base + len(body); body += sync
            if len(body) & 1: body.append(0)
        ao = base + len(body); body += sol
        if len(body) & 1: body.append(0)
        idx += struct.pack('<IIIIHBB', key, ao, len(sol), so, len(sync), 1 if rate == 11025 else 0, fmt)
    with open(path, 'wb') as f:
        f.write(hdr + idx + body)
    return len(hdr) + len(idx) + len(body)

def main(src, dst):
    os.makedirs(dst, exist_ok=True)
    res = R.load_all(src)
    aud = open(os.path.join(src, 'RESOURCE.AUD'), 'rb').read()
    sfx = open(os.path.join(src, 'RESOURCE.SFX'), 'rb').read()
    total = 0; nclips = 0
    for (t, mod), m in sorted(res.items()):
        if t != 16 or mod == 65535: continue
        ents = []
        for (noun, verb, cond, seq), off, sync, rave in R.parse_audio36_map(m):
            h = R.sol_header(aud, off + sync + rave)
            if not h: continue
            rate, flags, size, hl = h
            a = off + sync + rave + hl
            key = noun << 24 | verb << 16 | cond << 8 | seq
            ents.append((key, aud[a:a + size], rate, 1 if flags & 1 else 0, aud[off:off + sync] if sync else b''))
        total += write_spk(os.path.join(dst, '%d.SPK' % mod), ents); nclips += len(ents)
    # numbered clips (RESOURCE.SFX)
    sm = R.parse_sfx_map(open(os.path.join(src, '65535.MAP'), 'rb').read()[2:])
    sounds = set(n for (t, n) in res if t == 4)
    ents = []; streamed = []
    for num, off in sorted(sm.items()):
        rate, flags, size, hl = R.sol_header(sfx, off)
        sol = sfx[off + hl:off + hl + size]
        ents.append((num, sol, rate, 1 if flags & 1 else 0, b''))
        pcm = decode_sol(sol, flags)
        if len(pcm) > STREAM_LIMIT:
            streamed.append((num, rate))
            body = b''; fl = 1
        else:
            body = pcm; fl = 0
        with open(os.path.join(dst, '%d.AUD' % num), 'wb') as f:
            f.write(b'\x8d\x00AUD1' + struct.pack('<HHI', rate, fl, len(pcm)) + body)
            total += 12 + len(body)
        if fl:
            with open(os.path.join(dst, '%d.raw' % num), 'wb') as f: f.write(pcm)
    total += write_spk(os.path.join(dst, '65535.SPK'), ents)
    print(nclips, 'speech clips,', len(ents), 'sfx clips,', total, 'bytes; streamed:', streamed)

if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])
