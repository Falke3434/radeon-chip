#include "rchip/rchip_library_version.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(int argc,char **argv) {
    unsigned a,b;
    const unsigned char test[]="junk\0$VER: ogles2.library 3.3 (date)\0$VER: MESA.library 1.27 (date)";
    assert(rchip_library_version(test,sizeof(test),"mesa.library",&a,&b)&&a==1&&b==27);
    assert(rchip_library_version(test,sizeof(test),"ogles2.library",&a,&b)&&a==3&&b==3);
    assert(!rchip_library_version(test,sizeof(test),"Warp3D.library",&a,&b));
    const unsigned char bad[]="$VER: mesa.library 65536.1\0$VER: mesa.library 1.2X\0$VER: mesa.library 1.2";
    assert(!rchip_library_version(bad,sizeof(bad)-1,"mesa.library",&a,&b));
    for (int i=1;i+1<argc;i+=2) {
        FILE *f=fopen(argv[i],"rb"); assert(f); unsigned char buf[4352]; size_t keep=0,got; int found=0;
        while ((got=fread(buf+keep,1,4096,f))) {
            size_t n=keep+got;
            if (rchip_library_version(buf,n,argv[i+1],&a,&b)) { found=1; break; }
            keep=n<256?n:256; memmove(buf,buf+n-keep,keep);
        }
        fclose(f); assert(found); printf("%s %u.%u\n",argv[i+1],a,b);
    }
    puts("library version parser PASS"); return 0;
}
