// SPDX-License-Identifier: Apache-2.0
// Chrome WebGPU worker backend for RV32IM. Views refer to the caller's Wasm
// memory. The caller serializes requests and keeps raw coefficients immutable
// through nextFamily() or finishTests(). There is no encoded-witness cache.
// At K=131072, 10M steps use 5,811 base tiles including the final mask tile.
// Thirteen buffers support chunks of 8,192 tiles, reusing a buffer on carry.
// The 208 MiB frontier and 48+128 MiB aggregate/coefficient set never
// coexist. The 340 MiB cap counts explicit device buffers, excluding driver
// overhead, browser staging and Wasm memory.
const cell = 32, MiB = 1 << 20, maxRaw = 16 * MiB, maxEncoded = 4 * maxRaw;
const cacheLimit = 128 * MiB, uploadWindow = 24 * MiB, timerSlots = 64;
const maxLevels = 13;
const groups = n => Math.ceil(n / 128);
const check = (ok, msg) => { if (!ok) throw new Error("WebGPU: " + msg); };
const add = (obj, key, delta) => { obj[key] = (obj[key] || 0) + delta; };
const asBytes = data => new Uint8Array(data.buffer, data.byteOffset, data.byteLength);

async function shader(name) {
    const response = await fetch("/shader/" + name + ".wgsl");
    check(response.ok, name + " download failed (" + response.status + ")");
    return response.text();
}

// Match the native NTT plan. A fused global kernel takes the smallest
// butterfly distance in its group. DIF visits those distances in descending
// order, DIT in ascending order. The final partial group uses a smaller radix.
function nttPlan(k, variant) {
    check(["base", "shared512", "radix4", "radix8"].includes(variant), "unknown NTT");
    const tile = variant === "base" ? 256 : 512;
    check(k >= tile, "packing too small for " + variant);
    const maxRadix = variant === "radix8" ? 8 : variant === "radix4" ? 4 : 2;
    const steps = [], n = 4 * k;
    function global(direction, length, h, radix) {
        const entry = direction + (radix === 2 ? "_pass" : "_radix" + radix);
        steps.push({entry, h, x: length / tile});
    }
    for (let span = k; span > tile;) {
        const radix = Math.min(maxRadix, span / tile);
        span /= radix;
        global("inverse", k, span, radix);
    }
    steps.push({entry: "inverse_local", h: 0, x: k / tile},
               {entry: "forward_local", h: 0, x: n / tile});
    // Sampled openings always switch to the pruned path at 512 points.
    if (tile === 256) global("forward", n, 256, 2);
    const prefix = steps.length;
    for (let h = 512; h < n;) {
        const radix = Math.min(maxRadix, n / h);
        global("forward", n, h, radix);
        h *= radix;
    }
    return {tile, steps, prefix};
}

export async function createGPU(k, factors, heap, variant = k === 256 ? "base" : "radix4") {
    const start = performance.now();
    check(navigator.gpu, "requires WebGPU in a secure context");
    check(k >= 256 && k <= 131072 && Number.isInteger(Math.log2(k)), "invalid K");
    const transform = nttPlan(k, variant);
    check(factors.byteLength === cell * 7 * k / 2, "wrong factor count");
    const adapter = await navigator.gpu.requestAdapter({powerPreference: "high-performance"});
    check(adapter, "no adapter");
    const {vendor, architecture, device, description, isFallbackAdapter} =
        adapter.info || await adapter.requestAdapterInfo();
    const info = {vendor, architecture, device, description};
    const name = Object.values(info).filter(Boolean).join(" / ");
    check(!(adapter.isFallbackAdapter || isFallbackAdapter || /swiftshader|llvmpipe|software/i.test(name)),
          "software adapter " + name);
    const timers = adapter.features.has("timestamp-query");
    const gpu = await adapter.requestDevice({requiredFeatures: timers ? ["timestamp-query"] : []});
    try {
        const limits = gpu.limits;
        check(limits.maxBufferSize >= maxEncoded && limits.maxStorageBufferBindingSize >= maxEncoded &&
              limits.maxComputeWorkgroupsPerDimension >= groups(maxEncoded / cell), "device limits");
        const threads = transform.tile / 2;
        check(limits.maxComputeWorkgroupStorageSize >= transform.tile * cell &&
              limits.maxComputeWorkgroupSizeX >= threads &&
              limits.maxComputeInvocationsPerWorkgroup >= threads, "NTT workgroup limits");
        const result = await build(gpu, k, factors, heap, timers, variant, transform);
        result.stats.initMs = performance.now() - start;
        return {...result, info, adapter: name || "WebGPU (adapter name withheld)"};
    } catch (e) {
        gpu.destroy();
        throw e;
    }
}

async function build(gpu, k, factors, heap, timers, variant, {tile, steps, prefix}) {
    const n = 4 * k, row = n * cell;
    const stats = {
        ntt: variant, nttDispatches: steps.length, openingPrefix: prefix,
        timestamps: timers, calls: {}, wallMs: {}, gpuMs: {}, gpuPasses: {}, invalidTimestamps: 0,
        bytesUploaded: 0, bytesDownloaded: 0, cacheHits: 0, submissions: 0,
        gpuBufferBytes: 0, peakGPUBufferBytes: 0, fallbackScratchBytes: 0,
        maxFrontierBuffers: 0, commitTiles: []
    };
    let failure = "", closed = false;
    gpu.addEventListener("uncapturederror", event => { failure ||= event.error.message; });
    gpu.lost.then(info => { if (!closed) failure ||= info.message || "device lost"; });
    function healthy() { check(!failure && !closed, failure || "device closed"); }
    gpu.pushErrorScope("validation");
    const nttShader = tile === 256 ? "batch_ntt" : "rv_ntt512";
    const [ntt, sha, rv, sampling] = await Promise.all(
        [nttShader, "batch_sha256", "rv_tests", "batch_tests"].map(async label => {
            const module = gpu.createShaderModule({label, code: await shader(label)});
            const diagnostics = await module.getCompilationInfo();
            const errors = diagnostics.messages.filter(m => m.type === "error");
            check(!errors.length, label + ": " + errors.map(m => m.lineNum + " " + m.message).join("\n"));
            return module;
        }));
    const transformLayout = gpu.createBindGroupLayout({
        entries: ["storage","storage","read-only-storage","uniform"].map((type, binding) =>
            ({binding, visibility: GPUShaderStage.COMPUTE, buffer: {type}}))
    });
    const layout = gpu.createPipelineLayout({bindGroupLayouts: [transformLayout]});
    const pipeline = (module, entryPoint) => gpu.createComputePipelineAsync({
        label: entryPoint, layout: module === ntt ? layout : "auto", compute: {module, entryPoint}
    });
    const entries = new Set(steps.map(step => step.entry));
    const [kernels, hashWitness, hashPair,
           openColumns, evaluate, products, reciprocals, gatherAll] = await Promise.all([
        Promise.all(Array.from(entries, async entry => [entry, await pipeline(ntt, entry)])),
        pipeline(sha, "hash_witness"), pipeline(sha, "hash_pair"),
        pipeline(rv, "open_columns"), pipeline(rv, "evaluate"),
        pipeline(rv, "products"), pipeline(rv, "reciprocals"), pipeline(sampling, "gather")
    ]);

    const usage = GPUBufferUsage, queue = gpu.queue;
    const storage = usage.STORAGE | usage.COPY_SRC | usage.COPY_DST;
    function buffer(label, size, flags = storage) {
        check(stats.gpuBufferBytes + size <= 340 * MiB, "GPU buffer budget exceeded");
        const result = gpu.createBuffer({label, size, usage: flags});
        stats.gpuBufferBytes += size;
        stats.peakGPUBufferBytes = Math.max(stats.peakGPUBufferBytes, stats.gpuBufferBytes);
        return result;
    }
    function release(buf) {
        stats.gpuBufferBytes -= buf.size;
        buf.destroy();
    }

    // writeBuffer snapshots the view before returning. Older implementations
    // may reject a SharedArrayBuffer, in which case copy at most 1 MiB at once.
    let scratch = null;
    function write(dst, data, offset = 0) {
        const bytes = asBytes(data);
        const shared = typeof SharedArrayBuffer !== "undefined" && bytes.buffer instanceof SharedArrayBuffer;
        stats.bytesUploaded += bytes.byteLength;
        if (!shared || !scratch) {
            try {
                queue.writeBuffer(dst, offset, bytes);
                return;
            } catch (e) {
                if (!shared || !(e instanceof TypeError)) throw e;
                scratch = new Uint8Array(MiB);
                stats.fallbackScratchBytes = scratch.byteLength;
            }
        }
        for (let i = 0; i < bytes.length; i += MiB) {
            const src = bytes.subarray(i, i + MiB);
            scratch.set(src);
            queue.writeBuffer(dst, offset + i, scratch, 0, src.length);
        }
    }
    function upload(label, data, flags = usage.STORAGE) {
        const buf = buffer(label, data.byteLength, flags | usage.COPY_DST);
        write(buf, data);
        return buf;
    }

    const input = buffer("message", maxRaw);
    const encoded = buffer("encoding", maxEncoded);
    let aggregate;
    const totals = buffer("stripe totals", maxRaw / 32);
    let columns;
    const weights = buffer("test weights", 3 * maxRaw / k);
    const roots = upload("twiddles", factors);
    const stage = buffer("readback", maxRaw + 8 * timerSlots, usage.MAP_READ | usage.COPY_DST);
    const queries = timers ? gpu.createQuerySet({type: "timestamp", count: timerSlots}) : null;
    const resolved = timers ? buffer("timestamps", 8 * timerSlots, usage.QUERY_RESOLVE | usage.COPY_SRC) : null;
    const tags = [];
    let pending = 0, queued = 0;
    function startPass(cmd, key) {
        if (!timers) return cmd.beginComputePass({label: key});
        const i = 2 * tags.length;
        check(i + 1 < timerSlots, "too many pending timestamp pairs");
        tags.push(key);
        return cmd.beginComputePass({label: key, timestampWrites: {
            querySet: queries, beginningOfPassWriteIndex: i, endOfPassWriteIndex: i + 1
        }});
    }
    function submit(cmd) {
        healthy();
        queue.submit([cmd.finish()]);
        ++stats.submissions;
    }
    // Read GPU timestamps in the same map operation as the payload. The
    // largest result is paged to keep staging capacity independent of K.
    async function read(cmd, from, out) {
        const dst = asBytes(out);
        for (let i = 0; i < dst.length || tags.length; i += maxRaw) {
            const count = Math.min(dst.length - i, maxRaw);
            const timingSize = 16 * tags.length;
            if (count) cmd.copyBufferToBuffer(from, i, stage, 0, count);
            if (timingSize) {
                cmd.resolveQuerySet(queries, 0, 2 * tags.length, resolved, 0);
                cmd.copyBufferToBuffer(resolved, 0, stage, count, timingSize);
            }
            submit(cmd);
            await stage.mapAsync(GPUMapMode.READ, 0, count + timingSize);
            try {
                healthy();
                const page = stage.getMappedRange(0, count + timingSize);
                if (count) dst.set(new Uint8Array(page, 0, count), i);
                if (timingSize) {
                    const times = new BigUint64Array(page, count, 2 * tags.length);
                    for (let j = 0; j < tags.length; ++j) {
                        const delta = times[2*j + 1] - times[2*j];
                        if (delta < 0n) { ++stats.invalidTimestamps; continue; }
                        add(stats.gpuMs, tags[j], Number(delta) / 1e6);
                        add(stats.gpuPasses, tags[j], 1);
                    }
                    tags.length = 0;
                }
            } finally {
                stage.unmap();
            }
            if (i + maxRaw < dst.length) cmd = gpu.createCommandEncoder();
        }
        stats.bytesDownloaded += dst.length;
        pending = queued = 0;
    }
    async function drain() {
        if (tags.length) await read(gpu.createCommandEncoder(), null, new Uint8Array());
        else if (queued) await queue.onSubmittedWorkDone();
        pending = queued = 0;
        healthy();
    }
    async function reserve(bytes, passes) {
        if (pending + bytes > uploadWindow || queued >= 8 ||
            (timers && 2 * (tags.length + passes) > timerSlots)) await drain();
    }

    function bind(kernel, resources, first = 0) {
        const entries = resources.map(([buf, size], i) =>
            ({binding: first + i, resource: {buffer: buf, size: size ?? buf.size}}));
        return gpu.createBindGroup({layout: kernel.getBindGroupLayout(0), entries});
    }
    function dispatch(pass, kernel, group, x, y = 1) {
        pass.setPipeline(kernel);
        pass.setBindGroup(0, group);
        pass.dispatchWorkgroups(x, y);
    }
    function onePass(cmd, label, kernel, resources, items, first = 0) {
        const pass = startPass(cmd, label);
        dispatch(pass, kernel, bind(kernel, resources, first), groups(items));
        pass.end();
    }
    const byEntry = new Map(kernels), opening = [];
    function uniform(h) {
        return upload("transform configuration", new Uint32Array([k, n, h, 0]), usage.UNIFORM);
    }
    const plan = steps.map(({entry, h, x}) => {
        const kernel = byEntry.get(entry);
        const group = bind(kernel, [[input], [encoded], [roots], [uniform(h)]]);
        return {kernel, group, x};
    });
    for (let size = 1024; size <= n; size *= 2) opening.push(uniform(size));
    const error = await gpu.popErrorScope();
    check(!error, error?.message);
    queue.submit([]);
    await queue.onSubmittedWorkDone();
    healthy();

    function rows(raw) {
        const count = raw.byteLength / (cell * k);
        check(count > 0 && Number.isInteger(count) && raw.byteLength <= maxRaw, "invalid message tile");
        return count;
    }
    function encode(cmd, label, raw, prune = false) {
        const count = rows(raw);
        write(input, raw);
        const pass = startPass(cmd, label);
        const stop = prune ? prefix : plan.length;
        for (let i = 0; i < stop; ++i) {
            const {kernel, group, x} = plan[i];
            dispatch(pass, kernel, group, x, count);
        }
        pass.end();
    }

    // Limit browser-managed staging for large immutable uploads. The hot
    // path (a cache hit) only uploads the <= 16 MiB input and row weights.
    async function uploadLarge(destination, data) {
        const bytes = asBytes(data);
        for (let i = 0; i < bytes.length; i += uploadWindow) {
            write(destination, bytes.subarray(i, i + uploadWindow), i);
            queue.submit([]);
            await queue.onSubmittedWorkDone();
            healthy();
        }
    }
    async function digest(cmd, kernel, size, out, label) {
        check(out.byteLength === row, "invalid digest output length");
        onePass(cmd, label, kernel, [[encoded, size], [input, row]], n);
        await read(cmd, input, out);
    }
    async function commit(raw, out) {
        const cmd = gpu.createCommandEncoder();
        encode(cmd, "commit.ntt", raw);
        await digest(cmd, hashWitness, 4 * raw.byteLength, out, "commit.sha256");
    }
    async function hash(rawEncoded, out) {
        const size = rawEncoded.byteLength;
        check(size && size <= maxEncoded && !(size % row), "invalid encoded rows");
        if (size > uploadWindow) await uploadLarge(encoded, rawEncoded);
        else write(encoded, rawEncoded);
        await digest(gpu.createCommandEncoder(), hashWitness, size, out, "hash.sha256");
    }
    async function pair(left, right, out) {
        check(left.byteLength === row && right.byteLength === row, "invalid digest pair");
        write(encoded, left);
        write(encoded, right, row);
        await digest(gpu.createCommandEncoder(), hashPair, 2 * row, out, "pair.sha256");
    }

    // The same left-to-right binary carry as Frontier<Digests> in
    // rv_protocol.cpp. Between dispatches the newest digest is in input.
    const levels = [], spare = [];
    let tiles = 0;
    function merge(cmd, left) {
        cmd.copyBufferToBuffer(left, 0, encoded, 0, row);
        cmd.copyBufferToBuffer(input, 0, encoded, row, row);
        onePass(cmd, "pair.sha256", hashPair, [[encoded, 2 * row], [input, row]], n);
    }
    function clearFrontier() {
        for (const buf of levels) if (buf) release(buf);
        for (const buf of spare) release(buf);
        levels.length = spare.length = tiles = 0;
    }
    async function push(raw, isEncoded = false) {
        check(!aggregate, "cannot push during tests");
        let level = 0;
        while (levels[level]) ++level;
        check(tiles < 2 ** maxLevels, "too many tiles in this chunk");
        let upload = raw.byteLength;
        await reserve(upload, level + (isEncoded ? 1 : 2));
        const cmd = gpu.createCommandEncoder();
        if (isEncoded) {
            check(upload === 3 * row, "expected three encoded masks");
            if (upload > uploadWindow) {
                await uploadLarge(encoded, raw);
                upload = 0;
            } else write(encoded, raw);
        } else encode(cmd, "commit.ntt", raw);
        const size = isEncoded ? raw.byteLength : 4 * raw.byteLength;
        onePass(cmd, "commit.sha256", hashWitness, [[encoded, size], [input, row]], n);
        for (let i = 0; i < level; ++i) {
            merge(cmd, levels[i]);
            spare.push(levels[i]);
            levels[i] = null;
        }
        // Same-command reuse is safe because copy and compute commands
        // execute in order. Allocate only at a new high-water mark.
        levels[level] = spare.pop() ?? buffer("digest subtree", row, usage.COPY_SRC | usage.COPY_DST);
        cmd.copyBufferToBuffer(input, 0, levels[level], 0, row);
        submit(cmd);
        pending += upload;
        ++queued;
        ++tiles;
        const live = levels.filter(Boolean).length;
        stats.maxFrontierBuffers = Math.max(stats.maxFrontierBuffers, live + spare.length);
    }
    async function finishCommit(out) {
        check(tiles && out.byteLength === row, "invalid commitment output");
        // For a non-power-of-two count the lowest occupied level is the
        // rightmost subtree. Prepend each larger older subtree in turn.
        const remaining = levels.filter(Boolean);
        await reserve(0, remaining.length - 1);
        const cmd = gpu.createCommandEncoder();
        cmd.copyBufferToBuffer(remaining[0], 0, input, 0, row);
        for (let i = 1; i < remaining.length; ++i) merge(cmd, remaining[i]);
        await read(cmd, input, out);
        stats.commitTiles.push(tiles);
        clearFrontier();
    }

    async function gather(raw, indices, out) {
        const count = rows(raw);
        const size = indices.byteLength;
        check(indices instanceof Uint32Array && indices.length && indices.length <= n &&
              out.byteLength === count * indices.length * cell, "invalid opening dimensions");
        for (const id of indices) check(id < n, "invalid opening column");
        columns ??= buffer("sample columns", 4 * n);
        write(columns, indices);
        const cmd = gpu.createCommandEncoder();
        const prune = indices.length <= 256;
        encode(cmd, "gather.ntt", raw, prune);
        if (!prune) {
            check(out.byteLength <= maxRaw, "opening too large for readback scratch");
            const pass = startPass(cmd, "gather.full");
            const entries = [
                {binding: 0, resource: {buffer: input, size: out.byteLength}},
                {binding: 1, resource: {buffer: encoded, size: count * row}},
                {binding: 4, resource: {buffer: columns, size}}
            ];
            const group = gpu.createBindGroup({layout: gatherAll.getBindGroupLayout(0), entries});
            dispatch(pass, gatherAll, group, groups(out.byteLength / cell));
            pass.end();
            await read(cmd, input, out);
            return;
        }
        // Route only the sampled columns after the 512-point tile transform.
        let from = encoded, to = input, items = (out.byteLength / cell) * (n / 1024);
        const pass = startPass(cmd, "gather.pruned");
        for (const config of opening) {
            const group = bind(openColumns, [
                [from], [to, items * cell], [roots], [columns, size], [config]
            ], 7);
            dispatch(pass, openColumns, group, groups(items));
            [from, to] = [to, from];
            items /= 2;
        }
        pass.end();
        await read(cmd, from, out);
    }

    async function invert(values, invertCPU) {
        check(!(values.byteLength % cell), "invalid denominator count");
        const bytes = asBytes(values);
        for (let i = 0; i < bytes.length; i += maxRaw) {
            const tile = bytes.subarray(i, i + maxRaw);
            // The first stripe of the source tile is no longer needed on
            // the host until the final readback. Reuse it for the CPU call.
            const lanes = Math.ceil(tile.length / cell / 32);
            const stripe = tile.subarray(0, lanes * cell);
            const buffers = [[input, tile.length], [encoded, tile.length], [totals, stripe.length]];
            write(input, tile);
            let cmd = gpu.createCommandEncoder();
            onePass(cmd, "invert.products", products, buffers, lanes, 4);
            await read(cmd, totals, stripe);
            const t = performance.now();
            await invertCPU(stripe);
            add(stats.wallMs, "invert.stripes", performance.now() - t);
            write(totals, stripe);
            cmd = gpu.createCommandEncoder();
            onePass(cmd, "invert.reciprocals", reciprocals, buffers, lanes, 4);
            await read(cmd, input, tile);
        }
    }


    const cache = [];
    let cacheBytes = 0;
    function clearCache() {
        for (const {buf} of cache) release(buf);
        cache.length = cacheBytes = 0;
    }
    async function resetTests() {
        check(!tiles, "unfinished commitment");
        await drain();
        clearCache();
        aggregate ??= buffer("aggregate", 3 * row);
        const cmd = gpu.createCommandEncoder();
        cmd.clearBuffer(aggregate);
        submit(cmd);
        ++queued;
    }
    async function nextFamily() {
        check(aggregate, "test accumulation not started");
        await drain();
        clearCache();
    }

    async function test(raw, coeff, factors) {
        const count = rows(raw);
        const size = 4 * coeff.byteLength;
        const triples = factors.byteLength / (2 * cell) - count;
        check(aggregate && size === count * row && Number.isInteger(triples) &&
              triples >= 0 && 3 * triples <= count, "invalid test tile");
        const entry = cache.find(e => e.offset === coeff.byteOffset && e.size === size &&
                                     e.source === coeff.buffer);
        const upload = raw.byteLength + factors.byteLength;
        let buf;
        if (entry) {
            buf = entry.buf;
            ++stats.cacheHits;
        } else {
            if (cacheBytes + size > cacheLimit) await drain();
            while (cacheBytes + size > cacheLimit) {
                const old = cache.shift();
                release(old.buf);
                cacheBytes -= old.size;
            }
            // Coefficients start as K-point messages. Submit their transform
            // before the witness write reuses input, then keep the resulting
            // 4K-point rows on the device for all other blocks in this family.
            await reserve(coeff.byteLength, 1);
            buf = buffer("encoded coefficients", size, usage.STORAGE | usage.COPY_DST);
            const init = gpu.createCommandEncoder();
            encode(init, "tests.coeffNtt", coeff);
            init.copyBufferToBuffer(encoded, 0, buf, 0, size);
            submit(init);
            pending += coeff.byteLength;
            ++queued;
            cache.push({source: coeff.buffer, offset: coeff.byteOffset, size, buf});
            cacheBytes += size;
        }
        await reserve(upload, 2);
        const cmd = gpu.createCommandEncoder();
        write(weights, factors);
        encode(cmd, "tests.ntt", raw);
        onePass(cmd, "tests.dot", evaluate, [
            [aggregate], [encoded, size], [buf], [weights, factors.byteLength]
        ], n);
        submit(cmd);
        pending += upload;
        ++queued;
    }
    async function finishTests(out) {
        check(aggregate && out.byteLength === row * 3, "invalid aggregate");
        await read(gpu.createCommandEncoder(), aggregate, out);
        clearCache();
        release(aggregate);
        aggregate = null;
    }

    async function close() {
        if (closed) return;
        try {
            await drain();
        } finally {
            closed = true;
            clearCache();
            clearFrontier();
            queries?.destroy();
            gpu.destroy();
            stats.gpuBufferBytes = 0;
        }
    }
    function measure(key, fn) {
        return async (...args) => {
            healthy();
            const start = performance.now();
            if (queued && !["test", "push", "finishCommit", "finishTests"].includes(key)) await drain();
            await fn(...args);
            healthy();
            add(stats.calls, key, 1);
            add(stats.wallMs, key, performance.now() - start);
            if (heap) stats.heapBytes = heap.byteLength;
        };
    }
    return {
        stats, close,
        commit: measure("commit", commit), hash: measure("hash", hash), pair: measure("pair", pair),
        push: measure("push", push), finishCommit: measure("finishCommit", finishCommit),
        invert: measure("invert", invert), gather: measure("gather", gather),
        resetTests: measure("resetTests", resetTests), test: measure("test", test),
        nextFamily: measure("nextFamily", nextFamily), finishTests: measure("finishTests", finishTests)
    };
}
