// SPDX-License-Identifier: Apache-2.0
// Chrome WebGPU worker backend for RV32IM. Views refer to the caller's Wasm
// memory. The caller serializes requests and keeps raw coefficients immutable
// through nextFamily() or finishTests(). There is no encoded-witness cache.
// Thirteen 32-byte-digest buffers support chunks of 8,192 tiles. At
// K=131072 the 208 MiB commitment frontier and 24+128 MiB aggregate /
// coefficient set never coexist. The 340 MiB explicit device buffer cap
// excludes driver overhead, browser staging and Wasm memory.
const cell = 8, digestBytes = 32, repetitions = 2, testRows = repetitions * 3;
const MiB = 1 << 20, maxRaw = 16 * MiB, maxEncoded = 4 * maxRaw;
const cacheLimit = 128 * MiB, uploadWindow = 24 * MiB, timerSlots = 64;
const maxLevels = 13;
const groups = (n, threads = 128) => Math.ceil(n / threads);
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
    const aliases = {base: "r2-t256", shared512: "r2-t512", radix4: "r4-t512", radix8: "r8-t512"};
    const mode = /^r(2|4|8|16)-t(256|512|1024|2048)$/.exec(aliases[variant] ?? variant);
    check(mode, "unknown NTT");
    const maxRadix = Number(mode[1]), tile = Number(mode[2]);
    check(k >= tile, "packing too small for " + variant);
    // Large local transforms use multiple butterflies per lane. Global
    // kernels always operate on two elements per lane.
    const threads = Math.min(tile / 2, 256);
    const steps = [], n = 4 * k;
    function global(direction, length, h, radix) {
        const entry = direction + (radix === 2 ? "_pass" : "_radix" + radix);
        steps.push({entry, h, x: length / (2 * threads)});
    }
    for (let span = k; span > tile;) {
        const radix = Math.min(maxRadix, span / tile);
        span /= radix;
        global("inverse", k, span, radix);
    }
    steps.push({entry: "inverse_local", h: 0, x: k / tile},
               {entry: "forward_local", h: 0, x: n / tile});
    // Reach at least 512 points so the first 256 sampled branches fit
    // in the original K-point scratch buffer.
    if (tile === 256) global("forward", n, 256, 2);
    const prefix = steps.length, firstSpan = 2 * Math.max(tile, 512);
    for (let h = firstSpan / 2; h < n;) {
        const radix = Math.min(maxRadix, n / h);
        global("forward", n, h, radix);
        h *= radix;
    }
    return {tile, threads, steps, prefix, firstSpan};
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
        check(limits.maxBufferSize >= repetitions * maxEncoded &&
              limits.maxStorageBufferBindingSize >= repetitions * maxEncoded &&
              limits.maxComputeWorkgroupsPerDimension >= groups(maxEncoded / cell, 256), "device limits");
        const {threads} = transform;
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

async function build(gpu, k, factors, heap, timers, variant, {tile, steps, prefix, firstSpan}) {
    const n = 4 * k, row = n * cell, digestRow = n * digestBytes;
    const byStage = () => ({commit: {}, reciprocal: {}, tests: {}, open: {}});
    let phase = "commit";
    const stats = {
        field: "goldilocks", cellBytes: cell, testRepetitions: repetitions,
        ntt: variant, nttDispatches: steps.length, openingPrefix: prefix,
        timestamps: timers, calls: {}, wallMs: {}, gpuMs: {}, gpuPasses: {}, invalidTimestamps: 0,
        stageGpuMs: byStage(), stageWallMs: byStage(),
        bytesUploaded: 0, bytesDownloaded: 0, cacheHits: 0, submissions: 0,
        gpuBufferBytes: 0, peakGPUBufferBytes: 0, fallbackScratchBytes: 0,
        maxFrontierBuffers: 0, commitTiles: [], auxiliaryTiles: 0, gatherReadbacks: 0
    };
    let failure = "", closed = false;
    gpu.addEventListener("uncapturederror", event => { failure ||= event.error.message; });
    gpu.lost.then(info => { if (!closed) failure ||= info.message || "device lost"; });
    function healthy() { check(!failure && !closed, failure || "device closed"); }
    gpu.pushErrorScope("validation");
    const nttShader = "rv_ntt" + tile;
    const [ntt, sha, rv] = await Promise.all(
        [nttShader, "rv_sha256", "rv_tests"].map(async label => {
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
           openColumns, evaluate, grouped, invertStripes, prepareAux, gatherAll] = await Promise.all([
        Promise.all(Array.from(entries, async entry => [entry, await pipeline(ntt, entry)])),
        pipeline(sha, "hash_goldilocks"), pipeline(sha, "hash_pair"),
        pipeline(rv, "open_columns"), pipeline(rv, "evaluate"),
        pipeline(rv, "evaluate_grouped"), pipeline(rv, "invert_stripes"),
        pipeline(rv, "prepare_aux"), pipeline(rv, "gather")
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
    let columns, openingBatch, deferredBytes = 0;
    const weights = buffer("test weights", repetitions * 3 * maxRaw / k);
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
        // The timestamp pair may be read back by a later request.
        tags.push({key, phase});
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
                        const {key, phase} = tags[j];
                        const ms = Number(delta) / 1e6;
                        add(stats.gpuMs, key, ms);
                        add(stats.stageGpuMs[phase], key, ms);
                        add(stats.gpuPasses, key, 1);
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
    function onePass(cmd, label, kernel, resources, items, first = 0, y = 1) {
        const pass = startPass(cmd, label);
        dispatch(pass, kernel, bind(kernel, resources, first), groups(items), y);
        pass.end();
    }
    const byEntry = new Map(kernels), opening = [], auxBindings = new Map();
    function uniform(h, first = 0) {
        return upload("transform configuration", new Uint32Array([k, n, h, first]), usage.UNIFORM);
    }
    const plan = steps.map(({entry, h, x}) => {
        const kernel = byEntry.get(entry);
        const group = bind(kernel, [[input], [encoded], [roots], [uniform(h)]]);
        return {kernel, group, x};
    });
    for (let size = firstSpan; size <= n; size *= 2) opening.push(uniform(size, firstSpan));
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
    function encode(cmd, label, raw, prune = false, auxiliary = false) {
        const count = rows(raw);
        write(input, raw);
        if (auxiliary) {
            // Form Y = Z / X directly in the uploaded message. The kernel
            // borrows NTT output space for stripe prefixes and uses only K
            // from the first opening configuration. No reciprocal readback.
            check(count % 3 === 0, "expected complete auxiliary triples");
            let binding = auxBindings.get(count);
            if (!binding) {
                binding = gpu.createBindGroup({layout: prepareAux.getBindGroupLayout(0), entries: [
                    {binding: 4, resource: {buffer: input, size: raw.byteLength}},
                    {binding: 5, resource: {buffer: encoded, size: raw.byteLength}},
                    {binding: 11, resource: {buffer: opening[0]}}
                ]});
                auxBindings.set(count, binding);
            }
            const aux = startPass(cmd, "aux.prepare");
            dispatch(aux, prepareAux, binding, groups(Math.ceil(count * k / 3 / 32)));
            aux.end();
            ++stats.auxiliaryTiles;
        }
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
        check(out.byteLength === digestRow, "invalid digest output length");
        onePass(cmd, label, kernel, [[encoded, size], [input, digestRow]], n);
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
        check(left.byteLength === digestRow && right.byteLength === digestRow, "invalid digest pair");
        write(encoded, left);
        write(encoded, right, digestRow);
        await digest(gpu.createCommandEncoder(), hashPair, 2 * digestRow, out, "pair.sha256");
    }

    // The same left-to-right binary carry as Frontier<Digests> in
    // rv_protocol.cpp. Between dispatches the newest digest is in input.
    const levels = [], spare = [];
    let tiles = 0;
    function merge(cmd, left) {
        cmd.copyBufferToBuffer(left, 0, encoded, 0, digestRow);
        cmd.copyBufferToBuffer(input, 0, encoded, digestRow, digestRow);
        onePass(cmd, "pair.sha256", hashPair, [[encoded, 2 * digestRow], [input, digestRow]], n);
    }
    function clearFrontier() {
        for (const buf of levels) if (buf) release(buf);
        for (const buf of spare) release(buf);
        levels.length = spare.length = tiles = 0;
    }
    async function push(raw, isEncoded = false, auxiliary = false) {
        phase = auxiliary ? "reciprocal" : "commit";
        check(!(isEncoded && auxiliary), "cannot prepare encoded rows");
        check(!aggregate, "cannot push during tests");
        let level = 0;
        while (levels[level]) ++level;
        check(tiles < 2 ** maxLevels, "too many tiles in this chunk");
        let upload = raw.byteLength;
        await reserve(upload, level + (isEncoded ? 1 : 2) + Number(auxiliary));
        const cmd = gpu.createCommandEncoder();
        if (isEncoded) {
            check(upload === testRows * row, "expected one encoded mask per test");
            if (upload > uploadWindow) {
                await uploadLarge(encoded, raw);
                upload = 0;
            } else write(encoded, raw);
        } else encode(cmd, "commit.ntt", raw, false, auxiliary);
        const size = isEncoded ? raw.byteLength : 4 * raw.byteLength;
        onePass(cmd, "commit.sha256", hashWitness, [[encoded, size], [input, digestRow]], n);
        for (let i = 0; i < level; ++i) {
            merge(cmd, levels[i]);
            spare.push(levels[i]);
            levels[i] = null;
        }
        // Same-command reuse is safe because copy and compute commands
        // execute in order. Allocate only at a new high-water mark.
        levels[level] = spare.pop() ?? buffer("digest subtree", digestRow, usage.COPY_SRC | usage.COPY_DST);
        cmd.copyBufferToBuffer(input, 0, levels[level], 0, digestRow);
        submit(cmd);
        pending += upload;
        ++queued;
        ++tiles;
        const live = levels.filter(Boolean).length;
        stats.maxFrontierBuffers = Math.max(stats.maxFrontierBuffers, live + spare.length);
    }
    async function finishCommit(out) {
        check(tiles && out.byteLength === digestRow, "invalid commitment output");
        // For a non-power-of-two count the lowest occupied level is the
        // rightmost subtree. Prepend each larger older subtree in turn.
        const remaining = levels.filter(Boolean);
        await reserve(0, remaining.length - 1);
        const cmd = gpu.createCommandEncoder();
        cmd.copyBufferToBuffer(remaining[0], 0, input, 0, digestRow);
        for (let i = 1; i < remaining.length; ++i) merge(cmd, remaining[i]);
        await read(cmd, input, out);
        stats.commitTiles.push(tiles);
        clearFrontier();
    }

    async function gather(raw, indices, out, auxiliary = false) {
        phase = "open";
        const count = rows(raw);
        const size = indices.byteLength;
        const prune = indices.length <= 256;
        const defer = out.byteLength === 0;
        const bytes = count * indices.length * cell;
        const total = deferredBytes + bytes;
        check(indices instanceof Uint32Array && indices.length && indices.length <= n &&
              (defer || out.byteLength === total), "invalid opening dimensions");
        if (defer || deferredBytes) check(prune && total <= maxRaw, "invalid opening batch");
        for (const id of indices) check(id < n, "invalid opening column");
        const upload = raw.byteLength + size;
        await reserve(upload, 2 + Number(auxiliary));
        columns ??= buffer("sample columns", 4 * n);
        write(columns, indices);
        const cmd = gpu.createCommandEncoder();
        encode(cmd, "gather.ntt", raw, prune, auxiliary);
        if (!prune) {
            const dst = out.byteLength <= maxRaw ? input : buffer("full opening", out.byteLength);
            const pass = startPass(cmd, "gather.full");
            const entries = [
                {binding: 0, resource: {buffer: dst, size: out.byteLength}},
                {binding: 1, resource: {buffer: encoded, size: count * row}},
                {binding: 10, resource: {buffer: columns, size}}
            ];
            const group = gpu.createBindGroup({layout: gatherAll.getBindGroupLayout(0), entries});
            dispatch(pass, gatherAll, group, groups(out.byteLength / cell, 256));
            pass.end();
            try {
                await read(cmd, dst, out);
                stats.gatherReadbacks += Math.ceil(out.byteLength / maxRaw);
            } finally {
                if (dst !== input) release(dst);
            }
            return;
        }
        // Route only the sampled columns after the full transform prefix.
        let from = encoded, to = input, items = (bytes / cell) * (n / firstSpan);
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
        // Preserve sampled columns before the next NTT reuses both scratch
        // buffers. One readback flushes all tiles in their original order.
        if (defer || deferredBytes) {
            openingBatch ??= buffer("opening batch", maxRaw, usage.COPY_SRC | usage.COPY_DST);
            cmd.copyBufferToBuffer(from, 0, openingBatch, deferredBytes, bytes);
            if (defer) {
                submit(cmd);
                deferredBytes = total;
                pending += upload;
                ++queued;
                return;
            }
            from = openingBatch;
        }
        await read(cmd, from, out);
        deferredBytes = 0;
        ++stats.gatherReadbacks;
    }

    // One invocation handles a stripe of up to 32 denominators. The lane
    // product is inverted on-device, avoiding any mid-stripe CPU round trip.
    async function invert(values) {
        check(!(values.byteLength % cell), "invalid denominator count");
        const bytes = asBytes(values);
        for (let i = 0; i < bytes.length; i += maxRaw) {
            const tile = bytes.subarray(i, i + maxRaw);
            const lanes = Math.ceil(tile.length / cell / 32);
            // The reciprocal readback also collects timestamps from prior
            // work. Avoid a separate GPU fence before every block.
            await reserve(tile.length, 1);
            write(input, tile);
            const cmd = gpu.createCommandEncoder();
            onePass(cmd, "invert.stripes", invertStripes, [
                [input, tile.length], [encoded, tile.length]
            ], lanes, 4);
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
        phase = "tests";
        check(!tiles, "unfinished commitment");
        await drain();
        clearCache();
        aggregate ??= buffer("aggregate", testRows * row);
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

    async function test(raw, coeff, factors, shared = false, auxiliary = false) {
        const count = rows(raw);
        const size = 4 * coeff.byteLength;
        const triples = factors.byteLength / (repetitions * cell) - 2 * count;
        check(aggregate && size === repetitions * count * row && Number.isInteger(triples) &&
              triples >= 0 && 3 * triples <= count && (!auxiliary || 3 * triples === count),
              "invalid test tile");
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
            // Encode the repeated K-point messages in bounded chunks. Both
            // sets fit the same coefficient binding, but their combined raw
            // size can exceed the 16 MiB witness scratch buffer.
            buf = buffer("encoded coefficients", size, usage.STORAGE | usage.COPY_DST);
            const bytes = asBytes(coeff);
            for (let i = 0; i < bytes.length; i += maxRaw) {
                const chunk = bytes.subarray(i, i + maxRaw);
                await reserve(chunk.length, 1);
                const init = gpu.createCommandEncoder();
                encode(init, "tests.coeffNtt", chunk);
                init.copyBufferToBuffer(encoded, 0, buf, 4 * i, 4 * chunk.length);
                submit(init);
                pending += chunk.length;
                ++queued;
            }
            cache.push({source: coeff.buffer, offset: coeff.byteOffset, size, buf});
            cacheBytes += size;
        }
        await reserve(upload, 2 + Number(auxiliary));
        const cmd = gpu.createCommandEncoder();
        write(weights, factors);
        encode(cmd, "tests.ntt", raw, false, auxiliary);
        // The y dimension runs both independently weighted tests against
        // the same witness encoding. Each invocation writes one column.
        onePass(cmd, "tests.dot", shared ? grouped : evaluate, [
            [aggregate], [encoded, count * row], [buf], [weights, factors.byteLength]
        ], n, 0, repetitions);
        submit(cmd);
        pending += upload;
        ++queued;
    }
    async function finishTests(out) {
        check(aggregate && out.byteLength === row * testRows, "invalid aggregate");
        await read(gpu.createCommandEncoder(), aggregate, out);
        clearCache();
        release(aggregate);
        aggregate = null;
    }

    async function close() {
        if (closed) return;
        try {
            check(!deferredBytes, "opening batch was never flushed");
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
            if (queued && !["test", "push", "invert", "gather", "finishCommit", "finishTests"].includes(key)) await drain();
            await fn(...args);
            healthy();
            const elapsed = performance.now() - start;
            add(stats.calls, key, 1);
            add(stats.wallMs, key, elapsed);
            add(stats.stageWallMs[phase], key, elapsed);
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
