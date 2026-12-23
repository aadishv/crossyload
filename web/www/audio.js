class Out extends AudioWorkletProcessor {
    constructor(o) { super(); const { sab, ptr } = o.processorOptions; this.h = new Int32Array(sab, ptr, 4); this.s = new Float32Array(sab, ptr + 16, 32768); this.last = 0; }
    process(_, [out]) {
        const l = out[0], r = out[1] || out[0], n = l.length; let rd = this.h[1]; const av = (Atomics.load(this.h, 0) - rd) | 0;
        const k = Math.min(av, n);
        for (let i = 0; i < k; i++) { const j = ((rd + i) & 16383) * 2; l[i] = this.s[j]; r[i] = this.s[j + 1]; }
        for (let i = k; i < n; i++) l[i] = r[i] = 0;
        Atomics.store(this.h, 1, (rd + k) | 0);
        return true;
    }
}
registerProcessor('crossy-out', Out);
