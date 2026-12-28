// Copyright (C) 2023-2026 Ligero, Inc.
// SPDX-License-Identifier: Apache-2.0
//
// SHA-256 messages from zkp/batch/protocol.hpp. Each invocation
// hashes one column (or one Merkle parent) with a private 16-word schedule.
// Both buffers carry raw bytes in little-endian host order. Bind the exact
// witness input and output ranges to determine row count and column stride.

@group(0) @binding(0) var<storage, read> input_words: array<u32>;
@group(0) @binding(1) var<storage, read_write> output_words: array<u32>;

struct State {
    abcd: vec4u,
    efgh: vec4u,
}

const IV = State(vec4u(0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a),
                 vec4u(0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19));
const K = array<vec4u, 16>(
    vec4u(0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5),
    vec4u(0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5),
    vec4u(0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3),
    vec4u(0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174),
    vec4u(0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc),
    vec4u(0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da),
    vec4u(0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7),
    vec4u(0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967),
    vec4u(0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13),
    vec4u(0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85),
    vec4u(0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3),
    vec4u(0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070),
    vec4u(0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5),
    vec4u(0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3),
    vec4u(0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208),
    vec4u(0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2)
);

fn rotr(x: u32, n: u32) -> u32 {
    return (x >> n) | (x << (32u - n));
}

fn sha_round(s: State, kw: u32) -> State {
    let a = s.abcd.x;
    let e = s.efgh.x;
    let ch = (e & s.efgh.y) ^ (~e & s.efgh.z);
    let maj = (a & s.abcd.y) ^ (a & s.abcd.z) ^ (s.abcd.y & s.abcd.z);
    let t1 = s.efgh.w + (rotr(e, 6u) ^ rotr(e, 11u) ^ rotr(e, 25u)) + ch + kw;
    let t2 = (rotr(a, 2u) ^ rotr(a, 13u) ^ rotr(a, 22u)) + maj;
    return State(vec4u(t1 + t2, s.abcd.xyz), vec4u(s.abcd.w + t1, s.efgh.xyz));
}

fn sigma0(x: vec4u) -> vec4u {
    return ((x >> vec4u(7)) | (x << vec4u(25))) ^
           ((x >> vec4u(18)) | (x << vec4u(14))) ^ (x >> vec4u(3));
}

fn sigma1(x: vec2u) -> vec2u {
    return ((x >> vec2u(17)) | (x << vec2u(15))) ^
           ((x >> vec2u(19)) | (x << vec2u(13))) ^ (x >> vec2u(10));
}

fn compress(s: State, a: vec4u, b: vec4u, c: vec4u, d: vec4u) -> State {
    var w0 = a;
    var w1 = b;
    var w2 = c;
    var w3 = d;
    var v = s;
    for (var i = 0u; i < 16u; i++) {
        if (i >= 4u) {
            // W[t] = W[t-16] + sigma0(W[t-15]) + W[t-7] + sigma1(W[t-2]).
            let base = w0 + sigma0(vec4u(w0.yzw, w1.x)) + vec4u(w2.yzw, w3.x);
            let xy = base.xy + sigma1(w3.zw);
            w0 = vec4u(xy, base.zw + sigma1(xy));
        }
        let kw = K[i] + w0;
        v = sha_round(v, kw.x);
        v = sha_round(v, kw.y);
        v = sha_round(v, kw.z);
        v = sha_round(v, kw.w);
        let first = w0;
        w0 = w1;
        w1 = w2;
        w2 = w3;
        w3 = first;
    }
    return State(s.abcd + v.abcd, s.efgh + v.efgh);
}

fn swap_bytes(x: u32) -> u32 {
    return (x << 24u) | ((x & 0xff00u) << 8u) | ((x >> 8u) & 0xff00u) | (x >> 24u);
}

fn read_four(i: u32) -> vec4u {
    return vec4u(swap_bytes(input_words[i]), swap_bytes(input_words[i + 1u]),
                 swap_bytes(input_words[i + 2u]), swap_bytes(input_words[i + 3u]));
}

// The input is indexed in 32-byte units, either field elements or digests.
fn read_item(i: u32) -> State {
    return State(read_four(8u * i), read_four(8u * i + 4u));
}

fn write_digest(i: u32, s: State) {
    for (var j = 0u; j < 4u; j++) {
        output_words[8u * i + j] = swap_bytes(s.abcd[j]);
        output_words[8u * i + 4u + j] = swap_bytes(s.efgh[j]);
    }
}

const PAD = vec4u(0x80000000, 0, 0, 0);
const ZERO = vec4u(0);

fn block(s: State, x: State, y: State) -> State {
    return compress(s, x.abcd, x.efgh, y.abcd, y.efgh);
}

@compute @workgroup_size(128)
fn hash_witness(@builtin(global_invocation_id) id: vec3u) {
    let i = id.x;
    let n = arrayLength(&output_words) / 8u;
    if (i >= n) { return; }
    let rows = arrayLength(&input_words) / (8u * n);
    // Each pair of row elements fills a complete 64-byte SHA-256 block.
    var s = IV;
    for (var r = 0u; r + 1u < rows; r += 2u) {
        s = block(s, read_item(i + r * n), read_item(i + (r + 1u) * n));
    }
    let length = vec4u(0u, 0u, 0u, rows * 256u);
    if (rows % 2u == 1u) {
        let last = read_item(i + (rows - 1u) * n);
        write_digest(i, compress(s, last.abcd, last.efgh, PAD, length));
    } else {
        write_digest(i, compress(s, PAD, ZERO, ZERO, length));
    }
}

@compute @workgroup_size(128)
fn hash_masks(@builtin(global_invocation_id) id: vec3u) {
    let i = id.x;
    let n = arrayLength(&output_words) / 8u;
    if (i >= n) { return; }
    let s = block(IV, read_item(i), read_item(i + n));
    let z = read_item(i + 2u * n);
    write_digest(i, compress(s, z.abcd, z.efgh, PAD, vec4u(0, 0, 0, 96 * 8)));
}

// The 25-byte domain tag leaves the digests one byte off word alignment.
fn shift_byte(prev: u32, x: vec4u) -> vec4u {
    return (vec4u(prev, x.xyz) << vec4u(24)) | (x >> vec4u(8));
}

@compute @workgroup_size(128)
fn hash_pair(@builtin(global_invocation_id) id: vec3u) {
    let i = id.x;
    let n = arrayLength(&output_words) / 8u;
    if (i >= n) { return; }
    let left = read_item(i);
    let right = read_item(i + n);
    // "Ligero/EditBatch/v1/pair" including the trailing NUL hashed by C++.
    let tag = vec4u(0x4c696765, 0x726f2f45, 0x64697442, 0x61746368);
    let a = shift_byte(0u, left.abcd);
    let b = shift_byte(left.abcd.w, left.efgh);
    let c = shift_byte(left.efgh.w, right.abcd);
    let d = shift_byte(right.abcd.w, right.efgh);
    let s = compress(IV, tag, vec4u(0x2f76312f, 0x70616972, a.xy),
                     vec4u(a.zw, b.xy), vec4u(b.zw, c.xy));
    let tail = (right.efgh.w << 24u) | 0x00800000u;
    write_digest(i, compress(s, vec4u(c.zw, d.xy), vec4u(d.zw, tail, 0u),
                             ZERO, vec4u(0, 0, 0, 89 * 8)));
}

@compute @workgroup_size(128)
fn hash_parent(@builtin(global_invocation_id) id: vec3u) {
    let i = id.x;
    if (i >= arrayLength(&output_words) / 8u) { return; }
    let s = block(IV, read_item(2u * i), read_item(2u * i + 1u));
    write_digest(i, compress(s, PAD, ZERO, ZERO, vec4u(0, 0, 0, 64 * 8)));
}
