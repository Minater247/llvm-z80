from pathlib import Path
if not __debug__:
 raise RuntimeError('Verification requires assertions')
import json,re,subprocess as sp,sys
import argparse
parser=argparse.ArgumentParser(description='Verify the foreground handoff on the linked image.')
parser.add_argument('image', type=Path)
parser.add_argument('objects', nargs='*')
parser.add_argument('--tools', type=Path, default=Path('build/bin'))
options=parser.parse_args()
d=options.image
plan=json.loads((d/'plan.json').read_text())
cursor=plan['word'];pair=plan['physical_pair'];assert plan['alternate']
def run(*args):return sp.check_output(list(map(str,args)),text=True)
tools=options.tools
listing={};objects=[]
for tag,src in [('boot',d/'start.S'),('code',d/'ordered.s')]:
 lines=[]
 for raw in src.read_text().splitlines():
  op=raw.split(';')[0].strip()
  if not op or op.startswith('.') or op.endswith(':'):lines.append(raw);continue
  label='verify_'+tag+str(len(listing));listing[label]=op
  lines.extend([label+':',raw,label+'_end:'])
 src=d/(tag+'-proof.s');src.write_text('\n'.join(lines)+'\n');obj=src.with_suffix('.o')
 run(tools/'clang','--target=z80','-Wa,-L','-c',src,'-o',obj);objects.append(obj)
elf=d/'proof.elf'
run(tools/'ld.lld','--gc-sections','--enable-non-contiguous-regions','-T',d/'image.ld',*objects,*options.objects,'-o',elf)
run(tools/'llvm-objcopy','-O','binary',elf,d/'proof.bin')
raw=(d/'ordered.bin').read_bytes();assert (d/'proof.bin').read_bytes().ljust(len(raw),b'\0')==raw
sy={t[2]:int(t[0],16) for l in run(tools/'llvm-nm','-an',elf).splitlines() if len(t:=l.split())==3}
code={sy[k]:(op,sy[k+'_end']) for k,op in listing.items() if k in sy}
entry=int(re.search(r'Entry point address:\s*(0x\w+)',run(tools/'llvm-readelf','-h',elf))[1],16)
assert entry==0 and code[entry][0]=='di'
assert len(plan['handlers'])==1 and raw[56]==195 and int.from_bytes(raw[57:59],'little')==sy[plan['handlers'][0]]
def check(table):
 todo=[(entry,(),False,0,False,False,False,0)];seen=set();sites=set()
 def target(arg):return sy[arg] if arg in sy else int(arg,0)
 while todo:
  state=todo.pop()
  if state in seen:continue
  seen.add(state)
  pc,stack,swapped,iff,initialized,resident,active,im=state
  if iff==2:
   if swapped or not resident or im!=1:raise ValueError(('ambiguous IRQ entry',hex(pc),state[2:]))
   sites.add(pc)
  op,n=table[pc];v=op.split(None,1);mn=v[0];args=tuple(s.strip() for s in v[1].split(',')) if len(v)>1 else ()
  oldiff=iff;iff=2 if iff==1 else iff
  if mn=='exx':swapped=not swapped
  elif mn=='di':iff=0
  elif mn=='ei':iff=1;active=True
  elif mn=='im':im=int(args[0])
  if mn=='ld' and args[0]=='('+cursor+')':
   if active:raise ValueError('memory cursor written after publication')
   initialized=True;resident=swapped and args[1]==pair
  if mn=='ld' and args==(pair,'('+cursor+')') and swapped:
   if active:raise ValueError('cursor reloaded after publication')
   resident=initialized
  elif swapped and args:
   lanes=(pair,pair[0],pair[-1])
   if (mn in ('ld','inc','dec','pop','add','adc','sbc','rl','rr','srl','sra','sla') and args[0] in lanes or mn in ('set','res') and args[-1] in lanes or mn in ('ldir','ldi','djnz') and pair in ('de','hl','bc') or mn=='ex' and pair in args):
    if active and mn in ('inc','dec') and args==(pair[-1],) and oldiff==0:pass
    else:
     resident=False
     if active:raise ValueError(('cursor clobbered',hex(pc),op))
  if active and not resident:raise ValueError(('no cursor at first enable',op))
  if mn in ('jr','jp','djnz','call','rst','ret'):
   conditional=len(args)>1 or mn=='djnz' or (mn=='ret' and args)
   if conditional:todo.append((n,stack,swapped,iff,initialized,resident,active,im))
   if mn=='ret':
    assert stack;n,stack=stack[-1],stack[:-1]
   else:
    if mn in ('call','rst'):
     assert len(stack)<24;stack=stack+(n,)
    n=target(args[-1])
  elif mn not in ('exx','ex','di','ei','im','ld','inc','dec','add','adc','sub','sbc','and','or','xor','cp','bit','push','pop','srl','sla','sra','rr','rl','rrca','rlca','cpl','neg','rra','rla','set','res','nop','ldir','ldi','scf','ccf'):
   raise ValueError(('opaque instruction',hex(pc),op))
  todo.append((n,stack,swapped,iff,initialized,resident,active,im))
 return len(seen),len(sites)
print('Reachable foreground states and IRQ entry PCs:',check(code))
for addr in [entry,sy[plan['root']]]:
 modified=dict(code);modified[addr]=('ei',code[addr][1])
 try:check(modified)
 except ValueError:pass
 else:raise AssertionError('unsafe early enable accepted')
print('Rejected both early-enable controls.')
polls=[v for n,v in sy.items() if re.fullmatch('poll_ready_[0-9]+',n)]
for addr in polls:
 modified=dict(code);modified[addr]=('exx',code[addr][1])
 try:check(modified)
 except ValueError:pass
 else:raise AssertionError(('accepted an interruptible bank exchange',addr))
print('Rejected bank exchanges at',len(polls),'unmasked polls.')
