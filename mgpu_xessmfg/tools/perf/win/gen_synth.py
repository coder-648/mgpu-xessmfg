import os, struct, random, math
ROOT = r'E:\mgpu_trackb_test\bench\synth'
os.makedirs('/mnt/e/mgpu_trackb_test/bench/synth', exist_ok=True)

# f16 <-> f32 helpers (exact)
def f32_from_f16(bits):
    s = -1.0 if (bits & 0x8000) else 1.0
    e = (bits >> 10) & 0x1F
    m = bits & 0x3FF
    if e == 0:
        v = s * (m / 1024.0) * (2.0 ** -14)
    elif e == 31:
        v = float('nan') if m else s * float('inf')
    else:
        v = s * (1.0 + m / 1024.0) * (2.0 ** (e - 15))
    return struct.unpack('<I', struct.pack('<f', v))[0] if not (isinstance(v,float) and math.isnan(v)) else 0x7FC00000

def write_raw(path, w, h, fmt, words):
    pitch = w * 4
    with open(path, 'wb') as f:
        f.write(struct.pack('<4I', w, h, fmt, pitch))
        f.write(struct.pack('<%dI' % len(words), *words))

def make_words(kind, w, h, stream):
    n = w * h
    rnd = random.Random(1234 + len(kind) + n + (1 if stream=='mv' else 2 if stream=='depth' else 3))
    if kind == 'zero': return [0]*n
    if kind == 'ones': return [0xFFFFFFFF]*n
    if kind == 'rands': return [rnd.getrandbits(32) for _ in range(n)]
    if kind == 'rand2':
        r = random.Random(999); return [r.getrandbits(32) for _ in range(n)]
    if kind == 'ramp': return [(i * 2654435761) & 0xFFFFFFFF for i in range(n)]
    if kind == 'alt': return [0x7FFF8000 if (i & 1) else 0x80007FFF for i in range(n)]
    if kind == 'f16edge':
        vals = [0x0000,0x8000,0x0001,0x7BFF,0xFBFF,0x7C00,0xFC00,0x7E00,0x7FFF,0x8001,0x3C00,0xC000,0x0400,0x83FF]
        if stream == 'colour':
            out=[]
            for i in range(n):
                r=rnd.getrandbits(10); g=rnd.getrandbits(10); b=rnd.getrandbits(10); a=rnd.getrandbits(2)
                out.append(r | (g<<10) | (b<<20) | (a<<30))
            return out
        if stream == 'depth':
            return [f32_from_f16(vals[i % len(vals)]) for i in range(n)]
        # mv: 2x16-bit lanes random edge combos
        return [(vals[i % len(vals)]) | (vals[(i*7+3) % len(vals)] << 16) for i in range(n)]
    if kind == 'colour_wrap':
        # adversarial R-G/B-G wrap and constants
        out=[]
        for i in range(n):
            if i % 5 == 0: r,g,b,a = 0,1023,1023,3
            elif i % 5 == 1: r,g,b,a = 1023,0,0,0
            elif i % 5 == 2: r,g,b,a = 512,511,513,1
            else: r,g,b,a = rnd.getrandbits(10), rnd.getrandbits(10), rnd.getrandbits(10), rnd.getrandbits(2)
            out.append(r | (g<<10) | (b<<20) | (a<<30))
        return out
    raise ValueError(kind)

PATTERNS = ['zero','ones','rands','rand2','ramp','alt','f16edge','colour_wrap']
GEOMS = [(256,144),(1265,711),(3840,2160)]
for (w,h) in GEOMS:
    d = os.path.join('/mnt/e/mgpu_trackb_test/bench/synth', 'g%dx%d' % (w,h))
    os.makedirs(d, exist_ok=True)
    lines=[]
    for k in PATTERNS:
        ps=[]
        for stream,fmt in (('mv',34),('depth',41),('colour',24)):
            p = os.path.join(d, '%s_%s.raw' % (k, stream))
            write_raw(p, w, h, fmt, make_words(k, w, h, stream))
            ps.append('E:\\mgpu_trackb_test\\bench\\synth\\g%dx%d\\%s_%s.raw' % (w,h,k,stream))
        lines.append('frame color="%s" color_fmt=24 color_w=%d color_h=%d mv="%s" mv_fmt=34 mv_w=%d mv_h=%d depth="%s" depth_fmt=41 depth_w=%d depth_h=%d' % (ps[2],w,h,ps[0],w,h,ps[1],w,h))
    with open(os.path.join(d,'manifest.txt'),'w') as f:
        f.write('\n'.join(lines)+'\n')
    print('generated', w, h, len(lines), 'frames')
