// wasm half: fn_cmp.mjs game.wasm image.bin out.bin
import fs from 'fs';
const [,,W,I,R]=process.argv; const mem=new WebAssembly.Memory({initial:65536,maximum:65536,shared:true}); const U8=new Uint8Array(mem.buffer),U32=new Uint32Array(mem.buffer),DV=new DataView(mem.buffer);
{const b=fs.readFileSync(I),v=new DataView(b.buffer,b.byteOffset),n=v.getUint32(0,true);let o=4+n*8;for(let i=0;i<n;i++){const a=v.getUint32(4+i*8,true),s=v.getUint32(8+i*8,true);U8.set(b.subarray(o,o+s),a);o+=s;}}
const m=new WebAssembly.Module(fs.readFileSync(W)); const X=new WebAssembly.Instance(m,{e:{mem,hcall:()=>{throw new Error('hcall')},unimpl:(p,w)=>{throw new Error('unimpl '+p.toString(16)+' '+(w>>>0).toString(16))}}}).exports;
const BUF=0x10000000,BSZ=0x40000,TP=0x0b000000,SI=0x0c000000; X.g31.value=BigInt(TP);
const N0=+fs.readFileSync(W.replace('.wasm','.n'),'utf8'),T0=X.tab.length-N0-6; // NIMP + NHELP of module.rs
const f=fs.readFileSync(R),v=new DataView(f.buffer,f.byteOffset);let p=0;const orig=f.subarray(0,BSZ);U8.set(orig,BUF);p=BSZ;const o32=new Uint32Array(orig.slice().buffer);
const exp32=o32.slice();const S=80+128;let runs=0;const bad=new Map();const isn=x=>(x&0x7f800000)===0x7f800000&&(x&0x7fffff);
const mono=x=>x&0x80000000?-(x&0x7fffffff):x; const nearf=(a,b)=>{const d=Math.abs(mono(a|0)-mono(b|0));return d<=64;};
const isn64=x=>(x&0x7fffffffffffffffn)>0x7ff0000000000000n,mono64=x=>x>>63n?-(x&0x7fffffffffffffffn):x,near64=(a,b)=>{const d=mono64(a)-mono64(b);return d<=64n&&d>=-64n;};
// errors by class: hard (memory, exception), ≈mem (near as a float; nothing says it is one, so look), ~ (return value only, mostly scratch), ≈d0
const rank=e=>e[0]==='~'?2:e[0]!=='≈'?0:e[1]==='m'?1:3;
while(p<f.length){const ix=v.getUint32(p,true),a=v.getUint32(p+4,true);p+=8;const i=p;p+=S;const o=p;p+=S;const nd=v.getUint32(p,true);p+=4;const d=p;p+=nd*4;runs++;
 if(process.env.ONLY&&!process.env.ONLY.split(',').includes(a.toString(16)))continue;
 if(bad.has(a)&&bad.get(a).n>3&&!rank(bad.get(a).err)){bad.get(a).n++;continue;}
 U8.set(f.subarray(i,i+S),SI); U8.fill(0,0x0a7ff000-0x3000,0x0a7ff000+0xfff); X.setargs(SI,0n,0n,0n,0n); const q=k=>v.getBigInt64(i+k*8,true);let r,err=null,near=null;
 try{r=X.tab.get(T0+ix)(0x0a7ff000,q(0),q(1),q(2),q(3));}catch(e){err='exc '+e.message;}
 X.getv(SI,0n,0n,0n,0n);
 const want=new Map();for(let k=0;k<nd;k+=3)want.set(v.getUint32(d+k*4,true),[v.getUint32(d+k*4+4,true),v.getUint32(d+k*4+8,true)]);
 if(!err){const b=(BUF>>2);for(const[k,w]of want)for(let h=0;h<2;h++){const g=U32[b+k*2+h];if(g!==w[h]&&!(isn(g)&&isn(w[h]))){const t=`mem+${(k*8+h*4).toString(16)} want ${w[h].toString(16)} got ${g.toString(16)}`;if(nearf(g,w[h]))near??=t;else err??=t;}}
  if(!err){const b0=(BUF>>2);for(const[k]of want)for(let h=0;h<2;h++)exp32[k*2+h]=U32[b0+k*2+h];const same=Buffer.compare(Buffer.from(exp32.buffer),Buffer.from(mem.buffer,BUF,BSZ))===0;for(const[k]of want){exp32[k*2]=o32[k*2];exp32[k*2+1]=o32[k*2+1];}if(!same)for(let k=0;k<BSZ/4;k++)if(U32[b+k]!==o32[k]&&!want.has(k>>1)){err=`stray write +${(k*4).toString(16)} got ${U32[b+k].toString(16)}`;break;}}
  if(!err&&near)err='≈'+near;
  if(!err){const w=v.getBigUint64(o,true),g=BigInt.asUintN(64,r),fw=v.getBigUint64(o+80,true),fg=DV.getBigUint64(SI+80,true),lw=Number(fw&0xffffffffn),lg=Number(fg&0xffffffffn),hi=fw>>32n===fg>>32n;
   if(w!==g)err=`~x0 want ${w.toString(16)} got ${g.toString(16)}`;
   else if(fw!==fg&&!(isn64(fw)&&isn64(fg))&&!(hi&&isn(lw)&&isn(lg))){const t=`d0 want ${fw.toString(16)} got ${fg.toString(16)}`;if(near64(fw,fg)||hi&&nearf(lw,lg))err='≈'+t;else err='~'+t;}}}
 if(err){let e=bad.get(a);if(!e||rank(err)<rank(e.err))e={n:0,err};if(rank(err)===rank(e.err))e.n++;bad.set(a,e);}
 if(want.size||err)U8.set(orig,BUF);
}
if(process.env.LIST){console.log(L0().join(','));process.exit();}
function L0(){return [...bad].filter(x=>!rank(x[1].err)).map(x=>x[0].toString(16));}
if(process.env.ORDER){for(const[a,e]of[...bad].filter(x=>!rank(x[1].err)).slice(0,12))console.log('order',a.toString(16),e.err);}
const L=[...bad].sort((x,y)=>rank(x[1].err)-rank(y[1].err));const n=k=>L.filter(x=>rank(x[1].err)===k).length;
console.log(`${runs} runs; ${bad.size} functions differ (${n(0)} memory/exception, ${n(1)} memory only near, ${n(2)} return value only, ${n(3)} d0 only near)`);
for(const[a,e]of L.slice(0,+(process.env.N||200)))console.log((a>=0x4000000?'il2cpp+'+(a-0x4000000).toString(16):a>=0x2000000?'unity+'+(a-0x2000000).toString(16):a.toString(16)).padEnd(18),a.toString(16),e.n,e.err);
for(const[a,e]of L.slice(-(+(process.env.S||0))||L.length))console.log(a.toString(16),e.n,e.err);
