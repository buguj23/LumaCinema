//! Native Linux credential storage for `luma-hub`.
//!
//! Replaces the external `secret-tool` CLI dependency with a zero-dependency pure-Rust
//! Linux D-Bus v1 client supporting:
//! 1. Native desktop Secret Service (`org.freedesktop.secrets`, unlocked via `gnome-keyring`,
//!    `kwallet`, `ksecretd`, `keepassxc`, etc.).
//! 2. XDG Desktop Portal Secret (`org.freedesktop.portal.Secret.RetrieveSecret` over
//!    `SCM_RIGHTS` Unix FD passing) + RFC 8439 ChaCha20-Poly1305 AEAD encrypted local vault
//!    (`portal-secrets.v1.enc`, mode `0600`) for Flatpak sandboxes (`/.flatpak-info` /
//!    `FLATPAK_ID`) and as automatic fallback when `org.freedesktop.secrets` is unavailable.
//! 3. Graceful failure diagnostics in headless CI / non-D-Bus sessions so `db/mod.rs`
//!    falls back safely to session-only RAM storage (`MEMORY_SECRET_SENTINEL_PREFIX`),
//!    never silently writing plaintext secrets to SQLite.

use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use subtle::ConstantTimeEq;

pub const KEYRING_SENTINEL_PREFIX: &str = "__luma_keyring__:";
pub const MEMORY_SECRET_SENTINEL_PREFIX: &str = "__luma_mem__:";

const PORTAL_VAULT_FILE: &str = "portal-secrets.v1.enc";
const PORTAL_VAULT_MAGIC: &[u8; 8] = b"LUMAVLT1";
const PORTAL_VAULT_AAD: &[u8] = b"lumacinema-portal-vault-v1";

/// Returns true when running inside a Flatpak sandbox (`/.flatpak-info` or `FLATPAK_ID`).
#[allow(dead_code)]
pub fn is_flatpak_sandbox() -> bool {
    Path::new("/.flatpak-info").exists()
        || std::env::var("FLATPAK_ID")
            .ok()
            .is_some_and(|v| !v.trim().is_empty())
}

/// Derives a deterministic, URL-safe key identifier for a remote source URL (128-bit FNV-1a pair).
pub fn make_source_key(url: &str) -> String {
    let mut h1: u64 = 14695981039346656037;
    let mut h2: u64 = 0x9e3779b97f4a7c15;
    for b in url.as_bytes() {
        h1 ^= *b as u64;
        h1 = h1.wrapping_mul(1099511628211);
        h2 ^= (*b as u64).rotate_left(13);
        h2 = h2.wrapping_mul(0xbf58476d1ce4e5b9);
    }
    format!("src_{h1:016x}{h2:016x}")
}

pub trait SecretStore: Send + Sync {
    fn store(&self, key: &str, secret: &str) -> Result<(), String>;
    fn lookup(&self, key: &str) -> Option<String>;
    fn delete(&self, key: &str) -> Result<(), String>;
}

// ============================================================================
// Pure-Rust Cryptographic Primitives for Portal Encrypted Vault
// (FIPS 180-4 SHA-256 + RFC 8439 ChaCha20-Poly1305 AEAD, zero external crates)
// ============================================================================

pub(crate) fn sha256(data: &[u8]) -> [u8; 32] {
    crypto::sha256(data)
}

mod crypto {
    use super::*;

    const SHA256_K: [u32; 64] = [
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
        0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
        0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
        0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
        0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2,
    ];

    pub fn sha256(data: &[u8]) -> [u8; 32] {
        let mut h: [u32; 8] = [
            0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab,
            0x5be0cd19,
        ];
        let bit_len = (data.len() as u64).wrapping_mul(8);
        let mut msg = Vec::with_capacity((data.len() + 9 + 63) & !63);
        msg.extend_from_slice(data);
        msg.push(0x80);
        while (msg.len() % 64) != 56 {
            msg.push(0);
        }
        msg.extend_from_slice(&bit_len.to_be_bytes());

        for chunk in msg.as_chunks::<64>().0 {
            let mut w = [0u32; 64];
            for i in 0..16 {
                w[i] = u32::from_be_bytes(chunk[i * 4..i * 4 + 4].try_into().unwrap());
            }
            for i in 16..64 {
                let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
                let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
                w[i] = w[i - 16]
                    .wrapping_add(s0)
                    .wrapping_add(w[i - 7])
                    .wrapping_add(s1);
            }
            let [mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut hh] = h;
            for i in 0..64 {
                let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
                let ch = (e & f) ^ ((!e) & g);
                let temp1 = hh
                    .wrapping_add(s1)
                    .wrapping_add(ch)
                    .wrapping_add(SHA256_K[i])
                    .wrapping_add(w[i]);
                let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
                let maj = (a & b) ^ (a & c) ^ (b & c);
                let temp2 = s0.wrapping_add(maj);

                hh = g;
                g = f;
                f = e;
                e = d.wrapping_add(temp1);
                d = c;
                c = b;
                b = a;
                a = temp1.wrapping_add(temp2);
            }
            h[0] = h[0].wrapping_add(a);
            h[1] = h[1].wrapping_add(b);
            h[2] = h[2].wrapping_add(c);
            h[3] = h[3].wrapping_add(d);
            h[4] = h[4].wrapping_add(e);
            h[5] = h[5].wrapping_add(f);
            h[6] = h[6].wrapping_add(g);
            h[7] = h[7].wrapping_add(hh);
        }

        let mut out = [0u8; 32];
        for (i, word) in h.iter().enumerate() {
            out[i * 4..i * 4 + 4].copy_from_slice(&word.to_be_bytes());
        }
        out
    }

    pub fn derive_vault_key(master_secret: &[u8]) -> [u8; 32] {
        let mut input = Vec::with_capacity(32 + master_secret.len());
        input.extend_from_slice(b"lumacinema-portal-vault-key-v1\0");
        input.extend_from_slice(master_secret);
        sha256(&input)
    }

    #[inline]
    fn quarter_round(state: &mut [u32; 16], a: usize, b: usize, c: usize, d: usize) {
        state[a] = state[a].wrapping_add(state[b]);
        state[d] ^= state[a];
        state[d] = state[d].rotate_left(16);

        state[c] = state[c].wrapping_add(state[d]);
        state[b] ^= state[c];
        state[b] = state[b].rotate_left(12);

        state[a] = state[a].wrapping_add(state[b]);
        state[d] ^= state[a];
        state[d] = state[d].rotate_left(8);

        state[c] = state[c].wrapping_add(state[d]);
        state[b] ^= state[c];
        state[b] = state[b].rotate_left(7);
    }

    fn chacha20_block(key: &[u8; 32], counter: u32, nonce: &[u8; 12]) -> [u8; 64] {
        let mut init = [0u32; 16];
        init[0] = 0x61707865;
        init[1] = 0x3320646e;
        init[2] = 0x79622d32;
        init[3] = 0x6b206574;
        for i in 0..8 {
            init[4 + i] = u32::from_le_bytes(key[i * 4..i * 4 + 4].try_into().unwrap());
        }
        init[12] = counter;
        init[13] = u32::from_le_bytes(nonce[0..4].try_into().unwrap());
        init[14] = u32::from_le_bytes(nonce[4..8].try_into().unwrap());
        init[15] = u32::from_le_bytes(nonce[8..12].try_into().unwrap());

        let mut working = init;
        for _ in 0..10 {
            quarter_round(&mut working, 0, 4, 8, 12);
            quarter_round(&mut working, 1, 5, 9, 13);
            quarter_round(&mut working, 2, 6, 10, 14);
            quarter_round(&mut working, 3, 7, 11, 15);
            quarter_round(&mut working, 0, 5, 10, 15);
            quarter_round(&mut working, 1, 6, 11, 12);
            quarter_round(&mut working, 2, 7, 8, 13);
            quarter_round(&mut working, 3, 4, 9, 14);
        }

        let mut out = [0u8; 64];
        for i in 0..16 {
            let word = working[i].wrapping_add(init[i]);
            out[i * 4..i * 4 + 4].copy_from_slice(&word.to_le_bytes());
        }
        out
    }

    fn chacha20_xor(key: &[u8; 32], initial_counter: u32, nonce: &[u8; 12], data: &mut [u8]) {
        let mut counter = initial_counter;
        for chunk in data.chunks_mut(64) {
            let block = chacha20_block(key, counter, nonce);
            for (d, k) in chunk.iter_mut().zip(block.iter()) {
                *d ^= *k;
            }
            counter = counter.wrapping_add(1);
        }
    }

    fn poly1305_mac(key: &[u8; 32], msg: &[u8]) -> [u8; 16] {
        // 5-limb 26-bit Poly1305 (Donna layout, constant-time mod 2^130 - 5)
        let r0 = u32::from_le_bytes(key[0..4].try_into().unwrap()) & 0x03ff_ffff;
        let r1 = (u32::from_le_bytes(key[3..7].try_into().unwrap()) >> 2) & 0x03ff_ff03;
        let r2 = (u32::from_le_bytes(key[6..10].try_into().unwrap()) >> 4) & 0x03ff_c0ff;
        let r3 = (u32::from_le_bytes(key[9..13].try_into().unwrap()) >> 6) & 0x03f0_3fff;
        let r4 = (u32::from_le_bytes(key[12..16].try_into().unwrap()) >> 8) & 0x000f_ffff;

        let r0 = r0 as u64;
        let r1 = r1 as u64;
        let r2 = r2 as u64;
        let r3 = r3 as u64;
        let r4 = r4 as u64;

        let s1 = r1 * 5;
        let s2 = r2 * 5;
        let s3 = r3 * 5;
        let s4 = r4 * 5;

        let mut h0: u64 = 0;
        let mut h1: u64 = 0;
        let mut h2: u64 = 0;
        let mut h3: u64 = 0;
        let mut h4: u64 = 0;

        for chunk in msg.chunks(16) {
            let mut block = [0u8; 17];
            block[..chunk.len()].copy_from_slice(chunk);
            block[chunk.len()] = 1;

            let t0 = u32::from_le_bytes(block[0..4].try_into().unwrap()) as u64;
            let t1 = u32::from_le_bytes(block[3..7].try_into().unwrap()) as u64;
            let t2 = u32::from_le_bytes(block[6..10].try_into().unwrap()) as u64;
            let t3 = u32::from_le_bytes(block[9..13].try_into().unwrap()) as u64;
            let t4 = u32::from_le_bytes(block[12..16].try_into().unwrap()) as u64;

            h0 += t0 & 0x03ff_ffff;
            h1 += (t1 >> 2) & 0x03ff_ffff;
            h2 += (t2 >> 4) & 0x03ff_ffff;
            h3 += (t3 >> 6) & 0x03ff_ffff;
            h4 += (t4 >> 8) | ((block[16] as u64) << 24);

            let d0 = (h0 as u128) * (r0 as u128)
                + (h1 as u128) * (s4 as u128)
                + (h2 as u128) * (s3 as u128)
                + (h3 as u128) * (s2 as u128)
                + (h4 as u128) * (s1 as u128);
            let mut d1 = (h0 as u128) * (r1 as u128)
                + (h1 as u128) * (r0 as u128)
                + (h2 as u128) * (s4 as u128)
                + (h3 as u128) * (s3 as u128)
                + (h4 as u128) * (s2 as u128);
            let mut d2 = (h0 as u128) * (r2 as u128)
                + (h1 as u128) * (r1 as u128)
                + (h2 as u128) * (r0 as u128)
                + (h3 as u128) * (s4 as u128)
                + (h4 as u128) * (s3 as u128);
            let mut d3 = (h0 as u128) * (r3 as u128)
                + (h1 as u128) * (r2 as u128)
                + (h2 as u128) * (r1 as u128)
                + (h3 as u128) * (r0 as u128)
                + (h4 as u128) * (s4 as u128);
            let mut d4 = (h0 as u128) * (r4 as u128)
                + (h1 as u128) * (r3 as u128)
                + (h2 as u128) * (r2 as u128)
                + (h3 as u128) * (r1 as u128)
                + (h4 as u128) * (r0 as u128);

            let mut c: u128 = d0 >> 26;
            h0 = (d0 as u64) & 0x03ff_ffff;
            d1 += c;
            c = d1 >> 26;
            h1 = (d1 as u64) & 0x03ff_ffff;
            d2 += c;
            c = d2 >> 26;
            h2 = (d2 as u64) & 0x03ff_ffff;
            d3 += c;
            c = d3 >> 26;
            h3 = (d3 as u64) & 0x03ff_ffff;
            d4 += c;
            c = d4 >> 26;
            h4 = (d4 as u64) & 0x03ff_ffff;
            h0 += (c as u64) * 5;
            let c0 = h0 >> 26;
            h0 &= 0x03ff_ffff;
            h1 += c0;
        }

        // Final carry propagation
        let mut c = h1 >> 26;
        h1 &= 0x03ff_ffff;
        h2 += c;
        c = h2 >> 26;
        h2 &= 0x03ff_ffff;
        h3 += c;
        c = h3 >> 26;
        h3 &= 0x03ff_ffff;
        h4 += c;
        c = h4 >> 26;
        h4 &= 0x03ff_ffff;
        h0 += c * 5;
        c = h0 >> 26;
        h0 &= 0x03ff_ffff;
        h1 += c;

        // Compute h + (-p) = h + 5 - 2^130
        let mut g0 = h0.wrapping_add(5);
        c = g0 >> 26;
        g0 &= 0x03ff_ffff;
        let mut g1 = h1.wrapping_add(c);
        c = g1 >> 26;
        g1 &= 0x03ff_ffff;
        let mut g2 = h2.wrapping_add(c);
        c = g2 >> 26;
        g2 &= 0x03ff_ffff;
        let mut g3 = h3.wrapping_add(c);
        c = g3 >> 26;
        g3 &= 0x03ff_ffff;
        let g4 = h4.wrapping_add(c).wrapping_sub(1 << 26);

        let mask = (g4 >> 63).wrapping_sub(1);
        g0 &= mask;
        g1 &= mask;
        g2 &= mask;
        g3 &= mask;
        let g4m = g4 & mask;
        let nmask = !mask;
        h0 = (h0 & nmask) | g0;
        h1 = (h1 & nmask) | g1;
        h2 = (h2 & nmask) | g2;
        h3 = (h3 & nmask) | g3;
        h4 = (h4 & nmask) | g4m;

        // Reassemble 128-bit h and add pad s = key[16..32]
        let mut f0 = (h0 | (h1 << 26)) & 0xffff_ffff;
        let mut f1 = ((h1 >> 6) | (h2 << 20)) & 0xffff_ffff;
        let mut f2 = ((h2 >> 12) | (h3 << 14)) & 0xffff_ffff;
        let mut f3 = ((h3 >> 18) | (h4 << 8)) & 0xffff_ffff;

        f0 += u32::from_le_bytes(key[16..20].try_into().unwrap()) as u64;
        f1 += (f0 >> 32) + u32::from_le_bytes(key[20..24].try_into().unwrap()) as u64;
        f2 += (f1 >> 32) + u32::from_le_bytes(key[24..28].try_into().unwrap()) as u64;
        f3 += (f2 >> 32) + u32::from_le_bytes(key[28..32].try_into().unwrap()) as u64;

        let mut tag = [0u8; 16];
        tag[0..4].copy_from_slice(&(f0 as u32).to_le_bytes());
        tag[4..8].copy_from_slice(&(f1 as u32).to_le_bytes());
        tag[8..12].copy_from_slice(&(f2 as u32).to_le_bytes());
        tag[12..16].copy_from_slice(&(f3 as u32).to_le_bytes());
        tag
    }

    fn build_aead_mac_input(aad: &[u8], ciphertext: &[u8]) -> Vec<u8> {
        let aad_pad = (16 - (aad.len() % 16)) % 16;
        let ct_pad = (16 - (ciphertext.len() % 16)) % 16;
        let mut buf = Vec::with_capacity(aad.len() + aad_pad + ciphertext.len() + ct_pad + 16);
        buf.extend_from_slice(aad);
        buf.resize(buf.len() + aad_pad, 0);
        buf.extend_from_slice(ciphertext);
        buf.resize(buf.len() + ct_pad, 0);
        buf.extend_from_slice(&(aad.len() as u64).to_le_bytes());
        buf.extend_from_slice(&(ciphertext.len() as u64).to_le_bytes());
        buf
    }

    pub fn chacha20_poly1305_encrypt(
        key: &[u8; 32],
        nonce: &[u8; 12],
        aad: &[u8],
        plaintext: &[u8],
    ) -> (Vec<u8>, [u8; 16]) {
        let otk_block = chacha20_block(key, 0, nonce);
        let otk: [u8; 32] = otk_block[0..32].try_into().unwrap();
        let mut ct = plaintext.to_vec();
        chacha20_xor(key, 1, nonce, &mut ct);
        let mac_in = build_aead_mac_input(aad, &ct);
        let tag = poly1305_mac(&otk, &mac_in);
        (ct, tag)
    }

    pub fn chacha20_poly1305_decrypt(
        key: &[u8; 32],
        nonce: &[u8; 12],
        aad: &[u8],
        ciphertext: &[u8],
        tag: &[u8; 16],
    ) -> Result<Vec<u8>, String> {
        let otk_block = chacha20_block(key, 0, nonce);
        let otk: [u8; 32] = otk_block[0..32].try_into().unwrap();
        let mac_in = build_aead_mac_input(aad, ciphertext);
        let expected = poly1305_mac(&otk, &mac_in);
        if expected.ct_eq(tag).unwrap_u8() != 1 {
            return Err("Portal 密钥保险库认证校验失败（密钥不匹配或文件已损坏）".into());
        }
        let mut pt = ciphertext.to_vec();
        chacha20_xor(key, 1, nonce, &mut pt);
        Ok(pt)
    }
}

// ============================================================================
// Pure-Rust Linux D-Bus v1 Wire Client (EXTERNAL auth + SCM_RIGHTS FD passing)
// ============================================================================

#[cfg(unix)]
mod dbus_wire {
    use std::collections::{HashMap, VecDeque};
    use std::io::{Read, Write};
    use std::os::fd::{AsRawFd, RawFd};
    use std::os::unix::fs::MetadataExt;
    use std::os::unix::net::UnixStream;
    use std::path::{Path, PathBuf};
    use std::time::{Duration, Instant};

    const MAX_DBUS_NESTING_DEPTH: usize = 32;
    const MAX_BUFFERED_SIGNALS: usize = 64;

    pub const MSG_METHOD_CALL: u8 = 1;
    pub const MSG_METHOD_RETURN: u8 = 2;
    pub const MSG_ERROR: u8 = 3;
    pub const MSG_SIGNAL: u8 = 4;

    pub const HDR_PATH: u8 = 1;
    pub const HDR_INTERFACE: u8 = 2;
    pub const HDR_MEMBER: u8 = 3;
    pub const HDR_ERROR_NAME: u8 = 4;
    pub const HDR_REPLY_SERIAL: u8 = 5;
    pub const HDR_DESTINATION: u8 = 6;
    pub const HDR_SENDER: u8 = 7;
    pub const HDR_SIGNATURE: u8 = 8;
    pub const HDR_UNIX_FDS: u8 = 9;

    const MAX_MSG_BYTES: usize = 4 * 1024 * 1024;
    const DBUS_IO_TIMEOUT: Duration = Duration::from_millis(1800);

    #[derive(Debug, Clone, PartialEq, Eq)]
    pub enum BusEndpoint {
        Path(PathBuf),
        #[cfg(target_os = "linux")]
        Abstract(Vec<u8>),
    }

    fn percent_unescape_bytes(raw: &str) -> Vec<u8> {
        let bytes = raw.as_bytes();
        let mut out = Vec::with_capacity(bytes.len());
        let mut i = 0;
        while i < bytes.len() {
            if bytes[i] == b'%'
                && i + 2 < bytes.len()
                && let (Some(hi), Some(lo)) = (hex_nibble(bytes[i + 1]), hex_nibble(bytes[i + 2]))
            {
                out.push((hi << 4) | lo);
                i += 3;
                continue;
            }
            out.push(bytes[i]);
            i += 1;
        }
        out
    }

    fn hex_nibble(b: u8) -> Option<u8> {
        match b {
            b'0'..=b'9' => Some(b - b'0'),
            b'a'..=b'f' => Some(b - b'a' + 10),
            b'A'..=b'F' => Some(b - b'A' + 10),
            _ => None,
        }
    }

    /// Parses `DBUS_SESSION_BUS_ADDRESS` (or falls back to `$XDG_RUNTIME_DIR/bus`) into
    /// candidate Unix endpoints, rejecting foreign-owned sockets (e.g. root's `/run/user/0/bus`).
    pub fn resolve_session_bus_endpoints(
        dbus_addr_env: Option<&str>,
        xdg_runtime_dir: Option<&str>,
        euid: u32,
        check_uid: impl Fn(&Path) -> Option<u32>,
    ) -> Vec<BusEndpoint> {
        let mut out = Vec::new();
        if let Some(addr_list) = dbus_addr_env {
            for entry in addr_list
                .split(';')
                .map(str::trim)
                .filter(|s| !s.is_empty())
            {
                let Some(rest) = entry.strip_prefix("unix:") else {
                    continue;
                };
                for kv in rest.split(',') {
                    if let Some(raw_path) = kv.strip_prefix("path=") {
                        let decoded = percent_unescape_bytes(raw_path);
                        if let Ok(s) = String::from_utf8(decoded)
                            && !s.is_empty()
                        {
                            let p = PathBuf::from(s);
                            if check_uid(&p).is_some_and(|owner| owner == euid) {
                                out.push(BusEndpoint::Path(p));
                            }
                        }
                    } else if let Some(raw_abs) = kv.strip_prefix("abstract=") {
                        #[cfg(target_os = "linux")]
                        {
                            let decoded = percent_unescape_bytes(raw_abs);
                            if !decoded.is_empty() {
                                out.push(BusEndpoint::Abstract(decoded));
                            }
                        }
                        #[cfg(not(target_os = "linux"))]
                        {
                            let _ = raw_abs;
                        }
                    } else if kv == "runtime=yes"
                        && let Some(rdir) = xdg_runtime_dir
                        && !rdir.trim().is_empty()
                    {
                        let p = Path::new(rdir).join("bus");
                        if check_uid(&p).is_some_and(|owner| owner == euid) {
                            out.push(BusEndpoint::Path(p));
                        }
                    }
                }
            }
        }
        if out.is_empty()
            && let Some(rdir) = xdg_runtime_dir
            && !rdir.trim().is_empty()
        {
            let p = Path::new(rdir).join("bus");
            if check_uid(&p).is_some_and(|owner| owner == euid) {
                out.push(BusEndpoint::Path(p));
            }
        }
        out
    }

    pub fn detect_session_bus_endpoints() -> Vec<BusEndpoint> {
        // SAFETY: geteuid() is always safe on Unix.
        let euid = unsafe { libc::geteuid() };
        let dbus_addr = std::env::var("DBUS_SESSION_BUS_ADDRESS").ok();
        let xdg_rt = std::env::var("XDG_RUNTIME_DIR").ok();
        resolve_session_bus_endpoints(dbus_addr.as_deref(), xdg_rt.as_deref(), euid, |p| {
            std::fs::metadata(p).ok().map(|m| m.uid())
        })
    }

    // ---------- Wire Encoder ----------

    #[derive(Default)]
    pub struct Encoder {
        buf: Vec<u8>,
    }

    impl Encoder {
        pub fn new() -> Self {
            Self {
                buf: Vec::with_capacity(256),
            }
        }

        pub fn into_bytes(self) -> Vec<u8> {
            self.buf
        }

        pub fn align(&mut self, boundary: usize) {
            let rem = self.buf.len() % boundary;
            if rem != 0 {
                self.buf.resize(self.buf.len() + (boundary - rem), 0);
            }
        }

        pub fn write_u8(&mut self, v: u8) {
            self.buf.push(v);
        }

        pub fn write_bool(&mut self, v: bool) {
            self.write_u32(if v { 1 } else { 0 });
        }

        pub fn write_u32(&mut self, v: u32) {
            self.align(4);
            self.buf.extend_from_slice(&v.to_le_bytes());
        }

        pub fn write_str(&mut self, s: &str) {
            self.align(4);
            let bytes = s.as_bytes();
            self.buf
                .extend_from_slice(&(bytes.len() as u32).to_le_bytes());
            self.buf.extend_from_slice(bytes);
            self.buf.push(0);
        }

        pub fn write_object_path(&mut self, path: &str) {
            self.write_str(path);
        }

        pub fn write_signature(&mut self, sig: &str) {
            let bytes = sig.as_bytes();
            debug_assert!(bytes.len() <= 255);
            self.buf.push(bytes.len() as u8);
            self.buf.extend_from_slice(bytes);
            self.buf.push(0);
        }

        pub fn write_byte_array(&mut self, data: &[u8]) {
            self.write_u32(data.len() as u32);
            self.buf.extend_from_slice(data);
        }

        pub fn write_array<F>(&mut self, elem_align: usize, f: F)
        where
            F: FnOnce(&mut Encoder),
        {
            self.align(4);
            let len_pos = self.buf.len();
            self.buf.extend_from_slice(&0u32.to_le_bytes());
            self.align(elem_align);
            let start = self.buf.len();
            f(self);
            let byte_len = (self.buf.len() - start) as u32;
            self.buf[len_pos..len_pos + 4].copy_from_slice(&byte_len.to_le_bytes());
        }

        pub fn write_struct<F>(&mut self, f: F)
        where
            F: FnOnce(&mut Encoder),
        {
            self.align(8);
            f(self);
        }

        pub fn write_variant_str(&mut self, s: &str) {
            self.write_signature("s");
            self.write_str(s);
        }

        pub fn write_variant_str_dict(&mut self, entries: &[(&str, &str)]) {
            self.write_signature("a{ss}");
            self.write_array(8, |enc| {
                for (k, v) in entries {
                    enc.write_struct(|e| {
                        e.write_str(k);
                        e.write_str(v);
                    });
                }
            });
        }

        pub fn write_str_dict(&mut self, entries: &[(&str, &str)]) {
            self.write_array(8, |enc| {
                for (k, v) in entries {
                    enc.write_struct(|e| {
                        e.write_str(k);
                        e.write_str(v);
                    });
                }
            });
        }

        pub fn write_object_path_array(&mut self, paths: &[&str]) {
            self.write_array(4, |enc| {
                for p in paths {
                    enc.write_object_path(p);
                }
            });
        }
    }

    // ---------- Wire Decoder (handles little- and big-endian messages) ----------

    pub struct Decoder<'a> {
        data: &'a [u8],
        pos: usize,
        le: bool,
    }

    #[derive(Debug, Clone)]
    #[allow(dead_code)]
    pub enum Value {
        Byte(u8),
        Bool(bool),
        Int16(i16),
        Uint16(u16),
        Int32(i32),
        Uint32(u32),
        Int64(i64),
        Uint64(u64),
        Double(f64),
        String(String),
        ObjectPath(String),
        Signature(String),
        UnixFd(u32),
        Bytes(Vec<u8>),
        Array(Vec<Value>),
        Struct(Vec<Value>),
        DictEntry(Box<Value>, Box<Value>),
        Variant(String, Box<Value>),
    }

    impl Value {
        pub fn as_str(&self) -> Option<&str> {
            match self {
                Value::String(s) | Value::ObjectPath(s) | Value::Signature(s) => Some(s),
                _ => None,
            }
        }

        pub fn as_u32(&self) -> Option<u32> {
            match self {
                Value::Uint32(v) => Some(*v),
                _ => None,
            }
        }

        pub fn as_bytes(&self) -> Option<&[u8]> {
            match self {
                Value::Bytes(b) => Some(b),
                _ => None,
            }
        }

        pub fn as_array(&self) -> Option<&[Value]> {
            match self {
                Value::Array(a) => Some(a),
                _ => None,
            }
        }

        pub fn as_struct(&self) -> Option<&[Value]> {
            match self {
                Value::Struct(s) => Some(s),
                _ => None,
            }
        }

        pub fn into_variant_inner(self) -> Value {
            match self {
                Value::Variant(_, inner) => *inner,
                other => other,
            }
        }
    }

    impl<'a> Decoder<'a> {
        pub fn new(data: &'a [u8], le: bool) -> Self {
            Self { data, pos: 0, le }
        }

        pub fn new_at(data: &'a [u8], pos: usize, le: bool) -> Self {
            Self { data, pos, le }
        }

        pub fn align(&mut self, boundary: usize) -> Result<(), String> {
            let rem = self.pos % boundary;
            if rem != 0 {
                let pad = boundary - rem;
                if self.pos + pad > self.data.len() {
                    return Err("D-Bus 消息对齐越界".into());
                }
                self.pos += pad;
            }
            Ok(())
        }

        fn take(&mut self, n: usize) -> Result<&'a [u8], String> {
            if self.pos + n > self.data.len() {
                return Err("D-Bus 消息体截断".into());
            }
            let slice = &self.data[self.pos..self.pos + n];
            self.pos += n;
            Ok(slice)
        }

        pub fn read_u8(&mut self) -> Result<u8, String> {
            Ok(self.take(1)?[0])
        }

        pub fn read_u16(&mut self) -> Result<u16, String> {
            self.align(2)?;
            let b: [u8; 2] = self.take(2)?.try_into().unwrap();
            Ok(if self.le {
                u16::from_le_bytes(b)
            } else {
                u16::from_be_bytes(b)
            })
        }

        pub fn read_u32(&mut self) -> Result<u32, String> {
            self.align(4)?;
            let b: [u8; 4] = self.take(4)?.try_into().unwrap();
            Ok(if self.le {
                u32::from_le_bytes(b)
            } else {
                u32::from_be_bytes(b)
            })
        }

        pub fn read_u64(&mut self) -> Result<u64, String> {
            self.align(8)?;
            let b: [u8; 8] = self.take(8)?.try_into().unwrap();
            Ok(if self.le {
                u64::from_le_bytes(b)
            } else {
                u64::from_be_bytes(b)
            })
        }

        pub fn read_str(&mut self) -> Result<String, String> {
            let len = self.read_u32()? as usize;
            let bytes = self.take(len)?;
            let _nul = self.read_u8()?;
            String::from_utf8(bytes.to_vec()).map_err(|e| format!("D-Bus UTF-8 错误: {e}"))
        }

        pub fn read_signature(&mut self) -> Result<String, String> {
            let len = self.read_u8()? as usize;
            let bytes = self.take(len)?;
            let _nul = self.read_u8()?;
            String::from_utf8(bytes.to_vec()).map_err(|e| format!("D-Bus 签名错误: {e}"))
        }

        pub fn read_sig_values(&mut self, sig: &str) -> Result<Vec<Value>, String> {
            self.read_sig_values_depth(sig, 0)
        }

        fn read_sig_values_depth(&mut self, sig: &str, depth: usize) -> Result<Vec<Value>, String> {
            if depth > MAX_DBUS_NESTING_DEPTH {
                return Err("D-Bus 签名嵌套深度超限".into());
            }
            let mut out = Vec::new();
            let mut idx = 0usize;
            let bytes = sig.as_bytes();
            while idx < bytes.len() {
                let end = next_complete_type_end(bytes, idx)?;
                let sub = &sig[idx..end];
                out.push(self.read_type_depth(sub, depth)?);
                idx = end;
            }
            Ok(out)
        }

        pub fn read_type(&mut self, ty: &str) -> Result<Value, String> {
            let bytes = ty.as_bytes();
            if bytes.is_empty() {
                return Err("空 D-Bus 类型签名".into());
            }
            let end = next_complete_type_end(bytes, 0)?;
            if end != bytes.len() {
                return Err(format!("非法或未闭合的 D-Bus 类型签名: {ty}"));
            }
            self.read_type_depth(ty, 0)
        }

        fn read_type_depth(&mut self, ty: &str, depth: usize) -> Result<Value, String> {
            if depth > MAX_DBUS_NESTING_DEPTH {
                return Err("D-Bus 类型嵌套深度超限".into());
            }
            let bytes = ty.as_bytes();
            if bytes.is_empty() {
                return Err("空 D-Bus 类型签名".into());
            }
            match bytes[0] {
                b'y' => Ok(Value::Byte(self.read_u8()?)),
                b'b' => Ok(Value::Bool(self.read_u32()? != 0)),
                b'n' => Ok(Value::Int16(self.read_u16()? as i16)),
                b'q' => Ok(Value::Uint16(self.read_u16()?)),
                b'i' => Ok(Value::Int32(self.read_u32()? as i32)),
                b'u' => Ok(Value::Uint32(self.read_u32()?)),
                b'x' => Ok(Value::Int64(self.read_u64()? as i64)),
                b't' => Ok(Value::Uint64(self.read_u64()?)),
                b'd' => Ok(Value::Double(f64::from_bits(self.read_u64()?))),
                b's' => Ok(Value::String(self.read_str()?)),
                b'o' => Ok(Value::ObjectPath(self.read_str()?)),
                b'g' => Ok(Value::Signature(self.read_signature()?)),
                b'h' => Ok(Value::UnixFd(self.read_u32()?)),
                b'v' => {
                    let inner_sig = self.read_signature()?;
                    let ib = inner_sig.as_bytes();
                    if ib.is_empty() {
                        return Err("空 D-Bus Variant 签名".into());
                    }
                    let end = next_complete_type_end(ib, 0)?;
                    if end != ib.len() {
                        return Err(format!("非法 D-Bus Variant 签名: {inner_sig}"));
                    }
                    let inner = self.read_type_depth(&inner_sig, depth + 1)?;
                    Ok(Value::Variant(inner_sig, Box::new(inner)))
                }
                b'a' => {
                    let elem_sig = &ty[1..];
                    let eb = elem_sig.as_bytes();
                    if eb.is_empty() || next_complete_type_end(eb, 0)? != eb.len() {
                        return Err(format!("非法 D-Bus 数组元素签名: {ty}"));
                    }
                    let byte_len = self.read_u32()? as usize;
                    let elem_align = type_alignment(eb)?;
                    self.align(elem_align)?;
                    if elem_sig == "y" {
                        let raw = self.take(byte_len)?;
                        return Ok(Value::Bytes(raw.to_vec()));
                    }
                    let end_pos = self
                        .pos
                        .checked_add(byte_len)
                        .ok_or_else(|| "D-Bus 数组长度溢出".to_string())?;
                    if end_pos > self.data.len() {
                        return Err("D-Bus 数组越界".into());
                    }
                    let mut items = Vec::new();
                    while self.pos < end_pos {
                        items.push(self.read_type_depth(elem_sig, depth + 1)?);
                    }
                    Ok(Value::Array(items))
                }
                b'(' => {
                    if ty.len() < 3 || !ty.ends_with(')') {
                        return Err(format!("非法 D-Bus 结构体签名: {ty}"));
                    }
                    self.align(8)?;
                    let inner = &ty[1..ty.len() - 1];
                    let fields = self.read_sig_values_depth(inner, depth + 1)?;
                    Ok(Value::Struct(fields))
                }
                b'{' => {
                    if ty.len() < 4 || !ty.ends_with('}') {
                        return Err(format!("非法 D-Bus 字典项签名: {ty}"));
                    }
                    self.align(8)?;
                    let inner = &ty[1..ty.len() - 1];
                    let b = inner.as_bytes();
                    let k_end = next_complete_type_end(b, 0)?;
                    let k = self.read_type_depth(&inner[..k_end], depth + 1)?;
                    let v = self.read_type_depth(&inner[k_end..], depth + 1)?;
                    Ok(Value::DictEntry(Box::new(k), Box::new(v)))
                }
                other => Err(format!("不支持的 D-Bus 类型: {}", other as char)),
            }
        }
    }

    fn type_alignment(sig: &[u8]) -> Result<usize, String> {
        match sig.first().copied() {
            Some(b'y' | b'g' | b'v') => Ok(1),
            Some(b'n' | b'q') => Ok(2),
            Some(b'b' | b'i' | b'u' | b's' | b'o' | b'h' | b'a') => Ok(4),
            Some(b'x' | b't' | b'd' | b'(' | b'{') => Ok(8),
            _ => Err("无效的 D-Bus 类型对齐".into()),
        }
    }

    fn next_complete_type_end(sig: &[u8], start: usize) -> Result<usize, String> {
        if start >= sig.len() {
            return Err("签名解析越界".into());
        }
        match sig[start] {
            b'y' | b'b' | b'n' | b'q' | b'i' | b'u' | b'x' | b't' | b'd' | b's' | b'o' | b'g'
            | b'h' | b'v' => Ok(start + 1),
            b'a' => next_complete_type_end(sig, start + 1),
            b'(' => {
                let mut i = start + 1;
                while i < sig.len() && sig[i] != b')' {
                    i = next_complete_type_end(sig, i)?;
                }
                if i >= sig.len() || sig[i] != b')' {
                    return Err("D-Bus 结构体签名缺少 ')'".into());
                }
                Ok(i + 1)
            }
            b'{' => {
                let mut i = start + 1;
                i = next_complete_type_end(sig, i)?;
                i = next_complete_type_end(sig, i)?;
                if i >= sig.len() || sig[i] != b'}' {
                    return Err("D-Bus 字典签名缺少 '}'".into());
                }
                Ok(i + 1)
            }
            c => Err(format!("非法 D-Bus 签名字符: {}", c as char)),
        }
    }

    // ---------- Message Envelope ----------

    #[derive(Debug, Clone)]
    #[allow(dead_code)]
    pub struct Message {
        pub msg_type: u8,
        pub serial: u32,
        pub path: Option<String>,
        pub interface: Option<String>,
        pub member: Option<String>,
        pub error_name: Option<String>,
        pub reply_serial: Option<u32>,
        pub destination: Option<String>,
        pub sender: Option<String>,
        pub signature: String,
        pub body: Vec<Value>,
    }

    pub struct CallSpec<'a> {
        pub dest: &'a str,
        pub path: &'a str,
        pub interface: &'a str,
        pub member: &'a str,
        pub signature: &'a str,
        pub body: &'a [u8],
        pub fds: &'a [RawFd],
    }

    pub fn build_message(
        msg_type: u8,
        serial: u32,
        fields: &[(u8, FieldValue<'_>)],
        body: &[u8],
    ) -> Vec<u8> {
        let mut enc = Encoder::new();
        enc.write_u8(b'l');
        enc.write_u8(msg_type);
        enc.write_u8(0); // flags
        enc.write_u8(1); // protocol version
        enc.write_u32(body.len() as u32);
        enc.write_u32(serial);

        enc.write_array(8, |arr| {
            for (code, val) in fields {
                arr.write_struct(|s| {
                    s.write_u8(*code);
                    match val {
                        FieldValue::ObjectPath(p) => {
                            s.write_signature("o");
                            s.write_object_path(p);
                        }
                        FieldValue::Str(st) => {
                            s.write_signature("s");
                            s.write_str(st);
                        }
                        FieldValue::Signature(sg) => {
                            s.write_signature("g");
                            s.write_signature(sg);
                        }
                        FieldValue::U32(u) => {
                            s.write_signature("u");
                            s.write_u32(*u);
                        }
                    }
                });
            }
        });
        enc.align(8);
        let mut raw = enc.into_bytes();
        raw.extend_from_slice(body);
        raw
    }

    pub enum FieldValue<'a> {
        ObjectPath(&'a str),
        Str(&'a str),
        Signature(&'a str),
        U32(u32),
    }

    // ---------- Unix Connection & SASL Handshake ----------

    pub struct DbusConnection {
        stream: UnixStream,
        next_serial: u32,
        pub unique_name: String,
        pub unix_fd_supported: bool,
        buffered_signals: VecDeque<Message>,
    }

    #[cfg(target_os = "linux")]
    fn verify_peer_same_uid(stream: &UnixStream) -> Result<(), String> {
        let mut cred: libc::ucred = unsafe { std::mem::zeroed() };
        let mut len = std::mem::size_of::<libc::ucred>() as libc::socklen_t;
        // SAFETY: Valid Unix socket fd and properly sized `ucred` output buffer.
        let rc = unsafe {
            libc::getsockopt(
                stream.as_raw_fd(),
                libc::SOL_SOCKET,
                libc::SO_PEERCRED,
                &mut cred as *mut libc::ucred as *mut libc::c_void,
                &mut len,
            )
        };
        if rc != 0 {
            return Err(format!(
                "无法校验 D-Bus 对端凭据 (SO_PEERCRED): {}",
                std::io::Error::last_os_error()
            ));
        }
        // SAFETY: geteuid() is always safe on Linux.
        let euid = unsafe { libc::geteuid() };
        if cred.uid != euid {
            return Err(format!(
                "已拒绝异属主 D-Bus 守护进程连接 (peer uid={} != euid={euid})",
                cred.uid
            ));
        }
        Ok(())
    }

    impl DbusConnection {
        pub fn connect_endpoint(
            endpoint: &BusEndpoint,
            negotiate_unix_fd: bool,
        ) -> Result<Self, String> {
            let stream = match endpoint {
                BusEndpoint::Path(p) => UnixStream::connect(p)
                    .map_err(|e| format!("无法连接 D-Bus 套接字 {}: {e}", p.display()))?,
                #[cfg(target_os = "linux")]
                BusEndpoint::Abstract(name) => {
                    use std::os::linux::net::SocketAddrExt;
                    let addr = std::os::unix::net::SocketAddr::from_abstract_name(name)
                        .map_err(|e| format!("无效 D-Bus 抽象套接字地址: {e}"))?;
                    UnixStream::connect_addr(&addr)
                        .map_err(|e| format!("无法连接 D-Bus 抽象套接字: {e}"))?
                }
            };
            #[cfg(target_os = "linux")]
            verify_peer_same_uid(&stream)?;
            stream
                .set_read_timeout(Some(DBUS_IO_TIMEOUT))
                .map_err(|e| e.to_string())?;
            stream
                .set_write_timeout(Some(DBUS_IO_TIMEOUT))
                .map_err(|e| e.to_string())?;

            let mut conn = Self {
                stream,
                next_serial: 1,
                unique_name: String::new(),
                unix_fd_supported: false,
                buffered_signals: VecDeque::new(),
            };
            conn.sasl_authenticate(negotiate_unix_fd)?;
            let hello_reply = conn.call(CallSpec {
                dest: "org.freedesktop.DBus",
                path: "/org/freedesktop/DBus",
                interface: "org.freedesktop.DBus",
                member: "Hello",
                signature: "",
                body: &[],
                fds: &[],
            })?;
            conn.unique_name = hello_reply
                .body
                .first()
                .and_then(Value::as_str)
                .ok_or_else(|| "D-Bus Hello 未返回唯一总线名".to_string())?
                .to_string();
            Ok(conn)
        }

        pub fn connect_session(negotiate_unix_fd: bool) -> Result<Self, String> {
            let endpoints = detect_session_bus_endpoints();
            if endpoints.is_empty() {
                return Err(
                    "当前会话无可用的 D-Bus Session Bus（轻量桌面或 headless 会话未启动 Secret Service / Portal）"
                        .into(),
                );
            }
            let mut last_err = String::new();
            for ep in &endpoints {
                match Self::connect_endpoint(ep, negotiate_unix_fd) {
                    Ok(c) => return Ok(c),
                    Err(e) => last_err = e,
                }
            }
            Err(last_err)
        }

        fn read_sasl_line(&mut self) -> Result<String, String> {
            let mut line = Vec::with_capacity(64);
            let mut b = [0u8; 1];
            loop {
                self.stream
                    .read_exact(&mut b)
                    .map_err(|e| format!("D-Bus SASL 读取失败: {e}"))?;
                line.push(b[0]);
                if line.len() > 4096 {
                    return Err("D-Bus SASL 响应过长".into());
                }
                if line.ends_with(b"\r\n") {
                    line.truncate(line.len() - 2);
                    return String::from_utf8(line)
                        .map_err(|e| format!("D-Bus SASL UTF-8 错误: {e}"));
                }
            }
        }

        fn sasl_authenticate(&mut self, negotiate_unix_fd: bool) -> Result<(), String> {
            // SAFETY: geteuid() is always safe on Unix.
            let uid_str = unsafe { libc::geteuid() }.to_string();
            let uid_hex: String = uid_str
                .as_bytes()
                .iter()
                .map(|b| format!("{b:02x}"))
                .collect();
            let auth_cmd = format!("\0AUTH EXTERNAL {uid_hex}\r\n");
            self.stream
                .write_all(auth_cmd.as_bytes())
                .map_err(|e| format!("D-Bus AUTH EXTERNAL 发送失败: {e}"))?;
            let resp = self.read_sasl_line()?;
            if !resp.starts_with("OK ") {
                return Err(format!("D-Bus EXTERNAL 鉴权被拒绝: {resp}"));
            }
            if negotiate_unix_fd {
                self.stream
                    .write_all(b"NEGOTIATE_UNIX_FD\r\n")
                    .map_err(|e| format!("D-Bus NEGOTIATE_UNIX_FD 发送失败: {e}"))?;
                let fd_resp = self.read_sasl_line()?;
                self.unix_fd_supported = fd_resp == "AGREE_UNIX_FD";
            }
            self.stream
                .write_all(b"BEGIN\r\n")
                .map_err(|e| format!("D-Bus BEGIN 发送失败: {e}"))?;
            Ok(())
        }

        fn send_raw(&mut self, bytes: &[u8], fds: &[RawFd]) -> Result<(), String> {
            if fds.is_empty() {
                return self
                    .stream
                    .write_all(bytes)
                    .map_err(|e| format!("D-Bus 发送失败: {e}"));
            }
            if !self.unix_fd_supported {
                return Err("D-Bus 服务端不支持 UNIX FD 传递 (SCM_RIGHTS)".into());
            }
            let raw_sock = self.stream.as_raw_fd();
            // Send first byte alongside SCM_RIGHTS control message, then write remaining bytes.
            let mut first = [bytes[0]];
            let mut iov = libc::iovec {
                iov_base: first.as_mut_ptr() as *mut libc::c_void,
                iov_len: 1,
            };
            let fd_bytes_len = std::mem::size_of_val(fds);
            // SAFETY: CMSG_SPACE computes aligned control buffer size for `fds`.
            let cmsg_space = unsafe { libc::CMSG_SPACE(fd_bytes_len as u32) as usize };
            // Word-aligned backing buffer guarantees `align_of::<libc::cmsghdr>()` alignment.
            let cmsg_words = cmsg_space.div_ceil(std::mem::size_of::<usize>());
            let mut cmsg_buf = vec![0usize; cmsg_words];

            // SAFETY: Valid msghdr referencing live iov and aligned cmsg_buf with valid fds.
            unsafe {
                let mut msg: libc::msghdr = std::mem::zeroed();
                msg.msg_iov = &mut iov;
                msg.msg_iovlen = 1;
                msg.msg_control = cmsg_buf.as_mut_ptr() as *mut libc::c_void;
                msg.msg_controllen = cmsg_space as _;

                let cmsg = libc::CMSG_FIRSTHDR(&msg);
                if cmsg.is_null() {
                    return Err("构造 SCM_RIGHTS 控制消息失败".into());
                }
                (*cmsg).cmsg_level = libc::SOL_SOCKET;
                (*cmsg).cmsg_type = libc::SCM_RIGHTS;
                (*cmsg).cmsg_len = libc::CMSG_LEN(fd_bytes_len as u32) as _;
                let data_ptr = libc::CMSG_DATA(cmsg);
                std::ptr::copy_nonoverlapping(fds.as_ptr() as *const u8, data_ptr, fd_bytes_len);

                let sent = libc::sendmsg(raw_sock, &msg, libc::MSG_NOSIGNAL);
                if sent <= 0 {
                    return Err(format!(
                        "D-Bus sendmsg(SCM_RIGHTS) 失败: {}",
                        std::io::Error::last_os_error()
                    ));
                }
            }
            if bytes.len() > 1 {
                self.stream
                    .write_all(&bytes[1..])
                    .map_err(|e| format!("D-Bus 后续载荷发送失败: {e}"))?;
            }
            Ok(())
        }

        pub fn read_message(&mut self) -> Result<Message, String> {
            let mut fixed = [0u8; 16];
            self.stream
                .read_exact(&mut fixed)
                .map_err(|e| format!("D-Bus 读取消息头失败: {e}"))?;
            let le = match fixed[0] {
                b'l' => true,
                b'B' => false,
                other => return Err(format!("无效 D-Bus 字节序标记: {other}")),
            };
            let msg_type = fixed[1];
            let body_len = if le {
                u32::from_le_bytes(fixed[4..8].try_into().unwrap())
            } else {
                u32::from_be_bytes(fixed[4..8].try_into().unwrap())
            } as usize;
            let serial = if le {
                u32::from_le_bytes(fixed[8..12].try_into().unwrap())
            } else {
                u32::from_be_bytes(fixed[8..12].try_into().unwrap())
            };
            let fields_len = if le {
                u32::from_le_bytes(fixed[12..16].try_into().unwrap())
            } else {
                u32::from_be_bytes(fixed[12..16].try_into().unwrap())
            } as usize;

            let hdr_unpadded = 16usize
                .checked_add(fields_len)
                .ok_or_else(|| "D-Bus 消息头长度溢出".to_string())?;
            let hdr_pad = (8 - (hdr_unpadded % 8)) % 8;
            let total_rem = fields_len
                .checked_add(hdr_pad)
                .and_then(|v| v.checked_add(body_len))
                .ok_or_else(|| "D-Bus 消息总长度溢出".to_string())?;
            if total_rem > MAX_MSG_BYTES {
                return Err(format!("D-Bus 消息过大 ({total_rem} bytes)"));
            }

            let mut full = Vec::with_capacity(16 + total_rem);
            full.extend_from_slice(&fixed);
            full.resize(16 + total_rem, 0);
            self.stream
                .read_exact(&mut full[16..])
                .map_err(|e| format!("D-Bus 读取消息体失败: {e}"))?;

            let mut dec = Decoder::new_at(&full[..hdr_unpadded], 12, le);
            let fields_val = dec.read_type("a(yv)")?;

            let mut path = None;
            let mut interface = None;
            let mut member = None;
            let mut error_name = None;
            let mut reply_serial = None;
            let mut destination = None;
            let mut sender = None;
            let mut signature = String::new();

            if let Value::Array(entries) = fields_val {
                for entry in entries {
                    if let Value::Struct(mut pair) = entry
                        && pair.len() == 2
                    {
                        let val = pair.pop().unwrap().into_variant_inner();
                        let code = match pair.pop().unwrap() {
                            Value::Byte(b) => b,
                            _ => continue,
                        };
                        match code {
                            HDR_PATH => path = val.as_str().map(str::to_string),
                            HDR_INTERFACE => interface = val.as_str().map(str::to_string),
                            HDR_MEMBER => member = val.as_str().map(str::to_string),
                            HDR_ERROR_NAME => error_name = val.as_str().map(str::to_string),
                            HDR_REPLY_SERIAL => reply_serial = val.as_u32(),
                            HDR_DESTINATION => destination = val.as_str().map(str::to_string),
                            HDR_SENDER => sender = val.as_str().map(str::to_string),
                            HDR_SIGNATURE => {
                                if let Some(s) = val.as_str() {
                                    signature = s.to_string();
                                }
                            }
                            _ => {}
                        }
                    }
                }
            }

            let body_start = hdr_unpadded + hdr_pad;
            let body = if !signature.is_empty() && body_len > 0 {
                let mut bdec = Decoder::new(&full[body_start..body_start + body_len], le);
                bdec.read_sig_values(&signature)?
            } else {
                Vec::new()
            };

            Ok(Message {
                msg_type,
                serial,
                path,
                interface,
                member,
                error_name,
                reply_serial,
                destination,
                sender,
                signature,
                body,
            })
        }

        pub fn call(&mut self, spec: CallSpec<'_>) -> Result<Message, String> {
            let serial = self.next_serial;
            self.next_serial = self.next_serial.wrapping_add(1).max(1);

            let mut fields = vec![
                (HDR_PATH, FieldValue::ObjectPath(spec.path)),
                (HDR_INTERFACE, FieldValue::Str(spec.interface)),
                (HDR_MEMBER, FieldValue::Str(spec.member)),
                (HDR_DESTINATION, FieldValue::Str(spec.dest)),
            ];
            if !spec.signature.is_empty() {
                fields.push((HDR_SIGNATURE, FieldValue::Signature(spec.signature)));
            }
            if !spec.fds.is_empty() {
                fields.push((HDR_UNIX_FDS, FieldValue::U32(spec.fds.len() as u32)));
            }

            let raw = build_message(MSG_METHOD_CALL, serial, &fields, spec.body);
            self.send_raw(&raw, spec.fds)?;

            let deadline = Instant::now() + DBUS_IO_TIMEOUT;
            while Instant::now() < deadline {
                let msg = self.read_message()?;
                if msg.reply_serial == Some(serial) {
                    if msg.msg_type == MSG_METHOD_RETURN {
                        return Ok(msg);
                    }
                    if msg.msg_type == MSG_ERROR {
                        let name = msg
                            .error_name
                            .unwrap_or_else(|| "org.freedesktop.DBus.Error.Failed".into());
                        let detail = msg
                            .body
                            .first()
                            .and_then(Value::as_str)
                            .unwrap_or("")
                            .to_string();
                        return Err(if detail.is_empty() {
                            name
                        } else {
                            format!("{name}: {detail}")
                        });
                    }
                } else if msg.msg_type == MSG_SIGNAL {
                    // Buffer signals arriving BEFORE METHOD_RETURN (e.g. fast Portal Request.Response)
                    // so wait_for_signal() never misses an early response!
                    if self.buffered_signals.len() >= MAX_BUFFERED_SIGNALS {
                        self.buffered_signals.pop_front();
                    }
                    self.buffered_signals.push_back(msg);
                }
            }
            Err("D-Bus 方法调用超时".into())
        }

        pub fn wait_for_signal(
            &mut self,
            expected_paths: &[&str],
            interface: &str,
            member: &str,
            timeout: Duration,
        ) -> Result<Message, String> {
            let matches = |msg: &Message| -> bool {
                msg.msg_type == MSG_SIGNAL
                    && msg.interface.as_deref() == Some(interface)
                    && msg.member.as_deref() == Some(member)
                    && msg
                        .path
                        .as_deref()
                        .is_some_and(|p| expected_paths.contains(&p))
            };

            // Drain any early signal already buffered during the preceding call()!
            if let Some(idx) = self.buffered_signals.iter().position(matches) {
                return Ok(self.buffered_signals.remove(idx).unwrap());
            }

            let deadline = Instant::now() + timeout;
            while Instant::now() < deadline {
                let rem = deadline.saturating_duration_since(Instant::now());
                let _ = self
                    .stream
                    .set_read_timeout(Some(rem.max(Duration::from_millis(50))));
                let msg = self.read_message()?;
                if matches(&msg) {
                    let _ = self.stream.set_read_timeout(Some(DBUS_IO_TIMEOUT));
                    return Ok(msg);
                }
                if msg.msg_type == MSG_SIGNAL {
                    if self.buffered_signals.len() >= MAX_BUFFERED_SIGNALS {
                        self.buffered_signals.pop_front();
                    }
                    self.buffered_signals.push_back(msg);
                }
            }
            let _ = self.stream.set_read_timeout(Some(DBUS_IO_TIMEOUT));
            Err("等待 D-Bus Portal Response 信号超时".into())
        }
    }

    pub fn extract_secrets_map(val: &Value) -> HashMap<String, Vec<u8>> {
        let mut out = HashMap::new();
        if let Some(entries) = val.as_array() {
            for e in entries {
                if let Value::DictEntry(k, v) = e
                    && let Some(item_path) = k.as_str()
                    && let Some(fields) = v.as_struct()
                    && fields.len() >= 3
                    && let Some(secret_bytes) = fields[2].as_bytes()
                {
                    out.insert(item_path.to_string(), secret_bytes.to_vec());
                }
            }
        }
        out
    }
}

// ============================================================================
// Backend 1: Native Linux Secret Service (`org.freedesktop.secrets`)
// ============================================================================

#[cfg(unix)]
mod secret_service {
    #[cfg(test)]
    use super::dbus_wire::BusEndpoint;
    use super::dbus_wire::{CallSpec, DbusConnection, Encoder, Value, extract_secrets_map};

    const DEST: &str = "org.freedesktop.secrets";
    const SERVICE_PATH: &str = "/org/freedesktop/secrets";
    const DEFAULT_COLLECTION: &str = "/org/freedesktop/secrets/aliases/default";
    const IFACE_SERVICE: &str = "org.freedesktop.Secret.Service";
    const IFACE_COLLECTION: &str = "org.freedesktop.Secret.Collection";
    const IFACE_ITEM: &str = "org.freedesktop.Secret.Item";
    const IFACE_SESSION: &str = "org.freedesktop.Secret.Session";

    pub struct SecretServiceClient {
        conn: DbusConnection,
        session_path: String,
    }

    impl SecretServiceClient {
        pub fn connect_session() -> Result<Self, String> {
            let conn = DbusConnection::connect_session(false)?;
            Self::from_connection(conn)
        }

        #[cfg(test)]
        pub fn connect_endpoint(ep: &BusEndpoint) -> Result<Self, String> {
            let conn = DbusConnection::connect_endpoint(ep, false)?;
            Self::from_connection(conn)
        }

        fn from_connection(mut conn: DbusConnection) -> Result<Self, String> {
            let mut body = Encoder::new();
            body.write_str("plain");
            body.write_variant_str("");
            let reply = conn.call(CallSpec {
                dest: DEST,
                path: SERVICE_PATH,
                interface: IFACE_SERVICE,
                member: "OpenSession",
                signature: "sv",
                body: &body.into_bytes(),
                fds: &[],
            })?;
            let session_path = reply
                .body
                .get(1)
                .and_then(Value::as_str)
                .filter(|s| !s.is_empty() && *s != "/")
                .ok_or_else(|| "org.freedesktop.secrets.OpenSession 未返回会话路径".to_string())?
                .to_string();
            Ok(Self { conn, session_path })
        }

        fn unlock_paths(&mut self, paths: &[&str]) -> Result<Vec<String>, String> {
            let mut body = Encoder::new();
            body.write_object_path_array(paths);
            let reply = self.conn.call(CallSpec {
                dest: DEST,
                path: SERVICE_PATH,
                interface: IFACE_SERVICE,
                member: "Unlock",
                signature: "ao",
                body: &body.into_bytes(),
                fds: &[],
            })?;
            let prompt = reply.body.get(1).and_then(Value::as_str).unwrap_or("/");
            if prompt != "/" {
                return Err(
                    "系统钥匙串已锁定，需要交互式解锁（请先解锁 gnome-keyring / kwallet）".into(),
                );
            }
            let unlocked = reply
                .body
                .first()
                .and_then(Value::as_array)
                .map(|arr| {
                    arr.iter()
                        .filter_map(Value::as_str)
                        .map(str::to_string)
                        .collect()
                })
                .unwrap_or_default();
            Ok(unlocked)
        }

        fn search_items(&mut self, key: &str) -> Result<(Vec<String>, Vec<String>), String> {
            let mut body = Encoder::new();
            body.write_str_dict(&[("app", "lumacinema"), ("key", key)]);
            let reply = self.conn.call(CallSpec {
                dest: DEST,
                path: SERVICE_PATH,
                interface: IFACE_SERVICE,
                member: "SearchItems",
                signature: "a{ss}",
                body: &body.into_bytes(),
                fds: &[],
            })?;
            let extract_paths = |idx: usize| -> Vec<String> {
                reply
                    .body
                    .get(idx)
                    .and_then(Value::as_array)
                    .map(|arr| {
                        arr.iter()
                            .filter_map(Value::as_str)
                            .map(str::to_string)
                            .collect()
                    })
                    .unwrap_or_default()
            };
            Ok((extract_paths(0), extract_paths(1)))
        }

        pub fn store(&mut self, key: &str, secret: &str) -> Result<(), String> {
            let _ = self.unlock_paths(&[DEFAULT_COLLECTION])?;

            // CreateItem(a{sv} properties, (oayays) secret, b replace) -> (o item, o prompt)
            let mut body = Encoder::new();
            body.write_array(8, |arr| {
                arr.write_struct(|e| {
                    e.write_str("org.freedesktop.Secret.Item.Label");
                    e.write_variant_str("LumaCinema Remote Source Credential");
                });
                arr.write_struct(|e| {
                    e.write_str("org.freedesktop.Secret.Item.Attributes");
                    e.write_variant_str_dict(&[("app", "lumacinema"), ("key", key)]);
                });
            });
            body.write_struct(|s| {
                s.write_object_path(&self.session_path);
                s.write_byte_array(&[]); // plain algorithm has empty parameters
                s.write_byte_array(secret.as_bytes());
                s.write_str("text/plain");
            });
            body.write_bool(true); // replace existing matching item

            let reply = self.conn.call(CallSpec {
                dest: DEST,
                path: DEFAULT_COLLECTION,
                interface: IFACE_COLLECTION,
                member: "CreateItem",
                signature: "a{sv}(oayays)b",
                body: &body.into_bytes(),
                fds: &[],
            })?;
            let prompt = reply.body.get(1).and_then(Value::as_str).unwrap_or("/");
            if prompt != "/" {
                return Err(
                    "系统钥匙串写入需要交互式授权，请先解锁 gnome-keyring / kwallet".into(),
                );
            }
            Ok(())
        }

        pub fn lookup(&mut self, key: &str) -> Result<Option<String>, String> {
            let (mut unlocked, locked) = self.search_items(key)?;
            if unlocked.is_empty() && !locked.is_empty() {
                let refs: Vec<&str> = locked.iter().map(String::as_str).collect();
                unlocked = self.unlock_paths(&refs)?;
            }
            let Some(item_path) = unlocked.first() else {
                return Ok(None);
            };
            let mut body = Encoder::new();
            body.write_object_path_array(&[item_path.as_str()]);
            body.write_object_path(&self.session_path);
            let reply = self.conn.call(CallSpec {
                dest: DEST,
                path: SERVICE_PATH,
                interface: IFACE_SERVICE,
                member: "GetSecrets",
                signature: "aoo",
                body: &body.into_bytes(),
                fds: &[],
            })?;
            let Some(map_val) = reply.body.first() else {
                return Ok(None);
            };
            let map = extract_secrets_map(map_val);
            let Some(raw) = map.get(item_path) else {
                return Ok(None);
            };
            let text = String::from_utf8(raw.clone())
                .map_err(|e| format!("Secret Service 返回非 UTF-8 密钥: {e}"))?;
            if text.is_empty() {
                Ok(None)
            } else {
                Ok(Some(text))
            }
        }

        pub fn delete(&mut self, key: &str) -> Result<(), String> {
            let (mut unlocked, locked) = self.search_items(key)?;
            if !locked.is_empty() {
                let refs: Vec<&str> = locked.iter().map(String::as_str).collect();
                if let Ok(newly) = self.unlock_paths(&refs) {
                    unlocked.extend(newly);
                }
            }
            for item_path in unlocked {
                let _ = self.conn.call(CallSpec {
                    dest: DEST,
                    path: &item_path,
                    interface: IFACE_ITEM,
                    member: "Delete",
                    signature: "",
                    body: &[],
                    fds: &[],
                });
            }
            Ok(())
        }
    }

    impl Drop for SecretServiceClient {
        fn drop(&mut self) {
            let _ = self.conn.call(CallSpec {
                dest: DEST,
                path: &self.session_path,
                interface: IFACE_SESSION,
                member: "Close",
                signature: "",
                body: &[],
                fds: &[],
            });
        }
    }
}

// ============================================================================
// Backend 2: XDG Desktop Portal Secret (`org.freedesktop.portal.Secret`)
// + Authenticated ChaCha20-Poly1305 Local Vault (`portal-secrets.v1.enc`)
// ============================================================================

#[cfg(unix)]
mod portal_secret {
    use super::crypto::{chacha20_poly1305_decrypt, chacha20_poly1305_encrypt, derive_vault_key};
    #[cfg(test)]
    use super::dbus_wire::BusEndpoint;
    use super::dbus_wire::{CallSpec, DbusConnection, Encoder, Value};
    use super::{PORTAL_VAULT_AAD, PORTAL_VAULT_FILE, PORTAL_VAULT_MAGIC};
    use std::collections::HashMap;
    use std::io::{Read, Write};
    use std::os::fd::FromRawFd;
    use std::path::{Path, PathBuf};
    use std::time::Duration;

    const PORTAL_DEST: &str = "org.freedesktop.portal.Desktop";
    const PORTAL_PATH: &str = "/org/freedesktop/portal/desktop";
    const PORTAL_SECRET_IFACE: &str = "org.freedesktop.portal.Secret";
    const PORTAL_REQUEST_IFACE: &str = "org.freedesktop.portal.Request";

    pub fn default_vault_path() -> PathBuf {
        let base = std::env::var("XDG_DATA_HOME")
            .ok()
            .filter(|v| !v.trim().is_empty())
            .map(|d| PathBuf::from(d).join("lumacinema"))
            .unwrap_or_else(|| {
                std::env::var("HOME")
                    .map(|h| PathBuf::from(h).join(".local/share/lumacinema"))
                    .unwrap_or_else(|_| PathBuf::from(".lumacinema"))
            });
        base.join(PORTAL_VAULT_FILE)
    }

    pub fn retrieve_portal_master_secret_from_conn(
        conn: &mut DbusConnection,
    ) -> Result<Vec<u8>, String> {
        if !conn.unix_fd_supported {
            return Err(
                "D-Bus 会话不支持 UNIX_FD 传递，无法调用 org.freedesktop.portal.Secret".into(),
            );
        }

        let mut token_bytes = [0u8; 8];
        getrandom::fill(&mut token_bytes)
            .map_err(|e| format!("CSPRNG 生成 Portal handle_token 失败: {e}"))?;
        let token_hex: String = token_bytes.iter().map(|b| format!("{b:02x}")).collect();
        let handle_token = format!("luma_{token_hex}");

        let sender_sanitized = conn.unique_name.trim_start_matches(':').replace('.', "_");
        let predicted_req_path =
            format!("/org/freedesktop/portal/desktop/request/{sender_sanitized}/{handle_token}");

        // Subscribe to Request.Response BEFORE calling RetrieveSecret to prevent signal race.
        let match_rule = format!(
            "type='signal',interface='{PORTAL_REQUEST_IFACE}',member='Response',path='{predicted_req_path}'"
        );
        let mut match_body = Encoder::new();
        match_body.write_str(&match_rule);
        let _ = conn.call(CallSpec {
            dest: "org.freedesktop.DBus",
            path: "/org/freedesktop/DBus",
            interface: "org.freedesktop.DBus",
            member: "AddMatch",
            signature: "s",
            body: &match_body.into_bytes(),
            fds: &[],
        });

        // Create pipe for Portal Secret write-back
        let mut pipe_fds = [-1i32; 2];
        // SAFETY: pipe2 initializes two valid file descriptors on success.
        let rc = unsafe { libc::pipe2(pipe_fds.as_mut_ptr(), libc::O_CLOEXEC) };
        if rc != 0 {
            return Err(format!(
                "创建 Portal Secret 管道失败: {}",
                std::io::Error::last_os_error()
            ));
        }
        // SAFETY: Ownership of pipe_fds[0] transfers immediately to File RAII handle.
        let mut read_file = unsafe { std::fs::File::from_raw_fd(pipe_fds[0]) };
        let write_fd = pipe_fds[1];

        let mut req_body = Encoder::new();
        req_body.write_u32(0); // UNIX FD index 0 in SCM_RIGHTS
        req_body.write_array(8, |arr| {
            arr.write_struct(|e| {
                e.write_str("handle_token");
                e.write_variant_str(&handle_token);
            });
        });

        let call_res = conn.call(CallSpec {
            dest: PORTAL_DEST,
            path: PORTAL_PATH,
            interface: PORTAL_SECRET_IFACE,
            member: "RetrieveSecret",
            signature: "ha{sv}",
            body: &req_body.into_bytes(),
            fds: &[write_fd],
        });
        // Close our copy of the write end IMMEDIATELY so read_to_end hits EOF once the portal writes & closes its copy.
        // SAFETY: write_fd is a valid pipe fd owned exclusively here.
        unsafe {
            libc::close(write_fd);
        }

        let reply = call_res?;
        let actual_req_path = reply
            .body
            .first()
            .and_then(Value::as_str)
            .unwrap_or(&predicted_req_path)
            .to_string();

        let expected: Vec<&str> = if actual_req_path == predicted_req_path {
            vec![predicted_req_path.as_str()]
        } else {
            vec![predicted_req_path.as_str(), actual_req_path.as_str()]
        };

        let sig = conn.wait_for_signal(
            &expected,
            PORTAL_REQUEST_IFACE,
            "Response",
            Duration::from_millis(2000),
        )?;
        let resp_code = sig.body.first().and_then(Value::as_u32).unwrap_or(2);
        if resp_code != 0 {
            return Err(format!(
                "org.freedesktop.portal.Secret.RetrieveSecret 返回非零状态 ({resp_code})"
            ));
        }

        let mut secret = Vec::new();
        let mut limited = (&mut read_file).take(512);
        limited
            .read_to_end(&mut secret)
            .map_err(|e| format!("读取 Portal Secret 管道失败: {e}"))?;
        if secret.len() < 16 {
            return Err(format!(
                "Portal Secret 返回密钥长度不足 ({} bytes)",
                secret.len()
            ));
        }
        Ok(secret)
    }

    pub fn retrieve_portal_master_secret() -> Result<Vec<u8>, String> {
        let mut conn = DbusConnection::connect_session(true)?;
        retrieve_portal_master_secret_from_conn(&mut conn)
    }

    #[cfg(test)]
    pub fn retrieve_portal_master_secret_from_endpoint(
        ep: &BusEndpoint,
    ) -> Result<Vec<u8>, String> {
        let mut conn = DbusConnection::connect_endpoint(ep, true)?;
        retrieve_portal_master_secret_from_conn(&mut conn)
    }

    /// Encrypted key-value vault authenticated with RFC 8439 ChaCha20-Poly1305 using the
    /// per-app master secret returned by `org.freedesktop.portal.Secret`.
    pub struct PortalEncryptedVault {
        vault_path: PathBuf,
        key: [u8; 32],
    }

    impl PortalEncryptedVault {
        pub fn new(vault_path: PathBuf, master_secret: &[u8]) -> Self {
            Self {
                vault_path,
                key: derive_vault_key(master_secret),
            }
        }

        pub fn load_map(&self) -> Result<HashMap<String, String>, String> {
            if !self.vault_path.exists() {
                return Ok(HashMap::new());
            }
            let raw = std::fs::read(&self.vault_path)
                .map_err(|e| format!("读取 Portal 密钥保险库失败: {e}"))?;
            // Format: MAGIC(8) || NONCE(12) || TAG(16) || CIPHERTEXT(n)
            if raw.len() < 8 + 12 + 16 || &raw[0..8] != PORTAL_VAULT_MAGIC {
                return Err("Portal 密钥保险库格式无效或版本不匹配".into());
            }
            let nonce: [u8; 12] = raw[8..20].try_into().unwrap();
            let tag: [u8; 16] = raw[20..36].try_into().unwrap();
            let ct = &raw[36..];
            let pt = chacha20_poly1305_decrypt(&self.key, &nonce, PORTAL_VAULT_AAD, ct, &tag)?;
            serde_json::from_slice(&pt).map_err(|e| format!("Portal 密钥保险库 JSON 解析失败: {e}"))
        }

        pub fn save_map(&self, map: &HashMap<String, String>) -> Result<(), String> {
            if let Some(parent) = self.vault_path.parent() {
                std::fs::create_dir_all(parent)
                    .map_err(|e| format!("创建密钥保险库目录失败: {e}"))?;
                use std::os::unix::fs::PermissionsExt;
                let _ = std::fs::set_permissions(parent, std::fs::Permissions::from_mode(0o700));
            }
            let pt = serde_json::to_vec(map)
                .map_err(|e| format!("序列化 Portal 密钥保险库失败: {e}"))?;
            let mut nonce = [0u8; 12];
            getrandom::fill(&mut nonce).map_err(|e| format!("生成随机 Nonce 失败: {e}"))?;
            let (ct, tag) = chacha20_poly1305_encrypt(&self.key, &nonce, PORTAL_VAULT_AAD, &pt);

            let mut blob = Vec::with_capacity(8 + 12 + 16 + ct.len());
            blob.extend_from_slice(PORTAL_VAULT_MAGIC);
            blob.extend_from_slice(&nonce);
            blob.extend_from_slice(&tag);
            blob.extend_from_slice(&ct);

            let mut rand_suffix = [0u8; 8];
            getrandom::fill(&mut rand_suffix)
                .map_err(|e| format!("生成临时文件随机后缀失败: {e}"))?;
            let suffix_hex: String = rand_suffix.iter().map(|b| format!("{b:02x}")).collect();
            let tmp_path = self
                .vault_path
                .with_extension(format!("tmp.{}.{suffix_hex}", std::process::id()));
            use std::os::unix::fs::OpenOptionsExt;
            let mut opts = std::fs::OpenOptions::new();
            opts.write(true).create_new(true).mode(0o600);
            let res = opts.open(&tmp_path).and_then(|mut f| {
                f.write_all(&blob)?;
                f.sync_all()?;
                std::fs::rename(&tmp_path, &self.vault_path)
            });
            if let Err(e) = res {
                let _ = std::fs::remove_file(&tmp_path);
                return Err(format!("写入 Portal 密钥保险库失败: {e}"));
            }
            Ok(())
        }

        pub fn store(&self, key: &str, secret: &str) -> Result<(), String> {
            let mut map = self.load_map()?;
            map.insert(key.to_string(), secret.to_string());
            self.save_map(&map)
        }

        pub fn lookup(&self, key: &str) -> Result<Option<String>, String> {
            let map = self.load_map()?;
            Ok(map.get(key).cloned())
        }

        pub fn delete(&self, key: &str) -> Result<(), String> {
            if !self.vault_path.exists() {
                return Ok(());
            }
            let mut map = self.load_map()?;
            if map.remove(key).is_some() {
                self.save_map(&map)?;
            }
            Ok(())
        }

        #[allow(dead_code)]
        pub fn path(&self) -> &Path {
            &self.vault_path
        }
    }
}

// ============================================================================
// Orchestrated SystemSecretStore (Secret Service <-> Portal Secret <-> Graceful Fallback)
// ============================================================================

/// Native Linux credential store using direct D-Bus v1 (`org.freedesktop.secrets`)
/// and XDG Desktop Portal Secret (`org.freedesktop.portal.Secret` + encrypted vault
/// inside Flatpak or as fallback), with zero `secret-tool` CLI dependency and an
/// in-process read cache.
#[cfg_attr(test, allow(dead_code))]
pub struct SystemSecretStore {
    cache: Mutex<HashMap<String, String>>,
    #[cfg(unix)]
    portal_master_secret: Mutex<Option<Vec<u8>>>,
    #[cfg(unix)]
    vault_io_lock: Mutex<()>,
    vault_path: PathBuf,
}

#[cfg_attr(test, allow(dead_code))]
impl SystemSecretStore {
    pub fn new() -> Self {
        #[cfg(unix)]
        let vault_path = portal_secret::default_vault_path();
        #[cfg(not(unix))]
        let vault_path = PathBuf::from(PORTAL_VAULT_FILE);
        Self {
            cache: Mutex::new(HashMap::new()),
            #[cfg(unix)]
            portal_master_secret: Mutex::new(None),
            #[cfg(unix)]
            vault_io_lock: Mutex::new(()),
            vault_path,
        }
    }

    fn disabled_by_env() -> bool {
        std::env::var("LUMA_DISABLE_KEYRING")
            .is_ok_and(|v| v == "1" || v.eq_ignore_ascii_case("true"))
    }

    #[cfg(unix)]
    fn get_or_fetch_portal_vault(&self) -> Result<portal_secret::PortalEncryptedVault, String> {
        let mut guard = self
            .portal_master_secret
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        if let Some(ref master) = *guard {
            return Ok(portal_secret::PortalEncryptedVault::new(
                self.vault_path.clone(),
                master,
            ));
        }
        let master = portal_secret::retrieve_portal_master_secret()?;
        let vault = portal_secret::PortalEncryptedVault::new(self.vault_path.clone(), &master);
        *guard = Some(master);
        Ok(vault)
    }

    #[cfg(unix)]
    fn store_via_native(&self, key: &str, secret: &str) -> Result<(), String> {
        let mut client = secret_service::SecretServiceClient::connect_session()?;
        client.store(key, secret)
    }

    #[cfg(unix)]
    fn lookup_via_native(&self, key: &str) -> Result<Option<String>, String> {
        let mut client = secret_service::SecretServiceClient::connect_session()?;
        client.lookup(key)
    }

    #[cfg(unix)]
    fn delete_via_native(&self, key: &str) -> Result<(), String> {
        let mut client = secret_service::SecretServiceClient::connect_session()?;
        client.delete(key)
    }
}

impl SecretStore for SystemSecretStore {
    fn store(&self, key: &str, secret: &str) -> Result<(), String> {
        if Self::disabled_by_env() {
            return Err("已通过 LUMA_DISABLE_KEYRING 禁用系统钥匙串".into());
        }
        #[cfg(not(unix))]
        {
            let _ = (key, secret);
            return Err("当前平台不支持 Linux D-Bus 钥匙串".into());
        }
        #[cfg(unix)]
        {
            let prefer_portal = is_flatpak_sandbox();
            let res = if prefer_portal {
                let _io = self.vault_io_lock.lock().unwrap_or_else(|e| e.into_inner());
                match self
                    .get_or_fetch_portal_vault()
                    .and_then(|v| v.store(key, secret))
                {
                    Ok(()) => Ok(()),
                    Err(portal_err) => Err(format!(
                        "Flatpak Portal Secret 不可用 ({portal_err})；请确认宿主已运行 xdg-desktop-portal 与 Secret Service"
                    )),
                }
            } else {
                match self.store_via_native(key, secret) {
                    Ok(()) => Ok(()),
                    Err(native_err) => {
                        let _io = self.vault_io_lock.lock().unwrap_or_else(|e| e.into_inner());
                        match self
                            .get_or_fetch_portal_vault()
                            .and_then(|v| v.store(key, secret))
                        {
                            Ok(()) => Ok(()),
                            Err(portal_err) => Err(format!(
                                "原生 D-Bus Secret Service 不可用 ({native_err})，Portal Secret 回退亦失败 ({portal_err})"
                            )),
                        }
                    }
                }
            };
            if res.is_ok() {
                let mut guard = self.cache.lock().unwrap_or_else(|e| e.into_inner());
                guard.insert(key.to_string(), secret.to_string());
            }
            res
        }
    }

    fn lookup(&self, key: &str) -> Option<String> {
        {
            let guard = self.cache.lock().unwrap_or_else(|e| e.into_inner());
            if let Some(cached) = guard.get(key) {
                return Some(cached.clone());
            }
        }
        if Self::disabled_by_env() {
            return None;
        }
        #[cfg(not(unix))]
        {
            None
        }
        #[cfg(unix)]
        {
            let found = if is_flatpak_sandbox() {
                let _io = self.vault_io_lock.lock().unwrap_or_else(|e| e.into_inner());
                if !self.vault_path.exists() {
                    None
                } else {
                    self.get_or_fetch_portal_vault()
                        .ok()
                        .and_then(|v| v.lookup(key).ok().flatten())
                }
            } else {
                match self.lookup_via_native(key) {
                    Ok(Some(val)) => Some(val),
                    _ => {
                        let _io = self.vault_io_lock.lock().unwrap_or_else(|e| e.into_inner());
                        if !self.vault_path.exists() {
                            None
                        } else {
                            self.get_or_fetch_portal_vault()
                                .ok()
                                .and_then(|v| v.lookup(key).ok().flatten())
                        }
                    }
                }
            };
            if let Some(ref val) = found {
                let mut guard = self.cache.lock().unwrap_or_else(|e| e.into_inner());
                guard.insert(key.to_string(), val.clone());
            }
            found
        }
    }

    fn delete(&self, key: &str) -> Result<(), String> {
        {
            let mut guard = self.cache.lock().unwrap_or_else(|e| e.into_inner());
            guard.remove(key);
        }
        if Self::disabled_by_env() {
            return Ok(());
        }
        #[cfg(unix)]
        {
            if is_flatpak_sandbox() {
                let _io = self.vault_io_lock.lock().unwrap_or_else(|e| e.into_inner());
                if self.vault_path.exists()
                    && let Ok(vault) = self.get_or_fetch_portal_vault()
                {
                    let _ = vault.delete(key);
                }
            } else {
                let _ = self.delete_via_native(key);
                let _io = self.vault_io_lock.lock().unwrap_or_else(|e| e.into_inner());
                if self.vault_path.exists()
                    && let Ok(vault) = self.get_or_fetch_portal_vault()
                {
                    let _ = vault.delete(key);
                }
            }
        }
        Ok(())
    }
}

/// Fallback store used in isolated unit tests (avoids polluting user desktop keyring).
#[cfg(test)]
pub struct DisabledSecretStore;

#[cfg(test)]
impl SecretStore for DisabledSecretStore {
    fn store(&self, _key: &str, _secret: &str) -> Result<(), String> {
        Err("keyring disabled".into())
    }
    fn lookup(&self, _key: &str) -> Option<String> {
        None
    }
    fn delete(&self, _key: &str) -> Result<(), String> {
        Ok(())
    }
}

#[cfg(test)]
pub struct MemorySecretStore {
    entries: Mutex<HashMap<String, String>>,
}

#[cfg(test)]
impl MemorySecretStore {
    pub fn new() -> Self {
        Self {
            entries: Mutex::new(HashMap::new()),
        }
    }

    pub fn len(&self) -> usize {
        self.entries.lock().unwrap().len()
    }
}

#[cfg(test)]
impl SecretStore for MemorySecretStore {
    fn store(&self, key: &str, secret: &str) -> Result<(), String> {
        self.entries
            .lock()
            .unwrap()
            .insert(key.to_string(), secret.to_string());
        Ok(())
    }
    fn lookup(&self, key: &str) -> Option<String> {
        self.entries.lock().unwrap().get(key).cloned()
    }
    fn delete(&self, key: &str) -> Result<(), String> {
        self.entries.lock().unwrap().remove(key);
        Ok(())
    }
}

pub fn default_store() -> Arc<dyn SecretStore> {
    #[cfg(test)]
    {
        Arc::new(DisabledSecretStore)
    }
    #[cfg(not(test))]
    {
        Arc::new(SystemSecretStore::new())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn hex_to_bytes(s: &str) -> Vec<u8> {
        let clean: String = s.chars().filter(|c| !c.is_whitespace()).collect();
        (0..clean.len())
            .step_by(2)
            .map(|i| u8::from_str_radix(&clean[i..i + 2], 16).unwrap())
            .collect()
    }

    fn bytes_to_hex(b: &[u8]) -> String {
        b.iter().map(|x| format!("{x:02x}")).collect()
    }

    #[test]
    fn sha256_matches_nist_test_vectors() {
        assert_eq!(
            bytes_to_hex(&crypto::sha256(b"")),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
        );
        assert_eq!(
            bytes_to_hex(&crypto::sha256(b"abc")),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        );
    }

    #[test]
    fn chacha20_poly1305_matches_rfc8439_section_2_8_2_vector_and_rejects_tamper() {
        let key: [u8; 32] =
            hex_to_bytes("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f")
                .try_into()
                .unwrap();
        let nonce: [u8; 12] = hex_to_bytes("070000004041424344454647").try_into().unwrap();
        let aad = hex_to_bytes("50515253c0c1c2c3c4c5c6c7");
        let plaintext = b"Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";

        let expected_ct = hex_to_bytes(
            "d31a8d34648e60db7b86afbc53ef7ec2\
             a4aded51296e08fea9e2b5a736ee62d6\
             3dbea45e8ca9671282fafb69da92728b\
             1a71de0a9e060b2905d6a5b67ecd3b36\
             92ddbd7f2d778b8c9803aee328091b58\
             fab324e4fad675945585808b4831d7bc\
             3ff4def08e4b7a9de576d26586cec64b\
             6116",
        );
        let expected_tag: [u8; 16] = hex_to_bytes("1ae10b594f09e26a7e902ecbd0600691")
            .try_into()
            .unwrap();

        let (ct, tag) = crypto::chacha20_poly1305_encrypt(&key, &nonce, &aad, plaintext);
        assert_eq!(ct, expected_ct);
        assert_eq!(tag, expected_tag);

        let dec = crypto::chacha20_poly1305_decrypt(&key, &nonce, &aad, &ct, &tag).unwrap();
        assert_eq!(dec, plaintext);

        // Tamper ciphertext -> MUST fail
        let mut bad_ct = ct.clone();
        bad_ct[0] ^= 0x01;
        assert!(crypto::chacha20_poly1305_decrypt(&key, &nonce, &aad, &bad_ct, &tag).is_err());

        // Tamper tag -> MUST fail
        let mut bad_tag = tag;
        bad_tag[15] ^= 0x80;
        assert!(crypto::chacha20_poly1305_decrypt(&key, &nonce, &aad, &ct, &bad_tag).is_err());

        // Tamper AAD -> MUST fail
        assert!(crypto::chacha20_poly1305_decrypt(&key, &nonce, b"wrong-aad", &ct, &tag).is_err());
    }

    #[cfg(unix)]
    #[test]
    fn dbus_session_address_parser_validates_uid_and_parses_variants() {
        use dbus_wire::{BusEndpoint, resolve_session_bus_endpoints};

        // Valid unix:path with percent encoding & matching UID
        let eps = resolve_session_bus_endpoints(
            Some("unix:path=/run/user/1000/bus%20dir/sock,guid=abc"),
            None,
            1000,
            |_| Some(1000),
        );
        assert_eq!(
            eps,
            vec![BusEndpoint::Path(PathBuf::from(
                "/run/user/1000/bus dir/sock"
            ))]
        );

        // Rejects foreign UID socket (e.g. root's /run/user/0/bus inherited via `su`)
        let foreign = resolve_session_bus_endpoints(
            Some("unix:path=/run/user/0/bus"),
            Some("/run/user/1000"),
            1000,
            |p| {
                if p == Path::new("/run/user/0/bus") {
                    Some(0)
                } else {
                    Some(1000)
                }
            },
        );
        assert_eq!(
            foreign,
            vec![BusEndpoint::Path(PathBuf::from("/run/user/1000/bus"))]
        );

        // Linux abstract socket support
        #[cfg(target_os = "linux")]
        {
            let abs = resolve_session_bus_endpoints(
                Some("unix:abstract=/tmp/dbus-luma123"),
                None,
                1000,
                |_| None,
            );
            assert_eq!(
                abs,
                vec![BusEndpoint::Abstract(b"/tmp/dbus-luma123".to_vec())]
            );
        }
    }

    #[cfg(unix)]
    #[test]
    fn portal_encrypted_vault_roundtrip_0600_and_no_plaintext() {
        use std::os::unix::fs::PermissionsExt;

        let dir = std::env::temp_dir().join(format!(
            "luma_portal_vault_test_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let vault_path = dir.join(PORTAL_VAULT_FILE);
        let master = b"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        let vault = portal_secret::PortalEncryptedVault::new(vault_path.clone(), master);

        vault.store("src_a", "UltraSecretPassword!99").unwrap();
        vault.store("src_b", "JellyfinToken_XYZ").unwrap();

        // Disk file MUST be 0600 and MUST NOT contain plaintext secrets
        let meta = std::fs::metadata(&vault_path).unwrap();
        assert_eq!(meta.permissions().mode() & 0o777, 0o600);
        let disk_bytes = std::fs::read(&vault_path).unwrap();
        assert!(
            !String::from_utf8_lossy(&disk_bytes).contains("UltraSecretPassword"),
            "Plaintext secret leaked into encrypted portal vault!"
        );

        assert_eq!(
            vault.lookup("src_a").unwrap().as_deref(),
            Some("UltraSecretPassword!99")
        );
        assert_eq!(
            vault.lookup("src_b").unwrap().as_deref(),
            Some("JellyfinToken_XYZ")
        );

        // Wrong master key MUST fail decryption cleanly
        let wrong_vault = portal_secret::PortalEncryptedVault::new(
            vault_path.clone(),
            b"different-master-key-000000000000",
        );
        assert!(wrong_vault.lookup("src_a").is_err());

        // Delete works
        vault.delete("src_a").unwrap();
        assert_eq!(vault.lookup("src_a").unwrap(), None);
        assert_eq!(
            vault.lookup("src_b").unwrap().as_deref(),
            Some("JellyfinToken_XYZ")
        );

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    fn mock_read_line(stream: &mut std::os::unix::net::UnixStream) -> String {
        use std::io::Read;
        let mut buf = Vec::new();
        let mut b = [0u8; 1];
        loop {
            stream.read_exact(&mut b).unwrap();
            buf.push(b[0]);
            if buf.ends_with(b"\r\n") {
                return String::from_utf8_lossy(&buf[..buf.len() - 2]).to_string();
            }
        }
    }

    #[cfg(unix)]
    fn mock_read_dbus_msg_with_fds(
        stream: &mut std::os::unix::net::UnixStream,
    ) -> Option<(dbus_wire::Message, Vec<std::os::fd::RawFd>)> {
        use std::io::Read;
        use std::os::fd::AsRawFd;

        // Read first byte via recvmsg to capture any SCM_RIGHTS FDs
        let mut first = [0u8; 1];
        let mut iov = libc::iovec {
            iov_base: first.as_mut_ptr() as *mut libc::c_void,
            iov_len: 1,
        };
        let mut cmsg_buf = [0u8; 128];
        let mut fds = Vec::new();
        unsafe {
            let mut msg: libc::msghdr = std::mem::zeroed();
            msg.msg_iov = &mut iov;
            msg.msg_iovlen = 1;
            msg.msg_control = cmsg_buf.as_mut_ptr() as *mut libc::c_void;
            msg.msg_controllen = cmsg_buf.len() as _;
            let n = libc::recvmsg(stream.as_raw_fd(), &mut msg, 0);
            if n <= 0 {
                return None;
            }
            let mut cmsg = libc::CMSG_FIRSTHDR(&msg);
            while !cmsg.is_null() {
                if (*cmsg).cmsg_level == libc::SOL_SOCKET && (*cmsg).cmsg_type == libc::SCM_RIGHTS {
                    let hdr_len = libc::CMSG_LEN(0) as usize;
                    let data_len = ((*cmsg).cmsg_len as usize).saturating_sub(hdr_len);
                    let count = data_len / std::mem::size_of::<libc::c_int>();
                    let ptr = libc::CMSG_DATA(cmsg) as *const libc::c_int;
                    for i in 0..count {
                        fds.push(std::ptr::read_unaligned(ptr.add(i)));
                    }
                }
                cmsg = libc::CMSG_NXTHDR(&msg, cmsg);
            }
        }

        let mut fixed = [0u8; 16];
        fixed[0] = first[0];
        stream.read_exact(&mut fixed[1..]).unwrap();
        let le = fixed[0] == b'l';
        let msg_type = fixed[1];
        let body_len = u32::from_le_bytes(fixed[4..8].try_into().unwrap()) as usize;
        let serial = u32::from_le_bytes(fixed[8..12].try_into().unwrap());
        let fields_len = u32::from_le_bytes(fixed[12..16].try_into().unwrap()) as usize;
        let hdr_unpadded = 16 + fields_len;
        let hdr_pad = (8 - (hdr_unpadded % 8)) % 8;
        let mut full = Vec::with_capacity(hdr_unpadded + hdr_pad + body_len);
        full.extend_from_slice(&fixed);
        full.resize(hdr_unpadded + hdr_pad + body_len, 0);
        stream.read_exact(&mut full[16..]).unwrap();

        let mut dec = dbus_wire::Decoder::new_at(&full[..hdr_unpadded], 12, le);
        let fields_val = dec.read_type("a(yv)").unwrap();
        let mut path = None;
        let mut interface = None;
        let mut member = None;
        let mut signature = String::new();
        if let dbus_wire::Value::Array(entries) = fields_val {
            for e in entries {
                if let dbus_wire::Value::Struct(mut p) = e {
                    let v = p.pop().unwrap().into_variant_inner();
                    if let dbus_wire::Value::Byte(code) = p.pop().unwrap() {
                        match code {
                            dbus_wire::HDR_PATH => path = v.as_str().map(str::to_string),
                            dbus_wire::HDR_INTERFACE => interface = v.as_str().map(str::to_string),
                            dbus_wire::HDR_MEMBER => member = v.as_str().map(str::to_string),
                            dbus_wire::HDR_SIGNATURE => {
                                signature = v.as_str().unwrap_or("").to_string()
                            }
                            _ => {}
                        }
                    }
                }
            }
        }
        let body = if !signature.is_empty() && body_len > 0 {
            let mut bdec = dbus_wire::Decoder::new(
                &full[hdr_unpadded + hdr_pad..hdr_unpadded + hdr_pad + body_len],
                le,
            );
            bdec.read_sig_values(&signature).unwrap()
        } else {
            Vec::new()
        };

        Some((
            dbus_wire::Message {
                msg_type,
                serial,
                path,
                interface,
                member,
                error_name: None,
                reply_serial: None,
                destination: None,
                sender: None,
                signature,
                body,
            },
            fds,
        ))
    }

    #[cfg(unix)]
    #[test]
    fn mock_dbus_secret_service_full_store_lookup_delete_roundtrip() {
        use std::io::{Read, Write};
        use std::os::unix::net::UnixListener;

        let sock_path = std::env::temp_dir().join(format!(
            "luma_mock_dbus_ss_{}_{}.sock",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let _ = std::fs::remove_file(&sock_path);
        let listener = UnixListener::bind(&sock_path).unwrap();

        let srv = std::thread::spawn(move || {
            let mut stored_items: HashMap<String, Vec<u8>> = HashMap::new();
            let mut srv_serial = 100u32;
            let (mut stream, _) = listener.accept().unwrap();

            // SASL EXTERNAL handshake
            let mut nul = [0u8; 1];
            stream.read_exact(&mut nul).unwrap();
            assert_eq!(nul[0], 0);
            let auth = mock_read_line(&mut stream);
            assert!(auth.starts_with("AUTH EXTERNAL "));
            stream.write_all(b"OK deadbeef01234567\r\n").unwrap();
            let begin = mock_read_line(&mut stream);
            assert_eq!(begin, "BEGIN");

            while let Some((msg, _)) = mock_read_dbus_msg_with_fds(&mut stream) {
                let member = msg.member.as_deref().unwrap_or("");
                let mut reply_body = dbus_wire::Encoder::new();
                let sig = match member {
                    "Hello" => {
                        reply_body.write_str(":1.77");
                        "s"
                    }
                    "OpenSession" => {
                        reply_body.write_variant_str("");
                        reply_body.write_object_path("/org/freedesktop/secrets/session/s1");
                        "vo"
                    }
                    "Unlock" => {
                        let paths: Vec<String> = msg
                            .body
                            .first()
                            .and_then(dbus_wire::Value::as_array)
                            .map(|a| {
                                a.iter()
                                    .filter_map(dbus_wire::Value::as_str)
                                    .map(str::to_string)
                                    .collect()
                            })
                            .unwrap_or_default();
                        let refs: Vec<&str> = paths.iter().map(String::as_str).collect();
                        reply_body.write_object_path_array(&refs);
                        reply_body.write_object_path("/");
                        "aoo"
                    }
                    "CreateItem" => {
                        // Extract key attribute and secret bytes
                        let mut key_attr = String::new();
                        if let Some(props) = msg.body.first().and_then(dbus_wire::Value::as_array) {
                            for entry in props {
                                if let dbus_wire::Value::DictEntry(k, v) = entry
                                    && k.as_str() == Some("org.freedesktop.Secret.Item.Attributes")
                                    && let dbus_wire::Value::Variant(_, inner) = v.as_ref()
                                    && let Some(attrs) = inner.as_array()
                                {
                                    for kv in attrs {
                                        if let dbus_wire::Value::DictEntry(ak, av) = kv
                                            && ak.as_str() == Some("key")
                                            && let Some(s) = av.as_str()
                                        {
                                            key_attr = s.to_string();
                                        }
                                    }
                                }
                            }
                        }
                        let sec_bytes = msg
                            .body
                            .get(1)
                            .and_then(dbus_wire::Value::as_struct)
                            .and_then(|f| f.get(2))
                            .and_then(dbus_wire::Value::as_bytes)
                            .unwrap_or(&[])
                            .to_vec();
                        let item_path =
                            format!("/org/freedesktop/secrets/collection/default/{key_attr}");
                        stored_items.insert(item_path.clone(), sec_bytes);
                        reply_body.write_object_path(&item_path);
                        reply_body.write_object_path("/");
                        "oo"
                    }
                    "SearchItems" => {
                        let mut want_key = String::new();
                        if let Some(attrs) = msg.body.first().and_then(dbus_wire::Value::as_array) {
                            for kv in attrs {
                                if let dbus_wire::Value::DictEntry(ak, av) = kv
                                    && ak.as_str() == Some("key")
                                    && let Some(s) = av.as_str()
                                {
                                    want_key = s.to_string();
                                }
                            }
                        }
                        let candidate =
                            format!("/org/freedesktop/secrets/collection/default/{want_key}");
                        let found: Vec<&str> = if stored_items.contains_key(&candidate) {
                            vec![candidate.as_str()]
                        } else {
                            Vec::new()
                        };
                        reply_body.write_object_path_array(&found);
                        reply_body.write_object_path_array(&[]);
                        "aoao"
                    }
                    "GetSecrets" => {
                        let items: Vec<String> = msg
                            .body
                            .first()
                            .and_then(dbus_wire::Value::as_array)
                            .map(|a| {
                                a.iter()
                                    .filter_map(dbus_wire::Value::as_str)
                                    .map(str::to_string)
                                    .collect()
                            })
                            .unwrap_or_default();
                        reply_body.write_array(8, |arr| {
                            for p in &items {
                                if let Some(val) = stored_items.get(p) {
                                    arr.write_struct(|de| {
                                        de.write_object_path(p);
                                        de.write_struct(|sec| {
                                            sec.write_object_path(
                                                "/org/freedesktop/secrets/session/s1",
                                            );
                                            sec.write_byte_array(&[]);
                                            sec.write_byte_array(val);
                                            sec.write_str("text/plain");
                                        });
                                    });
                                }
                            }
                        });
                        "a{o(oayays)}"
                    }
                    "Delete" => {
                        if let Some(p) = msg.path.as_deref() {
                            stored_items.remove(p);
                        }
                        reply_body.write_object_path("/");
                        "o"
                    }
                    "Close" => "",
                    _ => "",
                };

                srv_serial += 1;
                let body_bytes = reply_body.into_bytes();
                let mut fields = vec![(
                    dbus_wire::HDR_REPLY_SERIAL,
                    dbus_wire::FieldValue::U32(msg.serial),
                )];
                if !sig.is_empty() {
                    fields.push((
                        dbus_wire::HDR_SIGNATURE,
                        dbus_wire::FieldValue::Signature(sig),
                    ));
                }
                let raw = dbus_wire::build_message(
                    dbus_wire::MSG_METHOD_RETURN,
                    srv_serial,
                    &fields,
                    &body_bytes,
                );
                let _ = stream.write_all(&raw);
                if member == "Close" {
                    break;
                }
            }
        });

        let ep = dbus_wire::BusEndpoint::Path(sock_path.clone());
        let mut client = secret_service::SecretServiceClient::connect_endpoint(&ep).unwrap();
        client.store("src_nas_1", "MyWebDavPass#2026").unwrap();
        assert_eq!(
            client.lookup("src_nas_1").unwrap().as_deref(),
            Some("MyWebDavPass#2026")
        );
        // Replace existing credential
        client.store("src_nas_1", "RotatedPass#2027").unwrap();
        assert_eq!(
            client.lookup("src_nas_1").unwrap().as_deref(),
            Some("RotatedPass#2027")
        );
        client.delete("src_nas_1").unwrap();
        assert_eq!(client.lookup("src_nas_1").unwrap(), None);
        drop(client);

        srv.join().unwrap();
        let _ = std::fs::remove_file(&sock_path);
    }

    #[cfg(unix)]
    #[test]
    fn mock_dbus_portal_secret_scm_rights_fd_passing_roundtrip() {
        use std::io::{Read, Write};
        use std::os::unix::net::UnixListener;

        let sock_path = std::env::temp_dir().join(format!(
            "luma_mock_dbus_portal_{}_{}.sock",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let _ = std::fs::remove_file(&sock_path);
        let listener = UnixListener::bind(&sock_path).unwrap();

        let expected_master =
            b"PORTAL_MASTER_SECRET_64_BYTES_ABCDEFGHIJKLMNOPQRSTUVWXYZ01234567".to_vec();
        let master_for_srv = expected_master.clone();

        let srv = std::thread::spawn(move || {
            let mut srv_serial = 200u32;
            let (mut stream, _) = listener.accept().unwrap();

            // SASL EXTERNAL + NEGOTIATE_UNIX_FD handshake
            let mut nul = [0u8; 1];
            stream.read_exact(&mut nul).unwrap();
            let auth = mock_read_line(&mut stream);
            assert!(auth.starts_with("AUTH EXTERNAL "));
            stream.write_all(b"OK cafebabe12345678\r\n").unwrap();
            let neg = mock_read_line(&mut stream);
            assert_eq!(neg, "NEGOTIATE_UNIX_FD");
            stream.write_all(b"AGREE_UNIX_FD\r\n").unwrap();
            let begin = mock_read_line(&mut stream);
            assert_eq!(begin, "BEGIN");

            while let Some((msg, fds)) = mock_read_dbus_msg_with_fds(&mut stream) {
                let member = msg.member.as_deref().unwrap_or("");
                match member {
                    "Hello" => {
                        let mut b = dbus_wire::Encoder::new();
                        b.write_str(":1.99");
                        srv_serial += 1;
                        let raw = dbus_wire::build_message(
                            dbus_wire::MSG_METHOD_RETURN,
                            srv_serial,
                            &[
                                (
                                    dbus_wire::HDR_REPLY_SERIAL,
                                    dbus_wire::FieldValue::U32(msg.serial),
                                ),
                                (
                                    dbus_wire::HDR_SIGNATURE,
                                    dbus_wire::FieldValue::Signature("s"),
                                ),
                            ],
                            &b.into_bytes(),
                        );
                        stream.write_all(&raw).unwrap();
                    }
                    "AddMatch" => {
                        srv_serial += 1;
                        let raw = dbus_wire::build_message(
                            dbus_wire::MSG_METHOD_RETURN,
                            srv_serial,
                            &[(
                                dbus_wire::HDR_REPLY_SERIAL,
                                dbus_wire::FieldValue::U32(msg.serial),
                            )],
                            &[],
                        );
                        stream.write_all(&raw).unwrap();
                    }
                    "RetrieveSecret" => {
                        assert_eq!(fds.len(), 1, "Expected 1 SCM_RIGHTS pipe write fd!");
                        let mut handle_token = String::from("fallback");
                        if let Some(opts) = msg.body.get(1).and_then(dbus_wire::Value::as_array) {
                            for entry in opts {
                                if let dbus_wire::Value::DictEntry(k, v) = entry
                                    && k.as_str() == Some("handle_token")
                                    && let dbus_wire::Value::Variant(_, inner) = v.as_ref()
                                    && let Some(s) = inner.as_str()
                                {
                                    handle_token = s.to_string();
                                }
                            }
                        }
                        let req_path =
                            format!("/org/freedesktop/portal/desktop/request/1_99/{handle_token}");

                        // Write master secret into the received pipe FD and close it!
                        let write_fd = fds[0];
                        unsafe {
                            let written = libc::write(
                                write_fd,
                                master_for_srv.as_ptr() as *const libc::c_void,
                                master_for_srv.len(),
                            );
                            assert_eq!(written as usize, master_for_srv.len());
                            libc::close(write_fd);
                        }

                        // 1. Return object path
                        let mut ret_b = dbus_wire::Encoder::new();
                        ret_b.write_object_path(&req_path);
                        srv_serial += 1;
                        let ret_raw = dbus_wire::build_message(
                            dbus_wire::MSG_METHOD_RETURN,
                            srv_serial,
                            &[
                                (
                                    dbus_wire::HDR_REPLY_SERIAL,
                                    dbus_wire::FieldValue::U32(msg.serial),
                                ),
                                (
                                    dbus_wire::HDR_SIGNATURE,
                                    dbus_wire::FieldValue::Signature("o"),
                                ),
                            ],
                            &ret_b.into_bytes(),
                        );
                        stream.write_all(&ret_raw).unwrap();

                        // 2. Emit org.freedesktop.portal.Request.Response(0, {})
                        let mut sig_b = dbus_wire::Encoder::new();
                        sig_b.write_u32(0); // success
                        sig_b.write_array(8, |_| {});
                        srv_serial += 1;
                        let sig_raw = dbus_wire::build_message(
                            dbus_wire::MSG_SIGNAL,
                            srv_serial,
                            &[
                                (
                                    dbus_wire::HDR_PATH,
                                    dbus_wire::FieldValue::ObjectPath(&req_path),
                                ),
                                (
                                    dbus_wire::HDR_INTERFACE,
                                    dbus_wire::FieldValue::Str("org.freedesktop.portal.Request"),
                                ),
                                (
                                    dbus_wire::HDR_MEMBER,
                                    dbus_wire::FieldValue::Str("Response"),
                                ),
                                (
                                    dbus_wire::HDR_SIGNATURE,
                                    dbus_wire::FieldValue::Signature("ua{sv}"),
                                ),
                            ],
                            &sig_b.into_bytes(),
                        );
                        stream.write_all(&sig_raw).unwrap();
                        break;
                    }
                    _ => break,
                }
            }
        });

        let ep = dbus_wire::BusEndpoint::Path(sock_path.clone());
        let got_master = portal_secret::retrieve_portal_master_secret_from_endpoint(&ep).unwrap();
        assert_eq!(got_master, expected_master);

        srv.join().unwrap();
        let _ = std::fs::remove_file(&sock_path);
    }

    #[cfg(unix)]
    #[test]
    fn mock_dbus_portal_buffers_early_response_signal_before_method_return() {
        use std::io::{Read, Write};
        use std::os::unix::net::UnixListener;

        let sock_path = std::env::temp_dir().join(format!(
            "luma_mock_dbus_early_sig_{}_{}.sock",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let _ = std::fs::remove_file(&sock_path);
        let listener = UnixListener::bind(&sock_path).unwrap();

        let expected_master = b"EARLY_SIGNAL_MASTER_SECRET_0123456789ABCDEF".to_vec();
        let master_for_srv = expected_master.clone();

        let srv = std::thread::spawn(move || {
            let mut srv_serial = 300u32;
            let (mut stream, _) = listener.accept().unwrap();

            let mut nul = [0u8; 1];
            stream.read_exact(&mut nul).unwrap();
            let _ = mock_read_line(&mut stream);
            stream.write_all(b"OK cafebabe12345678\r\n").unwrap();
            let _ = mock_read_line(&mut stream);
            stream.write_all(b"AGREE_UNIX_FD\r\n").unwrap();
            let _ = mock_read_line(&mut stream);

            while let Some((msg, fds)) = mock_read_dbus_msg_with_fds(&mut stream) {
                match msg.member.as_deref().unwrap_or("") {
                    "Hello" => {
                        let mut b = dbus_wire::Encoder::new();
                        b.write_str(":1.55");
                        srv_serial += 1;
                        let raw = dbus_wire::build_message(
                            dbus_wire::MSG_METHOD_RETURN,
                            srv_serial,
                            &[
                                (
                                    dbus_wire::HDR_REPLY_SERIAL,
                                    dbus_wire::FieldValue::U32(msg.serial),
                                ),
                                (
                                    dbus_wire::HDR_SIGNATURE,
                                    dbus_wire::FieldValue::Signature("s"),
                                ),
                            ],
                            &b.into_bytes(),
                        );
                        stream.write_all(&raw).unwrap();
                    }
                    "AddMatch" => {
                        srv_serial += 1;
                        let raw = dbus_wire::build_message(
                            dbus_wire::MSG_METHOD_RETURN,
                            srv_serial,
                            &[(
                                dbus_wire::HDR_REPLY_SERIAL,
                                dbus_wire::FieldValue::U32(msg.serial),
                            )],
                            &[],
                        );
                        stream.write_all(&raw).unwrap();
                    }
                    "RetrieveSecret" => {
                        let mut handle_token = String::new();
                        if let Some(opts) = msg.body.get(1).and_then(dbus_wire::Value::as_array) {
                            for entry in opts {
                                if let dbus_wire::Value::DictEntry(k, v) = entry
                                    && k.as_str() == Some("handle_token")
                                    && let dbus_wire::Value::Variant(_, inner) = v.as_ref()
                                    && let Some(s) = inner.as_str()
                                {
                                    handle_token = s.to_string();
                                }
                            }
                        }
                        let req_path =
                            format!("/org/freedesktop/portal/desktop/request/1_55/{handle_token}");

                        unsafe {
                            libc::write(
                                fds[0],
                                master_for_srv.as_ptr() as *const libc::c_void,
                                master_for_srv.len(),
                            );
                            libc::close(fds[0]);
                        }

                        // Intentionally send Response SIGNAL *BEFORE* METHOD_RETURN (race test!)
                        let mut sig_b = dbus_wire::Encoder::new();
                        sig_b.write_u32(0);
                        sig_b.write_array(8, |_| {});
                        srv_serial += 1;
                        let sig_raw = dbus_wire::build_message(
                            dbus_wire::MSG_SIGNAL,
                            srv_serial,
                            &[
                                (
                                    dbus_wire::HDR_PATH,
                                    dbus_wire::FieldValue::ObjectPath(&req_path),
                                ),
                                (
                                    dbus_wire::HDR_INTERFACE,
                                    dbus_wire::FieldValue::Str("org.freedesktop.portal.Request"),
                                ),
                                (
                                    dbus_wire::HDR_MEMBER,
                                    dbus_wire::FieldValue::Str("Response"),
                                ),
                                (
                                    dbus_wire::HDR_SIGNATURE,
                                    dbus_wire::FieldValue::Signature("ua{sv}"),
                                ),
                            ],
                            &sig_b.into_bytes(),
                        );
                        stream.write_all(&sig_raw).unwrap();

                        let mut ret_b = dbus_wire::Encoder::new();
                        ret_b.write_object_path(&req_path);
                        srv_serial += 1;
                        let ret_raw = dbus_wire::build_message(
                            dbus_wire::MSG_METHOD_RETURN,
                            srv_serial,
                            &[
                                (
                                    dbus_wire::HDR_REPLY_SERIAL,
                                    dbus_wire::FieldValue::U32(msg.serial),
                                ),
                                (
                                    dbus_wire::HDR_SIGNATURE,
                                    dbus_wire::FieldValue::Signature("o"),
                                ),
                            ],
                            &ret_b.into_bytes(),
                        );
                        stream.write_all(&ret_raw).unwrap();
                        break;
                    }
                    _ => break,
                }
            }
        });

        let ep = dbus_wire::BusEndpoint::Path(sock_path.clone());
        let got = portal_secret::retrieve_portal_master_secret_from_endpoint(&ep).unwrap();
        assert_eq!(got, expected_master);

        srv.join().unwrap();
        let _ = std::fs::remove_file(&sock_path);
    }

    #[cfg(unix)]
    #[test]
    fn dbus_decoder_rejects_malformed_signatures_without_panicking() {
        let data = [0u8; 64];
        for bad in ["", "(", "{", "()", "{}", "(u", "{ss", "a", "a(", "us"] {
            let mut dec = dbus_wire::Decoder::new(&data, true);
            assert!(
                dec.read_type(bad).is_err(),
                "Malformed signature '{bad}' MUST return Err, not panic!"
            );
        }
        // Variant with malformed inner signature `"("` MUST return Err, not panic!
        let bad_variant = [1u8, b'(', 0u8, 0, 0, 0, 0, 0];
        let mut dec = dbus_wire::Decoder::new(&bad_variant, true);
        assert!(dec.read_type("v").is_err());
    }
}
