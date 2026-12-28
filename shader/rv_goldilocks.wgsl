// SPDX-License-Identifier: Apache-2.0
// Goldilocks elements are canonical little-endian pairs of 32-bit words.
// Write B = 2^32. Then p = B^2 - B + 1, B^2 = B - 1 and B^3 = -1 mod p.
alias Gold = vec2u;

// One subtraction suffices whenever the mathematical sum is below 2p.
// Subtracting p modulo B^2 is the same as adding B-1.
fn gold_add(a: Gold, b: Gold) -> Gold {
    let lo = a.x + b.x;
    let upper = a.y + b.y;
    let hi = upper + u32(lo < a.x);
    let reduce = upper < a.y || hi < upper || (hi == 0xffffffffu && lo != 0u);
    return select(Gold(lo, hi), Gold(lo - 1u, hi + u32(lo != 0u)), reduce);
}

// Also valid for a noncanonical minuend when the difference is below p.
fn gold_sub(a: Gold, b: Gold) -> Gold {
    let lo = a.x - b.x;
    let hi = a.y - b.y - u32(a.x < b.x);
    let borrow = a.y < b.y || (a.y == b.y && a.x < b.x);
    return select(Gold(lo, hi), Gold(lo + 1u, hi - u32(lo != 0xffffffffu)), borrow);
}

// Compute all four 32x32 partial products together. WGSL only guarantees
// 32-bit arithmetic. Splitting at 16 bits keeps each intermediate in range.
fn gold_mul(x: Gold, y: Gold) -> Gold {
    let a = x.xxyy;
    let b = y.xyxy;
    let al = a & vec4u(0xffffu);
    let bl = b & vec4u(0xffffu);
    let ah = a >> vec4u(16u);
    let bh = b >> vec4u(16u);
    let lo = a * b;
    let t = ah * bl + ((al * bl) >> vec4u(16u));
    let u = al * bh + (t & vec4u(0xffffu));
    let hi = ah * bh + (t >> vec4u(16u)) + (u >> vec4u(16u));

    // Join the four partial products into d0 + d1*B + d2*B^2 + d3*B^3.
    let s = hi.x + lo.y;
    let d1 = s + lo.z;
    let c1 = u32(s < hi.x) + u32(d1 < s);
    let v = hi.y + hi.z;
    let w = v + lo.w;
    let d2 = w + c1;
    let d3 = hi.w + u32(v < hi.y) + u32(w < v) + u32(d2 < w);

    // Fold the top two limbs. Even if the low half minus d3 is >= p,
    // its sum with (B-1)*d2 is <= B^2 - 1 + (B-1)^2 = 2p - 2.
    let low = gold_sub(Gold(lo.x, d1), Gold(d3, 0u));
    let correction = Gold(0u - d2, d2 - u32(d2 != 0u));
    return gold_add(low, correction);
}
