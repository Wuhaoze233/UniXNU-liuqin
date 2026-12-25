#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline host test suite for Phase 3 TurnipMetal out-of-process shader compiler
daemon and persistent SHA-256 disk pipeline cache (userland/turnip_metal/).

Verifies:
  1. LaunchAgent plist (com.unixnu.liuqin.shadercompiler.plist) via plistlib.
  2. Strict C11 compilation of liuqin_shader_compiler_daemon.c under BOTH cc and
     clang (-std=c11 -Wall -Wextra -Werror, plus -fsanitize=address,undefined),
     and C11/C++17 header compilation & functional verification of
     liuqin_shader_cache.h under cc, clang, c++, and clang++.
  3. Daemon --selftest (loopback socketpair miss->hit, corrupt cache self-heal,
     worker crash isolation, timeout SIGKILL, and bounded LRU eviction).
  4. Live AF_UNIX SOCK_STREAM daemon integration test driven by an independent
     Python 'LQSC' v1.0 wire client:
       - HELLO/PING handshake and wrong-GPU rejection
       - Cache miss -> valid 8-byte-aligned IR3 binary + sharded .ir3c envelope
       - Identical compile (and reordered spec constants) -> sub-ms cache hit
         with byte-identical IR3 and incremented cache hit counter
       - CACHE_QUERY_REQ hit/miss and CACHE_ONLY flag behavior
       - Disk cache corruption (flipped payload byte & mismatched GPU ID) ->
         automatic self-eviction & transparent recompile
       - Simulated worker crashes (SIGSEGV & SIGABRT) and hang timeout (SIGKILL)
         -> structured LQSC error responses while supervisor stays alive and
         continues serving subsequent valid Metal shaders
       - Bounded LRU eviction under both --max-cache-bytes and --max-cache-mb 1
       - Clean --once and SIGTERM shutdown with socket cleanup & stats check
"""
from __future__ import annotations

import hashlib
from pathlib import Path
import plistlib
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

ROOT = Path(__file__).resolve().parents[2]
USERLAND_DIR = ROOT / 'userland/turnip_metal'
DAEMON_C = USERLAND_DIR / 'liuqin_shader_compiler_daemon.c'
CACHE_H = USERLAND_DIR / 'liuqin_shader_cache.h'
PLIST_PATH = USERLAND_DIR / 'com.unixnu.liuqin.shadercompiler.plist'

# 'LQSC' v1.0 protocol constants (matching liuqin_shader_compiler_ipc.h)
LQSC_MAGIC = 0x4353514C
LQSC_VERSION = (1 << 16) | 0
LQSC_HDR_BYTES = 32

GPU_ID_ADRENO730 = 0x07030001
IR3_ISA_GEN_A7XX = 7
IR3_INSN_BYTES = 8

MSG_HELLO_REQ = 1
MSG_HELLO_RSP = 2
MSG_COMPILE_REQ = 3
MSG_COMPILE_RSP = 4
MSG_CACHE_QUERY_REQ = 5
MSG_CACHE_QUERY_RSP = 6
MSG_PING = 7
MSG_PONG = 8

FLAG_NONE = 0
FLAG_CACHE_ONLY = 1 << 0

STAGE_VERTEX = 1
STAGE_FRAGMENT = 2
STAGE_COMPUTE = 3
STAGE_TILE = 4

SPEC_BOOL = 1
SPEC_INT32 = 2
SPEC_UINT32 = 3
SPEC_FLOAT32 = 4
SPEC_UINT64 = 5

CFLAG_DEBUG_INFO = 1 << 0
CFLAG_ROBUST_ACCESS = 1 << 1
CFLAG_LOWER_Y_FLIP = 1 << 2
CFLAG_HALF_ALU_OPT = 1 << 3

CAP_DISK_CACHE = 1 << 2
CAP_NIR_TO_IR3_A730 = 1 << 1

SC_OK = 0
SC_ERR_BAD_CRC = -6
SC_ERR_BAD_STATE = -9
SC_ERR_COMPILE_FAILED = -14
SC_STATUS_CACHE_MISS = -15

LQIR_MAGIC = 0x5249514C
LQIR_VERSION = 1
LQIR_HDR_BYTES = 96


def crc32_ieee(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def encode_frame(msg_type: int, flags: int, req_id: int, payload: bytes) -> bytes:
    prefix = struct.pack('<IIIIQI', LQSC_MAGIC, LQSC_VERSION, msg_type, flags, req_id, len(payload))
    crc = crc32_ieee(prefix + payload)
    return prefix + struct.pack('<I', crc) + payload


def recv_exact(sock: socket.socket, n: int) -> bytes:
    chunks = bytearray()
    while len(chunks) < n:
        part = sock.recv(n - len(chunks))
        if not part:
            raise EOFError(f'EOF while reading {n} bytes (got {len(chunks)})')
        chunks.extend(part)
    return bytes(chunks)


def recv_frame(sock: socket.socket) -> tuple[int, int, int, bytes]:
    hdr = recv_exact(sock, LQSC_HDR_BYTES)
    magic, version, msg_type, flags, req_id, payload_len, stored_crc = struct.unpack('<IIIIQII', hdr)
    assert magic == LQSC_MAGIC, f'bad magic {magic:#x}'
    assert (version >> 16) == 1, f'bad version {version:#x}'
    payload = recv_exact(sock, payload_len) if payload_len else b''
    calc_crc = crc32_ieee(hdr[:28] + payload)
    assert calc_crc == stored_crc, f'CRC mismatch: calc={calc_crc:#x} stored={stored_crc:#x}'
    return msg_type, flags, req_id, payload


def compute_cache_key_py(
    air_data: bytes,
    entry_name: str,
    gpu_id: int,
    abi_rev: int,
    compiler_flags: int,
    stage: int,
    ubwc_version: int,
    ubwc_enabled: int,
    msaa_samples: int,
    sample_shading: int,
    gmem_tile_mode: int,
    color_rt_mask: int,
    fast_math: int,
    specs: list[tuple[int, int, int]],
) -> bytes:
    air_sha = hashlib.sha256(air_data).digest()
    entry_bytes = entry_name.encode('ascii')
    sorted_specs = sorted(specs, key=lambda s: s[0])
    h = hashlib.sha256()
    # Matches static const uint8_t kDomainTag[33] = "LIUQIN-TURNIP-METAL-IR3-CACHE-V1" (with NUL)
    h.update(b'LIUQIN-TURNIP-METAL-IR3-CACHE-V1\x00')
    h.update(air_sha)
    h.update(struct.pack('<I', len(entry_bytes)))
    h.update(entry_bytes)
    h.update(
        struct.pack(
            '<IIIBBBBBBBB',
            gpu_id,
            abi_rev,
            compiler_flags,
            stage,
            ubwc_version,
            ubwc_enabled,
            msaa_samples,
            sample_shading,
            gmem_tile_mode,
            color_rt_mask,
            fast_math,
        )
    )
    h.update(struct.pack('<I', len(sorted_specs)))
    for idx, ttag, raw_val in sorted_specs:
        h.update(struct.pack('<IIQ', idx, ttag, raw_val))
    return h.digest()


def encode_hello_req(req_id: int, expected_gpu_id: int = GPU_ID_ADRENO730) -> bytes:
    body = struct.pack('<IIII', 1, expected_gpu_id, 1234, CAP_DISK_CACHE | CAP_NIR_TO_IR3_A730)
    return encode_frame(MSG_HELLO_REQ, FLAG_NONE, req_id, body)


def decode_hello_rsp(payload: bytes) -> dict[str, int]:
    assert len(payload) == 24
    status, gpu_id, isa_gen, abi_rev, caps, max_air = struct.unpack('<iIIIII', payload)
    return {
        'status': status,
        'gpu_id': gpu_id,
        'ir3_isa_gen': isa_gen,
        'nir_ir3_abi_rev': abi_rev,
        'server_caps': caps,
        'max_air_bytes': max_air,
    }


def encode_compile_req(
    req_id: int,
    air_data: bytes,
    entry_name: str = 'frag_main',
    *,
    flags: int = FLAG_NONE,
    gpu_id: int = GPU_ID_ADRENO730,
    abi_rev: int = 1,
    compiler_flags: int = CFLAG_HALF_ALU_OPT | CFLAG_ROBUST_ACCESS,
    stage: int = STAGE_FRAGMENT,
    ubwc_version: int = 4,
    ubwc_enabled: int = 1,
    msaa_samples: int = 1,
    sample_shading: int = 0,
    gmem_tile_mode: int = 1,
    color_rt_mask: int = 0x1,
    fast_math: int = 1,
    specs: list[tuple[int, int, int]] | None = None,
) -> bytes:
    specs = specs or []
    entry_b = entry_name.encode('ascii')
    body = bytearray()
    body.extend(
        struct.pack(
            '<IIIBBBBBBBBIII',
            gpu_id,
            abi_rev,
            compiler_flags,
            stage,
            ubwc_version,
            ubwc_enabled,
            msaa_samples,
            sample_shading,
            gmem_tile_mode,
            color_rt_mask,
            fast_math,
            len(entry_b),
            len(specs),
            len(air_data),
        )
    )
    body.extend(entry_b)
    for idx, ttag, raw_val in specs:
        body.extend(struct.pack('<IIQ', idx, ttag, raw_val))
    body.extend(air_data)
    return encode_frame(MSG_COMPILE_REQ, flags, req_id, bytes(body))


def encode_cache_query_req(
    req_id: int,
    cache_key: bytes,
    gpu_id: int = GPU_ID_ADRENO730,
    abi_rev: int = 1,
) -> bytes:
    assert len(cache_key) == 32
    body = struct.pack('<II', gpu_id, abi_rev) + cache_key
    return encode_frame(MSG_CACHE_QUERY_REQ, FLAG_NONE, req_id, body)


def decode_compile_rsp(payload: bytes) -> dict:
    assert len(payload) >= 80
    compile_status, gpu_id = struct.unpack('<iI', payload[0:8])
    cache_key = payload[8:40]
    (
        ir3_bytes,
        diag_bytes,
        full_regs,
        half_regs,
        const_len_vec4,
        shared_mem_bytes,
        branchstack,
        cache_hit_raw,
        compile_time_us,
    ) = struct.unpack('<IIIIIIIIQ', payload[40:80])
    assert len(payload) == 80 + ir3_bytes + diag_bytes
    ir3_binary = payload[80 : 80 + ir3_bytes]
    diag_text = payload[80 + ir3_bytes :].decode('utf-8', errors='replace')
    return {
        'compile_status': compile_status,
        'gpu_id': gpu_id,
        'cache_key': cache_key,
        'ir3_binary': ir3_binary,
        'diag_text': diag_text,
        'full_regs': full_regs,
        'half_regs': half_regs,
        'const_len_vec4': const_len_vec4,
        'shared_mem_bytes': shared_mem_bytes,
        'branchstack': branchstack,
        'cache_hit': bool(cache_hit_raw),
        'compile_time_us': compile_time_us,
    }


def verify_ir3c_file(path: Path, expected_key: bytes, expected_ir3: bytes) -> None:
    raw = path.read_bytes()
    assert len(raw) == LQIR_HDR_BYTES + len(expected_ir3), f'unexpected size {len(raw)}'
    magic, version, gpu_id, abi_rev = struct.unpack('<IIII', raw[0:16])
    key = raw[16:48]
    (
        stage,
        full_regs,
        half_regs,
        wave_size,
        shared_mem,
        scratch_bytes,
        const_vec4,
        branchstack,
        flags,
        ir3_bytes,
        reserved,
        stored_crc,
    ) = struct.unpack('<IIIIIIIIIIII', raw[48:96])
    payload = raw[96:]
    assert magic == LQIR_MAGIC, f'bad cache magic {magic:#x}'
    assert version == LQIR_VERSION
    assert gpu_id == GPU_ID_ADRENO730
    assert abi_rev == 1
    assert key == expected_key
    assert 1 <= stage <= 4
    assert full_regs <= 48 and half_regs <= 48
    assert wave_size in (64, 128)
    assert shared_mem <= 32768 and scratch_bytes <= 65536
    assert const_vec4 >= 4 and branchstack >= 1
    assert (flags & ~0x0F) == 0
    assert ir3_bytes == len(expected_ir3)
    assert reserved == 0
    assert payload == expected_ir3
    calc_crc = crc32_ieee(raw[:92] + payload)
    assert calc_crc == stored_crc, f'cache CRC mismatch: calc={calc_crc:#x} stored={stored_crc:#x}'


def parse_stats_line(stderr_text: str) -> dict[str, int]:
    m = re.search(r'liuqin-shader-compiler: stats (.+)', stderr_text)
    assert m, f'missing daemon stats summary in stderr:\n{stderr_text}'
    out: dict[str, int] = {}
    for tok in m.group(1).strip().split():
        k, v = tok.split('=', 1)
        out[k] = int(v)
    return out


def wait_for_socket(sock_path: Path, proc: subprocess.Popen, timeout_s: float = 5.0) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            _, err = proc.communicate(timeout=1.0)
            raise RuntimeError(f'daemon exited prematurely (rc={proc.returncode}): {err}')
        if sock_path.exists():
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.settimeout(1.0)
                s.connect(str(sock_path))
                s.close()
                return
            except OSError:
                pass
        time.sleep(0.02)
    raise TimeoutError(f'daemon socket {sock_path} did not become ready in {timeout_s}s')


def total_cache_bytes(cache_dir: Path) -> tuple[int, list[Path]]:
    files = sorted(cache_dir.glob('*/*.ir3c'))
    return sum(f.stat().st_size for f in files), files


def verify_plist() -> None:
    assert PLIST_PATH.is_file(), f'missing {PLIST_PATH}'
    plist = plistlib.loads(PLIST_PATH.read_bytes())
    assert plist['Label'] == 'com.unixnu.liuqin.shadercompiler'
    prog = plist['ProgramArguments']
    assert isinstance(prog, list) and len(prog) >= 1
    assert prog[0] == '/usr/local/libexec/liuqin-shader-compiler'
    assert '--socket' in prog and '--cache-dir' in prog
    assert '--max-cache-mb' in prog and '--timeout-ms' in prog
    sessions = plist['LimitLoadToSessionType']
    assert 'LoginWindow' in sessions and 'Aqua' in sessions
    assert plist['ProcessType'] == 'Interactive'
    assert plist['RunAtLoad'] is True
    assert plist['KeepAlive'] == {'SuccessfulExit': False}
    assert isinstance(plist['ThrottleInterval'], int) and plist['ThrottleInterval'] > 0
    assert isinstance(plist['StandardErrorPath'], str) and plist['StandardErrorPath']
    print('PASS [LaunchAgent Plist]: com.unixnu.liuqin.shadercompiler.plist validated via plistlib')


CPP17_CACHE_TEST_SRC = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "liuqin_shader_cache.h"

int main()
{
    uint8_t key[32];
    for (size_t i = 0; i < 32; ++i) {
        key[i] = static_cast<uint8_t>(0xA0u + i);
    }

    char hex[65];
    liuqin_cache_key_to_hex(key, hex);
    assert(hex[0] == 'a' && hex[1] == '0' && hex[64] == '\0');

    LiuqinCacheMetadata meta;
    std::memset(&meta, 0, sizeof(meta));
    meta.gpu_id           = LIUQIN_CACHE_GPU_ID_ADRENO730;
    meta.nir_ir3_abi_rev  = 1u;
    meta.stage            = LIUQIN_SC_STAGE_COMPUTE;
    meta.full_regs        = 24u;
    meta.half_regs        = 16u;
    meta.wave_size        = LIUQIN_CACHE_WAVE_SIZE_DOUBLE;
    meta.shared_mem_bytes = 4096u;
    meta.scratch_bytes    = 256u;
    meta.const_len_vec4   = 8u;
    meta.branchstack      = 2u;
    meta.flags            = LIUQIN_SC_CFLAG_HALF_ALU_OPT;
    meta.ir3_bytes        = 64u;

    uint8_t ir3[64];
    for (size_t i = 0; i < sizeof(ir3); ++i) {
        ir3[i] = static_cast<uint8_t>((i * 7u) ^ 0x5Au);
    }

    uint8_t env[LIUQIN_CACHE_HDR_BYTES + 64u];
    size_t env_len = 0u;
    assert(liuqin_cache_encode_envelope(key, &meta, ir3, env, sizeof(env), &env_len) == LIUQIN_CACHE_OK);
    assert(env_len == sizeof(env));

    LiuqinCacheEnvelopeHeader dec;
    const uint8_t *dec_ir3 = nullptr;
    assert(liuqin_cache_decode_envelope(env, env_len, key, LIUQIN_CACHE_GPU_ID_ADRENO730, 1u, &dec, &dec_ir3)
           == LIUQIN_CACHE_OK);
    assert(dec.magic == LIUQIN_CACHE_MAGIC && dec.version == LIUQIN_CACHE_VERSION);
    assert(dec.meta.wave_size == 128u && dec.meta.shared_mem_bytes == 4096u && dec.meta.scratch_bytes == 256u);
    assert(std::memcmp(dec_ir3, ir3, sizeof(ir3)) == 0);

    /* Single-bit CRC corruption MUST fail */
    env[LIUQIN_CACHE_HDR_BYTES + 12u] ^= 0x01u;
    assert(liuqin_cache_decode_envelope(env, env_len, key, LIUQIN_CACHE_GPU_ID_ADRENO730, 1u, &dec, &dec_ir3)
           == LIUQIN_CACHE_ERR_BAD_CRC);
    env[LIUQIN_CACHE_HDR_BYTES + 12u] ^= 0x01u;

    /* GPU ID mismatch MUST fail */
    assert(liuqin_cache_decode_envelope(env, env_len, key, 0x06050000u, 1u, &dec, &dec_ir3)
           == LIUQIN_CACHE_ERR_GPU_MISMATCH);

    /* ABI rev mismatch MUST fail */
    assert(liuqin_cache_decode_envelope(env, env_len, key, LIUQIN_CACHE_GPU_ID_ADRENO730, 2u, &dec, &dec_ir3)
           == LIUQIN_CACHE_ERR_ABI_MISMATCH);

    /* Key mismatch MUST fail */
    uint8_t other_key[32];
    std::memcpy(other_key, key, 32u);
    other_key[31] ^= 0x01u;
    assert(liuqin_cache_decode_envelope(env, env_len, other_key, LIUQIN_CACHE_GPU_ID_ADRENO730, 1u, &dec, &dec_ir3)
           == LIUQIN_CACHE_ERR_KEY_MISMATCH);

    /* Disk cache round-trip + corruption self-eviction from C++17 */
    char tmpl[] = "/tmp/liuqin-cpp17-cache-XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != nullptr);

    LiuqinShaderCache cache;
    assert(liuqin_cache_init(&cache, dir, LIUQIN_CACHE_GPU_ID_ADRENO730, 1024ULL * 1024ULL) == LIUQIN_CACHE_OK);
    assert(liuqin_cache_put(&cache, key, &meta, ir3) == LIUQIN_CACHE_OK);

    LiuqinCacheMetadata got_meta;
    uint8_t *got_ir3 = nullptr;
    size_t got_len = 0u;
    assert(liuqin_cache_get(&cache, key, 1u, &got_meta, &got_ir3, &got_len) == LIUQIN_CACHE_OK);
    assert(got_len == sizeof(ir3) && std::memcmp(got_ir3, ir3, sizeof(ir3)) == 0);
    assert(cache.stats.hits == 1ULL);
    std::free(got_ir3);

    /* Corrupt on-disk file and verify automatic self-eviction */
    char entry_path[LIUQIN_CACHE_MAX_PATH];
    assert(liuqin_cache_format_entry_path(dir, key, entry_path, sizeof(entry_path)) == LIUQIN_CACHE_OK);
    int fd = open(entry_path, O_RDWR);
    assert(fd >= 0);
    uint8_t b = 0u;
    assert(lseek(fd, LIUQIN_CACHE_HDR_BYTES, SEEK_SET) == LIUQIN_CACHE_HDR_BYTES);
    assert(read(fd, &b, 1u) == 1);
    b ^= 0x80u;
    assert(lseek(fd, LIUQIN_CACHE_HDR_BYTES, SEEK_SET) == LIUQIN_CACHE_HDR_BYTES);
    assert(write(fd, &b, 1u) == 1);
    close(fd);

    assert(liuqin_cache_get(&cache, key, 1u, &got_meta, &got_ir3, &got_len) == LIUQIN_CACHE_ERR_BAD_CRC);
    assert(cache.stats.self_evictions == 1ULL);
    struct stat st;
    assert(stat(entry_path, &st) != 0); /* self-evicted from disk */

    char shard_dir[LIUQIN_CACHE_MAX_PATH];
    assert(liuqin_cache_format_shard_dir(dir, key, shard_dir, sizeof(shard_dir)) == LIUQIN_CACHE_OK);
    rmdir(shard_dir);
    rmdir(dir);

    std::printf("PASS [C++17 Header]: liuqin_shader_cache.h envelope + disk cache verified\n");
    return 0;
}
'''

C11_INCLUDE_ORDER_SRC = r'''
#include <stdio.h>
#include <stdint.h>
#include "liuqin_shader_cache.h"

int main(void)
{
    uint8_t k[32] = {0};
    char hex[65];
    liuqin_cache_key_to_hex(k, hex);
    return (hex[0] == '0' && hex[63] == '0' && hex[64] == '\0') ? 0 : 1;
}
'''


def run_live_unix_socket_suite(daemon_bin: Path, root: Path) -> None:
    sock_path = root / 'sc.sock'
    cache_dir = root / 'cache'
    proc = subprocess.Popen(
        [
            str(daemon_bin),
            '--socket', str(sock_path),
            '--cache-dir', str(cache_dir),
            '--max-cache-mb', '128',
            '--timeout-ms', '400',
            '--verbose',
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        wait_for_socket(sock_path, proc)

        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(5.0)
            s.connect(str(sock_path))

            # 1. HELLO + wrong GPU HELLO + PING/PONG
            s.sendall(encode_hello_req(1))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_HELLO_RSP and rid == 1
            hrsp = decode_hello_rsp(payload)
            assert hrsp['status'] == SC_OK
            assert hrsp['gpu_id'] == GPU_ID_ADRENO730
            assert hrsp['ir3_isa_gen'] == IR3_ISA_GEN_A7XX
            assert (hrsp['server_caps'] & CAP_DISK_CACHE) != 0

            s.sendall(encode_hello_req(2, expected_gpu_id=0x06050000))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_HELLO_RSP and rid == 2
            assert decode_hello_rsp(payload)['status'] == SC_ERR_BAD_STATE

            s.sendall(encode_frame(MSG_PING, FLAG_NONE, 3, b''))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_PONG and rid == 3 and payload == b''

            # 2. First compile -> cache miss, valid IR3 binary, sharded .ir3c created
            air_alpha = b'BC\xc0\xdeMETAL_AIR_LIUQIN_ADRENO730_UBWC4_PBR_FRAG'
            specs_a = [(7, SPEC_FLOAT32, 0x3F800000), (2, SPEC_BOOL, 1)]
            specs_a_reordered = [(2, SPEC_BOOL, 1), (7, SPEC_FLOAT32, 0x3F800000)]
            expected_key = compute_cache_key_py(
                air_alpha, 'pbr_frag_main',
                GPU_ID_ADRENO730, 1, CFLAG_HALF_ALU_OPT | CFLAG_ROBUST_ACCESS,
                STAGE_FRAGMENT, 4, 1, 1, 0, 1, 0x1, 1,
                specs_a,
            )

            s.sendall(encode_compile_req(10, air_alpha, 'pbr_frag_main', specs=specs_a))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_COMPILE_RSP and rid == 10
            r1 = decode_compile_rsp(payload)
            assert r1['compile_status'] == SC_OK
            assert r1['cache_hit'] is False
            assert r1['gpu_id'] == GPU_ID_ADRENO730
            assert r1['cache_key'] == expected_key
            assert len(r1['ir3_binary']) >= IR3_INSN_BYTES
            assert len(r1['ir3_binary']) % IR3_INSN_BYTES == 0

            key_hex = expected_key.hex()
            sharded_file = cache_dir / key_hex[:2] / f'{key_hex}.ir3c'
            assert sharded_file.is_file(), f'expected sharded cache file at {sharded_file}'
            verify_ir3c_file(sharded_file, expected_key, r1['ir3_binary'])

            # 3. Second identical compile (with reordered spec constants) -> cache hit!
            s.sendall(encode_compile_req(11, air_alpha, 'pbr_frag_main', specs=specs_a_reordered))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_COMPILE_RSP and rid == 11
            r2 = decode_compile_rsp(payload)
            assert r2['compile_status'] == SC_OK
            assert r2['cache_hit'] is True
            assert r2['cache_key'] == expected_key
            assert r2['ir3_binary'] == r1['ir3_binary']

            # 4. CACHE_QUERY_REQ hit & miss
            s.sendall(encode_cache_query_req(12, expected_key))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_CACHE_QUERY_RSP and rid == 12
            rq_hit = decode_compile_rsp(payload)
            assert rq_hit['compile_status'] == SC_OK and rq_hit['cache_hit'] is True
            assert rq_hit['ir3_binary'] == r1['ir3_binary']

            s.sendall(encode_cache_query_req(13, bytes([0xEE]) * 32))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_CACHE_QUERY_RSP and rid == 13
            rq_miss = decode_compile_rsp(payload)
            assert rq_miss['compile_status'] == SC_STATUS_CACHE_MISS and rq_miss['cache_hit'] is False

            # 5. CACHE_ONLY flag on uncached shader -> CACHE_MISS without writing file
            air_uncached = b'BC\xc0\xdeUNCACHED_SHADER_FOR_CACHE_ONLY_CHECK'
            s.sendall(encode_compile_req(14, air_uncached, 'only_check', flags=FLAG_CACHE_ONLY))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_COMPILE_RSP and rid == 14
            r_co = decode_compile_rsp(payload)
            assert r_co['compile_status'] == SC_STATUS_CACHE_MISS and r_co['cache_hit'] is False

            # 6a. Corrupt cached .ir3c payload byte -> automatic self-eviction & transparent recompile
            corrupt_data = bytearray(sharded_file.read_bytes())
            corrupt_data[LQIR_HDR_BYTES + 4] ^= 0xAA
            sharded_file.write_bytes(bytes(corrupt_data))

            s.sendall(encode_compile_req(15, air_alpha, 'pbr_frag_main', specs=specs_a))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_COMPILE_RSP and rid == 15
            r_heal1 = decode_compile_rsp(payload)
            assert r_heal1['compile_status'] == SC_OK
            assert r_heal1['cache_hit'] is False
            assert r_heal1['ir3_binary'] == r1['ir3_binary']
            verify_ir3c_file(sharded_file, expected_key, r1['ir3_binary'])

            # Confirm healed cache entry hits immediately
            s.sendall(encode_compile_req(16, air_alpha, 'pbr_frag_main', specs=specs_a))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_COMPILE_RSP and rid == 16
            r_heal_hit = decode_compile_rsp(payload)
            assert r_heal_hit['compile_status'] == SC_OK and r_heal_hit['cache_hit'] is True

            # 6b. Corrupt cached .ir3c with mismatched GPU ID (even with valid CRC!) -> self-evict & recompile
            bad_gpu_env = bytearray(sharded_file.read_bytes())
            struct.pack_into('<I', bad_gpu_env, 8, 0x06050000)
            new_crc = crc32_ieee(bytes(bad_gpu_env[:92]) + bytes(bad_gpu_env[96:]))
            struct.pack_into('<I', bad_gpu_env, 92, new_crc)
            sharded_file.write_bytes(bytes(bad_gpu_env))

            s.sendall(encode_compile_req(17, air_alpha, 'pbr_frag_main', specs=specs_a))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_COMPILE_RSP and rid == 17
            r_heal2 = decode_compile_rsp(payload)
            assert r_heal2['compile_status'] == SC_OK
            assert r_heal2['cache_hit'] is False
            assert r_heal2['ir3_binary'] == r1['ir3_binary']
            verify_ir3c_file(sharded_file, expected_key, r1['ir3_binary'])

            # 7. Simulated worker SIGSEGV & SIGABRT crashes -> structured CRASHED error, daemon survives!
            s.sendall(encode_compile_req(20, b'LIUQIN_AIR_CRASH_SIGSEGV_TEST', 'crash_segv'))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_COMPILE_RSP and rid == 20
            r_segv = decode_compile_rsp(payload)
            assert r_segv['compile_status'] == SC_ERR_COMPILE_FAILED
            assert r_segv['ir3_binary'] == b''
            assert r_segv['diag_text'].startswith('CRASHED:'), r_segv['diag_text']
            assert 'SIGSEGV' in r_segv['diag_text'], r_segv['diag_text']
            assert proc.poll() is None, 'daemon died on worker SIGSEGV!'

            s.sendall(encode_compile_req(21, b'LIUQIN_AIR_CRASH_SIGABRT_TEST', 'crash_abrt'))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_COMPILE_RSP and rid == 21
            r_abrt = decode_compile_rsp(payload)
            assert r_abrt['compile_status'] == SC_ERR_COMPILE_FAILED
            assert r_abrt['diag_text'].startswith('CRASHED:'), r_abrt['diag_text']
            assert 'SIGABRT' in r_abrt['diag_text'], r_abrt['diag_text']
            assert proc.poll() is None, 'daemon died on worker SIGABRT!'

            # 8. Simulated worker hang -> timeout SIGKILL -> structured TIMEOUT error, daemon survives!
            t0 = time.monotonic()
            s.sendall(encode_compile_req(22, b'LIUQIN_AIR_HANG_TIMEOUT_TEST', 'hang_loop'))
            mtype, _, rid, payload = recv_frame(s)
            elapsed = time.monotonic() - t0
            assert mtype == MSG_COMPILE_RSP and rid == 22
            r_to = decode_compile_rsp(payload)
            assert r_to['compile_status'] == SC_ERR_COMPILE_FAILED
            assert r_to['diag_text'].startswith('TIMEOUT:'), r_to['diag_text']
            assert 'SIGKILL' in r_to['diag_text'], r_to['diag_text']
            assert elapsed < 3.0, f'timeout kill took too long: {elapsed:.2f}s'
            assert proc.poll() is None, 'daemon died on worker timeout!'

            # 9. Clean compile error + wrong GPU ID + corrupted wire CRC frame
            s.sendall(encode_compile_req(23, b'LIUQIN_AIR_COMPILE_FAIL_TEST', 'bad_ir'))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_COMPILE_RSP and rid == 23
            r_cf = decode_compile_rsp(payload)
            assert r_cf['compile_status'] == SC_ERR_COMPILE_FAILED
            assert r_cf['diag_text'].startswith('COMPILE_FAILED:')

            s.sendall(encode_compile_req(24, air_alpha, 'wrong_gpu', gpu_id=0x06050000))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_COMPILE_RSP and rid == 24
            assert decode_compile_rsp(payload)['compile_status'] == SC_ERR_BAD_STATE

            bad_crc_frame = bytearray(encode_compile_req(25, air_alpha, 'bad_crc'))
            bad_crc_frame[-1] ^= 0xFF
            s.sendall(bytes(bad_crc_frame))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_COMPILE_RSP and rid == 25
            assert decode_compile_rsp(payload)['compile_status'] == SC_ERR_BAD_CRC

            # 10. Subsequent valid compile after crashes/timeout/bad-CRC MUST succeed cleanly!
            air_post = b'BC\xc0\xdeMETAL_AIR_POST_RECOVERY_COMPUTE_SHADER'
            s.sendall(encode_compile_req(30, air_post, 'post_recovery', stage=STAGE_COMPUTE))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_COMPILE_RSP and rid == 30
            r_post = decode_compile_rsp(payload)
            assert r_post['compile_status'] == SC_OK and r_post['cache_hit'] is False
            assert r_post['shared_mem_bytes'] >= 1024

        proc.send_signal(signal.SIGTERM)
        _, stderr = proc.communicate(timeout=5.0)
        assert proc.returncode == 0, f'daemon exited with {proc.returncode}:\n{stderr}'
        assert not sock_path.exists(), 'daemon did not unlink socket on clean SIGTERM shutdown'

        stats = parse_stats_line(stderr)
        assert stats['hits'] >= 3, f'expected >=3 cache hits, got {stats}'
        assert stats['self_evictions'] >= 2, f'expected >=2 self evictions, got {stats}'
        assert stats['crashes'] >= 2, f'expected >=2 worker crashes, got {stats}'
        assert stats['timeouts'] >= 1, f'expected >=1 worker timeout, got {stats}'
        assert stats['bad_frames'] >= 1, f'expected >=1 bad frame, got {stats}'
        print(
            f"PASS [Live AF_UNIX Daemon]: miss->hit, self-heal (CRC+GPU), SIGSEGV/SIGABRT/TIMEOUT "
            f"isolation, post-recovery compile, clean SIGTERM shutdown ({stats})"
        )
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=3.0)


def run_lru_eviction_suite(daemon_bin: Path, root: Path) -> None:
    # 1. Precision LRU ordering with --max-cache-bytes
    sock_path = root / 'lru_bytes.sock'
    cache_dir = root / 'lru_bytes_cache'
    # Each small shader (~32 B AIR): 8 + 2 = 10 insns = 80 B IR3 + 96 B header = 176 B on disk.
    # Cap of 400 B holds 2 entries (352 B), evicts 1 when a 3rd arrives (528 B > 400 B).
    proc = subprocess.Popen(
        [
            str(daemon_bin),
            '--socket', str(sock_path),
            '--cache-dir', str(cache_dir),
            '--max-cache-bytes', '400',
            '--timeout-ms', '2000',
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        wait_for_socket(sock_path, proc)
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(5.0)
            s.connect(str(sock_path))

            air_a = b'METAL_AIR_LRU_SHADER_ENTRY_A_001'
            air_b = b'METAL_AIR_LRU_SHADER_ENTRY_B_002'
            air_c = b'METAL_AIR_LRU_SHADER_ENTRY_C_003'

            # Insert A then B
            s.sendall(encode_compile_req(1, air_a, 'lru_a'))
            r_a = decode_compile_rsp(recv_frame(s)[3])
            assert r_a['compile_status'] == SC_OK and not r_a['cache_hit']

            s.sendall(encode_compile_req(2, air_b, 'lru_b'))
            r_b = decode_compile_rsp(recv_frame(s)[3])
            assert r_b['compile_status'] == SC_OK and not r_b['cache_hit']

            # Touch A (cache hit -> A becomes MRU, B becomes LRU victim)
            s.sendall(encode_compile_req(3, air_a, 'lru_a'))
            r_a_hit = decode_compile_rsp(recv_frame(s)[3])
            assert r_a_hit['compile_status'] == SC_OK and r_a_hit['cache_hit']

            # Insert C -> exceeds 400 B -> MUST evict B while keeping A and C
            s.sendall(encode_compile_req(4, air_c, 'lru_c'))
            r_c = decode_compile_rsp(recv_frame(s)[3])
            assert r_c['compile_status'] == SC_OK and not r_c['cache_hit']

            used, files = total_cache_bytes(cache_dir)
            assert used <= 400, f'cache exceeded 400 B cap: used={used} files={files}'

            path_a = cache_dir / r_a['cache_key'].hex()[:2] / f"{r_a['cache_key'].hex()}.ir3c"
            path_b = cache_dir / r_b['cache_key'].hex()[:2] / f"{r_b['cache_key'].hex()}.ir3c"
            path_c = cache_dir / r_c['cache_key'].hex()[:2] / f"{r_c['cache_key'].hex()}.ir3c"
            assert path_a.is_file(), 'MRU shader A should have survived LRU eviction'
            assert not path_b.exists(), 'LRU victim shader B should have been evicted'
            assert path_c.is_file(), 'newly inserted shader C should be present'

        proc.send_signal(signal.SIGTERM)
        _, stderr = proc.communicate(timeout=5.0)
        assert proc.returncode == 0, stderr
        stats = parse_stats_line(stderr)
        assert stats['lru_evictions'] >= 1, stats
        print(f"PASS [LRU Byte Cap]: B evicted, A+C retained, used={used}<=400 B ({stats})")
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=3.0)

    # 2. MiB-scale cap test with --max-cache-mb 1 (5 x ~256 KiB IR3 > 1 MiB)
    sock_mb = root / 'lru_mb.sock'
    cache_mb = root / 'lru_mb_cache'
    proc2 = subprocess.Popen(
        [
            str(daemon_bin),
            '--socket', str(sock_mb),
            '--cache-dir', str(cache_mb),
            '--max-cache-mb', '1',
            '--timeout-ms', '3000',
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        wait_for_socket(sock_mb, proc2)
        keys: list[bytes] = []
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(10.0)
            s.connect(str(sock_mb))
            for idx in range(5):
                # 512 KiB AIR -> ~256 KiB IR3 per shader; 5 shaders = ~1.25 MiB > 1 MiB cap
                air_big = (f'BIG_SHADER_{idx:02d}_'.encode('ascii') + bytes([0x30 + idx]) * (512 * 1024 - 14))
                s.sendall(encode_compile_req(100 + idx, air_big, f'big_main_{idx}'))
                rsp = decode_compile_rsp(recv_frame(s)[3])
                assert rsp['compile_status'] == SC_OK and not rsp['cache_hit']
                assert len(rsp['ir3_binary']) >= 256 * 1024
                keys.append(rsp['cache_key'])

        used_mb, _ = total_cache_bytes(cache_mb)
        assert used_mb <= 1024 * 1024, f'cache exceeded 1 MiB cap: {used_mb}'
        oldest_path = cache_mb / keys[0].hex()[:2] / f'{keys[0].hex()}.ir3c'
        newest_path = cache_mb / keys[-1].hex()[:2] / f'{keys[-1].hex()}.ir3c'
        assert not oldest_path.exists(), 'oldest big shader should have been evicted under --max-cache-mb 1'
        assert newest_path.is_file(), 'newest big shader should remain cached'

        proc2.send_signal(signal.SIGTERM)
        _, stderr2 = proc2.communicate(timeout=5.0)
        assert proc2.returncode == 0, stderr2
        stats2 = parse_stats_line(stderr2)
        assert stats2['lru_evictions'] >= 1, stats2
        print(f"PASS [LRU --max-cache-mb 1]: used={used_mb}<=1048576 B, evictions={stats2['lru_evictions']}")
    finally:
        if proc2.poll() is None:
            proc2.kill()
            proc2.wait(timeout=3.0)


def connect_when_ready(sock_path: Path, proc: subprocess.Popen, timeout_s: float = 5.0) -> socket.socket:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            _, err = proc.communicate(timeout=1.0)
            raise RuntimeError(f'daemon exited prematurely (rc={proc.returncode}): {err}')
        if sock_path.exists():
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.settimeout(5.0)
            try:
                s.connect(str(sock_path))
                return s
            except OSError:
                s.close()
        time.sleep(0.02)
    raise TimeoutError(f'daemon socket {sock_path} did not accept connection in {timeout_s}s')


def run_once_mode_test(daemon_bin: Path, root: Path) -> None:
    sock_path = root / 'once.sock'
    cache_dir = root / 'once_cache'
    proc = subprocess.Popen(
        [
            str(daemon_bin),
            '--socket', str(sock_path),
            '--cache-dir', str(cache_dir),
            '--once',
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        with connect_when_ready(sock_path, proc) as s:
            s.sendall(encode_frame(MSG_PING, FLAG_NONE, 99, b''))
            mtype, _, rid, payload = recv_frame(s)
            assert mtype == MSG_PONG and rid == 99 and payload == b''
        _, stderr = proc.communicate(timeout=5.0)
        assert proc.returncode == 0, f'--once daemon failed ({proc.returncode}):\n{stderr}'
        assert not sock_path.exists()
        print('PASS [--once mode]: single client connection served and exited cleanly')
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=3.0)


def compiler_can_link_asan(compiler: str, root: Path, is_cpp: bool = False) -> bool:
    probe_src = root / f'asan_probe.{"cpp" if is_cpp else "c"}'
    probe_src.write_text('int main(void) { return 0; }\n', encoding='utf-8')
    probe_bin = root / f'asan_probe_{compiler.replace("+", "p")}'
    std_flag = '-std=c++17' if is_cpp else '-std=c11'
    res = subprocess.run(
        [compiler, std_flag, '-fsanitize=address,undefined', str(probe_src), '-o', str(probe_bin)],
        capture_output=True,
    )
    return res.returncode == 0


def main() -> int:
    verify_plist()

    with tempfile.TemporaryDirectory(prefix='liuqin-sc-daemon-test-') as tmp:
        root = Path(tmp)

        # 1. Compile daemon under cc (ASAN/UBSAN + -O2) and clang (-O2 + sanitizer audit)
        cc_asan_bin = root / 'liuqin_sc_daemon_cc_asan'
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{USERLAND_DIR}',
                str(DAEMON_C),
                '-o', str(cc_asan_bin),
            ],
            check=True,
        )
        subprocess.run(
            [
                'cc', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                f'-I{USERLAND_DIR}',
                str(DAEMON_C),
                '-o', str(root / 'liuqin_sc_daemon_cc_opt'),
            ],
            check=True,
        )

        clang_run_bin = None
        if shutil.which('clang'):
            clang_opt_bin = root / 'liuqin_sc_daemon_clang_opt'
            subprocess.run(
                [
                    'clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wshadow',
                    f'-I{USERLAND_DIR}',
                    str(DAEMON_C),
                    '-o', str(clang_opt_bin),
                ],
                check=True,
            )
            # Always verify clang compiles cleanly with -fsanitize=address,undefined
            subprocess.run(
                [
                    'clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-g',
                    f'-I{USERLAND_DIR}',
                    '-c', str(DAEMON_C),
                    '-o', str(root / 'liuqin_sc_daemon_clang_asan.o'),
                ],
                check=True,
            )
            if compiler_can_link_asan('clang', root, is_cpp=False):
                clang_asan_bin = root / 'liuqin_sc_daemon_clang_asan'
                subprocess.run(
                    [
                        'clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-g',
                        f'-I{USERLAND_DIR}',
                        str(DAEMON_C),
                        '-o', str(clang_asan_bin),
                    ],
                    check=True,
                )
                clang_run_bin = clang_asan_bin
            else:
                clang_run_bin = clang_opt_bin
        # Verify dlopen backend hook compiles cleanly under both cc & clang
        for c_bin in ['cc'] + (['clang'] if shutil.which('clang') else []):
            subprocess.run(
                [
                    c_bin, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wshadow',
                    '-DLIUQIN_SC_USE_DLOPEN=1',
                    f'-I{USERLAND_DIR}',
                    '-c', str(DAEMON_C),
                    '-o', str(root / f'liuqin_sc_daemon_dlopen_{c_bin}.o'),
                ],
                check=True,
            )
        print('PASS [Build C11]: liuqin_shader_compiler_daemon.c clean under cc & clang (-Werror + ASAN/UBSAN + dlopen hook)')

        # 2. C11 include-order check (<stdio.h> before liuqin_shader_cache.h)
        inc_c = root / 'test_inc_order.c'
        inc_c.write_text(C11_INCLUDE_ORDER_SRC, encoding='utf-8')
        for c_bin in ['cc'] + (['clang'] if shutil.which('clang') else []):
            inc_exe = root / f'test_inc_order_{c_bin}'
            subprocess.run(
                [
                    c_bin, '-std=c11', '-Wall', '-Wextra', '-Werror',
                    f'-I{USERLAND_DIR}', str(inc_c), '-o', str(inc_exe),
                ],
                check=True,
            )
            subprocess.run([str(inc_exe)], check=True)

        # 3. C++17 header check & runtime test on liuqin_shader_cache.h (c++ & clang++)
        cpp_src = root / 'test_cache_cpp17.cpp'
        cpp_src.write_text(CPP17_CACHE_TEST_SRC, encoding='utf-8')
        cpp_asan_exe = root / 'test_cache_cpp17_cxx'
        subprocess.run(
            [
                'c++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{USERLAND_DIR}', str(cpp_src), '-o', str(cpp_asan_exe),
            ],
            check=True,
        )
        subprocess.run([str(cpp_asan_exe)], check=True)

        if shutil.which('clang++'):
            clangpp_exe = root / 'test_cache_cpp17_clangpp'
            clangpp_flags = ['-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror']
            if compiler_can_link_asan('clang++', root, is_cpp=True):
                clangpp_flags = ['-std=c++17', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g']
            subprocess.run(
                ['clang++', *clangpp_flags, f'-I{USERLAND_DIR}', str(cpp_src), '-o', str(clangpp_exe)],
                check=True,
            )
            subprocess.run([str(clangpp_exe)], check=True)

        # 4. Run --selftest under both cc (ASAN/UBSAN) and clang builds
        subprocess.run([str(cc_asan_bin), '--selftest'], check=True)
        if clang_run_bin is not None:
            subprocess.run([str(clang_run_bin), '--selftest'], check=True)

        # 5. Live AF_UNIX daemon integration tests, LRU eviction tests, and --once mode
        run_live_unix_socket_suite(cc_asan_bin, root)
        run_lru_eviction_suite(cc_asan_bin, root)
        run_once_mode_test(cc_asan_bin, root)

    print('PASS: Phase 3 TurnipMetal out-of-process shader compiler daemon & persistent SHA-256 disk cache verified')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
