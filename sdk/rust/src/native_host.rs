/*
 * Copyright (C) 2023-2026 Ligero, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

//! Pure-Rust native backend for running Ligetron SDK operations outside the WASM prover runtime.
//!
//! Compiled only when `target_arch != "wasm32"`. On `wasm32`, all operations continue to link
//! directly against the Ligetron prover host imports with zero overhead.

use std::collections::HashMap;
use std::ffi::CStr;
use std::sync::{Mutex, OnceLock};

use crate::bn254fr::{bn254fr_t, ORDER_LITTLE};
use crate::vbn254fr::{VBn254Fr, VBn254FrConstant};

// BN254 scalar field modulus:
// p = 21888242871839275222246405745257275088548364400416034343698204186575808495617
//   = 0x30644e72e131a029b85045b68181585d2833e84879b9709143e1f593f0000001
const MODULUS: [u64; 4] = [
    0x43e1f593f0000001,
    0x2833e84879b97091,
    0xb85045b68181585d,
    0x30644e72e131a029,
];

// p - 2, used for Fermat inversion a^(p-2) mod p
const MODULUS_MINUS_2: [u64; 4] = [
    0x43e1f593efffffff,
    0x2833e84879b97091,
    0xb85045b68181585d,
    0x30644e72e131a029,
];

// (p + 1) / 2, matching bn254_gmp::modulus_middle for signed shift wrapping
const MODULUS_MIDDLE: [u64; 4] = [
    0xa1f0fac9f8000001,
    0x9419f4243cdcb848,
    0xdc2822db40c0ac2e,
    0x183227397098d014,
];

// R^{-1} = (2^256)^{-1} mod p, used by vbn254fr_mont_mul_constant
// Verified: 2^256 * R_INV ≡ 1 (mod p)
const R_INV: [u64; 4] = [
    0xdc5ba0056db1194e,
    0x090ef5a9e111ec87,
    0xc8260de4aeb85d5d,
    0x15ebf95182c5551c,
];

/// Exact 254-bit BN254 scalar field element in canonical form `[0, p)`.
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub(crate) struct Fr([u64; 4]);

impl Fr {
    const ZERO: Self = Fr([0, 0, 0, 0]);
    const ONE: Self = Fr([1, 0, 0, 0]);

    #[inline]
    fn from_u64(v: u64) -> Self {
        Fr([v, 0, 0, 0])
    }

    #[inline]
    fn cmp_raw(a: &[u64; 4], b: &[u64; 4]) -> std::cmp::Ordering {
        for i in (0..4).rev() {
            match a[i].cmp(&b[i]) {
                std::cmp::Ordering::Equal => continue,
                ord => return ord,
            }
        }
        std::cmp::Ordering::Equal
    }

    #[inline]
    fn is_zero(&self) -> bool {
        (self.0[0] | self.0[1] | self.0[2] | self.0[3]) == 0
    }

    #[inline]
    fn add_raw(a: &[u64; 4], b: &[u64; 4]) -> ([u64; 4], bool) {
        let mut out = [0u64; 4];
        let mut carry = 0u128;
        for i in 0..4 {
            let sum = (a[i] as u128) + (b[i] as u128) + carry;
            out[i] = sum as u64;
            carry = sum >> 64;
        }
        (out, carry != 0)
    }

    #[inline]
    fn sub_raw(a: &[u64; 4], b: &[u64; 4]) -> ([u64; 4], bool) {
        let mut out = [0u64; 4];
        let mut borrow = 0u128;
        for i in 0..4 {
            let ai = a[i] as u128;
            let bi = (b[i] as u128) + borrow;
            if ai >= bi {
                out[i] = (ai - bi) as u64;
                borrow = 0;
            } else {
                out[i] = ((1u128 << 64) + ai - bi) as u64;
                borrow = 1;
            }
        }
        (out, borrow != 0)
    }

    fn from_u256_mod(mut v: [u64; 4]) -> Self {
        while Self::cmp_raw(&v, &MODULUS) != std::cmp::Ordering::Less {
            let (s, _) = Self::sub_raw(&v, &MODULUS);
            v = s;
        }
        Fr(v)
    }

    fn add(self, rhs: Self) -> Self {
        let (sum, carry) = Self::add_raw(&self.0, &rhs.0);
        if carry || Self::cmp_raw(&sum, &MODULUS) != std::cmp::Ordering::Less {
            let (s, _) = Self::sub_raw(&sum, &MODULUS);
            Fr(s)
        } else {
            Fr(sum)
        }
    }

    fn sub(self, rhs: Self) -> Self {
        let (diff, borrow) = Self::sub_raw(&self.0, &rhs.0);
        if borrow {
            let (s, _) = Self::add_raw(&diff, &MODULUS);
            Fr(s)
        } else {
            Fr(diff)
        }
    }

    fn neg(self) -> Self {
        if self.is_zero() {
            Self::ZERO
        } else {
            let (diff, _) = Self::sub_raw(&MODULUS, &self.0);
            Fr(diff)
        }
    }

    /// Multiply two 254-bit numbers and reduce modulo `MODULUS` via 512-bit schoolbook + bitwise reduction.
    fn mul(self, rhs: Self) -> Self {
        let mut prod = [0u64; 8];
        for i in 0..4 {
            let mut carry = 0u128;
            for j in 0..4 {
                let acc = (prod[i + j] as u128) + (self.0[i] as u128) * (rhs.0[j] as u128) + carry;
                prod[i + j] = acc as u64;
                carry = acc >> 64;
            }
            prod[i + 4] = carry as u64;
        }
        Self::reduce_512(&prod)
    }

    fn reduce_512(prod: &[u64; 8]) -> Self {
        // Long division remainder: shift-and-subtract over 512 bits (exact, simple, zero dependencies).
        let mut rem = [0u64; 4];
        for limb_idx in (0..8).rev() {
            let word = prod[limb_idx];
            for bit in (0..64).rev() {
                let b = (word >> bit) & 1;
                // rem = (rem << 1) | b
                let top = (rem[3] >> 63) != 0;
                rem[3] = (rem[3] << 1) | (rem[2] >> 63);
                rem[2] = (rem[2] << 1) | (rem[1] >> 63);
                rem[1] = (rem[1] << 1) | (rem[0] >> 63);
                rem[0] = (rem[0] << 1) | b;
                if top || Self::cmp_raw(&rem, &MODULUS) != std::cmp::Ordering::Less {
                    let (s, _) = Self::sub_raw(&rem, &MODULUS);
                    rem = s;
                }
            }
        }
        Fr(rem)
    }

    fn pow(self, exp: &[u64; 4]) -> Self {
        let mut result = Self::ONE;
        let mut base = self;
        for limb in exp.iter() {
            let mut e = *limb;
            for _ in 0..64 {
                if (e & 1) != 0 {
                    result = result.mul(base);
                }
                base = base.mul(base);
                e >>= 1;
            }
        }
        result
    }

    fn inv(self) -> Self {
        if self.is_zero() {
            return Self::ZERO;
        }
        self.pow(&MODULUS_MINUS_2)
    }

    fn div(self, rhs: Self) -> Self {
        self.mul(rhs.inv())
    }

    fn bit(&self, idx: usize) -> u64 {
        if idx >= 256 {
            return 0;
        }
        (self.0[idx / 64] >> (idx % 64)) & 1
    }

    fn bit_len(&self) -> usize {
        for i in (0..4).rev() {
            if self.0[i] != 0 {
                return i * 64 + (64 - self.0[i].leading_zeros() as usize);
            }
        }
        0
    }

    fn idiv_rem(self, rhs: Self) -> (Self, Self) {
        assert!(!rhs.is_zero(), "division by zero in bn254fr idiv/irem");
        let mut q = [0u64; 4];
        let mut r = [0u64; 4];
        for idx in (0..256).rev() {
            // r = (r << 1) | self.bit(idx)
            r[3] = (r[3] << 1) | (r[2] >> 63);
            r[2] = (r[2] << 1) | (r[1] >> 63);
            r[1] = (r[1] << 1) | (r[0] >> 63);
            r[0] = (r[0] << 1) | self.bit(idx);
            if Self::cmp_raw(&r, &rhs.0) != std::cmp::Ordering::Less {
                let (s, _) = Self::sub_raw(&r, &rhs.0);
                r = s;
                q[idx / 64] |= 1u64 << (idx % 64);
            }
        }
        (Fr(q), Fr(r))
    }

    fn shl_u32(self, shift: u32) -> Self {
        let mut base = Fr::from_u64(2);
        let mut exp = shift;
        let mut pow2 = Fr::ONE;
        while exp > 0 {
            if (exp & 1) != 0 {
                pow2 = pow2.mul(base);
            }
            base = base.mul(base);
            exp >>= 1;
        }
        self.mul(pow2)
    }

    fn shr_u32(self, shift: u32) -> Self {
        if shift >= 256 {
            return Self::ZERO;
        }
        let word_shift = (shift / 64) as usize;
        let bit_shift = shift % 64;
        let mut out = [0u64; 4];
        for i in 0..(4 - word_shift) {
            out[i] = self.0[i + word_shift] >> bit_shift;
            if bit_shift > 0 && i + word_shift + 1 < 4 {
                out[i] |= self.0[i + word_shift + 1] << (64 - bit_shift);
            }
        }
        Fr(out)
    }

    fn shlmod(self, k: Self) -> Self {
        if Self::cmp_raw(&k.0, &MODULUS_MIDDLE) == std::cmp::Ordering::Less {
            assert!(k.0[1] == 0 && k.0[2] == 0 && k.0[3] == 0 && k.0[0] <= u32::MAX as u64, "shift value too large");
            self.shl_u32(k.0[0] as u32)
        } else {
            let wrap = k.neg();
            self.shrmod(wrap)
        }
    }

    fn shrmod(self, k: Self) -> Self {
        if Self::cmp_raw(&k.0, &MODULUS_MIDDLE) == std::cmp::Ordering::Less {
            if k.0[1] != 0 || k.0[2] != 0 || k.0[3] != 0 || k.0[0] >= 256 {
                return Self::ZERO;
            }
            self.shr_u32(k.0[0] as u32)
        } else {
            let wrap = k.neg();
            self.shlmod(wrap)
        }
    }

    fn from_bytes(bytes: &[u8], order: i32) -> Self {
        // Reduce arbitrary-length byte slice modulo p
        let mut acc = Fr::ZERO;
        let radix = Fr::from_u64(256);
        if order == ORDER_LITTLE {
            for &b in bytes.iter().rev() {
                acc = acc.mul(radix).add(Fr::from_u64(b as u64));
            }
        } else {
            for &b in bytes.iter() {
                acc = acc.mul(radix).add(Fr::from_u64(b as u64));
            }
        }
        acc
    }

    fn to_bytes(&self, out: &mut [u8], order: i32) {
        let req = (self.bit_len() + 7) / 8;
        assert!(
            out.len() <= 32 && out.len() >= req,
            "invalid size {} for bn254fr_to_bytes (required {})",
            out.len(),
            req
        );
        out.fill(0);
        let mut le = [0u8; 32];
        for i in 0..4 {
            le[i * 8..(i + 1) * 8].copy_from_slice(&self.0[i].to_le_bytes());
        }
        if order == ORDER_LITTLE {
            out.copy_from_slice(&le[..out.len()]);
        } else {
            let n = out.len();
            for i in 0..n {
                out[n - 1 - i] = le[i];
            }
        }
    }

    fn parse_str(s: &str, base: u32) -> Result<Self, ()> {
        let s = s.trim();
        let (neg, s) = if let Some(rest) = s.strip_prefix('-') {
            (true, rest.trim())
        } else {
            (false, s)
        };
        let (radix, digits) = if base == 0 {
            if let Some(hex) = s.strip_prefix("0x").or_else(|| s.strip_prefix("0X")) {
                (16u32, hex)
            } else if let Some(bin) = s.strip_prefix("0b").or_else(|| s.strip_prefix("0B")) {
                (2u32, bin)
            } else {
                (10u32, s)
            }
        } else if base == 16 {
            let hex = s.strip_prefix("0x").or_else(|| s.strip_prefix("0X")).unwrap_or(s);
            (16u32, hex)
        } else {
            (base, s)
        };
        if digits.is_empty() {
            return Err(());
        }
        let mut acc = Fr::ZERO;
        let base_fr = Fr::from_u64(radix as u64);
        for ch in digits.chars() {
            if ch == '_' || ch.is_ascii_whitespace() {
                continue;
            }
            let d = ch.to_digit(radix).ok_or(())?;
            acc = acc.mul(base_fr).add(Fr::from_u64(d as u64));
        }
        Ok(if neg { acc.neg() } else { acc })
    }

    fn to_hex_string(&self) -> String {
        format!(
            "0x{:016x}{:016x}{:016x}{:016x}",
            self.0[3], self.0[2], self.0[1], self.0[0]
        )
    }

    fn from_u32_limbs(limbs: &[u32; 8]) -> Self {
        let mut v = [0u64; 4];
        for i in 0..4 {
            v[i] = (limbs[2 * i] as u64) | ((limbs[2 * i + 1] as u64) << 32);
        }
        Self::from_u256_mod(v)
    }

    fn to_u32_limbs(&self) -> [u32; 8] {
        let mut out = [0u32; 8];
        for i in 0..4 {
            out[2 * i] = self.0[i] as u32;
            out[2 * i + 1] = (self.0[i] >> 32) as u32;
        }
        out
    }
}

struct HandleStore {
    next_id: u64,
    values: HashMap<u64, Fr>,
}

impl HandleStore {
    fn new() -> Self {
        Self {
            next_id: 1,
            values: HashMap::new(),
        }
    }

    fn alloc(&mut self) -> u64 {
        let id = self.next_id;
        self.next_id += 1;
        self.values.insert(id, Fr::ZERO);
        id
    }

    fn free(&mut self, id: u64) {
        self.values.remove(&id);
    }

    fn get(&self, id: u64) -> Fr {
        *self
            .values
            .get(&id)
            .expect("invalid or freed bn254fr_t handle")
    }

    fn set(&mut self, id: u64, val: Fr) {
        *self
            .values
            .get_mut(&id)
            .expect("invalid or freed bn254fr_t handle") = val;
    }
}

fn fr_store() -> &'static Mutex<HandleStore> {
    static STORE: OnceLock<Mutex<HandleStore>> = OnceLock::new();
    STORE.get_or_init(|| Mutex::new(HandleStore::new()))
}

const NATIVE_VEC_SIZE: usize = 16;

struct VecHandleStore {
    next_id: u32,
    values: HashMap<u32, Vec<Fr>>,
}

impl VecHandleStore {
    fn new() -> Self {
        Self {
            next_id: 1,
            values: HashMap::new(),
        }
    }

    fn alloc(&mut self) -> u32 {
        let id = self.next_id;
        self.next_id += 1;
        self.values.insert(id, vec![Fr::ZERO; NATIVE_VEC_SIZE]);
        id
    }

    fn free(&mut self, id: u32) {
        self.values.remove(&id);
    }

    fn get(&self, id: u32) -> Vec<Fr> {
        self.values
            .get(&id)
            .expect("invalid or freed VBn254Fr handle")
            .clone()
    }

    fn set(&mut self, id: u32, val: Vec<Fr>) {
        *self
            .values
            .get_mut(&id)
            .expect("invalid or freed VBn254Fr handle") = val;
    }
}

fn vfr_store() -> &'static Mutex<VecHandleStore> {
    static STORE: OnceLock<Mutex<VecHandleStore>> = OnceLock::new();
    STORE.get_or_init(|| Mutex::new(VecHandleStore::new()))
}

pub(crate) mod env {
    use super::*;

    pub unsafe fn _assert_zero(value: i32) {
        assert_eq!(value, 0, "ligetron::assert_zero failed: got {}", value);
    }

    pub unsafe fn _assert_one(value: i32) {
        assert_eq!(value, 1, "ligetron::assert_one failed: got {}", value);
    }

    pub unsafe fn _assert_constant(_value: i32) {}

    pub unsafe fn _assert_is_concrete(_value: i32) {}

    pub unsafe fn _witness_cast_u32(value: u32) -> u32 {
        value
    }

    pub unsafe fn _witness_cast_u64(value: u64) -> u64 {
        value
    }

    pub unsafe fn _print_str(ptr: *const u8, len: i32) {
        if ptr.is_null() || len <= 0 {
            return;
        }
        let slice = std::slice::from_raw_parts(ptr, len as usize);
        print!("{}", String::from_utf8_lossy(slice));
    }

    pub unsafe fn _dump_memory(ptr: *const u8, len: i32) {
        if ptr.is_null() || len <= 0 {
            return;
        }
        let slice = std::slice::from_raw_parts(ptr, len as usize);
        for b in slice {
            print!("{:02x}", b);
        }
        println!();
    }

    pub unsafe fn _file_size_get(name_ptr: *const u8) -> i32 {
        let path = CStr::from_ptr(name_ptr as *const std::ffi::c_char)
            .to_str()
            .unwrap_or("");
        std::fs::metadata(path).map(|m| m.len() as i32).unwrap_or(-1)
    }

    pub unsafe fn _file_get(buf_ptr: *mut u8, name_ptr: *const u8) -> i32 {
        let path = CStr::from_ptr(name_ptr as *const std::ffi::c_char)
            .to_str()
            .unwrap_or("");
        match std::fs::read(path) {
            Ok(data) => {
                std::ptr::copy_nonoverlapping(data.as_ptr(), buf_ptr, data.len());
                data.len() as i32
            }
            Err(_) => -1,
        }
    }
}

pub(crate) mod wasi {
    pub unsafe fn _args_sizes_get(argc: *mut i32, buf_size: *mut i32) -> i32 {
        let args: Vec<String> = std::env::args().collect();
        *argc = args.len() as i32;
        *buf_size = args.iter().map(|a| a.len() + 1).sum::<usize>() as i32;
        0
    }

    pub unsafe fn _args_get(argv: *mut *mut u8, mut buf: *mut u8) -> i32 {
        for (i, arg) in std::env::args().enumerate() {
            *argv.add(i) = buf;
            let bytes = arg.as_bytes();
            std::ptr::copy_nonoverlapping(bytes.as_ptr(), buf, bytes.len());
            *buf.add(bytes.len()) = 0;
            buf = buf.add(bytes.len() + 1);
        }
        0
    }
}

pub(crate) mod bn254fr {
    use super::*;

    pub unsafe fn _bn254fr_alloc(fr: *mut bn254fr_t) {
        let id = fr_store().lock().unwrap_or_else(|e| e.into_inner()).alloc();
        (*fr).handle = id;
    }

    pub unsafe fn _bn254fr_free(fr: *mut bn254fr_t) {
        let id = (*fr).handle;
        if id != 0 {
            fr_store().lock().unwrap_or_else(|e| e.into_inner()).free(id);
            (*fr).handle = 0;
        }
    }

    pub unsafe fn _bn254fr_set_u32(out: *mut bn254fr_t, x: u32) {
        fr_store().lock().unwrap_or_else(|e| e.into_inner()).set((*out).handle, Fr::from_u64(x as u64));
    }

    pub unsafe fn _bn254fr_set_u64(out: *mut bn254fr_t, x: u64) {
        fr_store().lock().unwrap_or_else(|e| e.into_inner()).set((*out).handle, Fr::from_u64(x));
    }

    pub unsafe fn _bn254fr_set_bytes(out: *mut bn254fr_t, bytes: *const u8, len: u32, order: i32) {
        let slice = std::slice::from_raw_parts(bytes, len as usize);
        let val = Fr::from_bytes(slice, order);
        fr_store().lock().unwrap_or_else(|e| e.into_inner()).set((*out).handle, val);
    }

    pub unsafe fn _bn254fr_set_str(out: *mut bn254fr_t, s: *const i8, base: u32) {
        let cs = CStr::from_ptr(s as *const std::ffi::c_char)
            .to_str()
            .expect("non-UTF8 string in bn254fr_set_str");
        let val = Fr::parse_str(cs, base)
            .unwrap_or_else(|_| panic!("invalid bn254fr string {:?} for base {}", cs, base));
        fr_store().lock().unwrap_or_else(|e| e.into_inner()).set((*out).handle, val);
    }

    pub unsafe fn _bn254fr_get_u64(x: *const bn254fr_t) -> u64 {
        fr_store().lock().unwrap_or_else(|e| e.into_inner()).get((*x).handle).0[0]
    }

    pub unsafe fn _bn254fr_copy(dest: *mut bn254fr_t, src: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let v = s.get((*src).handle);
        s.set((*dest).handle, v);
    }

    pub unsafe fn _bn254fr_print(a: *const bn254fr_t, _base: u32) {
        let v = fr_store().lock().unwrap_or_else(|e| e.into_inner()).get((*a).handle);
        println!("{}", v.to_hex_string());
    }

    pub unsafe fn _bn254fr_assert_equal(a: *const bn254fr_t, b: *const bn254fr_t) {
        let s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let va = s.get((*a).handle);
        let vb = s.get((*b).handle);
        assert_eq!(
            va, vb,
            "bn254fr_assert_equal failed: {} != {}",
            va.to_hex_string(),
            vb.to_hex_string()
        );
    }

    pub unsafe fn _bn254fr_assert_add(out: *const bn254fr_t, a: *const bn254fr_t, b: *const bn254fr_t) {
        let s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let vo = s.get((*out).handle);
        let va = s.get((*a).handle);
        let vb = s.get((*b).handle);
        assert_eq!(vo, va.add(vb), "bn254fr_assert_add failed");
    }

    pub unsafe fn _bn254fr_assert_mul(out: *const bn254fr_t, a: *const bn254fr_t, b: *const bn254fr_t) {
        let s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let vo = s.get((*out).handle);
        let va = s.get((*a).handle);
        let vb = s.get((*b).handle);
        assert_eq!(vo, va.mul(vb), "bn254fr_assert_mul failed");
    }

    pub unsafe fn _bn254fr_assert_mulc(out: *const bn254fr_t, a: *const bn254fr_t, k: *const bn254fr_t) {
        _bn254fr_assert_mul(out, a, k);
    }

    pub unsafe fn _bn254fr_to_bits(outs: *mut bn254fr_t, a: *const bn254fr_t, count: u32) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let va = s.get((*a).handle);
        for i in 0..count as usize {
            let h = (*outs.add(i)).handle;
            s.set(h, Fr::from_u64(va.bit(i)));
        }
    }

    pub unsafe fn _bn254fr_to_bits_checked(outs: *mut bn254fr_t, a: *const bn254fr_t, count: u32) {
        let s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let va = s.get((*a).handle);
        assert!(
            va.bit_len() <= count as usize,
            "bn254fr_to_bits_checked: value has {} bits > {}",
            va.bit_len(),
            count
        );
        drop(s);
        _bn254fr_to_bits(outs, a, count);
    }

    pub unsafe fn _bn254fr_from_bits(outs: *mut bn254fr_t, bits: *const bn254fr_t, count: u32) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let mut acc = Fr::ZERO;
        let mut pow2 = Fr::ONE;
        let two = Fr::from_u64(2);
        for i in 0..count as usize {
            let bi = s.get((*bits.add(i)).handle);
            acc = acc.add(bi.mul(pow2));
            pow2 = pow2.mul(two);
        }
        s.set((*outs).handle, acc);
    }

    pub unsafe fn _bn254fr_from_bits_checked(outs: *mut bn254fr_t, bits: *const bn254fr_t, count: u32) {
        let s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        for i in 0..count as usize {
            let bi = s.get((*bits.add(i)).handle);
            assert!(bi == Fr::ZERO || bi == Fr::ONE, "non-boolean bit in from_bits_checked");
        }
        drop(s);
        _bn254fr_from_bits(outs, bits, count);
    }

    pub unsafe fn _bn254fr_addmod(out: *mut bn254fr_t, a: *const bn254fr_t, b: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let res = s.get((*a).handle).add(s.get((*b).handle));
        s.set((*out).handle, res);
    }

    pub unsafe fn _bn254fr_submod(out: *mut bn254fr_t, a: *const bn254fr_t, b: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let res = s.get((*a).handle).sub(s.get((*b).handle));
        s.set((*out).handle, res);
    }

    pub unsafe fn _bn254fr_mulmod(out: *mut bn254fr_t, a: *const bn254fr_t, b: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let res = s.get((*a).handle).mul(s.get((*b).handle));
        s.set((*out).handle, res);
    }

    pub unsafe fn _bn254fr_divmod(out: *mut bn254fr_t, a: *const bn254fr_t, b: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let res = s.get((*a).handle).div(s.get((*b).handle));
        s.set((*out).handle, res);
    }

    pub unsafe fn _bn254fr_invmod(out: *mut bn254fr_t, a: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let res = s.get((*a).handle).inv();
        s.set((*out).handle, res);
    }

    pub unsafe fn _bn254fr_negmod(out: *mut bn254fr_t, a: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let res = s.get((*a).handle).neg();
        s.set((*out).handle, res);
    }

    pub unsafe fn _bn254fr_powmod(out: *mut bn254fr_t, a: *const bn254fr_t, b: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let va = s.get((*a).handle);
        let vb = s.get((*b).handle);
        s.set((*out).handle, va.pow(&vb.0));
    }

    pub unsafe fn _bn254fr_idiv(out: *mut bn254fr_t, a: *const bn254fr_t, b: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let (q, _) = s.get((*a).handle).idiv_rem(s.get((*b).handle));
        s.set((*out).handle, q);
    }

    pub unsafe fn _bn254fr_irem(out: *mut bn254fr_t, a: *const bn254fr_t, b: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let (_, r) = s.get((*a).handle).idiv_rem(s.get((*b).handle));
        s.set((*out).handle, r);
    }

    pub unsafe fn _bn254fr_eq(a: *const bn254fr_t, b: *const bn254fr_t) -> bool {
        let s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        s.get((*a).handle) == s.get((*b).handle)
    }

    pub unsafe fn _bn254fr_lt(a: *const bn254fr_t, b: *const bn254fr_t) -> bool {
        let s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        Fr::cmp_raw(&s.get((*a).handle).0, &s.get((*b).handle).0) == std::cmp::Ordering::Less
    }

    pub unsafe fn _bn254fr_lte(a: *const bn254fr_t, b: *const bn254fr_t) -> bool {
        let s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        Fr::cmp_raw(&s.get((*a).handle).0, &s.get((*b).handle).0) != std::cmp::Ordering::Greater
    }

    pub unsafe fn _bn254fr_gt(a: *const bn254fr_t, b: *const bn254fr_t) -> bool {
        let s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        Fr::cmp_raw(&s.get((*a).handle).0, &s.get((*b).handle).0) == std::cmp::Ordering::Greater
    }

    pub unsafe fn _bn254fr_gte(a: *const bn254fr_t, b: *const bn254fr_t) -> bool {
        let s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        Fr::cmp_raw(&s.get((*a).handle).0, &s.get((*b).handle).0) != std::cmp::Ordering::Less
    }

    pub unsafe fn _bn254fr_eqz(a: *const bn254fr_t) -> bool {
        fr_store().lock().unwrap_or_else(|e| e.into_inner()).get((*a).handle).is_zero()
    }

    pub unsafe fn _bn254fr_land(a: *const bn254fr_t, b: *const bn254fr_t) -> bool {
        let s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        !s.get((*a).handle).is_zero() && !s.get((*b).handle).is_zero()
    }

    pub unsafe fn _bn254fr_lor(a: *const bn254fr_t, b: *const bn254fr_t) -> bool {
        let s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        !s.get((*a).handle).is_zero() || !s.get((*b).handle).is_zero()
    }

    pub unsafe fn _bn254fr_band(out: *mut bn254fr_t, a: *const bn254fr_t, b: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let va = s.get((*a).handle).0;
        let vb = s.get((*b).handle).0;
        s.set((*out).handle, Fr::from_u256_mod([va[0] & vb[0], va[1] & vb[1], va[2] & vb[2], va[3] & vb[3]]));
    }

    pub unsafe fn _bn254fr_bor(out: *mut bn254fr_t, a: *const bn254fr_t, b: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let va = s.get((*a).handle).0;
        let vb = s.get((*b).handle).0;
        s.set((*out).handle, Fr::from_u256_mod([va[0] | vb[0], va[1] | vb[1], va[2] | vb[2], va[3] | vb[3]]));
    }

    pub unsafe fn _bn254fr_bxor(out: *mut bn254fr_t, a: *const bn254fr_t, b: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let va = s.get((*a).handle).0;
        let vb = s.get((*b).handle).0;
        s.set((*out).handle, Fr::from_u256_mod([va[0] ^ vb[0], va[1] ^ vb[1], va[2] ^ vb[2], va[3] ^ vb[3]]));
    }

    pub unsafe fn _bn254fr_bnot(out: *mut bn254fr_t, a: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let va = s.get((*a).handle).0;
        s.set((*out).handle, Fr::from_u256_mod([!va[0], !va[1], !va[2], !va[3]]));
    }

    pub unsafe fn _bn254fr_shrmod(out: *mut bn254fr_t, a: *const bn254fr_t, b: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let res = s.get((*a).handle).shrmod(s.get((*b).handle));
        s.set((*out).handle, res);
    }

    pub unsafe fn _bn254fr_shlmod(out: *mut bn254fr_t, a: *const bn254fr_t, b: *const bn254fr_t) {
        let mut s = fr_store().lock().unwrap_or_else(|e| e.into_inner());
        let res = s.get((*a).handle).shlmod(s.get((*b).handle));
        s.set((*out).handle, res);
    }

    pub unsafe fn _bn254fr_to_bytes(out: *mut u8, x: *const bn254fr_t, size: u32, order: i32) {
        let val = fr_store().lock().unwrap_or_else(|e| e.into_inner()).get((*x).handle);
        let slice = std::slice::from_raw_parts_mut(out, size as usize);
        val.to_bytes(slice, order);
    }

    pub unsafe fn _bn254fr_assert_equal_u32(x: *const bn254fr_t, y: u32) {
        let vx = fr_store().lock().unwrap_or_else(|e| e.into_inner()).get((*x).handle);
        let vy = Fr::from_u64(y as u64);
        assert_eq!(vx, vy, "bn254fr_assert_equal_u32 failed: {} != {}", vx.to_hex_string(), y);
    }

    pub unsafe fn _bn254fr_assert_equal_u64(x: *const bn254fr_t, y: u64) {
        let vx = fr_store().lock().unwrap_or_else(|e| e.into_inner()).get((*x).handle);
        let vy = Fr::from_u64(y);
        assert_eq!(vx, vy, "bn254fr_assert_equal_u64 failed: {} != {}", vx.to_hex_string(), y);
    }

    pub unsafe fn _bn254fr_assert_equal_bytes(x: *const bn254fr_t, bytes: *const u8, size: u32, order: i32) {
        let vx = fr_store().lock().unwrap_or_else(|e| e.into_inner()).get((*x).handle);
        let slice = std::slice::from_raw_parts(bytes, size as usize);
        let vy = Fr::from_bytes(slice, order);
        assert_eq!(
            vx, vy,
            "bn254fr_assert_equal_bytes failed: {} != {}",
            vx.to_hex_string(),
            vy.to_hex_string()
        );
    }
}

pub(crate) mod vbn254fr {
    use super::*;

    pub unsafe fn _vbn254fr_get_size() -> u64 {
        NATIVE_VEC_SIZE as u64
    }

    pub unsafe fn _vbn254fr_alloc(v: *mut VBn254Fr) {
        (*v).vhandle = vfr_store().lock().unwrap_or_else(|e| e.into_inner()).alloc();
    }

    pub unsafe fn _vbn254fr_free(v: *mut VBn254Fr) {
        let id = (*v).vhandle;
        if id != 0 {
            vfr_store().lock().unwrap_or_else(|e| e.into_inner()).free(id);
            (*v).vhandle = 0;
        }
    }

    pub unsafe fn _vbn254fr_constant_set_str(k: *const VBn254FrConstant, s: *const i8, base: i32) -> i32 {
        let cs = match CStr::from_ptr(s as *const std::ffi::c_char).to_str() {
            Ok(v) => v,
            Err(_) => return -1,
        };
        match Fr::parse_str(cs, base as u32) {
            Ok(val) => {
                (*(k as *mut VBn254FrConstant)).data = val.to_u32_limbs();
                0
            }
            Err(_) => -1,
        }
    }

    pub unsafe fn _vbn254fr_set_ui(v: *mut VBn254Fr, nums: *mut u32, len: u64) {
        let slice = std::slice::from_raw_parts(nums, len as usize);
        let mut vec = vec![Fr::ZERO; NATIVE_VEC_SIZE];
        for (i, &n) in slice.iter().take(NATIVE_VEC_SIZE).enumerate() {
            vec[i] = Fr::from_u64(n as u64);
        }
        vfr_store().lock().unwrap_or_else(|e| e.into_inner()).set((*v).vhandle, vec);
    }

    pub unsafe fn _vbn254fr_set_ui_scalar(v: *mut VBn254Fr, num: u32) {
        vfr_store()
            .lock()
            .unwrap()
            .set((*v).vhandle, vec![Fr::from_u64(num as u64); NATIVE_VEC_SIZE]);
    }

    pub unsafe fn _vbn254fr_set_str(v: *mut VBn254Fr, strings: *const *const i8, len: u64, base: i32) -> i32 {
        let mut vec = vec![Fr::ZERO; NATIVE_VEC_SIZE];
        for i in 0..(len as usize).min(NATIVE_VEC_SIZE) {
            let cs = match CStr::from_ptr(*strings.add(i) as *const std::ffi::c_char).to_str() {
                Ok(s) => s,
                Err(_) => return -1,
            };
            match Fr::parse_str(cs, base as u32) {
                Ok(val) => vec[i] = val,
                Err(_) => return -1,
            }
        }
        vfr_store().lock().unwrap_or_else(|e| e.into_inner()).set((*v).vhandle, vec);
        0
    }

    pub unsafe fn _vbn254fr_set_str_scalar(v: *mut VBn254Fr, s: *const i8, base: i32) -> i32 {
        let cs = match CStr::from_ptr(s as *const std::ffi::c_char).to_str() {
            Ok(val) => val,
            Err(_) => return -1,
        };
        match Fr::parse_str(cs, base as u32) {
            Ok(val) => {
                vfr_store().lock().unwrap_or_else(|e| e.into_inner()).set((*v).vhandle, vec![val; NATIVE_VEC_SIZE]);
                0
            }
            Err(_) => -1,
        }
    }

    pub unsafe fn _vbn254fr_set_bytes(v: *mut VBn254Fr, bytes: *const u8, num_bytes: u64, count: u64) {
        let nb = num_bytes as usize;
        let mut vec = vec![Fr::ZERO; NATIVE_VEC_SIZE];
        for i in 0..(count as usize).min(NATIVE_VEC_SIZE) {
            let slice = std::slice::from_raw_parts(bytes.add(i * nb), nb);
            vec[i] = Fr::from_bytes(slice, ORDER_LITTLE);
        }
        vfr_store().lock().unwrap_or_else(|e| e.into_inner()).set((*v).vhandle, vec);
    }

    pub unsafe fn _vbn254fr_set_bytes_scalar(v: *mut VBn254Fr, bytes: *const u8, num_bytes: u64) {
        let slice = std::slice::from_raw_parts(bytes, num_bytes as usize);
        let val = Fr::from_bytes(slice, ORDER_LITTLE);
        vfr_store().lock().unwrap_or_else(|e| e.into_inner()).set((*v).vhandle, vec![val; NATIVE_VEC_SIZE]);
    }

    pub unsafe fn _vbn254fr_addmod(out: *mut VBn254Fr, x: *const VBn254Fr, y: *const VBn254Fr) {
        let mut s = vfr_store().lock().unwrap_or_else(|e| e.into_inner());
        let vx = s.get((*x).vhandle);
        let vy = s.get((*y).vhandle);
        let res = vx.iter().zip(vy.iter()).map(|(&a, &b)| a.add(b)).collect();
        s.set((*out).vhandle, res);
    }

    pub unsafe fn _vbn254fr_addmod_constant(out: *mut VBn254Fr, x: *const VBn254Fr, k: *const VBn254FrConstant) {
        let mut s = vfr_store().lock().unwrap_or_else(|e| e.into_inner());
        let vx = s.get((*x).vhandle);
        let kv = Fr::from_u32_limbs(&(*k).data);
        let res = vx.iter().map(|&a| a.add(kv)).collect();
        s.set((*out).vhandle, res);
    }

    pub unsafe fn _vbn254fr_submod(out: *mut VBn254Fr, x: *const VBn254Fr, y: *const VBn254Fr) {
        let mut s = vfr_store().lock().unwrap_or_else(|e| e.into_inner());
        let vx = s.get((*x).vhandle);
        let vy = s.get((*y).vhandle);
        let res = vx.iter().zip(vy.iter()).map(|(&a, &b)| a.sub(b)).collect();
        s.set((*out).vhandle, res);
    }

    pub unsafe fn _vbn254fr_submod_constant(out: *mut VBn254Fr, x: *const VBn254Fr, k: *const VBn254FrConstant) {
        let mut s = vfr_store().lock().unwrap_or_else(|e| e.into_inner());
        let vx = s.get((*x).vhandle);
        let kv = Fr::from_u32_limbs(&(*k).data);
        let res = vx.iter().map(|&a| a.sub(kv)).collect();
        s.set((*out).vhandle, res);
    }

    pub unsafe fn _vbn254fr_constant_submod(out: *mut VBn254Fr, k: *const VBn254FrConstant, x: *const VBn254Fr) {
        let mut s = vfr_store().lock().unwrap_or_else(|e| e.into_inner());
        let vx = s.get((*x).vhandle);
        let kv = Fr::from_u32_limbs(&(*k).data);
        let res = vx.iter().map(|&a| kv.sub(a)).collect();
        s.set((*out).vhandle, res);
    }

    pub unsafe fn _vbn254fr_mulmod(out: *mut VBn254Fr, x: *const VBn254Fr, y: *const VBn254Fr) {
        let mut s = vfr_store().lock().unwrap_or_else(|e| e.into_inner());
        let vx = s.get((*x).vhandle);
        let vy = s.get((*y).vhandle);
        let res = vx.iter().zip(vy.iter()).map(|(&a, &b)| a.mul(b)).collect();
        s.set((*out).vhandle, res);
    }

    pub unsafe fn _vbn254fr_mulmod_constant(out: *mut VBn254Fr, x: *const VBn254Fr, k: *const VBn254FrConstant) {
        let mut s = vfr_store().lock().unwrap_or_else(|e| e.into_inner());
        let vx = s.get((*x).vhandle);
        let kv = Fr::from_u32_limbs(&(*k).data);
        let res = vx.iter().map(|&a| a.mul(kv)).collect();
        s.set((*out).vhandle, res);
    }

    pub unsafe fn _vbn254fr_mont_mul_constant(out: *mut VBn254Fr, x: *const VBn254Fr, k: *const VBn254FrConstant) {
        let mut s = vfr_store().lock().unwrap_or_else(|e| e.into_inner());
        let vx = s.get((*x).vhandle);
        let kv = Fr::from_u32_limbs(&(*k).data).mul(Fr(R_INV));
        let res = vx.iter().map(|&a| a.mul(kv)).collect();
        s.set((*out).vhandle, res);
    }

    pub unsafe fn _vbn254fr_divmod(out: *mut VBn254Fr, x: *const VBn254Fr, y: *const VBn254Fr) {
        let mut s = vfr_store().lock().unwrap_or_else(|e| e.into_inner());
        let vx = s.get((*x).vhandle);
        let vy = s.get((*y).vhandle);
        let res = vx.iter().zip(vy.iter()).map(|(&a, &b)| a.div(b)).collect();
        s.set((*out).vhandle, res);
    }

    pub unsafe fn _vbn254fr_copy(out: *mut VBn254Fr, input: *const VBn254Fr) {
        let mut s = vfr_store().lock().unwrap_or_else(|e| e.into_inner());
        let v = s.get((*input).vhandle);
        s.set((*out).vhandle, v);
    }

    pub unsafe fn _vbn254fr_print(v: *const VBn254Fr, _base: u32) {
        let vals = vfr_store().lock().unwrap_or_else(|e| e.into_inner()).get((*v).vhandle);
        if let Some(first) = vals.first() {
            println!("[{}, ...]", first.to_hex_string());
        }
    }

    pub unsafe fn _vbn254fr_bit_decompose(arr: *mut VBn254Fr, x: *const VBn254Fr) {
        let mut s = vfr_store().lock().unwrap_or_else(|e| e.into_inner());
        let vx = s.get((*x).vhandle);
        for bit in 0..254 {
            let h = (*arr.add(bit)).vhandle;
            let bits: Vec<Fr> = vx.iter().map(|v| Fr::from_u64(v.bit(bit))).collect();
            s.set(h, bits);
        }
    }

    pub unsafe fn _vbn254fr_assert_equal(x: *const VBn254Fr, y: *const VBn254Fr) {
        let s = vfr_store().lock().unwrap_or_else(|e| e.into_inner());
        let vx = s.get((*x).vhandle);
        let vy = s.get((*y).vhandle);
        assert_eq!(vx, vy, "vbn254fr_assert_equal failed");
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::babyjubjub::JubjubPoint;
    use crate::bn254fr::{self, Bn254Fr, ORDER_BIG, ORDER_LITTLE};
    use crate::eddsa::EddsaSignature;
    use crate::poseidon::{PoseidonContext3, PoseidonContext5, VPoseidonContext3};
    use crate::poseidon2::{poseidon2_hash_bytes, Poseidon2Context};
    use crate::vbn254fr::VBn254Fr;

    #[test]
    fn r_inv_is_exact_inverse_of_2_pow_256() {
        let two_256 = Fr::from_u64(1).shl_u32(256);
        assert_eq!(two_256.mul(Fr(R_INV)), Fr::ONE);
    }

    #[test]
    fn bn254fr_arithmetic_and_bytes_roundtrip() {
        let a = Bn254Fr::from_str("0x127788238591756923AF8211934512AABB");
        let b = Bn254Fr::from_u64(0x0565_99a3_2826_a8b4);

        // (a + b) - b == a
        let mut sum = a.clone();
        sum.addmod_checked(&b);
        sum.submod_checked(&b);
        Bn254Fr::assert_equal(&sum, &a);

        // (a * b) / b == a and b * b^-1 == 1
        let mut prod = a.clone();
        prod.mulmod_checked(&b);
        prod.divmod_checked(&b);
        Bn254Fr::assert_equal(&prod, &a);

        let mut inv = Bn254Fr::new();
        inv.invmod_checked(&b);
        inv.mulmod_checked(&b);
        bn254fr::assert_equal_u32(&inv, 1);

        // Byte roundtrips (LE and BE)
        let mut le = [0u8; 32];
        bn254fr::to_bytes_checked(&mut le, &a, ORDER_LITTLE);
        let mut from_le = Bn254Fr::new();
        from_le.set_bytes_little(&le);
        Bn254Fr::assert_equal(&from_le, &a);

        let mut be = [0u8; 32];
        bn254fr::to_bytes_checked(&mut be, &a, ORDER_BIG);
        let mut from_be = Bn254Fr::new();
        from_be.set_bytes_big(&be);
        Bn254Fr::assert_equal(&from_be, &a);
    }

    #[test]
    fn poseidon_2to1_matches_reference_vector() {
        // Reference vector from examples/poseidon/poseidon_2to1.rs (sol_poseidon / light-poseidon)
        let in0 = Bn254Fr::from_str("0x0101010101010101010101010101010101010101010101010101010101010101");
        let in1 = Bn254Fr::from_str("0x0202020202020202020202020202020202020202020202020202020202020202");
        let expected = Bn254Fr::from_str("0x0d54e1938f8a8c1c7deb5e0355f26319207b84fe9ca2ce1b26e735c829821990");

        let mut ctx = PoseidonContext3::new();
        ctx.update(&in0);
        ctx.update(&in1);
        let digest = ctx.finalize();
        Bn254Fr::assert_equal(&digest, &expected);

        // Verify vectorized Poseidon3 matches scalar Poseidon3 in both standard and Montgomery modes
        for use_mont in [false, true] {
            let v0 = VBn254Fr::from_str_scalar("0x0101010101010101010101010101010101010101010101010101010101010101");
            let v1 = VBn254Fr::from_str_scalar("0x0202020202020202020202020202020202020202020202020202020202020202");
            let vexp = VBn254Fr::from_str_scalar("0x0d54e1938f8a8c1c7deb5e0355f26319207b84fe9ca2ce1b26e735c829821990");
            let vres = if use_mont {
                let mut vctx = VPoseidonContext3::<true>::new();
                vctx.update(&v0);
                vctx.update(&v1);
                vctx.finalize()
            } else {
                let mut vctx = VPoseidonContext3::<false>::new();
                vctx.update(&v0);
                vctx.update(&v1);
                vctx.finalize()
            };
            VBn254Fr::assert_equal(&vres, &vexp);
        }
    }

    #[test]
    fn poseidon_constants_are_public() {
        assert!(!crate::poseidon_constant::POSEIDON_3_ARC_STR.is_empty());
        assert!(!crate::poseidon2_constant::POSEIDON2_T2_RC_STR.is_empty());
    }

    #[test]
    fn poseidon_4to1_and_poseidon2_bytes_work_natively() {
        let mut ctx5 = PoseidonContext5::new();
        for i in 1u32..=4 {
            ctx5.update(&Bn254Fr::from_u32(i));
        }
        let d5 = ctx5.finalize();
        assert!(!bn254fr::eq(&d5, &Bn254Fr::from_u32(0)));

        let h1 = poseidon2_hash_bytes(b"hello ligero");
        let h2 = poseidon2_hash_bytes(b"hello ligero");
        let h3 = poseidon2_hash_bytes(b"hello liger0");
        Bn254Fr::assert_equal(&h1, &h2);
        assert!(!bn254fr::eq(&h1, &h3));
    }

    #[test]
    fn babyjubjub_eddsa_matches_reference_vector() {
        // Reference vector from examples/eddsa/eddsa_verify_no_args.rs
        let message = Bn254Fr::from_u32(42);
        let mut public_key = JubjubPoint::new(
            Bn254Fr::from_str("0x2b00e7584d377a90c4ce698903466b37b2a11cf6936e79cddf0f055a2cdb2af0"),
            Bn254Fr::from_str("0x16975c19b438cbc029c40f818efc838ea7aee80ead7e67de957cb0c925c66bbf"),
        );
        let signature_r = JubjubPoint::new(
            Bn254Fr::from_str("0x248db8d47110053756e1c7c9e040f3e607494949a88e4ee54e344f18009870f9"),
            Bn254Fr::from_str("0x1ad1af70568fcaac16bcb645b189db6599506f97a3661e6a23f3bb5fba14c5fb"),
        );
        let signature_s = Bn254Fr::from_str("0x19084fb97be9c264ae13df247d87eee2d423f2dac3880cd4a3e6c1f6fe74f674");
        let mut signature = EddsaSignature::new(signature_r, signature_s);

        let mut ctx = Poseidon2Context::new();
        ctx.digest_update(&signature.r.x);
        ctx.digest_update(&signature.r.y);
        ctx.digest_update(&public_key.x);
        ctx.digest_update(&public_key.y);
        ctx.digest_update(&message);
        let mut digest = ctx.digest_final();

        EddsaSignature::verify(&mut signature, &mut public_key, &mut digest);
    }
}
