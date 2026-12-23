#include "kernel.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* This settings-only test must never dispatch guest code. */
void *recomp_lookup(ULONG address) { (void)address; abort(); }
void *recomp_lookup_manual(ULONG address) { (void)address; abort(); }
int main(void) {
    ULONG value=0xdeadbeef, type=0, length=0;
    NTSTATUS status=xbox_ExQueryNonVolatileSetting(XC_AUDIO,&type,&value,sizeof(value),&length);
    if(status || value!=0 || type!=4 || length!=sizeof(value)) {
        fprintf(stderr,"Unexpected audio setting: status=%lx value=%lx type=%lu length=%lu\n",status,value,type,length);
        return 1;
    }
    /* A host that plays more than two channels says so, in both queries. */
    unsigned char block[0x60];
    ULONG in_block=0;
    xbox_kernel_set_audio_flags(XC_AUDIO_FLAGS_SURROUND);
    xbox_ExQueryNonVolatileSetting(XC_AUDIO,&type,&value,sizeof(value),&length);
    xbox_ExQueryNonVolatileSetting(XC_MAX_OS,&type,block,sizeof(block),&length);
    memcpy(&in_block,block+0x38,4);
    if(value!=XC_AUDIO_FLAGS_SURROUND || in_block!=XC_AUDIO_FLAGS_SURROUND) {
        fprintf(stderr,"Surround not reported: value=%lx, in the settings block %lx\n",value,in_block);
        return 1;
    }
    puts("PASS: EEPROM reports stereo PCM without unsupported encoded output, and surround when the host has it.");
    return 0;
}
