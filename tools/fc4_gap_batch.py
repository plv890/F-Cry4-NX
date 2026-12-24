# FC4 batch: pointer candidates (data + lis/addi, window 32) plus gap starts that look like a whole function.
import sys,os,struct,json
sys.path.insert(0,'tools')
import pointer_fixpoint as pf
img=open('../work/image/game_image.bin','rb').read()
lo,hi=pf.code_range(); pf.CODE_LO,pf.CODE_HI=lo,hi; pf.BUILT_WINDOW=32
d='out/ptrscan/pass1'; os.makedirs(d,exist_ok=True)
gaps=pf.read_gaps(d)
cand=dict(pf.pointer_candidates(img,gaps,lo,hi))
w=lambda a: struct.unpack_from('>I',img,a-0x82000000)[0]
starts=pf.function_starts()
extra={}
for a,s in gaps:
    if s<8 or a in cand or a==0x840B7D20: continue  # 840B7D20: the import thunks
    words=[w(a+4*i) for i in range(s//4)]
    if words[0]==0x7D8802A6: extra[a]=(s,'prolog'); continue        # mflr r12
    ws=words[:]
    while ws and ws[-1]==0: ws.pop()
    if not ws: continue
    x=ws[-1]
    if x==0x4E800420: extra[a]=(s,'bctr')                           # ends in bctr
    elif x>>26==18 and not x&1:                                      # ends in b target
        off=x&0x03FFFFFC; off-=0x04000000 if off&0x02000000 else 0
        t=(a+4*(len(ws)-1)+off)&0xFFFFFFFF
        if t in starts: extra[a]=(s,f'b {t:08X}')
print(len(gaps),'gaps;',len(cand),'pointer candidates;',len(extra),'structural gap starts')
for k,(s,why) in list(extra.items())[:40]: print(hex(k),s,why)
allc=dict(cand)
for k,(s,why) in extra.items(): allc[k]=(s,[])
json.dump({'cand':{hex(k):[v[0],v[1]] for k,v in cand.items()},'extra':{hex(k):v for k,v in extra.items()}},open(d+'/candidates.json','w'))
if '--count' in sys.argv: sys.exit()
gen,log=pf.scratch_codegen(os.path.abspath('sdk/out/win-amd64/rexgluerd.exe'),d,allc)
acc,rej,notes=pf.classify(gen,log,allc)
json.dump({'accepted':{hex(k):v for k,v in acc.items()},'rejected':{hex(k):v for k,v in rej.items()},'notes':{hex(k):v for k,v in notes.items()}},open(d+'/result.json','w'))
print('accepted',len(acc),'rejected',len(rej))
