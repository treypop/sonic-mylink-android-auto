import capstone, pefile, sys

PATH = sys.argv[1]
LO = int(sys.argv[2], 0)
HI = int(sys.argv[3], 0)

pe = pefile.PE(PATH, fast_load=True)
IB = pe.OPTIONAL_HEADER.ImageBase
sec = [s for s in pe.sections if s.Name.rstrip(b'\x00') == b'.text'][0]
base = IB + sec.VirtualAddress
code = open(PATH, 'rb').read()[sec.PointerToRawData:sec.PointerToRawData + sec.Misc_VirtualSize]
md = capstone.Cs(capstone.CS_ARCH_MIPS, capstone.CS_MODE_MIPS32 + capstone.CS_MODE_LITTLE_ENDIAN)
md.skipdata = True
for ins in md.disasm(code, base):
    if LO <= ins.address < HI:
        print(f'{ins.address:06X}  {ins.mnemonic:<8} {ins.op_str}')
