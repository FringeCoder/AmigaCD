# armcpu's local patches to Amiberry: python3 patch_amiberry.py <amiberry>/src
# Safe to run again; prints a line for each file it changes.
import sys
src = sys.argv[1]
def patch(name, *reps):
    p = src + '/' + name
    s = open(p, newline='').read()
    if all(c in s for a, c in reps):
        return                          # already patched
    for a, c in reps:
        assert s.count(a) == 1, (name, a)
        s = s.replace(a, c)
    open(p, 'w', newline='').write(s)
    print('patched', name)

# The ARM32 JIT addresses countdown (pissoff) and NATMEM_OFFSET as
# [R_REGSTRUCT, #imm12] from &regs, so both must lie within 4095 bytes of regs.
# One section keeps them together.
patch('newcpu.cpp',
    ('int pissoff = 0;', '#define JITREGS __attribute__((section(".bss.jitregs")))\nint pissoff JITREGS = 0;\nuae_u8 *natmem_offset JITREGS;'),
    ('struct regstruct regs;', 'struct regstruct regs JITREGS;'))

# BSR's push did not tell the JIT that it wrote to chip RAM, as every other
# instruction does. So a block with a BSR and its stack in chip RAM was compiled
# with a direct store, faulted, was thrown away, and was compiled the same
# again: thousands of times a second.
patch('include/newcpu.h',
    ('\tput_long(m68k_areg(regs, 7), oldpc);\n\tm68k_incpc(offset);', '\tput_long_jit(m68k_areg(regs, 7), oldpc);\n\tm68k_incpc(offset);'))
