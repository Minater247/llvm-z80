from pathlib import Path
if not __debug__:
 raise RuntimeError('Verification requires assertions')
import re,sys,json
d=Path(sys.argv[1]);asm=(d/'ordered.s').read_text();sy={n:int(v,16) for n,v in re.findall(r'^([^:]+): equ ([0-9a-f]+)h$',(d/'ordered.exp').read_text(),re.M)}
plan=json.loads((d/'plan.json').read_text());handlers=set(plan['handlers'])
code={}
for m in re.finditer(r'^([\w.]+):[^\n]*; @[^\n]*\n(.*?)^\s*\.size\s+\1,',asm,re.M|re.S):
 code[m[1]]=m[2]
# This linked runtime leaf is outside the LTO assembly. Its instructions are
# PUSH HL, PUSH AF, POP HL, LD A,L, XOR 128, LD L,A, PUSH HL, POP AF, POP HL, RET.
runtime=bytes.fromhex('e5 f5 e1 7d ee 80 6f e5 f1 e1 c9')
image=(d/'ordered.bin').read_bytes()
for n,addr in sy.items():
 if n not in code and image[addr:addr+len(runtime)]==runtime:code[n]=' ret'
todo=list(handlers);seen=set();tables=0
while todo:
 f=todo.pop()
 if f in seen:continue
 seen.add(f);body=code[f]
 labels=set(re.findall(r'^([.\w]+):',body,re.M))
 ops=[l.split(';')[0].strip() for l in body.splitlines()]
 ops=[l for l in ops if l and not l.startswith('.') and not l.endswith(':')]
 if f in handlers:
  assert ops[-2:]==['ei','reti'];ops=ops[:-2]
 for i,l in enumerate(ops):
  v=l.split(None,1);op=v[0];arg=v[-1].split(',')[-1].strip()
  assert op not in ('ei','reti','retn','im','halt')
  if op=='rst':
   dst=[k for k in code if sy.get(k)==int(arg,0)];assert len(dst)==1;todo.extend(dst)
  if op=='call':assert arg in code,(f,l,arg);todo.append(arg)
  if op in ('jp','jr','djnz') and arg not in labels:
   if arg in code:todo.append(arg);continue
   assert arg=='(hl)'
   match=re.fullmatch(r'ld\s+hl, (\.LJTI\w+)',ops[i-10])
   assert match
   targets=re.search(r'(?m)^'+re.escape(match[1])+r':\n((?:\s*dw\s+\.\w+\n)+)',asm)
   assert targets and all(l.split()[-1] in labels for l in targets[1].strip().splitlines())
   tables+=1
print('IRQ functions:',len(seen),'local jump tables:',tables,'nested enables: 0')
