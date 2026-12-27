import os, struct
D='/mnt/e/mgpu_trackb_test/bench/synth/mvcase'
os.makedirs(D, exist_ok=True)
W,H=32,8
cases={
 'const0': [0x00000000]*(W*H),
 'const80': [0x00008000]*(W*H),
 'diff1': [0x00000000]+[0x00000001]*(W*H-1),
 'diff_big': [0x00000000]+[0x00008000]*(W*H-1),
 'alt_small': [0x00000000 if i%2==0 else 0x00000001 for i in range(W*H)],
 'alt_big': [0x00000000 if i%2==0 else 0x00008000 for i in range(W*H)],
 'two': [0x12345678, 0x9ABCDEF0]+[0x9ABCDEF0]*(W*H-2),
 'rowramp': [ (i%W) for i in range(W*H) ],
 'colramp': [ (i//W) for i in range(W*H) ],
 'onepix': [0xFFFFFFFF]+[0x00000000]*(W*H-1),
}
lines=[]
for name,words in cases.items():
    p=os.path.join(D, name+'.raw')
    with open(p,'wb') as f:
        f.write(struct.pack('<4I',W,H,34,W*4))
        f.write(struct.pack('<%dI'%len(words), *words))
    wp='E:\\mgpu_trackb_test\\bench\\synth\\mvcase\\%s.raw'%name
    lines.append('fr_codec_bench.exe --manifest synth\\mvcase\\m_%s.txt --frames 1 --warmup 1 --streams mv --define FR_MV_V3=1 > synth\\mvcase\\res_%s.log 2>&1'%(name,name))
    open(os.path.join(D,'m_%s.txt'%name),'w').write('frame mv="%s" mv_fmt=34 mv_w=%d mv_h=%d\n'%(wp,W,H))
open('/mnt/e/mgpu_trackb_test/bench/run_mvcase.bat','w').write('@echo off\r\ncd /d E:\\mgpu_trackb_test\\bench\r\n'+'\r\n'.join(lines)+'\r\n')
print('ok')
