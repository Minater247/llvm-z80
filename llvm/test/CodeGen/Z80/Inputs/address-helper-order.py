import re
import subprocess
import sys


def compile_module(candidates, alternate, addresses=(23457, 23457)):
    helpers = [
        f"""define internal fastcc void @helper{i}(ptr %p) noinline {{
  store volatile i8 {i}, ptr %p
  ret void
}}"""
        for i in range(8)
    ]
    accesses = [f"  %v{i} = load volatile i8, ptr inttoptr (i16 {address} to ptr)"
                for i, address in enumerate(addresses)]
    lookup = '\n'.join(["define internal fastcc i8 @lookup() noinline {",
                        *accesses, "  ret i8 %v0", "}"])
    helpers.insert(candidates, lookup)
    calls = [f"call fastcc void @helper{i}(ptr %p)" for i in range(8)]
    calls.append("call fastcc i8 @lookup()")
    ir = '\n'.join(['target triple = "z80"', *helpers,
                    'define void @run(ptr %p) {', *(calls * 3), 'ret void', '}'])
    return subprocess.check_output(
        [sys.argv[1], '-O2', '-mattr=' + alternate, '-stop-after=instruction-select',
         '-o', '-', '-'], input=ir, text=True)


for preceding in (0, 8):
    for feature in ('+alternate-regs', '-alternate-regs'):
        mir = compile_module(preceding, feature)
        match = re.search(r'define internal fastcc i8 @lookup\(([^)]*)\)', mir)
        assert match, 'missing lookup'
        assert ('inreg' in match[1]) == (feature == '+alternate-regs'), (
            preceding, feature, match[1])


for addresses in ([3821] * 2 + [9827] * 3 + [6719] * 5,
                  [6719] * 5 + [9827] * 3 + [3821] * 2):
    mir = compile_module(0, '+alternate-regs', addresses)
    assert re.search(r'call fastcc i8 @lookup\(i16 inreg 6719, i16 inreg 9827, i16 inreg 3821\)', mir)


# Each group has the same independent opportunity to amortize address setup.
with open(sys.argv[2]) as fixture:
    text = fixture.read()
group = re.search(r'define internal fastcc void @group\(\).*?^}', text,
                  re.MULTILINE | re.DOTALL)[0]
names = [f'group{i}' for i in range(9)]
text += '\n'.join(group.replace('@group()', f'@{name}()') for name in names)
text += '\ndefine void @run_groups() {\n'
text += '\n'.join(f'call fastcc void @{name}()' for name in names)
text += '\nret void\n}\n'
mir = subprocess.check_output(
    [sys.argv[1], '-O2', '-mattr=+alternate-regs', '-z80-bank-address-count=1',
     '-stop-after=instruction-select', '-o', '-', '-'], input=text, text=True)
for name in names:
    attributes = re.search(r'define internal .*?@' + name + r'\([^\n]* #(\d+)',
                           mir)[1]
    assert re.search(r'attributes #' + attributes + r' = \{[^\n]*"z80-save-region-bank"',
                     mir), name
