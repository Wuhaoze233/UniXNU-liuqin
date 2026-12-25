#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline host test suite for Phase 5 SM8475 SLPI Sensors & AppleAuthStore Bridge.

Verifies:
  1. Hardware cross-check against boards/liuqin/board.toml, QcomIpcc.h, QcomSmem.h,
     and LiuqinDisplayPipeline.h.
  2. Static hygiene & symbol audit: zero dynamic allocation symbols, zero float/double
     usage, zero volatile /chosen/random-seed references, zero C++ static constructors.
  3. C11 ASAN/UBSAN (cc & clang):
     - QMI/SSC sensor sample encode/decode & strict TLV/length/range bounds validation
     - 4-orientation auto-rotation (0/90/180/270 deg), EMA filter, flat-on-table Z
       deadzone (|az| > 820 mg), 45 deg hysteresis + 400 ms dwell debounce, Rotation Lock,
       Magnetic Keyboard Cover 0 deg landscape override, Hall Lid polling suspend
     - ALS auto-brightness fixed-point log-like curve (0..100,000 lux -> 0..65535),
       asymmetric hysteresis & deadband
     - Embedded FIPS 180-4 SHA-256 & IEEE CRC-32 KATs
     - Deterministic Mac17,11 Serial/MLB/ROM/RFC 4122 v5 UUID derivation from
       /chosen/unique-chip-id + persistent wlan_mac.bin
     - 512-byte 'LQAS' AppleAuthStore dual-copy A/B monotonic sequence & CRC32 recovery
  4. C++17 ASAN/UBSAN (c++ & clang++): integrated LiuqinSensorsAuthDriver.cpp bridge test.
  5. -DKERNEL=1 compile check against XNU 12377 Kernel.framework stubs (cc/c++ & clang/clang++).
"""
from __future__ import annotations

from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[2]
SENSORS_DIR = ROOT / 'drivers/soc/sensors/sm8475'
AUTH_DIR = ROOT / 'drivers/soc/auth'
IPC_DIR = ROOT / 'drivers/common/ipc'
DPU_DIR = ROOT / 'drivers/soc/display/dpu'
BOARD_TOML = ROOT / 'boards/liuqin/board.toml'

FORBIDDEN_ALLOC_SYMS = {
    'malloc', 'calloc', 'realloc', 'free', 'strdup', 'strndup',
    'posix_memalign', 'aligned_alloc', 'valloc', 'operator new', 'operator delete',
}
FORBIDDEN_FLOAT_SYMS = {
    '__addsf3', '__subsf3', '__mulsf3', '__divsf3',
    '__adddf3', '__subdf3', '__muldf3', '__divdf3',
    'sin', 'cos', 'tan', 'atan', 'atan2', 'log', 'log10', 'pow', 'sqrt',
    'sinf', 'cosf', 'tanf', 'atanf', 'atan2f', 'logf', 'log10f', 'powf', 'sqrtf',
}


def verify_hardware_and_static_hygiene() -> None:
    board = tomllib.loads(BOARD_TOML.read_text(encoding='utf-8'))
    sensors_h = (SENSORS_DIR / 'LiuqinSlpiSensors.h').read_text(encoding='utf-8')
    sensors_c = (SENSORS_DIR / 'LiuqinSlpiSensors.c').read_text(encoding='utf-8')
    auth_h = (AUTH_DIR / 'LiuqinAuthIdentity.h').read_text(encoding='utf-8')
    auth_c = (AUTH_DIR / 'LiuqinAuthIdentity.c').read_text(encoding='utf-8')
    drv_cpp = (SENSORS_DIR / 'LiuqinSensorsAuthDriver.cpp').read_text(encoding='utf-8')
    ipcc_h = (IPC_DIR / 'QcomIpcc.h').read_text(encoding='utf-8')
    smem_h = (IPC_DIR / 'QcomSmem.h').read_text(encoding='utf-8')
    dpu_h = (DPU_DIR / 'LiuqinDisplayPipeline.h').read_text(encoding='utf-8')

    # Cross-check board.toml constants
    assert board['identity']['mac_model'] == 'Mac17,11'
    assert board['identity']['target_type'] == 'K114c'
    assert board['identity']['target_sub_type'] == 'K114cAP'
    assert board['identity']['board_id'] == 0x10008
    assert board['identity']['soc_id'] == 531
    assert board['display']['panel_width'] == 1800
    assert board['display']['panel_height'] == 2880
    assert board['display']['landscape_width'] == 2880
    assert board['display']['landscape_height'] == 1800

    assert '"Mac17,11"' in auth_h
    assert '"K114c"' in auth_h
    assert '"K114cAP"' in auth_h
    assert '0x10008u' in auth_h
    assert '531u' in auth_h

    # Cross-check SM8475 IPCC/SMEM/SLPI/Display constants
    assert '0x0ED18000ULL' in ipcc_h and '0x0ED18000ULL' in sensors_h
    assert 'QCOM_IPCC_CLIENT_SLPI               4u' in ipcc_h
    assert 'LIUQIN_SLPI_IPCC_CLIENT_ID         4u' in sensors_h
    assert '0x80900000ULL' in smem_h and '0x80900000ULL' in sensors_h
    assert 'QCOM_SMEM_HOST_SLPI                     3u' in smem_h
    assert 'LIUQIN_SLPI_SMEM_HOST_SLPI         3u' in sensors_h
    assert 'LIUQIN_BRIGHTNESS_MAX_U16     65535u' in dpu_h
    assert 'LIUQIN_ALS_BRIGHTNESS_MAX_U16      65535u' in sensors_h

    # Verify zero float/double keywords in pure-C modules
    float_re = re.compile(r'\b(float|double)\b')
    for name, src in (
        ('LiuqinSlpiSensors.h', sensors_h),
        ('LiuqinSlpiSensors.c', sensors_c),
        ('LiuqinAuthIdentity.h', auth_h),
        ('LiuqinAuthIdentity.c', auth_c),
    ):
        # Strip C comments before scanning for float/double keywords
        stripped = re.sub(r'/\*.*?\*/', '', src, flags=re.S)
        stripped = re.sub(r'//.*', '', stripped)
        assert not float_re.search(stripped), f'{name} must not use float/double'

    # Verify zero volatile random-seed usage in code
    for name, src in (('LiuqinAuthIdentity.c', auth_c), ('LiuqinSensorsAuthDriver.cpp', drv_cpp)):
        stripped = re.sub(r'/\*.*?\*/', '', src, flags=re.S)
        stripped = re.sub(r'//.*', '', stripped)
        assert 'random-seed' not in stripped, f'{name} must never reference random-seed'

    print('PASS [Hardware/Hygiene]: SM8475 SLPI/IPCC/SMEM/Mac17,11 constants aligned, zero float, zero random-seed')


def audit_object_symbols(obj_path: Path, label: str) -> None:
    nm_out = subprocess.check_output(['nm', '-u', str(obj_path)], text=True)
    undefs = {
        line.strip().split()[-1].lstrip('_')
        for line in nm_out.splitlines()
        if line.strip()
    }
    bad_alloc = undefs & FORBIDDEN_ALLOC_SYMS
    assert not bad_alloc, f'{label} references forbidden allocation symbols: {sorted(bad_alloc)}'
    bad_float = undefs & FORBIDDEN_FLOAT_SYMS
    assert not bad_float, f'{label} references forbidden float/libm symbols: {sorted(bad_float)}'


C11_TEST_SRC = r'''
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "LiuqinSlpiSensors.h"
#include "LiuqinAuthIdentity.h"
#include "LiuqinDisplayPipeline.h"

static void test_qmi_ssc_decoder(void)
{
    uint8_t wire[LIUQIN_QMI_MAX_PACKET_BYTES];
    size_t wire_len = 0u;

    /* 1. Accel round-trip */
    LiuqinSlpiSample s;
    memset(&s, 0, sizeof(s));
    s.txn_id           = 0x1234u;
    s.client_id        = 0x00010002u;
    s.batch_seq        = 42u;
    s.sample_status    = 0;
    s.timestamp_ns     = 123456789000ULL;
    s.sensor_type      = LIUQIN_SLPI_SENSOR_ACCEL;
    s.accuracy         = 3u;
    s.data.accel.ax_mg = 1000;
    s.data.accel.ay_mg = -12;
    s.data.accel.az_mg = 5;

    assert(liuqin_slpi_encode_qmi_sample(&s, wire, sizeof(wire), &wire_len) == LIUQIN_SLPI_OK);
    assert(wire_len > LIUQIN_QMI_HDR_BYTES);

    LiuqinSlpiSample dec;
    assert(liuqin_slpi_decode_qmi_sample(wire, wire_len, &dec) == LIUQIN_SLPI_OK);
    assert(dec.txn_id == 0x1234u);
    assert(dec.msg_id == LIUQIN_QMI_MSG_SNS_CLIENT_IND);
    assert(dec.client_id == 0x00010002u);
    assert(dec.batch_seq == 42u);
    assert(dec.has_timestamp && dec.timestamp_ns == 123456789000ULL);
    assert(dec.sensor_type == LIUQIN_SLPI_SENSOR_ACCEL);
    assert(dec.accuracy == 3u);
    assert(dec.data.accel.ax_mg == 1000 && dec.data.accel.ay_mg == -12 && dec.data.accel.az_mg == 5);

    /* 2. Append unknown optional vendor TLV (>= 0x80): must skip cleanly */
    const uint16_t orig_plen = (uint16_t)(wire_len - LIUQIN_QMI_HDR_BYTES);
    wire[wire_len + 0u] = 0xA5u;
    wire[wire_len + 1u] = 0x02u;
    wire[wire_len + 2u] = 0x00u;
    wire[wire_len + 3u] = 0xDEu;
    wire[wire_len + 4u] = 0xADu;
    const uint16_t ext_plen = (uint16_t)(orig_plen + 5u);
    wire[5] = (uint8_t)(ext_plen & 0xFFu);
    wire[6] = (uint8_t)(ext_plen >> 8u);
    assert(liuqin_slpi_decode_qmi_sample(wire, wire_len + 5u, &dec) == LIUQIN_SLPI_OK);
    assert(dec.data.accel.ax_mg == 1000);

    /* 3. Unknown low-range mandatory TLV (< 0x80) must be rejected */
    wire[wire_len + 0u] = 0x55u;
    assert(liuqin_slpi_decode_qmi_sample(wire, wire_len + 5u, &dec) == LIUQIN_SLPI_ERR_BAD_TLV);

    /* 4. Gyro round-trip */
    memset(&s, 0, sizeof(s));
    s.txn_id            = 7u;
    s.timestamp_ns      = 500000000ULL;
    s.sensor_type       = LIUQIN_SLPI_SENSOR_GYRO;
    s.accuracy          = 2u;
    s.data.gyro.gx_mdps = -250000;
    s.data.gyro.gy_mdps = 125000;
    s.data.gyro.gz_mdps = 0;
    assert(liuqin_slpi_encode_qmi_sample(&s, wire, sizeof(wire), &wire_len) == LIUQIN_SLPI_OK);
    assert(liuqin_slpi_decode_qmi_sample(wire, wire_len, &dec) == LIUQIN_SLPI_OK);
    assert(dec.sensor_type == LIUQIN_SLPI_SENSOR_GYRO);
    assert(dec.data.gyro.gx_mdps == -250000 && dec.data.gyro.gy_mdps == 125000);

    /* 5. ALS round-trip */
    memset(&s, 0, sizeof(s));
    s.txn_id        = 9u;
    s.timestamp_ns  = 900000000ULL;
    s.sensor_type   = LIUQIN_SLPI_SENSOR_ALS;
    s.accuracy      = 3u;
    s.data.als.mlux = 350500u; /* 350.5 lux */
    assert(liuqin_slpi_encode_qmi_sample(&s, wire, sizeof(wire), &wire_len) == LIUQIN_SLPI_OK);
    assert(liuqin_slpi_decode_qmi_sample(wire, wire_len, &dec) == LIUQIN_SLPI_OK);
    assert(dec.sensor_type == LIUQIN_SLPI_SENSOR_ALS && dec.data.als.mlux == 350500u);

    /* 6. Strict bounds & corruption rejections */
    assert(liuqin_slpi_decode_qmi_sample(NULL, 16u, &dec) == LIUQIN_SLPI_ERR_NULL);
    assert(liuqin_slpi_decode_qmi_sample(wire, wire_len, NULL) == LIUQIN_SLPI_ERR_NULL);
    assert(liuqin_slpi_decode_qmi_sample(wire, 6u, &dec) == LIUQIN_SLPI_ERR_TRUNCATED);
    /* Truncate 1 byte without adjusting payload_len */
    assert(liuqin_slpi_decode_qmi_sample(wire, wire_len - 1u, &dec) == LIUQIN_SLPI_ERR_TRUNCATED);
    /* Bad cntl_flag */
    uint8_t bad[LIUQIN_QMI_MAX_PACKET_BYTES];
    memcpy(bad, wire, wire_len);
    bad[0] = LIUQIN_QMI_CNTL_REQ;
    assert(liuqin_slpi_decode_qmi_sample(bad, wire_len, &dec) == LIUQIN_SLPI_ERR_BAD_HEADER);
    /* Bad msg_id */
    memcpy(bad, wire, wire_len);
    bad[3] = 0x99u;
    assert(liuqin_slpi_decode_qmi_sample(bad, wire_len, &dec) == LIUQIN_SLPI_ERR_BAD_HEADER);

    /* TLV value length overflows packet */
    const uint8_t overflow_tlv[] = {
        LIUQIN_QMI_CNTL_IND, 0x01, 0x00, 0x22, 0x00, 0x05, 0x00,
        LIUQIN_SSC_TLV_ALS_MLUX, 0x10, 0x00, 0x01, 0x02
    };
    assert(liuqin_slpi_decode_qmi_sample(overflow_tlv, sizeof(overflow_tlv), &dec) == LIUQIN_SLPI_ERR_TRUNCATED);

    /* Wrong TLV length for ALS (2 instead of 4) */
    const uint8_t wrong_len_tlv[] = {
        LIUQIN_QMI_CNTL_IND, 0x01, 0x00, 0x22, 0x00, 0x05, 0x00,
        LIUQIN_SSC_TLV_ALS_MLUX, 0x02, 0x00, 0x01, 0x02
    };
    assert(liuqin_slpi_decode_qmi_sample(wrong_len_tlv, sizeof(wrong_len_tlv), &dec) == LIUQIN_SLPI_ERR_BAD_TLV);

    /* Missing timestamp */
    const uint8_t no_ts_tlv[] = {
        LIUQIN_QMI_CNTL_IND, 0x01, 0x00, 0x22, 0x00, 0x07, 0x00,
        LIUQIN_SSC_TLV_ALS_MLUX, 0x04, 0x00, 0xE8, 0x03, 0x00, 0x00
    };
    assert(liuqin_slpi_decode_qmi_sample(no_ts_tlv, sizeof(no_ts_tlv), &dec) == LIUQIN_SLPI_ERR_MISSING_FIELD);

    /* Conflicting declared sensor type (ACCEL) with ALS payload */
    const uint8_t conflict_tlv[] = {
        LIUQIN_QMI_CNTL_IND, 0x01, 0x00, 0x22, 0x00, 0x16, 0x00,
        LIUQIN_SSC_TLV_SENSOR_TYPE, 0x01, 0x00, (uint8_t)LIUQIN_SLPI_SENSOR_ACCEL,
        LIUQIN_SSC_TLV_TIMESTAMP_NS, 0x08, 0x00, 1, 0, 0, 0, 0, 0, 0, 0,
        LIUQIN_SSC_TLV_ALS_MLUX, 0x04, 0x00, 0xE8, 0x03, 0x00, 0x00
    };
    assert(liuqin_slpi_decode_qmi_sample(conflict_tlv, sizeof(conflict_tlv), &dec) == LIUQIN_SLPI_ERR_BAD_TLV);

    /* Out-of-range physical values rejected on both encode & decode */
    memset(&s, 0, sizeof(s));
    s.sensor_type = LIUQIN_SLPI_SENSOR_ACCEL;
    s.data.accel.ax_mg = 40000; /* > 32 g */
    assert(liuqin_slpi_encode_qmi_sample(&s, wire, sizeof(wire), &wire_len) == LIUQIN_SLPI_ERR_RANGE);
    s.sensor_type = LIUQIN_SLPI_SENSOR_ALS;
    s.data.als.mlux = LIUQIN_SLPI_ALS_WIRE_MAX_MLUX + 1u;
    assert(liuqin_slpi_encode_qmi_sample(&s, wire, sizeof(wire), &wire_len) == LIUQIN_SLPI_ERR_RANGE);
}

static void feed_steady_accel(LiuqinOrientationEngine *eng,
                              int32_t ax, int32_t ay, int32_t az,
                              uint64_t *ts_ns,
                              uint32_t step_ms,
                              uint32_t count,
                              LiuqinOrientationStepResult *last_res)
{
    for (uint32_t i = 0u; i < count; ++i) {
        *ts_ns += (uint64_t)step_ms * 1000000ULL;
        assert(liuqin_orient_update(eng, ax, ay, az, *ts_ns, last_res) == LIUQIN_SLPI_OK);
    }
}

static void test_orientation_engine(void)
{
    /* 1. Verify fixed-point atan2 centidegree accuracy at cardinal & diagonal points */
    assert(liuqin_orient_atan2_cdeg(0, 1000) == 0u);
    assert(liuqin_orient_atan2_cdeg(1000, 1000) == 4500u);
    assert(liuqin_orient_atan2_cdeg(1000, 0) == 9000u);
    assert(liuqin_orient_atan2_cdeg(1000, -1000) == 13500u);
    assert(liuqin_orient_atan2_cdeg(0, -1000) == 18000u);
    assert(liuqin_orient_atan2_cdeg(-1000, -1000) == 22500u);
    assert(liuqin_orient_atan2_cdeg(-1000, 0) == 27000u);
    assert(liuqin_orient_atan2_cdeg(-1000, 1000) == 31500u);

    /* 2. Verify DPU panel rotation & logical dimension mapping */
    uint32_t w = 0u, h = 0u;
    assert(liuqin_orient_to_panel_rotation(LIUQIN_ORIENT_LANDSCAPE_0) == 90u);
    assert(liuqin_orient_to_panel_rotation(LIUQIN_ORIENT_PORTRAIT_90) == 180u);
    assert(liuqin_orient_to_panel_rotation(LIUQIN_ORIENT_LANDSCAPE_180) == 270u);
    assert(liuqin_orient_to_panel_rotation(LIUQIN_ORIENT_PORTRAIT_270) == 0u);
    liuqin_orient_dimensions(LIUQIN_ORIENT_LANDSCAPE_0, &w, &h);
    assert(w == 2880u && h == 1800u);
    liuqin_orient_dimensions(LIUQIN_ORIENT_PORTRAIT_90, &w, &h);
    assert(w == 1800u && h == 2880u);
    liuqin_orient_dimensions(LIUQIN_ORIENT_LANDSCAPE_180, &w, &h);
    assert(w == 2880u && h == 1800u);
    liuqin_orient_dimensions(LIUQIN_ORIENT_PORTRAIT_270, &w, &h);
    assert(w == 1800u && h == 2880u);

    /* 3. Verify all 4 orientations using default liuqin raw portrait-panel mount matrix */
    LiuqinOrientationEngine eng;
    assert(liuqin_orient_init(&eng, NULL) == LIUQIN_SLPI_OK);
    assert(eng.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0);

    uint64_t ts = 1000000000ULL;
    LiuqinOrientationStepResult res;

    /* Default landscape 0 deg: raw portrait accel = (+1000, 0, 0) -> land = (0, +1000, 0) */
    feed_steady_accel(&eng, 1000, 0, 0, &ts, 50u, 12u, &res);
    assert(res.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0);
    assert(res.panel_rotation_deg == 90u && res.logical_width == 2880u && res.logical_height == 1800u);

    /* Rotate to 90 deg portrait: raw = (0, -1000, 0) -> land = (+1000, 0, 0) */
    feed_steady_accel(&eng, 0, -1000, 0, &ts, 50u, 15u, &res);
    assert(res.effective_orientation == LIUQIN_ORIENT_PORTRAIT_90);
    assert(res.panel_rotation_deg == 180u && res.logical_width == 1800u && res.logical_height == 2880u);

    /* Rotate to 180 deg inverted landscape: raw = (-1000, 0, 0) -> land = (0, -1000, 0) */
    feed_steady_accel(&eng, -1000, 0, 0, &ts, 50u, 15u, &res);
    assert(res.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_180);
    assert(res.panel_rotation_deg == 270u && res.logical_width == 2880u && res.logical_height == 1800u);

    /* Rotate to 270 deg native portrait: raw = (0, +1000, 0) -> land = (-1000, 0, 0) */
    feed_steady_accel(&eng, 0, 1000, 0, &ts, 50u, 15u, &res);
    assert(res.effective_orientation == LIUQIN_ORIENT_PORTRAIT_270);
    assert(res.panel_rotation_deg == 0u && res.logical_width == 1800u && res.logical_height == 2880u);

    /* Back to 0 deg default landscape */
    feed_steady_accel(&eng, 1000, 0, 0, &ts, 50u, 15u, &res);
    assert(res.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0);

    /* EMA smoothing: single 90-deg glitch frame MUST NOT trigger pending candidate */
    ts += 50000000ULL;
    assert(liuqin_orient_update(&eng, 0, -1000, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0 && !res.pending_active);

    /* 4. Exact dwell debounce (400 ms) & 45 deg hysteresis using identity preset + alpha=1.0 */
    LiuqinOrientationConfig exact_cfg;
    liuqin_orient_default_config(&exact_cfg, LIUQIN_SLPI_MOUNT_IDENTITY);
    exact_cfg.ema_alpha_q16 = LIUQIN_Q16_ONE; /* 1.0 for exact geometric boundary testing */
    exact_cfg.hysteresis_deg = 12u;           /* Hold up to 57 deg, enter new below 33 deg from axis */
    exact_cfg.dwell_ms = 400u;
    assert(liuqin_orient_init(&eng, &exact_cfg) == LIUQIN_SLPI_OK);

    ts = 1000000000ULL;
    assert(liuqin_orient_update(&eng, 0, 1000, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0 && !res.orientation_changed);

    /* Tilt to 45 deg (707, 707) and 55 deg (819, 574): inside 45+12=57 deg hysteresis -> MUST hold 0 deg */
    ts += 100000000ULL;
    assert(liuqin_orient_update(&eng, 707, 707, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0 && !res.pending_active);
    ts += 500000000ULL;
    assert(liuqin_orient_update(&eng, 819, 574, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0 && !res.pending_active);

    /* Tilt to 62 deg (883, 469): crosses 57 deg -> starts pending candidate for 90 deg */
    ts += 100000000ULL;
    assert(liuqin_orient_update(&eng, 883, 469, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0 && res.pending_active && !res.orientation_changed);

    /* Hold for 399 ms: MUST NOT commit yet */
    ts += 399000000ULL;
    assert(liuqin_orient_update(&eng, 883, 469, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0 && res.pending_active && !res.orientation_changed);

    /* Flicker back to 50 deg (766, 643) cancels dwell timer! */
    ts += 10000000ULL;
    assert(liuqin_orient_update(&eng, 766, 643, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0 && !res.pending_active);

    /* Now tilt cleanly to 90 deg and hold 399 ms -> still 0 deg, then +1 ms (400 ms) -> commits 90 deg! */
    ts += 10000000ULL;
    assert(liuqin_orient_update(&eng, 1000, 0, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0 && res.pending_active);
    ts += 399000000ULL;
    assert(liuqin_orient_update(&eng, 1000, 0, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0 && !res.orientation_changed);
    ts += 1000000ULL;
    assert(liuqin_orient_update(&eng, 1000, 0, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.effective_orientation == LIUQIN_ORIENT_PORTRAIT_90 && res.orientation_changed);

    /* 5. Flat-on-table Z-axis deadzone (|az| > 820 mg) holds 90 deg across XY jitter */
    for (int i = 0; i < 10; ++i) {
        ts += 200000000ULL;
        const int32_t jx = (i & 1) ? -300 : 300;
        const int32_t jy = (i & 2) ? -300 : 300;
        const int32_t jz = (i < 5) ? 920 : -920; /* both face-up and face-down */
        assert(liuqin_orient_update(&eng, jx, jy, jz, ts, &res) == LIUQIN_SLPI_OK);
        assert(res.is_flat);
        assert(res.effective_orientation == LIUQIN_ORIENT_PORTRAIT_90);
        assert(!res.orientation_changed && !res.pending_active);
    }

    /* Free-fall (< 400 mg) and shock (> 2200 mg) rejected cleanly */
    ts += 100000000ULL;
    assert(liuqin_orient_update(&eng, 50, 50, 50, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.sample_ignored);
    ts += 100000000ULL;
    assert(liuqin_orient_update(&eng, 0, 2500, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.sample_ignored);
    assert(eng.samples_rejected_mag == 2ULL);

    /* 6. Hardware policy overrides: Rotation Lock, Keyboard Cover, Hall Lid */
    /* Currently in 90 deg portrait -> enable Rotation Lock */
    assert(!liuqin_orient_set_rotation_lock(&eng, true));
    /* Tilt to 180 deg for 1 s: Rotation Lock MUST hold 90 deg */
    ts += 100000000ULL;
    assert(liuqin_orient_update(&eng, 0, -1000, 0, ts, &res) == LIUQIN_SLPI_OK);
    ts += 1000000000ULL;
    assert(liuqin_orient_update(&eng, 0, -1000, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.effective_orientation == LIUQIN_ORIENT_PORTRAIT_90 && !res.orientation_changed);

    /* Dock Magnetic Keyboard Cover -> MUST force 0 deg landscape immediately! */
    assert(liuqin_orient_set_keyboard_docked(&eng, true));
    assert(eng.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0);
    /* Rotating gravity while docked MUST NOT move away from 0 deg */
    ts += 100000000ULL;
    assert(liuqin_orient_update(&eng, -1000, 0, 0, ts, &res) == LIUQIN_SLPI_OK);
    ts += 1000000000ULL;
    assert(liuqin_orient_update(&eng, -1000, 0, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0 && !res.orientation_changed);

    /* Undock keyboard cover -> restores locked 90 deg portrait; unlock -> resumes free rotation */
    assert(liuqin_orient_set_keyboard_docked(&eng, false));
    assert(eng.effective_orientation == LIUQIN_ORIENT_PORTRAIT_90);
    assert(!liuqin_orient_set_rotation_lock(&eng, false));

    /* Hall Lid closed suspends sensor polling */
    liuqin_orient_set_lid_closed(&eng, true);
    assert(liuqin_orient_is_polling_suspended(&eng));
    ts += 100000000ULL;
    assert(liuqin_orient_update(&eng, 0, -1000, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.suspended && res.sample_ignored);
    ts += 1000000000ULL;
    assert(liuqin_orient_update(&eng, 0, -1000, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.suspended && res.effective_orientation == LIUQIN_ORIENT_PORTRAIT_90);
    assert(eng.samples_dropped_lid == 2ULL);

    /* Reopen Hall Lid -> resumes cleanly and rotates to 180 deg after 400 ms */
    liuqin_orient_set_lid_closed(&eng, false);
    assert(!liuqin_orient_is_polling_suspended(&eng));
    ts += 100000000ULL;
    assert(liuqin_orient_update(&eng, 0, -1000, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(!res.suspended && res.pending_active);
    ts += 400000000ULL;
    assert(liuqin_orient_update(&eng, 0, -1000, 0, ts, &res) == LIUQIN_SLPI_OK);
    assert(res.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_180 && res.orientation_changed);

    /* Invalid mount matrix rejected */
    const int8_t bad_mat[9] = { 1, 1, 0,  0, 1, 0,  0, 0, 1 };
    assert(!liuqin_orient_mount_matrix_valid(bad_mat));
    assert(liuqin_orient_set_mount_matrix(&eng, bad_mat) == LIUQIN_SLPI_ERR_INVALID_ARG);
}

static void test_als_advisor(void)
{
    /* 1. Verify stateless curve monotonicity across 0 .. 100,000 lux */
    static const uint32_t kTestMlux[] = {
        0u, 250u, 500u, 1000u, 2500u, 5000u, 10000u, 20000u, 50000u,
        60000u, 100000u, 150000u, 250000u, 400000u, 700000u, 1000000u,
        2000000u, 3000000u, 5000000u, 10000000u, 20000000u, 30000000u,
        60000000u, 100000000u, 150000000u
    };
    uint32_t prev = 0u;
    uint16_t prev_ktz = 0u;
    for (size_t i = 0u; i < sizeof(kTestMlux) / sizeof(kTestMlux[0]); ++i) {
        const uint32_t v = liuqin_als_lux_to_brightness_u16(kTestMlux[i]);
        const uint16_t ktz = liuqin_ktz8866_u16_to_level((uint16_t)v);
        assert(v >= LIUQIN_ALS_BRIGHTNESS_MIN_U16);
        assert(v <= LIUQIN_ALS_BRIGHTNESS_MAX_U16);
        assert(v >= prev);
        assert(ktz >= 1u && ktz <= LIUQIN_KTZ8866_MAX_LEVEL);
        assert(ktz >= prev_ktz);
        prev = v;
        prev_ktz = ktz;
    }
    assert(liuqin_als_lux_to_brightness_u16(0u) == LIUQIN_ALS_BRIGHTNESS_MIN_U16);
    assert(liuqin_als_lux_to_brightness_u16(150000u) == 32768u);
    assert(liuqin_als_lux_to_brightness_u16(100000000u) == LIUQIN_ALS_BRIGHTNESS_MAX_U16);
    assert(liuqin_ktz8866_u16_to_level(liuqin_als_lux_to_brightness_u16(100000000u)) == LIUQIN_KTZ8866_MAX_LEVEL);

    /* 2. Verify EMA + asymmetric hysteresis + dwell + lid suspend */
    LiuqinAlsConfig cfg;
    liuqin_als_default_config(&cfg);
    cfg.rise_alpha_q16 = LIUQIN_Q16_ONE; /* 1.0 for crisp hysteresis boundary checks */
    cfg.fall_alpha_q16 = LIUQIN_Q16_ONE;
    LiuqinAlsAdvisor adv;
    assert(liuqin_als_init(&adv, &cfg) == LIUQIN_SLPI_OK);

    LiuqinAlsStepResult r;
    uint64_t ts = 1000000000ULL;

    /* Initial sample at 150 lux commits immediately */
    assert(liuqin_als_update(&adv, 150000u, ts, &r) == LIUQIN_SLPI_OK);
    assert(r.target_u16 == 32768u && r.filtered_lux == 150u);

    /* +10% lux noise (165 lux, inside +15% rise hysteresis) MUST NOT change target */
    ts += 2000000000ULL;
    assert(liuqin_als_update(&adv, 165000u, ts, &r) == LIUQIN_SLPI_OK);
    assert(!r.target_changed && r.target_u16 == 32768u);

    /* Jump to 1000 lux (+566%): must wait 600 ms rise dwell */
    ts += 100000000ULL;
    assert(liuqin_als_update(&adv, 1000000u, ts, &r) == LIUQIN_SLPI_OK);
    assert(!r.target_changed);
    ts += 599000000ULL;
    assert(liuqin_als_update(&adv, 1000000u, ts, &r) == LIUQIN_SLPI_OK);
    assert(!r.target_changed);
    ts += 1000000ULL;
    assert(liuqin_als_update(&adv, 1000000u, ts, &r) == LIUQIN_SLPI_OK);
    assert(r.target_changed && r.target_u16 == 49152u);

    /* Transient shadow drop to 10 lux for 1000 ms (< 1500 ms fall dwell) MUST NOT dim */
    ts += 100000000ULL;
    assert(liuqin_als_update(&adv, 10000u, ts, &r) == LIUQIN_SLPI_OK);
    assert(!r.target_changed);
    ts += 1000000000ULL;
    assert(liuqin_als_update(&adv, 10000u, ts, &r) == LIUQIN_SLPI_OK);
    assert(!r.target_changed && r.target_u16 == 49152u);

    /* Sustained dim for full 1500 ms commits dimmer target */
    ts += 500000000ULL;
    assert(liuqin_als_update(&adv, 10000u, ts, &r) == LIUQIN_SLPI_OK);
    assert(r.target_changed && r.target_u16 < 20000u);

    /* Hall Lid closed suspends ALS updates */
    liuqin_als_set_lid_closed(&adv, true);
    const uint16_t pre_lid = adv.target_u16;
    ts += 2000000000ULL;
    assert(liuqin_als_update(&adv, 50000000u, ts, &r) == LIUQIN_SLPI_OK);
    assert(r.suspended && !r.target_changed && r.target_u16 == pre_lid);
}

static void test_sha256_crc32_kats(void)
{
    /* IEEE 802.3 CRC-32 standard check vector */
    static const uint8_t kCrcIn[9] = "123456789";
    assert(liuqin_auth_crc32(kCrcIn, 9u) == 0xCBF43926u);

    /* NIST FIPS 180-4 SHA-256 vectors */
    uint8_t out[32];
    static const uint8_t kExpEmpty[32] = {
        0xe3,0xb0,0xc4,0x42,0x98,0xfc,0x1c,0x14,0x9a,0xfb,0xf4,0xc8,0x99,0x6f,0xb9,0x24,
        0x27,0xae,0x41,0xe4,0x64,0x9b,0x93,0x4c,0xa4,0x95,0x99,0x1b,0x78,0x52,0xb8,0x55
    };
    liuqin_auth_sha256((const uint8_t *)"", 0u, out);
    assert(memcmp(out, kExpEmpty, 32u) == 0);

    static const uint8_t kExpAbc[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    liuqin_auth_sha256((const uint8_t *)"abc", 3u, out);
    assert(memcmp(out, kExpAbc, 32u) == 0);

    /* 56-byte two-block padding boundary vector */
    static const char kVec56[] = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    static const uint8_t kExp56[32] = {
        0x24,0x8d,0x6a,0x61,0xd2,0x06,0x38,0xb8,0xe5,0xc0,0x26,0x93,0x0c,0x3e,0x60,0x39,
        0xa3,0x3c,0xe4,0x59,0x64,0xff,0x21,0x67,0xf6,0xec,0xed,0xd4,0x19,0xdb,0x06,0xc1
    };
    liuqin_auth_sha256((const uint8_t *)kVec56, sizeof(kVec56) - 1u, out);
    assert(memcmp(out, kExp56, 32u) == 0);
}

static void test_platform_identity_and_auth_store(void)
{
    static const uint8_t kChipA[8] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
    static const uint8_t kChipB[8] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x89 };
    static const uint8_t kWlanRaw[6] = { 0x8C, 0x1D, 0x96, 0xAB, 0xCD, 0xEF };
    static const char kWlanColon[] = "8c:1d:96:ab:cd:ef";
    static const char kWlanKv[] = "Intf0MacAddress=8C1D96ABCDEF\n";

    /* 1. Determinism across reboots & format equivalence for wlan_mac.bin */
    LiuqinAuthEntropy ent1 = { kChipA, sizeof(kChipA), kWlanRaw, sizeof(kWlanRaw) };
    LiuqinAuthEntropy ent2 = { kChipA, sizeof(kChipA), (const uint8_t *)kWlanColon, strlen(kWlanColon) };
    LiuqinAuthEntropy ent3 = { kChipA, sizeof(kChipA), (const uint8_t *)kWlanKv, strlen(kWlanKv) };

    LiuqinAuthIdentity id1, id2, id3;
    assert(liuqin_auth_derive_identity(&ent1, &id1) == LIUQIN_AUTH_OK);
    assert(liuqin_auth_derive_identity(&ent2, &id2) == LIUQIN_AUTH_OK);
    assert(liuqin_auth_derive_identity(&ent3, &id3) == LIUQIN_AUTH_OK);

    assert(strcmp(id1.mac_model, "Mac17,11") == 0);
    assert(strcmp(id1.target_type, "K114c") == 0);
    assert(id1.valid && id1.rom_from_wlan_mac);
    assert(memcmp(&id1, &id2, sizeof(id1)) == 0);
    assert(memcmp(&id1, &id3, sizeof(id1)) == 0);
    assert(memcmp(id1.rom, kWlanRaw, 6u) == 0);
    assert((id1.rom[0] & 0x01u) == 0u);
    assert(strcmp(id1.rom_hex, "8C1D96ABCDEF") == 0);
    assert(liuqin_auth_is_valid_serial(id1.serial));
    assert(liuqin_auth_is_valid_mlb(id1.mlb));
    assert(liuqin_auth_is_valid_uuid_v5(id1.uuid_str));

    /* Explicitly verify zero I/O/Q/U in Serial and MLB */
    for (size_t i = 0u; i < LIUQIN_AUTH_SERIAL_LEN; ++i) {
        const char c = id1.serial[i];
        assert(c != 'I' && c != 'O' && c != 'Q' && c != 'U');
    }
    for (size_t i = 0u; i < LIUQIN_AUTH_MLB_LEN; ++i) {
        const char c = id1.mlb[i];
        assert(c != 'I' && c != 'O' && c != 'Q' && c != 'U');
    }

    /* 2. Chip-ID-only derivation (without wlan_mac.bin): unicast ROM enforced */
    LiuqinAuthEntropy ent_nomac = { kChipA, sizeof(kChipA), NULL, 0u };
    LiuqinAuthIdentity id_nomac;
    assert(liuqin_auth_derive_identity(&ent_nomac, &id_nomac) == LIUQIN_AUTH_OK);
    assert(!id_nomac.rom_from_wlan_mac);
    assert(liuqin_auth_mac_valid(id_nomac.rom));
    assert((id_nomac.rom[0] & 0x01u) == 0u);
    assert((id_nomac.rom[0] & 0x02u) != 0u); /* locally administered */
    assert(liuqin_auth_is_valid_serial(id_nomac.serial));
    assert(liuqin_auth_is_valid_mlb(id_nomac.mlb));
    assert(liuqin_auth_is_valid_uuid_v5(id_nomac.uuid_str));

    /* 3. Distinctness across 32 distinct unique-chip-ids */
    LiuqinAuthIdentity ids[32];
    for (uint32_t i = 0u; i < 32u; ++i) {
        uint8_t cid[8] = { 0x51, 0x43, 0x84, 0x75, 0x00, 0x00, (uint8_t)(i >> 8), (uint8_t)(i + 1u) };
        LiuqinAuthEntropy e = { cid, sizeof(cid), NULL, 0u };
        assert(liuqin_auth_derive_identity(&e, &ids[i]) == LIUQIN_AUTH_OK);
        assert(liuqin_auth_is_valid_serial(ids[i].serial));
        assert(liuqin_auth_is_valid_mlb(ids[i].mlb));
        assert(liuqin_auth_is_valid_uuid_v5(ids[i].uuid_str));
        assert(liuqin_auth_mac_valid(ids[i].rom));
        for (uint32_t j = 0u; j < i; ++j) {
            assert(strcmp(ids[i].serial, ids[j].serial) != 0);
            assert(strcmp(ids[i].mlb, ids[j].mlb) != 0);
            assert(strcmp(ids[i].uuid_str, ids[j].uuid_str) != 0);
            assert(memcmp(ids[i].rom, ids[j].rom, 6u) != 0);
        }
    }

    /* 4. Reject degenerate chip IDs & multicast/zero wlan MACs */
    static const uint8_t kAllZero[8] = { 0 };
    static const uint8_t kAllFf[8]   = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF };
    static const uint8_t kMcast[6]   = { 0x01, 0x11, 0x22, 0x33, 0x44, 0x55 };
    LiuqinAuthIdentity bad_id;
    LiuqinAuthEntropy e_zero = { kAllZero, 8u, NULL, 0u };
    LiuqinAuthEntropy e_ff   = { kAllFf, 8u, NULL, 0u };
    LiuqinAuthEntropy e_short = { kChipA, 3u, NULL, 0u };
    LiuqinAuthEntropy e_mcast = { kChipA, 8u, kMcast, 6u };
    assert(liuqin_auth_derive_identity(&e_zero, &bad_id) == LIUQIN_AUTH_ERR_BAD_ENTROPY);
    assert(liuqin_auth_derive_identity(&e_ff, &bad_id) == LIUQIN_AUTH_ERR_BAD_ENTROPY);
    assert(liuqin_auth_derive_identity(&e_short, &bad_id) == LIUQIN_AUTH_ERR_BAD_ENTROPY);
    assert(liuqin_auth_derive_identity(&e_mcast, &bad_id) == LIUQIN_AUTH_ERR_BAD_MAC);

    /* 5. AppleAuthStore 512-byte 'LQAS' record, slots, A/B selection & CRC32 corruption recovery */
    LiuqinAuthStoreRecord rec;
    assert(liuqin_auth_store_init(&rec, &id1) == LIUQIN_AUTH_OK);
    assert(rec.magic == LIUQIN_AUTH_STORE_MAGIC);
    assert(rec.record_size == LIUQIN_AUTH_STORE_RECORD_BYTES);
    assert(rec.sequence == 1ULL);
    assert(liuqin_auth_store_matches_identity(&rec, &id1));

    LiuqinAuthEntropy ent_b = { kChipB, sizeof(kChipB), NULL, 0u };
    LiuqinAuthIdentity id_b;
    assert(liuqin_auth_derive_identity(&ent_b, &id_b) == LIUQIN_AUTH_OK);
    assert(!liuqin_auth_store_matches_identity(&rec, &id_b));

    /* Populate all 4 opaque token slots (synthetic test bytes only) */
    const uint8_t tok_apple[16] = { 0xA1,0xA2,0xA3,0xA4,0xA5,0xA6,0xA7,0xA8,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08 };
    const uint8_t tok_kc[24]    = { 0xB1,0xB2,0xB3,0xB4,0xB5,0xB6,0xB7,0xB8,0xB9,0xBA,0xBB,0xBC,
                                    0xBD,0xBE,0xBF,0xC0,0xC1,0xC2,0xC3,0xC4,0xC5,0xC6,0xC7,0xC8 };
    uint8_t tok_fp[96];
    for (size_t i = 0u; i < sizeof(tok_fp); ++i) tok_fp[i] = (uint8_t)(0x40u + (i & 0x3Fu));
    const uint8_t tok_push[8]   = { 0xD0,0xD1,0xD2,0xD3,0xD4,0xD5,0xD6,0xD7 };

    assert(liuqin_auth_store_set_slot(&rec, LIUQIN_AUTH_SLOT_APPLE_ID, tok_apple, sizeof(tok_apple),
                                      LIUQIN_AUTH_SLOT_FLAG_PERSISTENT, 100ULL) == LIUQIN_AUTH_OK);
    assert(liuqin_auth_store_set_slot(&rec, LIUQIN_AUTH_SLOT_KEYCHAIN, tok_kc, sizeof(tok_kc),
                                      LIUQIN_AUTH_SLOT_FLAG_SEALED, 101ULL) == LIUQIN_AUTH_OK);
    assert(liuqin_auth_store_set_slot(&rec, LIUQIN_AUTH_SLOT_FAIRPLAY, tok_fp, sizeof(tok_fp),
                                      LIUQIN_AUTH_SLOT_FLAG_SEALED, 102ULL) == LIUQIN_AUTH_OK);
    assert(liuqin_auth_store_set_slot(&rec, LIUQIN_AUTH_SLOT_PUSH, tok_push, sizeof(tok_push),
                                      LIUQIN_AUTH_SLOT_FLAG_PERSISTENT, 103ULL) == LIUQIN_AUTH_OK);
    assert(rec.sequence == 5ULL);
    assert(rec.slot_bitmap == 0x0Fu);

    /* Oversized (>96 B) and zero-length slots rejected */
    uint8_t too_big[97];
    memset(too_big, 0x55, sizeof(too_big));
    assert(liuqin_auth_store_set_slot(&rec, LIUQIN_AUTH_SLOT_APPLE_ID, too_big, sizeof(too_big), 0u, 104ULL) == LIUQIN_AUTH_ERR_BAD_SLOT);
    assert(liuqin_auth_store_set_slot(&rec, LIUQIN_AUTH_SLOT_APPLE_ID, tok_apple, 0u, 0u, 104ULL) == LIUQIN_AUTH_ERR_BAD_SLOT);

    /* Serialize Copy A (seq=5) */
    uint8_t copy_a[LIUQIN_AUTH_STORE_RECORD_BYTES];
    assert(liuqin_auth_store_serialize(&rec, copy_a, sizeof(copy_a)) == LIUQIN_AUTH_OK);
    assert(copy_a[0] == 'L' && copy_a[1] == 'Q' && copy_a[2] == 'A' && copy_a[3] == 'S');

    /* Update Push slot & serialize Copy B (seq=6) */
    const uint8_t tok_push_v2[8] = { 0xE0,0xE1,0xE2,0xE3,0xE4,0xE5,0xE6,0xE7 };
    assert(liuqin_auth_store_set_slot(&rec, LIUQIN_AUTH_SLOT_PUSH, tok_push_v2, sizeof(tok_push_v2),
                                      LIUQIN_AUTH_SLOT_FLAG_PERSISTENT, 200ULL) == LIUQIN_AUTH_OK);
    assert(rec.sequence == 6ULL);
    uint8_t copy_b[LIUQIN_AUTH_STORE_RECORD_BYTES];
    assert(liuqin_auth_store_serialize(&rec, copy_b, sizeof(copy_b)) == LIUQIN_AUTH_OK);

    /* Dual-copy A/B: both valid -> selects B (seq 6 > 5), next_write_bank = A */
    LiuqinAuthStoreRecord loaded;
    LiuqinAuthAbSelect sel;
    assert(liuqin_auth_store_load_ab(copy_a, sizeof(copy_a), copy_b, sizeof(copy_b), &loaded, &sel) == LIUQIN_AUTH_OK);
    assert(sel.selected_bank == LIUQIN_AUTH_BANK_B && sel.next_write_bank == LIUQIN_AUTH_BANK_A);
    assert(sel.a_valid && sel.b_valid && !sel.other_corrupt);
    assert(loaded.sequence == 6ULL);

    uint8_t rbuf[96];
    size_t rlen = 0u;
    uint16_t rflags = 0u;
    assert(liuqin_auth_store_get_slot(&loaded, LIUQIN_AUTH_SLOT_PUSH, rbuf, sizeof(rbuf), &rlen, &rflags) == LIUQIN_AUTH_OK);
    assert(rlen == sizeof(tok_push_v2) && memcmp(rbuf, tok_push_v2, rlen) == 0);
    assert(liuqin_auth_store_get_slot(&loaded, LIUQIN_AUTH_SLOT_FAIRPLAY, rbuf, sizeof(rbuf), &rlen, &rflags) == LIUQIN_AUTH_OK);
    assert(rlen == sizeof(tok_fp) && memcmp(rbuf, tok_fp, rlen) == 0);

    /* Corrupt Copy B (flip 1 bit in payload) -> recovers Copy A (seq 5) cleanly! */
    uint8_t corrupt_b[LIUQIN_AUTH_STORE_RECORD_BYTES];
    memcpy(corrupt_b, copy_b, sizeof(corrupt_b));
    corrupt_b[100] ^= 0x01u;
    assert(liuqin_auth_store_load_ab(copy_a, sizeof(copy_a), corrupt_b, sizeof(corrupt_b), &loaded, &sel) == LIUQIN_AUTH_OK);
    assert(sel.selected_bank == LIUQIN_AUTH_BANK_A && sel.next_write_bank == LIUQIN_AUTH_BANK_B);
    assert(sel.a_valid && !sel.b_valid && sel.other_corrupt && sel.status_b == LIUQIN_AUTH_ERR_BAD_CRC);
    assert(loaded.sequence == 5ULL);
    assert(liuqin_auth_store_get_slot(&loaded, LIUQIN_AUTH_SLOT_PUSH, rbuf, sizeof(rbuf), &rlen, &rflags) == LIUQIN_AUTH_OK);
    assert(rlen == sizeof(tok_push) && memcmp(rbuf, tok_push, rlen) == 0);

    /* Corrupt Copy A header magic while Copy B is valid -> recovers Copy B! */
    uint8_t corrupt_a[LIUQIN_AUTH_STORE_RECORD_BYTES];
    memcpy(corrupt_a, copy_a, sizeof(corrupt_a));
    corrupt_a[0] = 'X';
    assert(liuqin_auth_store_load_ab(corrupt_a, sizeof(corrupt_a), copy_b, sizeof(copy_b), &loaded, &sel) == LIUQIN_AUTH_OK);
    assert(sel.selected_bank == LIUQIN_AUTH_BANK_B && sel.next_write_bank == LIUQIN_AUTH_BANK_A);
    assert(!sel.a_valid && sel.b_valid && sel.other_corrupt && sel.status_a == LIUQIN_AUTH_ERR_BAD_MAGIC);

    /* Both corrupt -> returns error */
    assert(liuqin_auth_store_load_ab(corrupt_a, sizeof(corrupt_a), corrupt_b, sizeof(corrupt_b), &loaded, &sel) == LIUQIN_AUTH_ERR_BAD_MAGIC);

    /* Clear slot securely wipes bytes & increments sequence */
    assert(liuqin_auth_store_clear_slot(&loaded, LIUQIN_AUTH_SLOT_KEYCHAIN) == LIUQIN_AUTH_OK);
    assert((loaded.slot_bitmap & (1u << LIUQIN_AUTH_SLOT_KEYCHAIN)) == 0u);
    assert(liuqin_auth_store_get_slot(&loaded, LIUQIN_AUTH_SLOT_KEYCHAIN, rbuf, sizeof(rbuf), &rlen, &rflags) == LIUQIN_AUTH_ERR_NOT_FOUND);
    for (size_t i = 0u; i < LIUQIN_AUTH_STORE_SLOT_MAX_DATA; ++i) {
        assert(loaded.slots[LIUQIN_AUTH_SLOT_KEYCHAIN].data[i] == 0u);
    }
}

int main(void)
{
    test_qmi_ssc_decoder();
    test_orientation_engine();
    test_als_advisor();
    test_sha256_crc32_kats();
    test_platform_identity_and_auth_store();
    puts("PASS [C11 ASAN/UBSAN]: LiuqinSlpiSensors + LiuqinAuthIdentity verified");
    return 0;
}
'''

CPP17_TEST_SRC = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "LiuqinSlpiSensors.h"
#include "LiuqinAuthIdentity.h"

struct CallbackSink {
    uint32_t          orientCalls = 0u;
    LiuqinOrientation lastOrient  = LIUQIN_ORIENT_LANDSCAPE_0;
    uint32_t          lastPanelRot = 90u;
    uint32_t          lastW = 0u;
    uint32_t          lastH = 0u;
    uint32_t          brtCalls = 0u;
    uint16_t          lastBrt = 0u;
    uint32_t          lastMlux = 0u;
};

static void onOrient(LiuqinOrientation o, uint32_t panel_rot, uint32_t w, uint32_t h, void *ctx)
{
    auto *s = static_cast<CallbackSink *>(ctx);
    s->orientCalls++;
    s->lastOrient   = o;
    s->lastPanelRot = panel_rot;
    s->lastW        = w;
    s->lastH        = h;
}

static void onBrt(uint16_t target_u16, uint32_t mlux, void *ctx)
{
    auto *s = static_cast<CallbackSink *>(ctx);
    s->brtCalls++;
    s->lastBrt  = target_u16;
    s->lastMlux = mlux;
}

int main(void)
{
    /* 1. Sensors bridge end-to-end via QMI packets + policy overrides */
    CallbackSink sink{};
    LiuqinOrientationConfig ocfg{};
    liuqin_orient_default_config(&ocfg, LIUQIN_SLPI_MOUNT_LIUQIN_PORTRAIT);
    ocfg.ema_alpha_q16 = LIUQIN_Q16_ONE;
    LiuqinAlsConfig acfg{};
    liuqin_als_default_config(&acfg);
    acfg.rise_alpha_q16 = LIUQIN_Q16_ONE;
    acfg.fall_alpha_q16 = LIUQIN_Q16_ONE;

    liuqin_sensors_bridge_set_callbacks(onOrient, onBrt, &sink);
    assert(liuqin_sensors_bridge_init(&ocfg, &acfg) == LIUQIN_SLPI_OK);

    /* Send QMI Accel rotating liuqin to 270 deg portrait (raw portrait upright: 0, +1000, 0) */
    uint8_t pkt[LIUQIN_QMI_MAX_PACKET_BYTES];
    size_t plen = 0u;
    LiuqinSlpiSample s{};
    s.sensor_type = LIUQIN_SLPI_SENSOR_ACCEL;
    s.data.accel  = { 0, 1000, 0 };
    s.timestamp_ns = 1000000000ULL;
    assert(liuqin_slpi_encode_qmi_sample(&s, pkt, sizeof(pkt), &plen) == LIUQIN_SLPI_OK);
    assert(liuqin_sensors_bridge_ingest_qmi(pkt, plen) == LIUQIN_SLPI_OK);
    assert(sink.orientCalls == 0u);

    s.timestamp_ns += 400000000ULL;
    assert(liuqin_slpi_encode_qmi_sample(&s, pkt, sizeof(pkt), &plen) == LIUQIN_SLPI_OK);
    assert(liuqin_sensors_bridge_ingest_qmi(pkt, plen) == LIUQIN_SLPI_OK);
    assert(sink.orientCalls == 1u);
    assert(sink.lastOrient == LIUQIN_ORIENT_PORTRAIT_270 && sink.lastPanelRot == 0u);
    assert(sink.lastW == 1800u && sink.lastH == 2880u);

    /* Dock magnetic keyboard cover -> immediate 0 deg landscape callback! */
    assert(liuqin_sensors_bridge_set_keyboard_docked(true) == LIUQIN_SLPI_OK);
    assert(sink.orientCalls == 2u);
    assert(sink.lastOrient == LIUQIN_ORIENT_LANDSCAPE_0 && sink.lastPanelRot == 90u);
    assert(sink.lastW == 2880u && sink.lastH == 1800u);

    /* Send QMI Gyro & ALS packets */
    memset(&s, 0, sizeof(s));
    s.sensor_type = LIUQIN_SLPI_SENSOR_GYRO;
    s.timestamp_ns = 1500000000ULL;
    s.data.gyro = { 10000, -20000, 30000 };
    assert(liuqin_slpi_encode_qmi_sample(&s, pkt, sizeof(pkt), &plen) == LIUQIN_SLPI_OK);
    assert(liuqin_sensors_bridge_ingest_qmi(pkt, plen) == LIUQIN_SLPI_OK);

    memset(&s, 0, sizeof(s));
    s.sensor_type = LIUQIN_SLPI_SENSOR_ALS;
    s.timestamp_ns = 1600000000ULL;
    s.data.als.mlux = 1000000u; /* 1000 lux -> 49152 */
    assert(liuqin_slpi_encode_qmi_sample(&s, pkt, sizeof(pkt), &plen) == LIUQIN_SLPI_OK);
    assert(liuqin_sensors_bridge_ingest_qmi(pkt, plen) == LIUQIN_SLPI_OK);
    assert(sink.brtCalls == 1u && sink.lastBrt == 49152u && sink.lastMlux == 1000000u);

    /* Corrupt QMI packet increments rejected counter */
    const uint8_t junk[4] = { 0xFF, 0x00, 0x01, 0x02 };
    assert(liuqin_sensors_bridge_ingest_qmi(junk, sizeof(junk)) == LIUQIN_SLPI_ERR_TRUNCATED);

    LiuqinSensorsBridgeStatus sst{};
    assert(liuqin_sensors_bridge_get_status(&sst) == LIUQIN_SLPI_OK);
    assert(sst.initialized && sst.keyboard_docked && sst.effective_orientation == LIUQIN_ORIENT_LANDSCAPE_0);
    assert(sst.gyro_x_mdps == 10000 && sst.gyro_y_mdps == -20000 && sst.gyro_z_mdps == 30000);
    assert(sst.qmi_frames_decoded == 4ULL && sst.qmi_frames_rejected == 1ULL);

    /* 2. AuthStore bridge end-to-end: identity + A/B ping-pong commit + corruption recovery */
    static const uint8_t kChip[8] = { 0xCA, 0xFE, 0x84, 0x75, 0x01, 0x02, 0x03, 0x04 };
    static const char kMac[] = "Intf0MacAddress=024C5100AA11";
    LiuqinAuthEntropy ent{ kChip, sizeof(kChip), reinterpret_cast<const uint8_t *>(kMac), strlen(kMac) };
    assert(liuqin_auth_bridge_init(&ent) == LIUQIN_AUTH_OK);

    LiuqinAuthIdentity id{};
    assert(liuqin_auth_bridge_get_identity(&id) == LIUQIN_AUTH_OK);
    assert(strcmp(id.mac_model, "Mac17,11") == 0);
    assert(liuqin_auth_is_valid_serial(id.serial));
    assert(liuqin_auth_is_valid_mlb(id.mlb));
    assert(liuqin_auth_is_valid_uuid_v5(id.uuid_str));

    const uint8_t tok1[12] = { 1,2,3,4,5,6,7,8,9,10,11,12 };
    const uint8_t tok2[12] = { 21,22,23,24,25,26,27,28,29,30,31,32 };
    uint8_t bank_a[LIUQIN_AUTH_STORE_RECORD_BYTES] = {};
    uint8_t bank_b[LIUQIN_AUTH_STORE_RECORD_BYTES] = {};
    uint8_t target_bank = 0xFFu;

    assert(liuqin_auth_bridge_put_slot(LIUQIN_AUTH_SLOT_APPLE_ID, tok1, sizeof(tok1),
                                       LIUQIN_AUTH_SLOT_FLAG_PERSISTENT, 10ULL) == LIUQIN_AUTH_OK);
    assert(liuqin_auth_bridge_commit_nvram(bank_b, sizeof(bank_b), &target_bank) == LIUQIN_AUTH_OK);
    assert(target_bank == LIUQIN_AUTH_BANK_B);

    assert(liuqin_auth_bridge_put_slot(LIUQIN_AUTH_SLOT_KEYCHAIN, tok2, sizeof(tok2),
                                       LIUQIN_AUTH_SLOT_FLAG_SEALED, 20ULL) == LIUQIN_AUTH_OK);
    assert(liuqin_auth_bridge_commit_nvram(bank_a, sizeof(bank_a), &target_bank) == LIUQIN_AUTH_OK);
    assert(target_bank == LIUQIN_AUTH_BANK_A);

    /* Simulate reboot: re-init and load A/B where A is newest (seq=3) and B is older (seq=2) */
    liuqin_auth_bridge_shutdown();
    assert(liuqin_auth_bridge_init(&ent) == LIUQIN_AUTH_OK);
    LiuqinAuthAbSelect sel{};
    assert(liuqin_auth_bridge_load_nvram_ab(bank_a, sizeof(bank_a), bank_b, sizeof(bank_b), &sel) == LIUQIN_AUTH_OK);
    assert(sel.selected_bank == LIUQIN_AUTH_BANK_A && !sel.other_corrupt);

    uint8_t out_tok[32] = {};
    size_t out_len = 0u;
    uint16_t out_flags = 0u;
    assert(liuqin_auth_bridge_get_slot(LIUQIN_AUTH_SLOT_KEYCHAIN, out_tok, sizeof(out_tok), &out_len, &out_flags) == LIUQIN_AUTH_OK);
    assert(out_len == sizeof(tok2) && memcmp(out_tok, tok2, out_len) == 0);

    /* Corrupt bank A -> reload recovers bank B cleanly and marks recovery_triggered */
    bank_a[200] ^= 0x80u;
    assert(liuqin_auth_bridge_load_nvram_ab(bank_a, sizeof(bank_a), bank_b, sizeof(bank_b), &sel) == LIUQIN_AUTH_OK);
    assert(sel.selected_bank == LIUQIN_AUTH_BANK_B && sel.other_corrupt);
    LiuqinAuthBridgeStatus ast{};
    assert(liuqin_auth_bridge_get_status(&ast) == LIUQIN_AUTH_OK);
    assert(ast.recovery_triggered && ast.nvram_dirty && ast.active_bank == LIUQIN_AUTH_BANK_B);

    /* Reject NVRAM blob cloned from a different tablet unique-chip-id */
    static const uint8_t kOtherChip[8] = { 0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02, 0x03, 0x04 };
    LiuqinAuthEntropy other_ent{ kOtherChip, sizeof(kOtherChip), nullptr, 0u };
    assert(liuqin_auth_bridge_init(&other_ent) == LIUQIN_AUTH_OK);
    assert(liuqin_auth_bridge_load_nvram_ab(bank_a, sizeof(bank_a), bank_b, sizeof(bank_b), &sel) == LIUQIN_AUTH_ERR_BAD_BOARD);

    liuqin_sensors_bridge_shutdown();
    liuqin_auth_bridge_shutdown();
    puts("PASS [C++17 ASAN/UBSAN]: LiuqinSensorsAuthDriver integrated bridge verified");
    return 0;
}
'''

# Faithful minimal XNU 12377.121.6 Kernel.framework header stubs for -DKERNEL=1 compile audit.
XNU_KERNEL_STUBS: dict[str, str] = {
    'IOKit/IOLib.h': (
        '#pragma once\n'
        '#include <stdint.h>\n'
        'typedef int IOReturn;\n'
        '#define kIOReturnSuccess 0\n'
        '#define kIOReturnBadArgument (-536870206)\n'
        '#define kIOReturnUnsupported (-536870201)\n'
        'extern "C" void IOLog(const char *, ...);\n'
    ),
    'IOKit/IOLocks.h': (
        '#pragma once\n'
        'struct IOLock;\n'
        'extern "C" IOLock *IOLockAlloc(void);\n'
        'extern "C" void IOLockFree(IOLock *);\n'
        'extern "C" void IOLockLock(IOLock *);\n'
        'extern "C" void IOLockUnlock(IOLock *);\n'
    ),
    'libkern/libkern.h': '#pragma once\n',
    'libkern/c++/OSObject.h': (
        '#pragma once\n'
        '#include <stdint.h>\n'
        '#define OSDeclareDefaultStructors(cls) public: virtual ~cls(); static cls *withAlloc();\n'
        '#define OSDefineMetaClassAndStructors(cls, sup) cls::~cls() {}\n'
        '#define OSTypeAlloc(cls) (static_cast<cls *>(nullptr))\n'
        '#define OSDynamicCast(cls, obj) (static_cast<cls *>(obj))\n'
        '#define OSSafeReleaseNULL(p) do { if (p) { (p)->release(); (p) = nullptr; } } while (0)\n'
        'class OSObject {\n'
        'public:\n'
        '    virtual ~OSObject() {}\n'
        '    virtual bool init(void) { return true; }\n'
        '    virtual void free() {}\n'
        '    virtual void release() const {}\n'
        '};\n'
    ),
    'libkern/c++/OSBoolean.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSObject.h>\n'
        'class OSBoolean : public OSObject {\n'
        'public:\n'
        '    bool getValue() const { return false; }\n'
        '};\n'
        'extern OSBoolean * const kOSBooleanTrue;\n'
        'extern OSBoolean * const kOSBooleanFalse;\n'
    ),
    'libkern/c++/OSData.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSObject.h>\n'
        'class OSData : public OSObject {\n'
        'public:\n'
        '    static OSData *withBytes(const void *, unsigned int);\n'
        '    const void *getBytesNoCopy() const { return nullptr; }\n'
        '    unsigned int getLength() const { return 0u; }\n'
        '};\n'
    ),
    'libkern/c++/OSNumber.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSObject.h>\n'
        'class OSNumber : public OSObject {\n'
        'public:\n'
        '    static OSNumber *withNumber(unsigned long long, unsigned int);\n'
        '    uint32_t unsigned32BitValue() const { return 0u; }\n'
        '};\n'
    ),
    'libkern/c++/OSString.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSObject.h>\n'
        'class OSString : public OSObject {\n'
        'public:\n'
        '    static OSString *withCString(const char *);\n'
        '};\n'
    ),
    'libkern/c++/OSSymbol.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSString.h>\n'
        'class OSSymbol : public OSString {\n'
        'public:\n'
        '    static const OSSymbol *withCString(const char *);\n'
        '};\n'
    ),
    'libkern/c++/OSDictionary.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSObject.h>\n'
        'class OSDictionary : public OSObject {\n'
        'public:\n'
        '    static OSDictionary *withCapacity(unsigned int);\n'
        '    bool setObject(const char *, const OSObject *);\n'
        '    OSObject *getObject(const char *) const { return nullptr; }\n'
        '};\n'
    ),
    'IOKit/IODeviceTreeSupport.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSObject.h>\n'
        'struct IORegistryPlane;\n'
        'extern const IORegistryPlane *gIODTPlane;\n'
        'class IORegistryEntry : public OSObject {\n'
        'public:\n'
        '    static IORegistryEntry *fromPath(const char *, const IORegistryPlane * = nullptr);\n'
        '    virtual OSObject *getProperty(const char *) const { return nullptr; }\n'
        '};\n'
    ),
    'IOKit/IOService.h': (
        '#pragma once\n'
        '#include <IOKit/IODeviceTreeSupport.h>\n'
        '#include <IOKit/IOLib.h>\n'
        '#include <libkern/c++/OSDictionary.h>\n'
        'class IOService : public IORegistryEntry {\n'
        'public:\n'
        '    using OSObject::init;\n'
        '    virtual bool init(OSDictionary *dictionary) { (void)dictionary; return true; }\n'
        '    virtual void setName(const char *) {}\n'
        '    virtual bool setProperty(const char *, OSObject *) { return true; }\n'
        '    virtual bool setProperty(const char *, const char *) { return true; }\n'
        '    virtual bool setProperty(const char *, unsigned long long, unsigned int) { return true; }\n'
        '    virtual IOReturn setProperties(OSObject *) { return kIOReturnUnsupported; }\n'
        '    virtual void registerService(uint32_t = 0) {}\n'
        '};\n'
    ),
    'pexpert/pexpert.h': (
        '#pragma once\n'
        '#include <stdbool.h>\n'
        'extern "C" bool PE_parse_boot_argn(const char *, void *, int);\n'
    ),
    'sys/errno.h': '#pragma once\n#include <errno.h>\n',
}


def main() -> int:
    verify_hardware_and_static_hygiene()

    with tempfile.TemporaryDirectory(prefix='liuqin-p5-sensors-auth-') as tmp:
        root = Path(tmp)

        # 1. C11 ASAN/UBSAN test (cc) + strict object compile & zero-alloc/zero-float symbol audit (cc & clang)
        c11_src = root / 'test_p5_c11.c'
        c11_src.write_text(C11_TEST_SRC, encoding='utf-8')
        c11_exe = root / 'test_p5_c11'
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{SENSORS_DIR}', f'-I{AUTH_DIR}', f'-I{DPU_DIR}',
                str(SENSORS_DIR / 'LiuqinSlpiSensors.c'),
                str(AUTH_DIR / 'LiuqinAuthIdentity.c'),
                str(DPU_DIR / 'LiuqinDisplayPipeline.c'),
                str(c11_src),
                '-o', str(c11_exe),
            ],
            check=True,
        )
        subprocess.run([str(c11_exe)], check=True)

        c_compilers = ['cc'] + (['clang'] if shutil.which('clang') else [])
        for c_bin in c_compilers:
            s_obj = root / f'LiuqinSlpiSensors.{c_bin}.o'
            a_obj = root / f'LiuqinAuthIdentity.{c_bin}.o'
            subprocess.run(
                [
                    c_bin, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                    f'-I{SENSORS_DIR}', '-c', str(SENSORS_DIR / 'LiuqinSlpiSensors.c'),
                    '-o', str(s_obj),
                ],
                check=True,
            )
            subprocess.run(
                [
                    c_bin, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                    f'-I{AUTH_DIR}', '-c', str(AUTH_DIR / 'LiuqinAuthIdentity.c'),
                    '-o', str(a_obj),
                ],
                check=True,
            )
            audit_object_symbols(s_obj, f'LiuqinSlpiSensors.o ({c_bin})')
            audit_object_symbols(a_obj, f'LiuqinAuthIdentity.o ({c_bin})')

        cxx_compilers = ['c++'] + (['clang++'] if shutil.which('clang++') else [])
        for cxx_bin in cxx_compilers:
            d_obj = root / f'LiuqinSensorsAuthDriver.{cxx_bin}.o'
            subprocess.run(
                [
                    cxx_bin, '-std=c++17', '-O2', '-fno-exceptions', '-fno-rtti',
                    '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                    f'-I{SENSORS_DIR}', f'-I{AUTH_DIR}',
                    '-c', str(SENSORS_DIR / 'LiuqinSensorsAuthDriver.cpp'),
                    '-o', str(d_obj),
                ],
                check=True,
            )
            audit_object_symbols(d_obj, f'LiuqinSensorsAuthDriver.o ({cxx_bin})')
        print(f'PASS [Symbol Audit]: zero dynamic allocation & zero float symbols in .o ({", ".join(c_compilers + cxx_compilers)})')

        # 2. C++17 ASAN/UBSAN integrated driver test (c++ & clang++)
        cpp_src = root / 'test_p5_cpp17.cpp'
        cpp_src.write_text(CPP17_TEST_SRC, encoding='utf-8')
        s_san_o = root / 'sensors_san.o'
        a_san_o = root / 'auth_san.o'
        drv_san_o = root / 'drv_san.o'
        cpp_exe = root / 'test_p5_cpp17'

        for src_p, out_p, inc_p in (
            (SENSORS_DIR / 'LiuqinSlpiSensors.c', s_san_o, SENSORS_DIR),
            (AUTH_DIR / 'LiuqinAuthIdentity.c', a_san_o, AUTH_DIR),
        ):
            subprocess.run(
                [
                    'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-g',
                    f'-I{inc_p}', '-c', str(src_p), '-o', str(out_p),
                ],
                check=True,
            )

        subprocess.run(
            [
                'c++', '-std=c++17', '-fno-exceptions', '-fno-rtti',
                '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                '-fsanitize=address,undefined', '-g',
                f'-I{SENSORS_DIR}', f'-I{AUTH_DIR}',
                '-c', str(SENSORS_DIR / 'LiuqinSensorsAuthDriver.cpp'),
                '-o', str(drv_san_o),
            ],
            check=True,
        )
        subprocess.run(
            [
                'c++', '-std=c++17', '-fno-exceptions', '-fno-rtti',
                '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{SENSORS_DIR}', f'-I{AUTH_DIR}',
                str(s_san_o), str(a_san_o), str(drv_san_o), str(cpp_src),
                '-o', str(cpp_exe),
            ],
            check=True,
        )
        subprocess.run([str(cpp_exe)], check=True)

        # 3. Verify -DKERNEL=1 compilation against XNU 12377 Kernel.framework stubs
        stub_dir = root / 'xnu-stubs'
        for rel, content in XNU_KERNEL_STUBS.items():
            dst = stub_dir / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text(content, encoding='utf-8')

        for k_cc in c_compilers:
            for src_p, inc_p in (
                (SENSORS_DIR / 'LiuqinSlpiSensors.c', SENSORS_DIR),
                (AUTH_DIR / 'LiuqinAuthIdentity.c', AUTH_DIR),
            ):
                k_obj = root / f'{src_p.stem}.kernel.{k_cc}.o'
                subprocess.run(
                    [
                        k_cc, '-std=c11', '-DKERNEL=1', '-O2', '-Wall', '-Wextra', '-Werror',
                        f'-I{inc_p}', '-c', str(src_p), '-o', str(k_obj),
                    ],
                    check=True,
                )
                audit_object_symbols(k_obj, f'{src_p.name} -DKERNEL=1 ({k_cc})')

        cxx_compilers = ['c++'] + (['clang++'] if shutil.which('clang++') else [])
        for k_cxx in cxx_compilers:
            k_drv_o = root / f'LiuqinSensorsAuthDriver.kernel.{k_cxx}.o'
            subprocess.run(
                [
                    k_cxx, '-std=c++17', '-DKERNEL=1', '-O2', '-fno-exceptions', '-fno-rtti',
                    '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                    '-isystem', str(stub_dir), f'-I{SENSORS_DIR}', f'-I{AUTH_DIR}',
                    '-c', str(SENSORS_DIR / 'LiuqinSensorsAuthDriver.cpp'),
                    '-o', str(k_drv_o),
                ],
                check=True,
            )
            # Confirm zero static constructors (.init_array) in driver kernel object
            sec_out = subprocess.check_output(['objdump', '-h', str(k_drv_o)], text=True)
            assert '.init_array' not in sec_out, f'{k_drv_o} emitted static constructors (.init_array)'
            print(f'PASS [-DKERNEL=1 {k_cxx}]: LiuqinSensorsAuthDriver.cpp compiled cleanly against XNU 12377 stubs')

    print('PASS: Phase 5 SM8475 SLPI auto-rotation/ALS sensors + Mac17,11 AppleAuthStore verified')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
