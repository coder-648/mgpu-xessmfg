import os, struct, random
D='/mnt/e/mgpu_trackb_test/bench/synth/clean'
os.makedirs(D, exist_ok=True)
W,H=256,144

def f16_to_f32_bits(h):
    s=(h & 0x8000) << 16
    e=(h >> 10) & 31; m=h & 0x3ff
    if e==0:
        if m==0: return s
        k=0; v=m
        while not (v & 0x400): v <<= 1; k += 1
        e32 = 113 - k
        mant = (v & 0x3ff) << 13
        return s | (e32<<23) | mant
    if e==31:
        return s | (0x7f800000 if m==0 else 0x7fc00000)
    return s | ((e+112)<<23) | (m<<13)

def write_raw(path, fmt, words):
    with open(path,'wb') as f:
        f.write(struct.pack('<4I', W,H,fmt,W*4))
        f.write(struct.pack('<%dI'%len(words), *words))

def finite_h(r):
    # normal f16 bits (e 1..30) + zeros
    t=r.randrange(0,33)
    if t==0: return 0x0000
    if t==1: return 0x8000
    e=r.randint(1,30); m=r.getrandbits(10); s=r.getrandbits(1)
    return (s<<15)|(e<<10)|m

cases={}
r=random.Random(42)
# MV finite normal+zero random, plus explicit extremes
cases['mv_finite']=[ (finite_h(r)) | (finite_h(r)<<16) for _ in range(W*H) ]
for i,pat in enumerate([(0x7BFF,0xFBFF),(0xFBFF,0x7BFF),(0x0000,0x8000),(0x7BFF,0x0000),(0x0001,0x0002)]):
    cases['mv_finite'][i]= pat[0] | (pat[1]<<16)
# MV subnormal bits only
cases['mv_subnorm']=[ (r.randint(1,1023) | (r.randint(0,1)<<15)) | ((r.randint(1,1023) | (r.randint(0,1)<<15))<<16) for _ in range(W*H) ]
# Depth f16-exact finite normal+zero
cases['dp_finite']=[ f16_to_f32_bits(finite_h(r)) for _ in range(W*H) ]
# Depth f16-exact subnormals
cases['dp_subnorm']=[ f16_to_f32_bits(r.randint(1,1023) | (r.randint(0,1)<<15)) for _ in range(W*H) ]
# Also finite colour random already covered; add one more
cases['col_rand2']=[ r.getrandbits(32) for _ in range(W*H) ]

lines=[]
for name,words in cases.items():
    fmt = 24 if name.startswith('col') else 41
    p=os.path.join(D,name+'.raw')
    write_raw(p, fmt, words)
    wp='E:\\mgpu_trackb_test\\bench\\synth\\clean\\%s.raw'%name
    if name.startswith('col'):
        lines.append('fr_codec_bench.exe --manifest synth\\clean\\m_%s.txt --frames 1 --warmup 1 --streams color --define FR_COLOUR_V3=1 > synth\\clean\\res_%s.log 2>&1'%(name,name))
        fr='frame color="%s" color_fmt=24 color_w=%d color_h=%d'%(wp,W,H)
    elif name.startswith('dp'):
        lines.append('fr_codec_bench.exe --manifest synth\\clean\\m_%s.txt --frames 1 --warmup 1 --streams depth --depth-fp16 --define FR_DEPTH_V3=1 > synth\\clean\\res_%s.log 2>&1'%(name,name))
        fr='frame depth="%s" depth_fmt=41 depth_w=%d depth_h=%d'%(wp,W,H)
    else:
        lines.append('fr_codec_bench.exe --manifest synth\\clean\\m_%s.txt --frames 1 --warmup 1 --streams mv --define FR_MV_V3=1 > synth\\clean\\res_%s.log 2>&1'%(name,name))
        fr='frame mv="%s" mv_fmt=34 mv_w=%d mv_h=%d'%(wp,W,H)
    open(os.path.join(D,'m_%s.txt'%name),'w').write(fr+'\n')
open('/mnt/e/mgpu_trackb_test/bench/run_clean.bat','w').write('@echo off\r\ncd /d E:\\mgpu_trackb_test\\bench\r\n'+'\r\n'.join(lines)+'\r\n')
print('ok', list(cases))
