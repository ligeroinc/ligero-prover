// SPDX-License-Identifier: Apache-2.0
// Use ordinary BN254 scalars and Montgomery factors.
// DIF interpolation. Inputs and outputs lie in [0,2p). Lazy reduction is
// safe since both the sum and the biased difference are less than 4p.
fn inverse_butterfly(x : bigint, y : bigint, j : u32, h : u32) -> Pair {
    let w = factors[j * (cfg.m / (2u * h))];
    let sum = bn254fr_reduce_2p(bigint_add(x, y));
    let diff = bigint_sub(bigint_add(x, BN254_2p), y);
    return Pair(sum, montgomery_mul_2p(diff, w));
}

fn inverse_last(x: bigint, y: bigint, index: u32) -> Pair {
    let exp0 = reverseBits(index) >> (32u - firstTrailingBit(cfg.m));
    let scale = (cfg.m + cfg.n) / 2u + exp0;
    let w0 = factors[scale];
    let w1 = factors[scale + cfg.m / 2u];
    let sum = bigint_add(x, y);
    let diff = bigint_sub(bigint_add(x, BN254_2p), y);
    return Pair(montgomery_mul_2p(sum, w0), montgomery_mul_2p(diff, w1));
}

// DIT evaluation. Reduce x once per butterfly to stay in [0,4p).
fn forward_butterfly(x : bigint, y : bigint, j : u32, h : u32) -> Pair {
    let w = factors[cfg.m / 2u + j * (cfg.n / (2u * h))];
    let a = bn254fr_reduce_2p(x);
    let b = montgomery_mul_2p(y, w);
    return Pair(bigint_add(a, b), bigint_sub(bigint_add(a, BN254_2p), b));
}

fn ntt_finish(x: bigint) -> bigint {
    return bn254fr_reduce(bn254fr_reduce_2p(x));
}
