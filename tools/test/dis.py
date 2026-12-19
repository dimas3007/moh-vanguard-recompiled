import sys,struct,capstone
elf=open(sys.argv[1],'rb').read()
# assume single PT_LOAD: vaddr 0x10A000 at file off from phdr
phoff=struct.unpack_from('<I',elf,28)[0]
_,off,va,_,fs,ms,_,_=struct.unpack_from('<8I',elf,phoff)
a=int(sys.argv[2],16); n=int(sys.argv[3])
md=capstone.Cs(capstone.CS_ARCH_MIPS,capstone.CS_MODE_MIPS64|capstone.CS_MODE_LITTLE_ENDIAN)
code=elf[off+a-va:off+a-va+n*4]
for i in range(n):
    w=code[i*4:i*4+4]; ins=list(md.disasm(w,a+i*4))
    print(hex(a+i*4), w[::-1].hex(), (ins[0].mnemonic+' '+ins[0].op_str) if ins else '??')
