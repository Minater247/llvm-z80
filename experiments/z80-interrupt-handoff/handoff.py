"""Build a Z80 register handoff in a linked image and compare interrupt entry conventions."""
from collections import Counter,defaultdict
import json
from pathlib import Path
import re,sys,subprocess as sp
import argparse
parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mode', choices=['static', 'lookup', 'original-lookup'], default='static',
                    help='select the fixed-location handoff or a PC lookup control')
parser.add_argument('--tools', type=Path, default=Path('build/bin'), help='LLVM tool directory')
parser.add_argument('--interrupt-abi',choices=['default','whole-program'],default='default')
parser.add_argument('base',type=Path);parser.add_argument('out',type=Path)
parser.add_argument('objects',nargs='*');options=parser.parse_args()
if options.interrupt_abi!='whole-program':parser.error('register handoff requires the whole-program interrupt ABI')
if not __debug__:raise RuntimeError('the experimental legality checks require assertions')
base,out=options.base,options.out;out.mkdir(exist_ok=True)
tools=options.tools
def run(*args):
 return sp.check_output(list(map(str,args)),text=True)
asm=(base/'ordered.s').read_text()
ir=run(tools/'llvm-dis',base/'ordered.elf.0.5.precodegen.bc','-o','-')
attrs=dict(re.findall(r'^attributes #(\d+) = \{ (.*) \}',ir,re.M))
roots=defaultdict(set)
for name,n in re.findall(r'^define [^@\n]+@([\w.]+)\([^\n]*?\)[^{\n]*?#(\d+)\b',ir,re.M):
 for key in ['noreturn','"interrupt"']:
  if key in attrs[n]: roots[key].add(name)
words=set(re.findall(r'^@([\w.]+) = (?:internal|private) [^\n]*?global i16 ',ir,re.M))
def direct_word(w):
 ref=r'@'+re.escape(w)+r'(?![\w.])'
 for l in ir.splitlines():
  if not re.search(ref,l) or l.lstrip().startswith('@'+w+' ='):continue
  if 'volatile' in l or 'atomic' in l or not re.search(r'(?:load i16,|store i16 [^,]+,) ptr '+ref+r'(?:,|$)',l):
   return False
 return True
words={w for w in words if direct_word(w)}
chunks={}; ops={}; labels={}; origins={}; lineids={}
def ins(line):
 s=line.split(';')[0].strip()
 if not s or s.endswith(':') or s.startswith('.'):return None
 t=s.split(None,1)
 return (t[0],tuple(a.strip() for a in t[1].split(',')) if len(t)>1 else ())
for m in re.finditer(r'^([\w.]+):[^\n]*; @[^\n]*\n(.*?)^\s*\.size\s+\1,',asm,re.M|re.S):
 f=m[1];lines=m[2].splitlines();chunks[f]=lines;origins[f]=(m.start(2),m.end(2));ops[f]=[];labels[f]={};lineids[f]=[]
 for j,l in enumerate(lines):
  s=l.split(';')[0].strip()
  if s.endswith(':'): labels[f][s[:-1]]=len(ops[f])
  if op:=ins(l):lineids[f].append(j);ops[f].append(op)
assert roots['"interrupt"'] <= set(chunks)
def succ(f,i):
 op,args=ops[f][i];edges=[]
 if op in ('jp','jr','djnz'):
  assert args[-1] in labels[f], (f,i,args)
  edges.append(labels[f][args[-1]])
  if len(args)==1 and op!='djnz':return edges
 if op in ('reti','retn') or op=='ret' and not args:return edges
 if i+1<len(ops[f]):edges.append(i+1)
 return edges
def parity(f):
 states={0:False};todo=[0]
 while todo:
  i=todo.pop();v=states[i]^(ops[f][i][0]=='exx')
  for j in succ(f,i):
   if j not in states:states[j]=v;todo.append(j)
   else:assert states[j]==v,(f,j,'ambiguous EXX')
 return states
def call(op):return op[1][-1] if op[0]=='call' else None
callers=defaultdict(list)
for f,ls in ops.items():
 for i,op in enumerate(ls):
  if g:=call(op):callers[g].append((f,i))
def sink(f):
 # Find a closed suffix with a single fallthrough entrance and a loop backedge.
 edges=[succ(f,i) for i in range(len(ops[f]))]
 starts={e for i,es in enumerate(edges) for e in es if e<i}
 for a in sorted(starts):
  if not any(e<a for es in edges[a:] for e in es) and not any(e>=a for es in edges[:a-1] for e in es) and edges[a-1]==[a] and all(edges[a:]):
   pred=defaultdict(list)
   for i,es in enumerate(edges[a:],a):
    for e in es:pred[e].append(i)
   seen={a};todo=[a]
   while todo:
    for e in pred[todo.pop()]:
     if e not in seen:seen.add(e);todo.append(e)
   if len(seen)==len(edges)-a:return a
 return None
plans=[]
for root in roots['noreturn'] & chunks.keys():
 start=sink(root)
 if start is None: continue
 top=set((root,i) for i in range(start,len(ops[root])))
 helpers={f for f,sites in callers.items() if f in chunks and sites and all(s in top for s in sites) and not any(map(call,ops[f])) and re.search(r'(?m)^\s*\.global\s+'+re.escape(f)+r'\s*$',asm) is None}
 for f in helpers:
  assert all(not parity(f)[i] for i,(op,_) in enumerate(ops[f]) if op=='ret')
 hits=Counter()
 for f in helpers:
  ph=parity(f)
  for i,(op,args) in enumerate(ops[f]):
   if op=='ld' and args[0] in ('hl','de','bc') and args[1].strip('()') in words and args[1].startswith('('):
    hits[args[1][1:-1],args[0],ph[i]]+=len(callers[f])
 for (word,pair,alt),score in hits.items():
  kept={f for f in helpers if any('('+word+')' in a for _,a in ops[f])}
  plans.append((score,root,start,kept,word,pair,alt))
assert plans
score,root,start,helpers,word,pair,alt=max(plans,key=lambda p:p[0])
isrs=[f for f in roots['"interrupt"'] if f in chunks]
assert all(roots[k] for k in ['noreturn','"interrupt"'])
print(dict(root=root,first=start,helpers=sorted(helpers),word=word,physical_pair=pair,alternate=alt,handlers=isrs,weighted_sites=score),flush=True)
assert isrs and all(x[0] not in ('ei','retn') for f in isrs for x in ops[f][:-2])
maddr='('+word+')';low=pair[-1]
spec={root:start,**dict.fromkeys(helpers,0)}
# RAM=0, inactive physical pair=1, visible physical pair=2.
names={};changes={};marks=[];serial=0
def mark(mode):
 global serial
 name='handoff_loc_'+str(serial);serial+=1;marks.append((name,mode));return name+':'
def interruptible(seq, targets):
 states=[set() for _ in seq];states[0]={0,1,2};todo=[0]
 while todo:
  i=todo.pop();op,args=seq[i];incoming=states[i]
  after={0} if op=='di' else {1} if op=='ei' else {0,1,2} if op=='call' else {2 if m==1 else m for m in incoming}
  edges=[]
  if op in ('jr','jp','djnz'):
   if args[-1] not in targets:raise ValueError(('opaque jump',op,args))
   edges.append(targets[args[-1]])
  if (op not in ('jp','jr','ret','reti','retn') or (op in ('jp','jr') and len(args)>1) or (op=='ret' and args)) and i+1<len(seq):edges.append(i+1)
  for j in edges:
   if after-states[j]:states[j]|=after;todo.append(j)
 return [2 in st for st in states]

def compress_masks(f,text):
 mode=0;mode_at={};seq=[];indexes=[];targets={};ls=text.splitlines()
 modes=dict(marks)
 for j,l in enumerate(ls):
  t=l.split(';')[0].strip()
  if t.endswith(':'):
   targets[t[:-1]]=len(seq)
   mode=modes.get(t[:-1],mode)
  elif op:=ins(l):
   mode_at[len(seq)]=mode;seq.append(op);indexes.append(j)
 can_irq=interruptible(seq,targets)
 last=0
 for j,l in enumerate(ls):
  if l.strip().rstrip(':') in modes:ls[j]=''
 for i,j in enumerate(indexes):
  if can_irq[i] and last!=mode_at[i]:
   ls[j]=mark(mode_at[i])+'\n'+ls[j];last=mode_at[i]
 if last:ls.append(mark(0))
 return '\n'.join(ls)+'\n'

# Keeping a leaf in the region needs a distinct PC range if other callers
# enter that leaf with RAM authoritative. Price the extra copy against the
# spills at its owned callers.
clones={}
for callee,sites in callers.items():
 owned=[(f,i) for f,i in sites if f in spec and i>=spec[f]]
 if not owned or callee in helpers or callee not in chunks:continue
 code=ops[callee]
 if any(op in ('exx','call','rst','reti','retn','ei','di') or maddr in args for op,args in code):continue
 if not alt and any(implicit_op not in ('ld','srl','inc','dec','nop','jr','jp','ret') for implicit_op,_ in code):continue
 if not alt and any(any(re.search(r'(?<!\w)(?:'+pair+'|'+pair[0]+'|'+low+r')(?!\w)',a) for a in args) for _,args in code):continue
 if len(code)>len(owned)*4:continue
 if any(op in ('jp','jr','djnz') and args[-1] not in labels[callee] for op,args in code):continue
 clones[callee]='handoff_owned_'+callee
print('owned leaf versions',clones)
def implicit_pair_clobber(op,pair):
 if op=='djnz':return pair=='bc'
 if op=='exx':return False
 if op in ('ld','add','adc','sub','sbc','cp','inc','dec','or','and','xor',
           'cpl','neg','scf','ccf','rrca','rlca','rla','rra','srl','sra',
           'sla','rl','rr','bit','set','res','push','pop','di','ei','nop',
           'call','jp','jr','ret','ex'):return False
 return True
def changes_for(f,a):
 p=parity(f);ls=chunks[f].copy();phase=None
 preemptible=interruptible(ops[f],labels[f])
 def mode(i):return 2 if p[i]==alt else 1
 for i in range(a,len(ops[f])):
  op,args=ops[f][i];l=lineids[f][i];md=mode(i);new=[ls[l]]
  visible=(md==2)
  if op=='ld' and args[1]==maddr:
   assert not preemptible[i],(f,i,'read can race interrupt')
   dst=args[0]
   if dst==pair and visible:new=[]
   elif dst in ('hl','de','bc','ix','iy'):
    new=([] if visible else [' exx'])+[' push '+pair]+([] if visible else [' exx'])+[' pop '+dst]
   else:raise ValueError((f,i,op,args))
  elif op=='ld' and args[0]==maddr:
   assert not preemptible[i],(f,i,'write can race interrupt')
   if args[1]=='a':
    prev=i-1
    while ops[f][prev][0]=='exx':prev-=1
    assert ops[f][prev]==('ld',('a',low)) and mode(prev)==2,(f,i)
    new=[]
   elif args[1]==pair and visible:new=[]
   else:raise ValueError((f,i,args))
  elif op=='call' and args[-1] in clones:
   assert not p[i]
   new=[ls[l].replace(args[-1],clones[args[-1]])]
  elif op=='call' and args[-1] not in helpers:
   assert not visible and args[-1] in chunks,(f,i,args)
   # Flush before entering code with an independent register allocation.
   new=[' exx',' ld '+maddr+','+pair,mark(0),' exx',ls[l],' exx',' ld '+pair+','+maddr,mark(2),' exx']
  elif visible and op!='exx':
   assert not implicit_pair_clobber(op,pair),(f,i,'unknown implicit register use',op)
   touches=any(re.search(r'(?<!\w)(?:'+pair+'|'+pair[0]+'|'+low+r')(?!\w)',x) for x in args)
   if touches:
    # Only updates implementing the eliminated store may write the live pair.
    permitted=op=='ld' and args[0]=='a' and args[1] in (low,'('+pair+')')
    if op in ('inc','dec') and args==(low,):
     j=i+1
     permitted=ops[f][j]==('ld',('a',low))
     j+=1
     while j<len(ops[f]) and ops[f][j][0]=='exx':j+=1
     permitted &= j<len(ops[f]) and ops[f][j]==('ld',(maddr,'a'))
    assert permitted and not preemptible[i],(f,i,op,args)
  if not new:
   ls[l]='';continue
  if phase!=md or (i==a and f!=root):
   new.insert(0,mark(md))
  # Split the generated register bridge at the actual EXX boundaries.
  current=md;expanded=[]
  for q in new:
   expanded.append(q)
   if q.strip()=='exx':
    current=3-current if current else 0;expanded.append(mark(current))
   elif q.endswith(':') and q.startswith('handoff_loc_'):
    current=dict(marks)[q[:-1]]
  phase=current;ls[l]='\n'.join(expanded)
 if f==root:
  # Insert on the unique fallthrough edge, before any branch target labels.
  l=lineids[f][a-1];assert p[a]==False
  ls[l]+='\n'+'\n'.join(([' exx'] if alt else [])+[' ld '+pair+','+maddr,mark(2)]+([' exx',mark(1)] if alt else []))
 ls.append(mark(0));return '\n'.join(ls)+'\n'
def recolor(source,dest):
 # Relocate a locally consumed state load only after establishing that its
 # original pair is overwritten or dead on return. A caller can still use
 # that pair for an independent address elsewhere in the region.
 lanes={source:dest,source[0]:dest[0],source[1]:dest[1],'('+source+')':'('+dest+')'}
 for f,lo in spec.items():
  ph=parity(f);code=ops[f];replacements=set()
  for i in range(lo,len(code)):
   if ph[i]!=alt or code[i]!=('ld',(source,maddr)):continue
   j=i+1
   if code[j]==('ld',('a','('+source+')')):j+=1
   elif code[j] in [('inc',(source[-1],)),('dec',(source[-1],))] and code[j+1]==('ld',('a',source[-1])) and code[j+2]==('ld',(maddr,'a')):j+=2
   else:raise ValueError('state use needs an explicit transfer')
   replacements.update(range(i,j))
   for k in range(j,len(code)):
    op,aa=code[k]
    if op=='ret' and not aa:break
    if op=='ld' and aa[0]==source and aa[1] not in lanes:break
    if op in ('call','exx','ex','jp','jr','djnz') or implicit_pair_clobber(op,source) or any(t in lanes for t in aa):raise ValueError('old pair remains live')
   else:raise ValueError('unresolved live-out')
  for i in replacements:
   op,aa=code[i];aa=tuple(lanes.get(x,x) for x in aa);code[i]=(op,aa)
   chunks[f][lineids[f][i]]=' '+op+' '+', '.join(aa)
source=pair;saved_ops={f:ops[f].copy() for f in spec};saved_lines={f:chunks[f].copy() for f in spec}
failures=[];viable=[];original_clones=clones.copy()
def cost(body):
 total=0
 for line in body.splitlines():
  parsed=ins(line)
  if not parsed:continue
  op,operands=parsed
  # The placement-sensitive register forms differ in stack traffic, bank
  # activations and the prefix on a word transfer through BC or DE.
  if op=='push':total+=11
  elif op=='pop':total+=10
  elif op=='exx':total+=4
  elif op=='ld' and maddr in operands:
   total+=16 if 'hl' in operands else 13 if 'a' in operands else 20
  elif op=='ld' and any(q.startswith('(') for q in operands):total+=7
  else:total+=4
 return total
for candidate in dict.fromkeys((source,'bc','de','hl')):
 for f in spec:ops[f]=saved_ops[f].copy();chunks[f]=saved_lines[f].copy()
 changes.clear();marks.clear();serial=0;clones=original_clones.copy()
 pair=candidate;low=pair[-1]
 try:
  if candidate!=source:
   clones.clear();recolor(source,candidate)
  for f,a in spec.items():changes[f]=changes_for(f,a)
  work=sum(cost(body)*(1 if f==root else len(callers[f])) for f,body in changes.items())
  viable.append(((work,len(marks),candidate!=source),candidate,changes.copy(),marks.copy(),serial,clones.copy()))
 except (AssertionError,ValueError,IndexError) as err:
  failures.append((candidate,str(err)))
if not viable:raise ValueError(('no legal assignment',failures))
_,pair,changes,marks,serial,clones=min(viable,key=lambda v:v[0]);low=pair[-1]
print('chosen register',pair,'alternate',alt,'previous assignments',failures)
changes={f:compress_masks(f,body) for f,body in changes.items()}
static=options.mode=='static'
fold=options.mode!='original-lookup'
def rewrite(body, transform):
 lines=body.splitlines()
 ids=[i for i,l in enumerate(lines) if ins(l)]
 code=[ins(lines[i]) for i in ids]
 transform(lines,ids,code)
 return '\n'.join(lines)+'\n'
if static:
 assert alt and not any(' ld '+maddr+','+pair in b for b in changes.values())
 def publish(lines,ids,code):
  pattern=[('ei',()),('exx',()),('ld',(pair,maddr)),('exx',())]
  matches=[i for i in range(len(code)) if code[i:i+4]==pattern]
  assert len(matches)==1
  i=matches[0]
  assert not any(l.split(';')[0].strip().endswith(':') and not l.startswith('handoff_loc_') for l in lines[ids[i]:ids[i+3]])
  lines[ids[i]]=''
  lines[ids[i+2]]+='\n ei'
 changes[root]=rewrite(changes[root],publish)
 for f in helpers:
  def neutral_poll(lines,ids,code):
   if code[:2]==[('di',()),('exx',())]:return
   assert code[:4]==[('exx',()),('bit',('0','(hl)')),('jr',('z',code[2][1][-1])),('di',())]
   assert code[2][1][-1]+':' in changes[f] and code[4][0]=='ld'
   fn=re.search(r'^define [^@\n]+@'+re.escape(f)+r'\(.*?^}',ir,re.M|re.S)
   ports=re.findall(r'load volatile i8, ptr inttoptr \(i16 (\d+) to ptr\)',fn[0])
   assert len(ports)==1 and re.search(r'and i8 [^,]+, 1\b',fn[0])
   assert code[5][0]=='ld' and code[5][1][0]=='a' and code[4][1][1].lstrip('-').isdigit()
   lines[ids[0]]=''
   lines[ids[1]]=' ld a,('+ports[0]+')\n rrca'
   lines[ids[2]]=' jr nc,'+code[2][1][-1]
   lines[ids[3]]+='\n exx'
  changes[f]=rewrite(changes[f],neutral_poll)
if fold:
 def consume(lines,ids,code):
  pattern=[('di',()),('exx',()),('push',(pair,)),('exx',()),('pop',('hl',)),('ei',()),('sub',('l',))]
  matches=[i for i in range(len(code)) if code[i:i+7]==pattern]
  assert len(matches)==1
  i=matches[0]
  # Prove both lanes of the former pop destination die on every continuation.
  targets={}
  for j,l in enumerate(lines):
   lab=l.split(';')[0].strip()
   if lab.endswith(':'):
    import bisect
    targets[lab[:-1]]=bisect.bisect_left(ids,j)
  todo=[(i+7,3)];seen=set()
  while todo:
   j,mask=todo.pop()
   if (j,mask) in seen:continue
   seen.add((j,mask))
   op,aa=code[j]
   if op=='ld' and aa[0] in ('l','h','hl'):
    assert not any(re.search(r'(?<!\w)(?:hl|h|l)(?!\w)',q) for q in aa[1:])
    mask &= ~{'h':2,'l':1,'hl':3}[aa[0]]
    if not mask:continue
   elif op=='call' and aa[-1] in helpers:
    seq=[ins(l) for l in changes[aa[-1]].splitlines() if ins(l)]
    # Every register-indirect HL access in these leaves is in the other bank.
    phase=False
    for hop,ha in seq:
     if hop=='exx':phase=not phase
     elif not phase:assert not any(re.search(r'(?<!\w)(?:hl|h|l)(?!\w)',q) for q in ha)
    assert not phase
   elif op in ('jp','jr'):
    todo.append((targets[aa[-1]],mask))
    if len(aa)==1:continue
   else:
    assert op in ('bit','ld','di','ei','rlca','rrca','and','or','cp','dec','inc','ex','add','xor','sub','set','res'),(j,op)
    assert not any(re.search(r'(?<!\w)(?:hl|'+('h' if mask==2 else 'l' if mask==1 else 'h|l')+r')(?!\w)',q) for q in aa),(j,aa,mask)
   todo.append((j+1,mask))
  for j in range(i+2,i+7):lines[ids[j]]=''
  # EI's delay covers EXX. The subtract reads the same version even if an
  # interrupt arrives immediately after the bank is restored.
  lines[ids[i+2]]=' sub '+low+'\n ei\n exx'
 changes[root]=rewrite(changes[root],consume)
def dead_outputs(f,areg,carry):
 # Track the old output through AF exchanges until it is consumed or replaced.
 todo=[(g,i+1,areg,carry,False,False) for g,i in callers[f]];seen=set()
 while todo:
  node=todo.pop()
  if node in seen:continue
  seen.add(node);g,i,a,c,aa,cc=node
  op,v=ops[g][i]
  def unknown():
   print("live or opaque",node,op,v);return False
  if op=='ex' and v==('af',"af'"): a,aa,c,cc=aa,a,cc,c
  elif op in ('jp','jr','ret','call'):
   if len(v)>1 and v[0] in ('c','nc') and c:return unknown()
   if op=='call':
    if v[-1] not in helpers:
     if a or c or v[-1] not in clones:return unknown()
     if any(x in ('ex','call','push','pop') and (x=='call' or any('af' in arg for arg in w)) for x,w in ops[v[-1]]):return unknown()
     todo.extend((g,n,a,c,aa,cc) for n in succ(g,i))
     continue
    if len(v)==1:
     # All these leaves load A before use, preserve AF' and do not read carry.
     h=ops[v[-1]]
     if any(x in ('adc','sbc','rla','rra','rl','rr','ex','call') for x,w in h):return unknown()
     if any(x in ('jp','jr') and w[0] in ('c','nc') for x,w in h):return unknown()
     first=next(((x,w) for x,w in h if 'a' in w),None)
     if not first or first[0]!='ld' or first[1][0]!='a':return unknown()
     a=False
   if op=='ret':return unknown()
  elif op=='ld':
   if a and v[1]=='a':return unknown()
   if v[0]=='a':a=False
  elif op in ('di','ei','exx','nop','djnz'):pass
  elif op in ('inc','dec','bit','set','res'):
   if a and 'a' in v:return unknown()
  elif op in ('and','or','xor','cp','sub','add','sbc','adc'):
   if a and (len(v)<2 or v[0]=='a' or 'a' in v) and not (op=='xor' and v==('a',)):return unknown()
   if c and op in ('adc','sbc'):return unknown()
   c=False
   if op!='cp' and (len(v)<2 or v[0]=='a'):a=False
  elif op in ('rrca','rlca','rra','rla','cpl','neg'):
   if a or c and op in ('rra','rla'):return unknown()
   if op!='cpl':c=False
  elif op in ('ldi','ldir'):pass
  elif op in ('push','pop') and v not in [('af',),("af'",)]:pass
  else:return unknown()
  if a or c or aa or cc:
   for n in succ(g,i):todo.append((g,n,a,c,aa,cc))
 return True
clean=fold
if static:
 for f in helpers:
  if ops[f][0][0]=='exx':
   assert dead_outputs(f,False,True),(f,'outgoing carry')
if clean:
 for f in helpers:
  assert dead_outputs(f,True,False),(f,'outgoing A')
  def erase(lines,ids,seq):
   sites=[i for i in range(len(seq)-1) if seq[i:i+2]==[('inc',(low,)),('ld',('a',low))]]
   assert len(sites)==1 and seq[sites[0]+2:]==[('ei',()),('exx',()),('ret',())]
   lines[ids[sites[0]+1]]=''
  changes[f]=rewrite(changes[f],erase)
 def erase_local(lines,ids,seq):
  matches=[i for i in range(len(seq)-4) if seq[i:i+4]==[('inc',(low,)),('ld',('a',low)),('exx',()),('ei',())] and seq[i+4][0]=='ld' and seq[i+4][1][0]=='a']
  assert len(matches)==1
  lines[ids[matches[0]+1]]=''
 changes[root]=rewrite(changes[root],erase_local)
if static:
 for callee,clone in clones.items():
  changes[root]=changes[root].replace(clone,callee)
 clones.clear()
if static:
 def reuse(lines,ids,seq):
  copies=[i for i,o in enumerate(seq) if o==('ld',(maddr,pair))]
  assert copies
  i=copies[-1]
  j=next(j for j in range(i+1,len(seq)) if seq[j][0]=='ei')
  assert seq[i+1]==('exx',()) and seq[j-2:j+2]==[('exx',()),('ld',(pair,maddr)),('ei',()),('exx',())]
  for op,v in seq[i+2:j-2]:
   assert op in ('call','ld') and maddr not in v
   if op=='call':
    assert v[-1] in chunks and all(hop not in ('exx','call','rst','ei','jp') and maddr not in ha for hop,ha in ops[v[-1]])
  for k in [j-2,j-1,j+1]:lines[ids[k]]=''
 changes[root]=rewrite(changes[root],reuse)

regentry={}
def resident_entry(f,ls):
 code=ops[f];refs=[i for i,(op,aa) in enumerate(code) if maddr in aa]
 if len(refs)<2:return False
 first,last=refs[0],refs[-1]
 if code[first]!=('ld',(pair,maddr)) or code[last]!=('ld',(maddr,pair)):return False
 def endpoint(lo,hi,reverse):
  phase=False;found=None
  for i in (range(hi-1,lo-1,-1) if reverse else range(lo,hi)):
   op,aa=code[i]
   if op=='exx':phase=not phase;continue
   if op not in ('push','pop','ld','add','inc','dec','ex','ei','reti'):return None
   if not phase:continue
   if op==('pop' if reverse else 'push') and aa==(pair,):
    if found is not None:return None
    found=i
   elif any(re.search(r'(?<!\w)(?:'+pair+'|'+pair[0]+'|'+low+r')(?!\w)',q) for q in aa):return None
  if not phase or found is None or code[found-1][0]!='exx' or code[found+1][0]!='exx':return None
  return found
 save=endpoint(0,first,False);restore=endpoint(last+1,len(code),True)
 if save is None or restore is None:return False
 for i in [first,last,save-1,save,save+1,restore-1,restore,restore+1]:ls[lineids[f][i]]=''
 return True
for f in isrs:
 assert ops[f][-2:]==[('ei',()),('reti',())]
 ls=chunks[f].copy();regentry[f]=resident_entry(f,ls)
 if static:
  assert regentry[f]
  changes[f]='\n'.join(ls)+'\n'
  continue
 ls[lineids[f][-2]]='';ls[lineids[f][-1]]=' ret'
 changes[f]=' call handoff_lookup\n'+'\n'.join(ls)+'\n'
 # The entry veneer jumps to this body with a continuation already pushed.
 changes[f]=changes[f].replace(' call handoff_lookup\n',' jp handoff_entry_'+f+'\nhandoff_body_'+f+':\n',1)
for f in sorted(changes,key=lambda f:-origins[f][0]):
 a,b=origins[f];asm=asm[:a]+changes[f]+asm[b:]
for callee,clone in clones.items():
 ls=[f' .section .text.{clone},"ax",@progbits',clone+':',mark(1 if alt else 2)]
 rename={n:clone+'_bb_'+str(i) for i,n in enumerate(labels[callee])}
 for line in chunks[callee]:
  for name in sorted(rename,key=len,reverse=True):
   line=re.sub(re.escape(name)+r'(?!\w)',rename[name],line)
  ls.append(line)
 ls.append(mark(0));asm+='\n'+'\n'.join(ls)+'\n'
ld=(base/'image.ld').read_text()
# Materialize the link-selected restart convention in the standalone assembler.
rst=re.findall(r'Z80_RST\((\w+)\)',ld)
def symbols(elf):
 return {t[2]:int(t[0],16) for l in run(tools/'llvm-nm','-an',elf).splitlines() if len(t:=l.split())==3}
base_sy=symbols(base/'ordered.elf')
for f in rst:
 pattern='*(.text.'+f+')'
 ld=ld.replace(pattern,'KEEP('+pattern+')',1)
startup=(base/'start.S').read_text()
if fold:
 def body_ops(f):
  return [q for l in changes[f].splitlines() if (q:=ins(l))]
 paced=next(f for f in helpers if any(op=='jr' for op,_ in body_ops(f)))
 direct,fast=sorted(helpers-{paced},key=lambda f:-len(body_ops(f)))
 assert len(rst)==1 and base_sy[rst[0]]==16
 selected=[(direct,40)]
 section=direct
 if static:
  seq=body_ops(paced);tail=body_ops(direct)
  assert seq[3:]==tail and seq[0][0]=='ld' and seq[1]==('rrca',()) and seq[2][0]=='jr'
  serial=0
  def inline(m):
   global serial
   serial+=1;lab='poll_ready_'+str(serial)
   return lab+':\n ld a,'+seq[0][1][1]+'\n rrca\n jr nc,'+lab+'\n call '+direct
  asm,n=re.subn(r'(?m)^[ \t]*call[ \t]+'+paced+r'[ \t]*$',inline,asm)
  assert n and 'call\tz, '+paced in asm
  # The conditional call still needs a normal entry. Share its DAC sequence.
  frag=re.search(r'(?m)^'+paced+r':[^\n]*\n.*?^\s*\.size\s+'+paced+r',',asm,re.S)
  assert frag
  code=frag[0];first_di=re.search(r'(?m)^[ \t]*di[ \t]*$',code)
  ending=re.search(r'(?m)^[ \t]*ret[ \t]*$',code)
  assert first_di and ending
  asm=asm[:frag.start()]+code[:first_di.start()]+' jp '+direct+code[ending.end():]+asm[frag.end():]
  def expand_cond(m):
   condition=m[1];inverse={'z':'nz','nz':'z','nc':'c','c':'nc'}[condition]
   after='poll_after_'+str(serial+1)
   return ' jr '+inverse+','+after+'\n'+inline(m)+'\n'+after+':'
  asm,count=re.subn(r'(?m)^[ \t]*call[ \t]+(z|nz|c|nc),[ \t]*'+paced+r'[ \t]*$',expand_cond,asm)
  assert count
 slot=' .second '+str(selected[0][1])+' : { KEEP(*(.text.'+section+')) } > vectors\n'
 ld=ld.replace('.im1 0x38',slot+'.im1 0x38')
 for f,addr in selected:
  rst.append(f);base_sy[f]=addr
 def verify_slots(sy):
  for f in rst:assert sy[f]==base_sy[f],(f,sy[f],base_sy[f])
else:
 def verify_slots(sy):pass
(out/'start.S').write_text(startup)

(out/'image.ld').write_text(ld)
def rstasm(s):
 for f in rst:s=re.sub(r'(?m)^\s*call\s+'+f+r'\s*$', '\trst\t'+str(base_sy[f]),s)
 return s
def link(s):
 (out/'ordered.s').write_text(rstasm(s))
 run(tools/'clang','--target=z80','-Wa,-L','-c',out/'ordered.s','-o',out/'body.o')
 run(tools/'ld.lld','--gc-sections','--enable-non-contiguous-regions','-T',out/'image.ld',out/'start.o',out/'body.o',*options.objects,'-o',out/'ordered.elf')
 return symbols(out/'ordered.elf')
run(tools/'clang','--target=z80','-Wa,-L','-c',out/'start.S','-o',out/'start.o')
def classifier(keys):
 # Group pages with identical low-byte decisions. Uniform pages share one
 # destination and need no second comparison.
 from bisect import bisect_right
 positions=[x for x,m in keys];values=[0]+[m for x,m in keys]
 def shape(page):
  prev=None;rows=[]
  for lo in range(256):
   mode=values[bisect_right(positions,page*256+lo)]
   if mode!=prev:rows.append((lo,mode));prev=mode
  return tuple(rows)
 pages=[shape(page) for page in range(256)]
 patterns=list(dict.fromkeys(pages));ret=[]
 for f in isrs:
  code=f'handoff_{f}_';case=lambda i:code+'case'+str(i)
  def label(plan):
   return case(plan[0][1]) if len(plan)==1 else code+'page'+str(patterns.index(plan))
  def dispatch(rows):
   seq=[]
   for (lo,dst),(end,_) in zip(rows,rows[1:]):
    seq+=[' cp '+str(end),' jp c,'+dst]
   return seq+[' jp '+rows[-1][1]]
  hi=[(i,label(p)) for i,p in enumerate(pages) if i==0 or p!=pages[i-1]]
  ret+=[' .section .text.handoff_'+f+',"ax",@progbits','handoff_entry_'+f+':',' push af',' push hl',' ld hl,4',' add hl,sp',' ld a,(hl)',' inc hl',' ld h,(hl)',' ld l,a',' ld a,h']+dispatch(hi)
  for plan in patterns:
   if len(plan)>1:ret += [label(plan)+':',' ld a,l']+dispatch([(lo,case(m)) for lo,m in plan])
  for mode in range(3):
   ex=[' exx'] if mode==1 else []
   ret+=[case(mode)+':',' pop hl',' pop af']
   if regentry[f]:
    if mode==0:ret+=[' exx',' push '+pair,' ld '+pair+','+maddr,' exx']
    if mode==2:ret+=[' exx']
    ret+=[' call handoff_body_'+f]
    if mode==0:ret+=[' exx',' ld '+maddr+','+pair,' pop '+pair,' exx']
    if mode==2:ret+=[' exx']
   else:
    ret+=(ex+[' ld '+maddr+','+pair]+ex if mode else [])+[' call handoff_body_'+f]+(ex+[' ld '+pair+','+maddr]+ex if mode else [])
   ret+=[' ei',' reti']
 return '\n'.join(ret)+'\n'
def thresholds(sy):
 layout={}
 for n,m in marks:
  if n not in sy:continue
  # Marks sharing an address describe the following instruction, so the last
  # mark in actual assembly order wins (including abutting functions).
  layout[sy[n]]=(n,m)
 out=[];mode=0
 for addr,(name,nextmode) in sorted(layout.items()):
  if nextmode!=mode:out.append((name,nextmode));mode=nextmode
 return out
# Sort same-address labels in assembly order within each input section.
order={m[1]:m.start() for m in re.finditer(r'^(handoff_loc_\d+):',asm,re.M)}
marks=[x for x in marks if x[0] in order];marks.sort(key=lambda x:order[x[0]])
keys=[]
for i in range(8):
 sy=link(asm if static else asm+classifier(keys));refs=thresholds(sy);nxt=[(sy[k],m) for k,m in refs]
 if keys==nxt:break
 keys=nxt
else:raise ValueError('unstable layout')
verify_slots(sy)
print('direct register entries',regentry,'thresholds',keys,flush=True)
run(tools/'llvm-objcopy','-O','binary',out/'ordered.elf',out/'ordered.bin')
p=out/'ordered.bin';p.write_bytes(p.read_bytes().ljust(len((base/'ordered.bin').read_bytes()),b'\0'))
sy.update({'local_'+k[1:]:v for k,v in list(sy.items()) if k.startswith('.LBB')})
(out/'ordered.exp').write_text(''.join(f'{k}: equ {v:x}h\n' for k,v in sy.items()))
(out/'plan.json').write_text(json.dumps(dict(root=root, word=word, physical_pair=pair,
    alternate=alt, handlers=isrs), indent=2)+'\n')
print(run(tools/'llvm-size','-A',out/'ordered.elf'))
