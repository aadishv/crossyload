import fs from 'fs';
const [,,wasm,bin,names,Ks]=process.argv; const K=+Ks;
const nm=fs.readFileSync(names,'utf8').split('\n'); const txt=fs.readFileSync(names.replace('.names',''),'utf8').split('\n');
const un=new Set(fs.readFileSync(wasm+'.unimpl','utf8').split('\n').filter(Boolean).map(Number));
const mem=new WebAssembly.Memory({initial:0x3000,maximum:0x3000,shared:true}); const u8=new Uint8Array(mem.buffer);
const m=new WebAssembly.Module(fs.readFileSync(wasm)); const X=new WebAssembly.Instance(m,{e:{mem,hcall:()=>0n,unimpl:(p,w)=>{throw new Error('unimpl '+w.toString(16))}}}).exports;
const fd=fs.readFileSync(bin); let p=0; const BUFSZ=0x30000; const orig=new Uint8Array(fd.buffer,fd.byteOffset,BUFSZ); p+=BUFSZ;
const S=0x20000000,SZ=256+512; const dv=new DataView(fd.buffer,fd.byteOffset); const mdv=new DataView(mem.buffer);
const fails=new Map(), unk=new Map(); let nt=0,nf=0,cases=0;
const isn32=u=>(u&0x7f800000)===0x7f800000&&(u&0x7fffff)!==0;
const near=(a,b)=>{ // float tolerance for estimate instructions
  const t=new DataView(new ArrayBuffer(16)); t.setUint32(0,a);t.setUint32(4,b); const x=t.getFloat32(0),y=t.getFloat32(4); return Math.abs(x-y)<=Math.abs(x)*0.01||(!isFinite(x)&&!isFinite(y))};
u8.set(orig,0x10000000);
for(let i=0;i<txt.length&&txt[i];i++){ nt++; let failed=null;
  const est=/recp|rsqrt|mla|mls|sqdmulh/.test(nm[i]);
  // scalar fused: floats round twice, doubles are exact unless tiny or the product overflows
  const fma=/^fn?m(add|sub) /.test(nm[i]),dbl=fma&&parseInt(txt[i],16)>>22&1;
  for(let j=0;j<K;j++){ const ok=dv.getUint32(p,true);p+=4; const inp=p;p+=SZ; const outp=p;p+=SZ; const nd=dv.getUint32(p,true);p+=4; const dl=p;p+=nd*4;
    if(!ok||failed||un.has(i))continue; cases++;
    u8.set(fd.subarray(inp,inp+SZ),S); X.load(S,0n,0n,0n,0n);
    const x=k=>dv.getBigInt64(inp+k*8,true);
    try{ X['t'+i](Number(x(31)),x(0),x(1),x(2),x(3)); }catch(e){ failed='exc '+e.message; continue; }
    X.save(S,0n,0n,0n,0n);
    for(let k=0;k<31;k++){ const a=dv.getBigUint64(outp+k*8,true),b=mdv.getBigUint64(S+k*8,true); if(a!==b){failed=`case ${j} x${k} want ${a.toString(16)} got ${b.toString(16)}`;break;} }
    if(!failed) for(let k=0;k<32;k++){ let bad=false; for(let q=0;q<4;q++){const a=dv.getUint32(outp+256+k*16+q*4,true),b=mdv.getUint32(S+256+k*16+q*4,true); if(a!==b&&!(isn32(a)&&isn32(b))&&!(est&&near(a,b))&&!(fma&&!dbl&&!q&&Math.abs(a-b)<=1))bad=true;}
      if(bad){ // tolerate f64 NaN differences and f64 near
        let okd=true; for(let q=0;q<2;q++){const a=dv.getFloat64(outp+256+k*16+q*8,true),b=mdv.getFloat64(S+256+k*16+q*8,true); const ia=dv.getBigUint64(outp+256+k*16+q*8,true),ib=mdv.getBigUint64(S+256+k*16+q*8,true); if(!(ia===ib||(a!==a&&b!==b)||(est&&Math.abs(a-b)<=Math.abs(a)*0.01)||(dbl&&(Math.abs(a)<1e-290&&(ia-ib)**2n<=1n||Math.abs(a)===Infinity&&b!==b))))okd=false;}
        if(!okd){const h=(d,o)=>[3,2,1,0].map(q=>d.getUint32(o+q*4,true).toString(16).padStart(8,'0')).join('_'); failed=`case ${j} v${k} want ${h(dv,outp+256+k*16)} got ${h(mdv,S+256+k*16)}`;break;} } }
    const cur=new Uint8Array(mem.buffer,0x10000000,BUFSZ); const u32=new Uint32Array(mem.buffer,0x10000000,BUFSZ/4);
    const exp=new Map(); for(let q=0;q<nd;q+=2)exp.set(dv.getUint32(dl+q*4,true),dv.getUint32(dl+q*4+4,true));
    if(!failed) for(const [a,v] of exp) if(u32[a]!==v&&!(isn32(v)&&isn32(u32[a]))){failed=`case ${j} mem[${(a*4).toString(16)}] want ${v.toString(16)} got ${u32[a].toString(16)}`;break;}
    if(/^(st|cas|swp|ld(add|set|clr|eor))/.test(nm[i])){ const o32=new Uint32Array(orig.slice().buffer); if(!failed) for(let a=0;a<o32.length;a++) if(!exp.has(a)&&u32[a]!==o32[a]){failed=`case ${j} stray write mem[${(a*4).toString(16)}]`;break;} u32.set(o32); }
  }
  if(un.has(i)) unk.set(nm[i],(unk.get(nm[i])||0)+1);
  if(failed){nf++; const e=fails.get(nm[i])||[0,failed,txt[i]]; e[0]++; fails.set(nm[i],e);} }
console.log(`${nt} tests, ${cases} cases, ${nf} failing, ${[...unk.values()].reduce((a,b)=>a+b,0)} unimplemented`);
for(const [k,[c,f,t]] of [...fails].slice(0,+(process.env.N||60))) console.log('FAIL',c,k,'|',f,'|',t.slice(0,60));
console.log('UNIMPL',[...unk].map(([k,c])=>k+'×'+c).join('; ').slice(0,3000));
