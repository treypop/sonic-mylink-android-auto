import capstone, pefile, re, sys

PATH = r'\\192.168.0.125\media\car radio dump\Storage Card\system\AppLink.exe'
TARGET = int(sys.argv[1], 0)
CTX = int(sys.argv[2]) if len(sys.argv) > 2 else 18

pe = pefile.PE(PATH, fast_load=True)
IB = pe.OPTIONAL_HEADER.ImageBase
sec = [s for s in pe.sections if s.Name.rstrip(b'\x00') == b'.text'][0]
code = open(PATH, 'rb').read()[sec.PointerToRawData:sec.PointerToRawData + sec.Misc_VirtualSize]
md = capstone.Cs(capstone.CS_ARCH_MIPS, capstone.CS_MODE_MIPS32 + capstone.CS_MODE_LITTLE_ENDIAN)
md.skipdata = True
ins = list(md.disasm(code, IB + sec.VirtualAddress))

hits = 0
for i, x in enumerate(ins):
    if x.mnemonic in ('jal', 'bal'):
        m = re.fullmatch(r'0x([0-9a-f]+)', x.op_str)
        if m and int(m.group(1), 16) == TARGET:
            hits += 1
            print(f'=== call at 0x{x.address:06X} ===')
            for j in range(max(0, i - CTX), min(len(ins), i + 2)):
                mark = '>>' if j == i else '  '
                print(f'{mark} {ins[j].address:06X}  {ins[j].mnemonic:<8} {ins[j].op_str}')
print('hits:', hits)
