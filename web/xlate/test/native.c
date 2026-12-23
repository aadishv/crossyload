// Runs each test on the real CPU. in: tests.txt out: states.bin (in/out register states + memory hash)
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/mman.h>
#include <signal.h>
#include <setjmp.h>
typedef struct { uint64_t x[32]; __uint128_t v[32]; } St; // x[31] = sp out
#define SIN ((St*)0x20000000)
#define SOUT ((St*)0x20001000)
#define BUF ((uint8_t*)0x10000000)
#define BUFSZ 0x30000
#define BASE 0x10010000ull
static uint64_t seed=12345; static uint64_t rnd(){seed^=seed<<13;seed^=seed>>7;seed^=seed<<17;return seed;}
static uint64_t rv(){ switch(rnd()%8){case 0:return rnd()%16;case 1:return (uint32_t)rnd();case 2:return -(int64_t)(rnd()%100);case 3:return rnd()&0x8000000080000000ull;case 4:return 0x7fffffff+(rnd()%3);case 5:return rnd()%200;default:return rnd();}}
static uint32_t rf(){ float f; uint32_t u; switch(rnd()%10){case 0:return 0;case 1:return 0x80000000;case 2:return (uint32_t)rnd();case 3:f=(float)(int)(rnd()%2000-1000)/2;break;case 4:f=(rnd()%1000)/1000.f;break;case 5:f=(float)(int64_t)(rnd()>>20)-8e12f;break;case 6: return rnd()%40==0?0x7fc00000:(rnd()%20==0?0x7f800000:0x3f800000);default:f=((int)(rnd()%200001)-100000)/777.f;} memcpy(&u,&f,4);return u;}
static uint64_t rd(){ double d; uint64_t u; switch(rnd()%8){case 0:return 0;case 1:return rnd();case 2:d=(double)(int)(rnd()%2000-1000)/2;break;case 3:d=(rnd()%1000)/1000.;break;case 4:d=(double)(int64_t)rnd();break;default:d=((int)(rnd()%200001)-100000)/777.;} memcpy(&u,&d,8);return u;}
static __uint128_t rvec(){ uint64_t a,b; switch(rnd()%5){case 0:a=rd();b=rd();break;case 1:case 2:a=rf()|((uint64_t)rf()<<32);b=rf()|((uint64_t)rf()<<32);break;case 3:a=rnd();b=rnd();break;default:a=rv();b=rv();} return a|((__uint128_t)b<<64);}
extern void run_test(void*code); 
__asm__(".text\n.global run_test\nrun_test:\n"
"sub sp,sp,#176\n stp x19,x20,[sp]\n stp x21,x22,[sp,#16]\n stp x23,x24,[sp,#32]\n stp x25,x26,[sp,#48]\n stp x27,x28,[sp,#64]\n stp x29,x30,[sp,#80]\n stp d8,d9,[sp,#96]\n stp d10,d11,[sp,#112]\n stp d12,d13,[sp,#128]\n stp d14,d15,[sp,#144]\n mrs x1,tpidr_el0\n str x1,[sp,#160]\n"
"movz x30,#0x2000,lsl #16\n mov x1,sp\n movz x2,#0x2000,lsl #16\n movk x2,#0x3000\n str x1,[x2]\n str x0,[x2,#8]\n"
"add x29,x30,#256\n ldp q0,q1,[x29],#32\n ldp q2,q3,[x29],#32\n ldp q4,q5,[x29],#32\n ldp q6,q7,[x29],#32\n ldp q8,q9,[x29],#32\n ldp q10,q11,[x29],#32\n ldp q12,q13,[x29],#32\n ldp q14,q15,[x29],#32\n ldp q16,q17,[x29],#32\n ldp q18,q19,[x29],#32\n ldp q20,q21,[x29],#32\n ldp q22,q23,[x29],#32\n ldp q24,q25,[x29],#32\n ldp q26,q27,[x29],#32\n ldp q28,q29,[x29],#32\n ldp q30,q31,[x29],#32\n"
"ldr x0,[x30,#248]\n mov sp,x0\n ldp x0,x1,[x30]\n ldp x2,x3,[x30,#16]\n ldp x4,x5,[x30,#32]\n ldp x6,x7,[x30,#48]\n ldp x8,x9,[x30,#64]\n ldp x10,x11,[x30,#80]\n ldp x12,x13,[x30,#96]\n ldp x14,x15,[x30,#112]\n ldp x16,x17,[x30,#128]\n ldp x18,x19,[x30,#144]\n ldp x20,x21,[x30,#160]\n ldp x22,x23,[x30,#176]\n ldp x24,x25,[x30,#192]\n ldp x26,x27,[x30,#208]\n ldp x28,x29,[x30,#224]\n ldr x30,[x30,#240]\n b test_slot\n"
".global test_done\ntest_done:\n msr tpidr_el0,x30\n movz x30,#0x2000,lsl #16\n movk x30,#0x1000\n stp x0,x1,[x30]\n stp x2,x3,[x30,#16]\n stp x4,x5,[x30,#32]\n stp x6,x7,[x30,#48]\n stp x8,x9,[x30,#64]\n stp x10,x11,[x30,#80]\n stp x12,x13,[x30,#96]\n stp x14,x15,[x30,#112]\n stp x16,x17,[x30,#128]\n stp x18,x19,[x30,#144]\n stp x20,x21,[x30,#160]\n stp x22,x23,[x30,#176]\n stp x24,x25,[x30,#192]\n stp x26,x27,[x30,#208]\n stp x28,x29,[x30,#224]\n mrs x0,tpidr_el0\n str x0,[x30,#240]\n mov x0,sp\n str x0,[x30,#248]\n add x29,x30,#256\n"
"stp q0,q1,[x29],#32\n stp q2,q3,[x29],#32\n stp q4,q5,[x29],#32\n stp q6,q7,[x29],#32\n stp q8,q9,[x29],#32\n stp q10,q11,[x29],#32\n stp q12,q13,[x29],#32\n stp q14,q15,[x29],#32\n stp q16,q17,[x29],#32\n stp q18,q19,[x29],#32\n stp q20,q21,[x29],#32\n stp q22,q23,[x29],#32\n stp q24,q25,[x29],#32\n stp q26,q27,[x29],#32\n stp q28,q29,[x29],#32\n stp q30,q31,[x29],#32\n"
"movz x2,#0x2000,lsl #16\n movk x2,#0x3000\n ldr x1,[x2]\n mov sp,x1\n ldr x1,[sp,#160]\n msr tpidr_el0,x1\n ldp x19,x20,[sp]\n ldp x21,x22,[sp,#16]\n ldp x23,x24,[sp,#32]\n ldp x25,x26,[sp,#48]\n ldp x27,x28,[sp,#64]\n ldp x29,x30,[sp,#80]\n ldp d8,d9,[sp,#96]\n ldp d10,d11,[sp,#112]\n ldp d12,d13,[sp,#128]\n ldp d14,d15,[sp,#144]\n add sp,sp,#176\n ret\n"
".balign 4096\n.global test_slot\ntest_slot:\n .space 4096\n");
extern uint32_t test_slot[]; extern char test_done[];
static jmp_buf jb; static uint64_t mytp;
static void onsig(int s,siginfo_t*i,void*u){ __asm__("msr tpidr_el0,%0"::"r"(mytp)); siglongjmp(jb,s);}
int main(int c,char**v){
  __asm__("mrs %0,tpidr_el0":"=r"(mytp));
  mmap((void*)0x20000000,0x10000,7,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);
  mmap(BUF,BUFSZ,3,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);
  mprotect(test_slot,4096,7);
  char*alt=malloc(65536); stack_t ss={alt,0,65536}; sigaltstack(&ss,0);
  struct sigaction sa={0}; sa.sa_sigaction=onsig; sa.sa_flags=SA_SIGINFO|SA_ONSTACK|SA_NODEFER; sigaction(SIGILL,&sa,0);sigaction(SIGSEGV,&sa,0);sigaction(SIGBUS,&sa,0);sigaction(SIGTRAP,&sa,0);
  FILE*f=fopen(v[1],"r"),*o=fopen(v[2],"wb"); int K=atoi(v[3]); static char line[4096]; int n=0,bad=0; uint8_t*orig=malloc(BUFSZ);
  for(int i=0;i<BUFSZ/4;i++)((uint32_t*)orig)[i]= i%3? rf():rnd();
  fwrite(orig,1,BUFSZ,o);
  while(fgets(line,sizeof line,f)){
    int k=0; char*p=line; for(char*t;(t=strtok(p," \n"));p=0) test_slot[k++]=strtoul(t,0,16);
    int64_t d=((char*)test_done-(char*)&test_slot[k])/4; test_slot[k]=0x14000000|(d&0x3ffffff); __builtin___clear_cache((char*)test_slot,(char*)&test_slot[k+1]);
    for(int j=0;j<K;j++){
      for(int i=0;i<31;i++)SIN->x[i]=rv(); for(int i=0;i<32;i++)SIN->v[i]=rvec();
      SIN->x[16]=(rnd()%64)*16; SIN->x[17]=(rnd()%64)*16; SIN->x[19]=BASE; SIN->x[20]=BASE+64; SIN->x[21]=BASE+4096; SIN->x[31]=BASE+1024;
      if(j&1){SIN->x[2]=SIN->x[1];}
      memcpy(BUF,orig,BUFSZ); uint32_t ok=1; memset(SOUT,0,sizeof(St));
      if(!sigsetjmp(jb,1)) run_test(0); else ok=0;
      bad+=!ok; fwrite(&ok,4,1,o); fwrite(SIN,sizeof(St),1,o); fwrite(SOUT,sizeof(St),1,o);
      // memory diff list
      uint32_t nd=0; static uint32_t df[4096]; if(ok) for(int i=0;i<BUFSZ/4&&nd<4094;i++) if(((uint32_t*)BUF)[i]!=((uint32_t*)orig)[i]){df[nd++]=i;df[nd++]=((uint32_t*)BUF)[i];}
      fwrite(&nd,4,1,o); fwrite(df,4,nd,o);
    } n++; }
  fclose(o); printf("%d tests, %d faulted cases\n",n,bad); }
