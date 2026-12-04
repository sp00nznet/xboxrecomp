"""Run real copy emission through an access-counting guest-memory fixture."""
from tools.recomp.lifter import Lifter
from tools.recomp.disasm import Instruction


def test_mmio_overlap_and_direction_at_every_element_width():
    prelude=r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
uint32_t esi,edi,ecx;
int g_df;
unsigned accesses;
uint8_t mem[131076],refmem[131076];
unsigned slot(uint32_t a){return (a&0xffffu)+(a>=0xFD000000u?65536u:0u);}
void* touch(uint32_t a){accesses++;return mem+slot(a);}
#define XBOX_PTR(a) (mem+slot(a))
#define MEM8(a) (*(volatile uint8_t*)touch(a))
#define MEM16(a) (*(volatile uint16_t*)touch(a))
#define MEM32(a) (*(volatile uint32_t*)touch(a))
#define RECOMP_DF_STEP(s) (g_df?-(s):(s))
'''
    functions=[]
    for size in (1,2,4):
        functions.append(f'void copy_{size}(void){{'+''.join(Lifter().lift_instruction(Instruction(0, 2, {1:'rep movsb',2:'rep movsw',4:'rep movsd'}[size], '', '')))+'}')
    main=r'''
int main(void){
    void(*copies[])(void)={copy_1,copy_2,copy_4};
    const unsigned sizes[]={1,2,4};
    for(unsigned w=0;w<3;w++) for(unsigned mode=0;mode<14;mode++) for(unsigned n=0;n<=8;n++){
        unsigned z=sizes[w];
        uint32_t s=0x100,d=0x400;
        int df=0;
        if(mode==1)d=s+z;                    /* forward propagation */
        if(mode==2){s+=8*z;d=s-z;df=1;}     /* backward overlap */
        if(mode==3)s=0xFD000100;
        if(mode==4)d=0xFD000400;
        if(mode==5){s=0xFD000100;d=0xFD000400;}
        if(mode==6)s=0xFD000000-2*z;        /* range crosses into hardware */
        if(mode==7)d=0xFD000000-2*z;
        if(mode==8){s=0xFFFFFFF0u;d=0xFD000400;} /* address wrap */
        if(mode==9){s=0xFD000100;d=0xFFFFFFF0u;}
        if(mode==10){s=0xFD000100+8*z;d=0xFD000400+8*z;df=1;}
        if(mode==11)d=s;                    /* same address */
        if(mode==12)s=0xFD000000-n*z;       /* ends at aperture */
        if(mode==13)d=0xFD000000-n*z;
        for(unsigned i=0;i<sizeof mem;i++)mem[i]=refmem[i]=(uint8_t)(i*37+13);
        uint32_t rs=s,rd=d;
        for(unsigned i=0;i<n;i++){
            uint8_t element[4];
            memcpy(element,refmem+slot(rs),z);memcpy(refmem+slot(rd),element,z);
            rs+=df?-(int)z:z;rd+=df?-(int)z:z;
        }
        esi=s;edi=d;ecx=n;g_df=df;accesses=0;copies[w]();
        int fast=!df && s<0xFD000000u && d<0xFD000000u
                && (uint64_t)s+n*z<=0xFD000000u && (uint64_t)d+n*z<=0xFD000000u
                && ((uint64_t)d+n*z<=s || (uint64_t)s+n*z<=d);
        if(memcmp(mem,refmem,sizeof mem) || esi!=rs || edi!=rd || ecx!=0 || accesses!=(fast?0:2*n)){
            printf("size %u mode %u count %u access %u\n",z,mode,n,accesses);return 1;
        }
    }
    return 0;
}
'''
    ran=_build_and_run(prelude+'\n'.join(functions)+main)
    assert ran.returncode == 0,ran.stdout+ran.stderr

def test_stos_fills_through_the_host_only_below_the_hardware_windows():
    """rep stos at every width: the fast arm only for a forward fill that
    ends at or below 0xFD000000 without wrapping; everything else goes an
    element at a time through MEMn, where the fault handler can see it."""
    prelude=r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
uint32_t eax,edi,ecx;
int g_df;
unsigned accesses;
uint8_t mem[131076],refmem[131076];
unsigned slot(uint32_t a){return (a&0xffffu)+(a>=0xFD000000u?65536u:0u);}
void* touch(uint32_t a){accesses++;return mem+slot(a);}
#define XBOX_PTR(a) (mem+slot(a))
#define MEM8(a) (*(volatile uint8_t*)touch(a))
#define MEM16(a) (*(volatile uint16_t*)touch(a))
#define MEM32(a) (*(volatile uint32_t*)touch(a))
#define LO8(r) ((uint8_t)((r)&0xFF))
#define LO16(r) ((uint16_t)((r)&0xFFFF))
#define RECOMP_DF_STEP(s) (g_df?-(s):(s))
"""
    functions=[]
    for size in (1,2,4):
        text={1:'rep stosb',2:'rep stosw',4:'rep stosd'}[size]
        functions.append(f'void fill_{size}(void){{'+''.join(Lifter().lift_instruction(Instruction(0, 2, text, '', '')))+'}')
    main=r"""
int main(void){
    void(*fills[])(void)={fill_1,fill_2,fill_4};
    const unsigned sizes[]={1,2,4};
    /* Not a repeated byte, so a memset-of-the-low-byte shortcut would show. */
    const uint32_t value=0x11223344u;
    for(unsigned w=0;w<3;w++) for(unsigned mode=0;mode<8;mode++) for(unsigned n=0;n<=9;n++){
        unsigned z=sizes[w];
        uint32_t d=0x400;
        int df=0;
        if(mode==1)d=0xFD000000u-n*z;       /* ends exactly at the edge */
        if(mode==2)d=0xFD000000u-2*z;       /* crosses into hardware */
        if(mode==3)d=0xFE800400u;           /* APU window */
        if(mode==4)d=0xFFFFFFF0u;           /* wraps the 32-bit address */
        if(mode==5){d=0x400+8*z;df=1;}
        if(mode==6){d=0xFE800400u+8*z;df=1;}
        if(mode==7)d=0x403;                 /* unaligned */
        for(unsigned i=0;i<sizeof mem;i++)mem[i]=refmem[i]=(uint8_t)(i*37+13);
        uint32_t rd=d;
        for(unsigned i=0;i<n;i++){
            memcpy(refmem+slot(rd),&value,z);
            rd+=df?-(int)z:z;
        }
        eax=value;edi=d;ecx=n;g_df=df;accesses=0;fills[w]();
        int fast=!df && (uint64_t)d+(uint64_t)n*z<=0xFD000000u;
        if(memcmp(mem,refmem,sizeof mem) || edi!=rd || ecx!=0 || eax!=value
           || accesses!=(fast?0:n)){
            printf("size %u mode %u count %u access %u\n",z,mode,n,accesses);return 1;
        }
    }
    return 0;
}
"""
    ran=_build_and_run(prelude+'\n'.join(functions)+main)
    assert ran.returncode == 0,ran.stdout+ran.stderr

def _build_and_run(source):
    import shutil
    import subprocess
    import tempfile
    from pathlib import Path
    import pytest
    cc = shutil.which("cl") or shutil.which("clang") or shutil.which("gcc")
    if not cc:
        pytest.skip("C compiler unavailable")
    with tempfile.TemporaryDirectory(prefix="recomp-regression-") as tmp:
        c, exe = Path(tmp) / "fixture.c", Path(tmp) / "fixture.exe"
        c.write_text(source, encoding="utf-8")
        args = ([cc, "/nologo", "/W0", "/O2", str(c), "/Fe:" + str(exe)]
                if Path(cc).stem.lower() == "cl"
                else [cc, "-w", "-O2", str(c), "-o", str(exe)])
        built = subprocess.run(args, cwd=tmp, capture_output=True, text=True)
        assert built.returncode == 0, built.stdout + built.stderr + source
        return subprocess.run([str(exe)], cwd=tmp, capture_output=True, text=True)
