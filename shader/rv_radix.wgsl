// SPDX-License-Identifier: Apache-2.0
// Global fusion always uses two elements per thread, even when the local
// transform takes a larger tile. Its workgroup storage stays at 2 or 4 KiB.
const strip_size = 2u * threads;
var<workgroup> strips : array<bigint, strip_size>;

// Example for radix 4, c=128, h=cfg.h. The workgroup loads the columns
// [j,j+c) at offsets 0, h, 2h and 3h. In the tile, stride h becomes c.
// Twiddle indices still refer to the original row. The fused stages
// write back once, with no synchronization between workgroups.
fn fused_inverse(group : vec3u, i : u32, radix : u32) {
    let c = strip_size / radix;
    let h = cfg.h;
    let j = (group.x * c) & (h - 1u);
    let base = group.y * cfg.m + (group.x * c - j) * radix + j;
    let a = base + (i / c) * h + i % c;
    let b = a + (radix / 2u) * h;
    strips[i] = src_rows[a];
    strips[i + threads] = src_rows[b];
    workgroupBarrier();

    for (var d = threads; d >= c; d >>= 1u) {
        let lane = i & (d - 1u);
        let pos = 2u * i - lane;
        let index = j + (lane / c) * h + lane % c;
        let v = inverse_butterfly(strips[pos], strips[pos + d], index, (d / c) * h);
        strips[pos] = v.lo;
        strips[pos + d] = v.hi;
        workgroupBarrier();
    }
    src_rows[a] = strips[i];
    src_rows[b] = strips[i + threads];
}

fn fused_forward(group : vec3u, i : u32, radix : u32) {
    let c = strip_size / radix;
    let h = cfg.h;
    let j = (group.x * c) & (h - 1u);
    let base = group.y * cfg.n + (group.x * c - j) * radix + j;
    let a = base + (i / c) * h + i % c;
    let b = a + (radix / 2u) * h;
    // Fuse two to four rounds and send the last output straight to
    // storage. All intermediate values stay in the workgroup tile.
    strips[i] = dst_rows[a];
    strips[i + threads] = dst_rows[b];
    workgroupBarrier();

    for (var d = c; d < threads; d <<= 1u) {
        let lane = i & (d - 1u);
        let pos = 2u * i - lane;
        let index = j + (lane / c) * h + lane % c;
        let v = forward_butterfly(strips[pos], strips[pos + d], index, (d / c) * h);
        strips[pos] = v.lo;
        strips[pos + d] = v.hi;
        workgroupBarrier();
    }
    let index = j + (i / c) * h + i % c;
    let last = forward_butterfly(strips[i], strips[i + threads], index, (radix / 2u) * h);
    dst_rows[a] = last.lo;
    dst_rows[b] = last.hi;
}

@compute @workgroup_size(threads)
fn inverse_radix4(@builtin(workgroup_id) group : vec3u, @builtin(local_invocation_index) i : u32) {
    fused_inverse(group, i, 4u);
}

@compute @workgroup_size(threads)
fn inverse_radix8(@builtin(workgroup_id) group : vec3u, @builtin(local_invocation_index) i : u32) {
    fused_inverse(group, i, 8u);
}

@compute @workgroup_size(threads)
fn inverse_radix16(@builtin(workgroup_id) group : vec3u, @builtin(local_invocation_index) i : u32) {
    fused_inverse(group, i, 16u);
}

@compute @workgroup_size(threads)
fn forward_radix4(@builtin(workgroup_id) group : vec3u, @builtin(local_invocation_index) i : u32) {
    fused_forward(group, i, 4u);
}

@compute @workgroup_size(threads)
fn forward_radix8(@builtin(workgroup_id) group : vec3u, @builtin(local_invocation_index) i : u32) {
    fused_forward(group, i, 8u);
}

@compute @workgroup_size(threads)
fn forward_radix16(@builtin(workgroup_id) group : vec3u, @builtin(local_invocation_index) i : u32) {
    fused_forward(group, i, 16u);
}
