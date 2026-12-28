// SPDX-License-Identifier: Apache-2.0
import createProver from "./rv.mjs";

onmessage = async ({data: {token,config}}) => {
    const start = performance.now();
    const backend = new Worker("/gpu-worker.js",{type:"module"});
    const mail = new Int32Array(new SharedArrayBuffer(65536));
    const message = () => new TextDecoder().decode(new Uint8Array(mail.buffer,16,mail[3]).slice());
    let metrics, failure, gpu;
    try {
        const [mod, elf, io] = await Promise.all([
            createProver({
                print: v => { metrics = JSON.parse(v); },
                printErr: text => { failure = text; postMessage({log:text}); },
                onAbort: e => postMessage({error:String(e)})
            }),
            fetch("/guest.elf").then(r=>r.arrayBuffer()),
            fetch("/io.txt").then(r=>r.text())
        ]);
        const {k,steps,block,limb,workers,rangeLimb} = config;
        const [input,output] = io.trim().split(/\s+/).map(Number);
        backend.postMessage({init:true,token,config,mail,heap:mod.HEAPU8});
        // One synchronous call at a time. Both workers share the same Wasm
        // memory. Do not post the SAB again or cache keys would change.
        globalThis.sendRV = (heap,op,...args) => {
            if (heap.buffer !== mod.HEAPU8.buffer) throw Error("unexpected heap change");
            Atomics.store(mail,0,0);
            backend.postMessage({op,args});
            for (;;) {
                if (Atomics.wait(mail,0,0,90000) === "timed-out") throw Error("GPU worker timeout");
                const state = Atomics.load(mail,0);
                if (state === 2) {
                    mod._rv_invert(mail[1],mail[2]);
                    Atomics.store(mail,0,0);
                    Atomics.notify(mail,0);
                    continue;
                }
                if (state === -1) throw Error(message());
                if (op === 10) gpu=JSON.parse(message());
                return 0;
            }
        };
        const data=mod._malloc(elf.byteLength);
        mod.HEAPU8.set(new Uint8Array(elf),data);
        const rc=mod._rv_prove(data,elf.byteLength,input,output,steps,block,k,limb,workers,rangeLimb);
        mod._free(data);
        if (rc !== 0 || !metrics || !gpu) throw Error(failure || "proving failed");
        postMessage({final:true,metrics,gpu,workerSeconds:(performance.now()-start)/1000});
    } catch(e) {
        postMessage({error:String(e)+" "+e.stack});
    } finally {
        backend.terminate();
    }
};
