// Whole-function differential test, native half: fn_native native.img runtime.elf pure.txt out.bin trials seed stride
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <signal.h>
#include <setjmp.h>
#include <fcntl.h>
#include <unistd.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <linux/seccomp.h>
#include <linux/filter.h>
#include <sys/syscall.h>
typedef struct { uint64_t x[10]; __uint128_t v[8]; } St;
#define BUF 0x10000000ul
#define BSZ 0x40000
#define SP 0x0a7ff000ul
static St in, out; static uint64_t tp, seed;
static uint64_t rnd(){seed^=seed<<13;seed^=seed>>7;seed^=seed<<17;return seed*0x2545F4914F6CDD1Dull;}
static uint32_t rf(){float f=((int)(rnd()%2001)-1000)/ (float)(1+rnd()%50);uint32_t u;memcpy(&u,&f,4);return u;}
static uint64_t rw(){switch(rnd()%10){case 0:return 0;case 1:return rnd()%8;case 2:return rnd()%64;case 3:return rf()|((uint64_t)rf()<<32);case 4:return (rnd()%6)|((rnd()%6)<<32);case 5:return rnd()&1?1:-1ull;default:return BUF+0x1000+(rnd()%(BSZ-0x8000)&~15ul);}}
void tramp(St*i,St*o,uint64_t fn);
__asm__(".text\n.global tramp\ntramp:\n stp x29,x30,[sp,#-176]!\n stp x19,x20,[sp,#16]\n stp x21,x22,[sp,#32]\n stp x23,x24,[sp,#48]\n stp x25,x26,[sp,#64]\n stp x27,x28,[sp,#80]\n stp d8,d9,[sp,#96]\n stp d10,d11,[sp,#112]\n stp d12,d13,[sp,#128]\n stp d14,d15,[sp,#144]\n adrp x9,saved\n mov x10,sp\n str x10,[x9,:lo12:saved]\n str x1,[sp,#160]\n mov x16,x2\n mov x17,x0\n"
" ldp q0,q1,[x17,#80]\n ldp q2,q3,[x17,#112]\n ldp q4,q5,[x17,#144]\n ldp q6,q7,[x17,#176]\n ldp x2,x3,[x17,#16]\n ldp x4,x5,[x17,#32]\n ldp x6,x7,[x17,#48]\n ldr x8,[x17,#64]\n ldp x0,x1,[x17]\n mov x19,#0\n mov x20,#0\n mov x21,#0\n mov x22,#0\n mov x23,#0\n mov x24,#0\n mov x25,#0\n mov x26,#0\n mov x27,#0\n mov x28,#0\n movi v8.2d,#0\n movi v9.2d,#0\n movi v10.2d,#0\n movi v11.2d,#0\n movi v12.2d,#0\n movi v13.2d,#0\n movi v14.2d,#0\n movi v15.2d,#0\n mov x29,#0\n movz x9,#0x0a7f,lsl #16\n movk x9,#0xf000\n mov sp,x9\n mov x9,#0\n mov x10,#0\n mov x11,#0\n mov x12,#0\n mov x13,#0\n mov x14,#0\n mov x15,#0\n blr x16\n"
" adrp x9,saved\n ldr x9,[x9,:lo12:saved]\n mov sp,x9\n ldr x9,[sp,#160]\n stp x0,x1,[x9]\n stp q0,q1,[x9,#80]\n stp q2,q3,[x9,#112]\n ldp d14,d15,[sp,#144]\n ldp d12,d13,[sp,#128]\n ldp d10,d11,[sp,#112]\n ldp d8,d9,[sp,#96]\n ldp x27,x28,[sp,#80]\n ldp x25,x26,[sp,#64]\n ldp x23,x24,[sp,#48]\n ldp x21,x22,[sp,#32]\n ldp x19,x20,[sp,#16]\n ldp x29,x30,[sp],#176\n ret\n .bss\n .balign 8\nsaved: .space 8\n.text\n");
// runtime.elf's __set_tls is tested too, so the thread pointer is put back after every function
static uint64_t mytp; static sigjmp_buf jb; static void h(int s,siginfo_t*i,void*u){__asm__ volatile("msr tpidr_el0,%0"::"r"(mytp));siglongjmp(jb,s);}
static void ld(const char*p,int elf){int fd=open(p,O_RDONLY);
 if(elf){static uint8_t e[4096];pread(fd,e,4096,0);uint64_t ph=*(uint64_t*)(e+32);int n=*(uint16_t*)(e+56);for(int i=0;i<n;i++){uint8_t*q=e+ph+i*56;if(*(uint32_t*)q!=1)continue;uint64_t o=*(uint64_t*)(q+8),v=*(uint64_t*)(q+16),f=*(uint64_t*)(q+32),m=*(uint64_t*)(q+40),a=v&~4095,z=(v+m+4095)&~4095;if(mmap((void*)a,z-a,7,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0)==MAP_FAILED)mprotect((void*)a,z-a,7);pread(fd,(void*)v,f,o);mprotect((void*)a,z-a,(*(uint32_t*)(q+4)&1)?5:1);}}
 else{struct{uint64_t a,o,s,m;}g[64];uint64_t n;pread(fd,&n,8,0);pread(fd,g,n*32,8);for(uint64_t i=0;i<n;i++){if(g[i].a<0x1400000)continue;uint64_t a=g[i].a&~4095,z=(g[i].a+g[i].m+4095)&~4095;if(mmap((void*)a,z-a,7,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0)==MAP_FAILED)mprotect((void*)a,z-a,7);for(uint64_t o=0;o<g[i].s;){long r=pread(fd,(void*)(g[i].a+o),g[i].s-o,g[i].o+o);if(r<=0)break;o+=r;}}for(uint64_t i=0;i<n;i++){if(g[i].a<0x1400000)continue;uint64_t a=g[i].a&~4095,z=(g[i].a+g[i].m+4095)&~4095;mprotect((void*)a,z-a,5);__builtin___clear_cache((void*)a,(void*)z);}}
 close(fd);}
int main(int c,char**v){__asm__("mrs %0,tpidr_el0":"=r"(mytp));ld(v[1],0);ld(v[2],1);int T=atoi(v[5]);uint64_t s0=atoll(v[6]);int stride=atoi(v[7]);
 mmap((void*)0x0a000000,0x800000,3,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);uint8_t*B=mmap((void*)BUF,BSZ,3,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);uint64_t*orig=mmap(0,BSZ,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);seed=99;for(int i=0;i<BSZ/8;i++)orig[i]=rw();memcpy(B,orig,BSZ);mprotect(orig,BSZ,1);
 stack_t ss={malloc(1<<16),0,1<<16};sigaltstack(&ss,0);struct sigaction sa={0};sa.sa_sigaction=h;sa.sa_flags=SA_SIGINFO|SA_ONSTACK|SA_NODEFER;for(int s=1;s<32;s++)if(s==SIGSEGV||s==SIGBUS||s==SIGILL||s==SIGTRAP||s==SIGFPE||s==SIGALRM||s==SIGABRT||s==SIGSYS)sigaction(s,&sa,0);
 FILE*f=fopen(v[3],"r"),*o=fopen(v[4],"wb");fwrite(orig,1,BSZ,o);unsigned long a;int ix;long n=0,ok=0;int line=0;
 while(fscanf(f,"%lx %d",&a,&ix)==2){if(line++%stride)continue;
  for(int t=0;t<T;t++){seed=s0*1000003+a*31+t+1;rnd();for(int i=0;i<10;i++)in.x[i]=(i<4&&rnd()%3)?BUF+0x1000+(rnd()%(BSZ-0x8000)&~15ul):rw();for(int i=0;i<8;i++){uint32_t k=rf();uint32_t k1=rf(),k2=rf();in.v[i]=k|((__uint128_t)k1<<32)|((__uint128_t)k2<<64);}
   memset(&out,0,sizeof out);n++;memset((void*)(SP-0x3000),0,0x3fff);int g=1;struct itimerval it={{0,0},{0,20000}};
   if(!sigsetjmp(jb,1)){setitimer(ITIMER_REAL,&it,0);__asm__ volatile("msr fpcr,xzr\n msr fpsr,xzr");tramp(&in,&out,a);__asm__ volatile("msr tpidr_el0,%0"::"r"(mytp));}else g=0;it.it_value.tv_usec=0;setitimer(ITIMER_REAL,&it,0);
   if(g){ok++;uint32_t hd[2]={ix,(uint32_t)a};fwrite(hd,4,2,o);fwrite(&in,sizeof in,1,o);fwrite(&out,sizeof out,1,o);static uint32_t df[BSZ/2];uint32_t nd=0;for(int i=0;i<BSZ/8;i++)if(((uint64_t*)B)[i]!=orig[i]){df[nd++]=i;df[nd++]=((uint64_t*)B)[i];df[nd++]=((uint64_t*)B)[i]>>32;}fwrite(&nd,4,1,o);fwrite(df,4,nd,o);}
   memcpy(B,orig,BSZ);}}
 fclose(o);printf("%ld runs, %ld completed\n",n,ok);}
