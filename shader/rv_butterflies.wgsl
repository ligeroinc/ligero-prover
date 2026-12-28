// SPDX-License-Identifier: Apache-2.0
// Canonical Goldilocks inputs, factors and outputs throughout the transform.
fn inverse_butterfly(x: Gold, y: Gold, j: u32, h: u32) -> Pair {
    let w = factors[j * (cfg.m / (2u * h))];
    return Pair(gold_add(x, y), gold_mul(gold_sub(x, y), w));
}

fn inverse_last(x: Gold, y: Gold, index: u32) -> Pair {
    // Goldilocks shift factors are already in bit-reversed DIF order.
    let scale = (cfg.m + cfg.n) / 2u + index;
    let w0 = factors[scale];
    let w1 = factors[scale + 1u];
    return Pair(gold_mul(gold_add(x, y), w0), gold_mul(gold_sub(x, y), w1));
}

fn forward_butterfly(x: Gold, y: Gold, j: u32, h: u32) -> Pair {
    let w = factors[cfg.m / 2u + j * (cfg.n / (2u * h))];
    let b = gold_mul(y, w);
    return Pair(gold_add(x, b), gold_sub(x, b));
}

fn ntt_finish(x: Gold) -> Gold { return x; }
