#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile and execute C11 and C++17 ASAN/UBSAN host tests for SM8475 AudioReach,
4x CS35L41 quad speakers, WCD9380 capture, and 19.2 MHz QTimer RT audio pacing.
"""
from __future__ import annotations

from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
AUDIO_DIR = ROOT / 'drivers/soc/audio/sm8475'

C11_TEST_SRC = r'''
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "LiuqinCs35l41.h"
#include "LiuqinAudioReach.h"

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void build_valid_cal_binary(uint8_t out[LIUQIN_CS35L41_CAL_BIN_BYTES])
{
    memset(out, 0, LIUQIN_CS35L41_CAL_BIN_BYTES);
    wr_le32(out + 0u, LIUQIN_CS35L41_CAL_MAGIC);
    wr_le16(out + 4u, LIUQIN_CS35L41_CAL_VERSION);
    wr_le16(out + 6u, LIUQIN_CS35L41_AMP_COUNT);
    const uint16_t r0s[4] = { 7120u, 7280u, 6950u, 7410u };
    const int16_t ambs[4] = { 24, 25, 24, 26 };
    for (unsigned i = 0u; i < 4u; ++i) {
        uint8_t *e = out + 8u + i * 8u;
        const uint16_t amb_u = (uint16_t)ambs[i];
        wr_le16(e + 0u, r0s[i]);
        wr_le16(e + 2u, amb_u);
        wr_le16(e + 4u, 1u);
        wr_le16(e + 6u, (uint16_t)(r0s[i] + amb_u + 1u));
    }
    wr_le32(out + 40u, liuqin_cs35l41_fnv1a32(out, 40u));
}

static void test_cs35l41_topology_and_gain_safety(void)
{
    /* Verify exact DTS-checked 4-amp layout (sm8475-xiaomi-liuqin.dts). */
    const LiuqinCs35l41AmpDesc *tl = liuqin_cs35l41_amp_desc(LIUQIN_AMP_TL);
    const LiuqinCs35l41AmpDesc *tr = liuqin_cs35l41_amp_desc(LIUQIN_AMP_TR);
    const LiuqinCs35l41AmpDesc *br = liuqin_cs35l41_amp_desc(LIUQIN_AMP_BR);
    const LiuqinCs35l41AmpDesc *bl = liuqin_cs35l41_amp_desc(LIUQIN_AMP_BL);
    assert(tl && tr && br && bl);
    assert(liuqin_cs35l41_amp_desc(4u) == NULL);

    assert(tl->i2c_bus == 15u && tl->i2c_mmio_base == 0x00880000ULL && tl->i2c_addr == 0x43u &&
           tl->reset_gpio == 1u && tl->irq_gpio == 88u && tl->tdm_slot == 0u);
    assert(tr->i2c_bus == 15u && tr->i2c_mmio_base == 0x00880000ULL && tr->i2c_addr == 0x40u &&
           tr->reset_gpio == 3u && tr->irq_gpio == 63u && tr->tdm_slot == 1u);
    assert(br->i2c_bus == 17u && br->i2c_mmio_base == 0x00888000ULL && br->i2c_addr == 0x40u &&
           br->reset_gpio == 92u && br->irq_gpio == 89u && br->tdm_slot == 2u);
    assert(bl->i2c_bus == 17u && bl->i2c_mmio_base == 0x00888000ULL && bl->i2c_addr == 0x41u &&
           bl->reset_gpio == 87u && bl->irq_gpio == 90u && bl->tdm_slot == 3u);

    /* Hard <= 0.0 dB digital gain clamping (calibrated vs uncalibrated). */
    bool fm = false;
    assert(liuqin_cs35l41_clamp_dig_gain_mdb(12000, true, 25000, 0u, &fm) == 0 && !fm);
    assert(liuqin_cs35l41_clamp_dig_gain_mdb(1, true, 25000, 0u, &fm) == 0 && !fm);
    assert(liuqin_cs35l41_clamp_dig_gain_mdb(INT32_MAX, true, 25000, 0u, &fm) == 0 && !fm);
    assert(liuqin_cs35l41_clamp_dig_gain_mdb(0, false, 25000, 0u, &fm) == -6000 && !fm);
    assert(liuqin_cs35l41_clamp_dig_gain_mdb(6000, false, 25000, 0u, &fm) == -6000 && !fm);
    assert(liuqin_cs35l41_clamp_dig_gain_mdb(-18000, false, 25000, 0u, &fm) == -18000 && !fm);
    assert(liuqin_cs35l41_clamp_dig_gain_mdb(INT32_MIN, true, 25000, 0u, &fm) == CS35L41_DIG_VOL_MIN_MDB && !fm);

    /* Register encoding/decoding & positive-gain rejection. */
    bool is_muted = true;
    const uint32_t r_zero = liuqin_cs35l41_encode_dig_vol_reg(0, LIUQIN_CS35L41_RAMP_15MS, false);
    assert(liuqin_cs35l41_validate_dig_vol_reg(r_zero));
    assert(((r_zero & CS35L41_DIG_VOL_PCM_MASK) >> CS35L41_DIG_VOL_PCM_SHIFT) == 0x000u);
    assert((r_zero & CS35L41_DIG_VOL_RAMP_MASK) == LIUQIN_CS35L41_RAMP_15MS);
    assert(liuqin_cs35l41_decode_dig_vol_mdb(r_zero, &is_muted) == 0 && !is_muted);

    /* Attempting to encode +6 dB MUST clamp to 0.0 dB (0x000). */
    const uint32_t r_over = liuqin_cs35l41_encode_dig_vol_reg(6000, LIUQIN_CS35L41_RAMP_8MS, false);
    assert(liuqin_cs35l41_validate_dig_vol_reg(r_over));
    assert(liuqin_cs35l41_decode_dig_vol_mdb(r_over, &is_muted) == 0 && !is_muted);

    /* Fractional negative value (-1 mdB) rounds down to -125 mdB (0x7FF), never up to 0 dB. */
    const uint32_t r_m1 = liuqin_cs35l41_encode_dig_vol_reg(-1, LIUQIN_CS35L41_RAMP_4MS, false);
    assert(liuqin_cs35l41_validate_dig_vol_reg(r_m1));
    assert(((r_m1 & CS35L41_DIG_VOL_PCM_MASK) >> CS35L41_DIG_VOL_PCM_SHIFT) == 0x7FFu);
    assert(liuqin_cs35l41_decode_dig_vol_mdb(r_m1, &is_muted) == -125 && !is_muted);

    /* -12.000 dB -> -96 steps -> 0x7A0. */
    const uint32_t r_m12 = liuqin_cs35l41_encode_dig_vol_reg(-12000, LIUQIN_CS35L41_RAMP_15MS, false);
    assert(liuqin_cs35l41_validate_dig_vol_reg(r_m12));
    assert(((r_m12 & CS35L41_DIG_VOL_PCM_MASK) >> CS35L41_DIG_VOL_PCM_SHIFT) == 0x7A0u);
    assert(liuqin_cs35l41_decode_dig_vol_mdb(r_m12, &is_muted) == -12000 && !is_muted);

    /* Hardware MUTE encoding (0x4CF). */
    const uint32_t r_mute = liuqin_cs35l41_encode_dig_vol_reg(-6000, LIUQIN_CS35L41_RAMP_15MS, true);
    assert(liuqin_cs35l41_validate_dig_vol_reg(r_mute));
    assert(((r_mute & CS35L41_DIG_VOL_PCM_MASK) >> CS35L41_DIG_VOL_PCM_SHIFT) == CS35L41_DIG_VOL_PCM_MUTE_RAW);
    assert(liuqin_cs35l41_decode_dig_vol_mdb(r_mute, &is_muted) == CS35L41_DIG_VOL_MIN_MDB && is_muted);

    /* Validator MUST reject any raw positive gain (+0.125 dB .. +12 dB) or reserved value. */
    assert(!liuqin_cs35l41_validate_dig_vol_reg(0x001u << CS35L41_DIG_VOL_PCM_SHIFT));
    assert(!liuqin_cs35l41_validate_dig_vol_reg(0x060u << CS35L41_DIG_VOL_PCM_SHIFT));
    assert(!liuqin_cs35l41_validate_dig_vol_reg(0x3FFu << CS35L41_DIG_VOL_PCM_SHIFT));
    assert(!liuqin_cs35l41_validate_dig_vol_reg(0x4CEu << CS35L41_DIG_VOL_PCM_SHIFT));

    /* Analog gain clamping */
    assert(liuqin_cs35l41_clamp_analog_gain(20u, false) == LIUQIN_CS35L41_ANALOG_GAIN_UNCAL_MAX);
    assert(liuqin_cs35l41_clamp_analog_gain(20u, true) == LIUQIN_CS35L41_ANALOG_GAIN_CAL_MAX);
    assert(liuqin_cs35l41_clamp_analog_gain(10u, false) == 10u);

    /* Thermal derating curve & IRQ fault forced mute */
    assert(liuqin_cs35l41_clamp_dig_gain_mdb(0, true, 65000, 0u, &fm) == 0 && !fm);
    assert(liuqin_cs35l41_clamp_dig_gain_mdb(0, true, 75000, 0u, &fm) == -6000 && !fm);
    assert(liuqin_cs35l41_clamp_dig_gain_mdb(0, true, 85000, 0u, &fm) == -12000 && !fm);
    assert(liuqin_cs35l41_clamp_dig_gain_mdb(0, true, 90000, 0u, &fm) == -18000 && !fm);
    assert(liuqin_cs35l41_clamp_dig_gain_mdb(0, true, 95000, 0u, &fm) == CS35L41_DIG_VOL_MIN_MDB && fm);
    assert(liuqin_cs35l41_clamp_dig_gain_mdb(0, true, 25000, CS35L41_IRQ1_TEMP_WARN, &fm) == CS35L41_DIG_VOL_MIN_MDB && fm);
    assert(liuqin_cs35l41_clamp_dig_gain_mdb(0, true, 25000, CS35L41_IRQ1_AMP_SHORT_ERR, &fm) == CS35L41_DIG_VOL_MIN_MDB && fm);

    /* Calibration parser: valid binary & text, plus adversarial rejections */
    uint8_t cal_bin[LIUQIN_CS35L41_CAL_BIN_BYTES];
    build_valid_cal_binary(cal_bin);
    LiuqinCs35l41CalRecord rec;
    assert(liuqin_cs35l41_cal_parse(cal_bin, sizeof(cal_bin), &rec));
    assert(rec.all_calibrated && rec.amp[0].r0_mohm == 7120u && rec.amp[3].ambient_c == 26);

    /* Corrupt CRC */
    cal_bin[41] ^= 0x01u;
    assert(!liuqin_cs35l41_cal_parse(cal_bin, sizeof(cal_bin), &rec) && !rec.all_calibrated);
    build_valid_cal_binary(cal_bin);
    /* Truncated buffer */
    assert(!liuqin_cs35l41_cal_parse(cal_bin, sizeof(cal_bin) - 1u, &rec));
    /* Shorted speaker R0 = 2000 mOhm (< 3000) with recomputed CRC must still fail */
    wr_le16(cal_bin + 8u, 2000u);
    wr_le16(cal_bin + 14u, (uint16_t)(2000u + 24u + 1u));
    wr_le32(cal_bin + 40u, liuqin_cs35l41_fnv1a32(cal_bin, 40u));
    assert(!liuqin_cs35l41_cal_parse(cal_bin, sizeof(cal_bin), &rec));

    /* Valid ASCII persist text calibration */
    const char *cal_txt =
        "r0_0=7200 ambient_0=25 status_0=1\n"
        "r0_1=7350 ambient_1=25 status_1=1\n"
        "r0_2=7100 ambient_2=24 status_2=1\n"
        "r0_3=7400 ambient_3=26 status_3=1\n";
    assert(liuqin_cs35l41_cal_parse((const uint8_t *)cal_txt, strlen(cal_txt), &rec));
    assert(rec.all_calibrated && rec.amp[2].r0_mohm == 7100u);

    /* Open coil (R0 > 15000 mOhm) text rejected */
    const char *bad_txt =
        "r0_0=16500 ambient_0=25 status_0=1\n"
        "r0_1=7350 ambient_1=25 status_1=1\n"
        "r0_2=7100 ambient_2=24 status_2=1\n"
        "r0_3=7400 ambient_3=26 status_3=1\n";
    assert(!liuqin_cs35l41_cal_parse((const uint8_t *)bad_txt, strlen(bad_txt), &rec));

    /* Init, unmute, and mute ramp sequencing */
    LiuqinCs35l41RegOp ops[LIUQIN_CS35L41_MAX_SEQ_OPS];
    const unsigned init_n = liuqin_cs35l41_build_init_seq(ops, LIUQIN_CS35L41_MAX_SEQ_OPS, br, 20u, false);
    assert(init_n >= 27u);
    /* Last init op leaves AMP_DIG_VOL_CTRL muted. */
    assert(ops[init_n - 1u].reg == CS35L41_REG_AMP_DIG_VOL_CTRL);
    assert(liuqin_cs35l41_validate_dig_vol_reg(ops[init_n - 1u].value));
    assert(liuqin_cs35l41_decode_dig_vol_mdb(ops[init_n - 1u].value, &is_muted) == CS35L41_DIG_VOL_MIN_MDB && is_muted);

    /* Unmute refuses under thermal shutdown (95 C). */
    assert(liuqin_cs35l41_build_unmute_seq(ops, LIUQIN_CS35L41_MAX_SEQ_OPS, 0, LIUQIN_CS35L41_RAMP_15MS, true, 95000, 0u) == 0u);
    /* Normal unmute with +10 dB request clamps target reg strictly to 0.0 dB and enables AMP_EN before ramp-up. */
    const unsigned unm_n = liuqin_cs35l41_build_unmute_seq(ops, LIUQIN_CS35L41_MAX_SEQ_OPS, 10000, LIUQIN_CS35L41_RAMP_15MS, true, 25000, 0u);
    assert(unm_n == 8u);
    assert(ops[0].reg == CS35L41_REG_AMP_DIG_VOL_CTRL); /* starts muted */
    assert(ops[5].reg == CS35L41_REG_PWR_CTRL2 && ops[5].value == CS35L41_PWR_CTRL2_AMP_EN);
    assert(ops[6].reg == CS35L41_REG_AMP_DIG_VOL_CTRL && liuqin_cs35l41_validate_dig_vol_reg(ops[6].value));
    assert(liuqin_cs35l41_decode_dig_vol_mdb(ops[6].value, &is_muted) == 0 && !is_muted);

    /* Mute sequence ramps down + waits BEFORE clearing AMP_EN & GLOBAL_EN. */
    const unsigned mut_n = liuqin_cs35l41_build_mute_seq(ops, LIUQIN_CS35L41_MAX_SEQ_OPS, LIUQIN_CS35L41_RAMP_15MS);
    assert(mut_n == 7u);
    assert(ops[0].reg == CS35L41_REG_AMP_DIG_VOL_CTRL);
    assert(ops[1].op == LIUQIN_CS35L41_OP_DELAY && ops[1].value >= 15u);
    assert(ops[2].reg == CS35L41_REG_PWR_CTRL2 && ops[2].value == 0u);
    assert(ops[3].reg == CS35L41_REG_PWR_CTRL1 && ops[3].value == 0u);

    /* Landscape / portrait quad routing balance & clipping prevention */
    const uint32_t angles[] = { 0u, 90u, 180u, 270u, 45u, 999u };
    for (unsigned i = 0u; i < 6u; ++i) {
        const LiuqinQuadRoute r = liuqin_cs35l41_route_for_rotation(angles[i]);
        assert(liuqin_cs35l41_route_is_balanced(&r));
        if (angles[i] != 0u && angles[i] != 90u && angles[i] != 180u && angles[i] != 270u) {
            assert(r.degrees == 0u);
        }
    }
    const LiuqinQuadRoute land = liuqin_cs35l41_route_for_rotation(0u);
    int16_t quad[4] = {0};
    /* Overdrive gain_q15 = 65535 clamped to 32767 (0 dB), preserving exact L/R values without overflow. */
    liuqin_cs35l41_mix_stereo_to_quad_s16(quad, 20000, -15000, &land, 65535);
    assert(quad[LIUQIN_AMP_TL] == 20000 && quad[LIUQIN_AMP_BL] == 20000);
    assert(quad[LIUQIN_AMP_TR] == -15000 && quad[LIUQIN_AMP_BR] == -15000);
}

static void test_gpr_codec_and_bounds(void)
{
    /* Round-trip encode/decode across empty, medium, and max payloads. */
    uint8_t wire[LIUQIN_GPR_MAX_PACKET];
    uint8_t payload[LIUQIN_GPR_MAX_PAYLOAD];
    for (uint32_t i = 0u; i < sizeof(payload); ++i) payload[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);

    const uint32_t sizes[] = { 0u, 12u, 64u, LIUQIN_GPR_MAX_PAYLOAD };
    for (unsigned s = 0u; s < 4u; ++s) {
        LiuqinGprPacket in_hdr;
        memset(&in_hdr, 0, sizeof(in_hdr));
        in_hdr.version = LIUQIN_GPR_WIRE_VERSION;
        in_hdr.dst_domain = LIUQIN_GPR_DOMAIN_ADSP;
        in_hdr.src_domain = LIUQIN_GPR_DOMAIN_APPS;
        in_hdr.src_port = 0x2001u + s;
        in_hdr.dst_port = LIUQIN_AR_IID_APM;
        in_hdr.token = 0x100u + s;
        in_hdr.opcode = LIUQIN_APM_OP_SET_CFG;

        const int32_t enc = liuqin_gpr_encode(wire, sizeof(wire), &in_hdr, sizes[s] ? payload : NULL, sizes[s]);
        assert(enc == (int32_t)(LIUQIN_GPR_HEADER_BYTES + sizes[s]));

        /* Exact-sized heap copy so ASAN catches any 1-byte OOB read. */
        uint8_t *exact = (uint8_t *)malloc((size_t)enc);
        assert(exact != NULL);
        memcpy(exact, wire, (size_t)enc);

        LiuqinGprPacket dec;
        assert(liuqin_gpr_decode(exact, (size_t)enc, &dec) == LIUQIN_GPR_OK);
        assert(dec.version == LIUQIN_GPR_WIRE_VERSION);
        assert(dec.header_bytes == LIUQIN_GPR_HEADER_BYTES);
        assert(dec.packet_size == (uint32_t)enc);
        assert(dec.dst_domain == LIUQIN_GPR_DOMAIN_ADSP && dec.src_domain == LIUQIN_GPR_DOMAIN_APPS);
        assert(dec.src_port == 0x2001u + s && dec.dst_port == LIUQIN_AR_IID_APM);
        assert(dec.token == 0x100u + s && dec.opcode == LIUQIN_APM_OP_SET_CFG);
        assert(dec.payload_bytes == sizes[s]);
        if (sizes[s] > 0u) {
            assert(dec.payload != NULL && memcmp(dec.payload, payload, sizes[s]) == 0);
        } else {
            assert(dec.payload == NULL);
        }
        free(exact);
    }

    /* Extended header (7 words = 28 bytes) decodes safely. */
    uint8_t *ext = (uint8_t *)calloc(1u, 36u);
    assert(ext != NULL);
    wr_le32(ext + 0u, (0u) | (7u << 4) | (36u << 8));
    wr_le32(ext + 4u, LIUQIN_GPR_DOMAIN_APPS | (LIUQIN_GPR_DOMAIN_ADSP << 8));
    wr_le32(ext + 20u, LIUQIN_APM_OP_RSP_SPF_STATE);
    wr_le32(ext + 28u, 1u);
    LiuqinGprPacket ext_dec;
    assert(liuqin_gpr_decode(ext, 36u, &ext_dec) == LIUQIN_GPR_OK);
    assert(ext_dec.header_bytes == 28u && ext_dec.payload_bytes == 8u);
    uint32_t ready = 0u;
    assert(liuqin_gpr_parse_spf_state(&ext_dec, &ready) == LIUQIN_GPR_OK && ready == 1u);
    free(ext);

    /* Malformed buffer bounds & error checks (exact heap allocations under ASAN). */
    LiuqinGprPacket bad;
    assert(liuqin_gpr_decode(NULL, 24u, &bad) == LIUQIN_GPR_ERR_NULL);
    assert(liuqin_gpr_decode(wire, 24u, NULL) == LIUQIN_GPR_ERR_NULL);

    for (size_t short_len = 0u; short_len < LIUQIN_GPR_HEADER_BYTES; ++short_len) {
        uint8_t *buf = (uint8_t *)calloc(1u, short_len ? short_len : 1u);
        assert(liuqin_gpr_decode(buf, short_len, &bad) == LIUQIN_GPR_ERR_SHORT);
        free(buf);
    }

    uint8_t *m = (uint8_t *)calloc(1u, 32u);
    assert(m != NULL);
    /* Bad version (2) */
    wr_le32(m + 0u, 2u | (6u << 4) | (24u << 8));
    wr_le32(m + 4u, LIUQIN_GPR_DOMAIN_APPS | (LIUQIN_GPR_DOMAIN_ADSP << 8));
    assert(liuqin_gpr_decode(m, 32u, &bad) == LIUQIN_GPR_ERR_VERSION);

    /* Header words < 6 */
    wr_le32(m + 0u, 0u | (5u << 4) | (24u << 8));
    assert(liuqin_gpr_decode(m, 32u, &bad) == LIUQIN_GPR_ERR_HEADER);

    /* Packet size < header bytes */
    wr_le32(m + 0u, 0u | (8u << 4) | (24u << 8));
    assert(liuqin_gpr_decode(m, 32u, &bad) == LIUQIN_GPR_ERR_SIZE);

    /* Packet size exceeds provided buffer length (claims 40B in 32B buffer) */
    wr_le32(m + 0u, 0u | (6u << 4) | (40u << 8));
    assert(liuqin_gpr_decode(m, 32u, &bad) == LIUQIN_GPR_ERR_SIZE);

    /* Packet size exceeds LIUQIN_GPR_MAX_PACKET */
    wr_le32(m + 0u, 0u | (6u << 4) | (600u << 8));
    assert(liuqin_gpr_decode(m, 600u, &bad) == LIUQIN_GPR_ERR_SIZE);

    /* Invalid domain (0 or 9) */
    wr_le32(m + 0u, 0u | (6u << 4) | (24u << 8));
    wr_le32(m + 4u, 0u | (LIUQIN_GPR_DOMAIN_ADSP << 8));
    assert(liuqin_gpr_decode(m, 32u, &bad) == LIUQIN_GPR_ERR_DOMAIN);
    wr_le32(m + 4u, LIUQIN_GPR_DOMAIN_APPS | (9u << 8));
    assert(liuqin_gpr_decode(m, 32u, &bad) == LIUQIN_GPR_ERR_DOMAIN);
    free(m);

    /* Encode error checks */
    LiuqinGprPacket good_hdr;
    memset(&good_hdr, 0, sizeof(good_hdr));
    good_hdr.dst_domain = LIUQIN_GPR_DOMAIN_ADSP;
    good_hdr.src_domain = LIUQIN_GPR_DOMAIN_APPS;
    assert(liuqin_gpr_encode(wire, 23u, &good_hdr, NULL, 0u) == LIUQIN_GPR_ERR_CAPACITY);
    assert(liuqin_gpr_encode(wire, sizeof(wire), &good_hdr, NULL, 8u) == LIUQIN_GPR_ERR_PAYLOAD);
    assert(liuqin_gpr_encode(wire, sizeof(wire), &good_hdr, payload, LIUQIN_GPR_MAX_PAYLOAD + 1u) == LIUQIN_GPR_ERR_SIZE);

    /* DSP SMMU address encoding (q6apmdai SID 0x1801) */
    uint64_t dsp_addr = 0ULL;
    assert(liuqin_ar_dsp_address(0x9FD00000ULL, LIUQIN_Q6APM_SMMU_SID, &dsp_addr) == 0);
    assert(dsp_addr == 0x000000019FD00000ULL);
    assert(liuqin_ar_dsp_address(0ULL, LIUQIN_Q6APM_SMMU_SID, &dsp_addr) != 0);
    assert(liuqin_ar_dsp_address(0x9FD00001ULL, LIUQIN_Q6APM_SMMU_SID, &dsp_addr) != 0);
    assert(liuqin_ar_dsp_address(0x8E8000000ULL, LIUQIN_Q6APM_SMMU_SID, &dsp_addr) != 0);
}

static size_t make_basic_reply(uint8_t out[64], uint32_t dst_port, uint32_t token, uint32_t cmd_op, uint32_t status)
{
    uint8_t body[8];
    wr_le32(body + 0u, cmd_op);
    wr_le32(body + 4u, status);
    LiuqinGprPacket hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.dst_domain = LIUQIN_GPR_DOMAIN_APPS;
    hdr.src_domain = LIUQIN_GPR_DOMAIN_ADSP;
    hdr.src_port = LIUQIN_AR_IID_APM;
    hdr.dst_port = dst_port;
    hdr.token = token;
    hdr.opcode = LIUQIN_GPR_OP_BASIC_RESULT;
    const int32_t n = liuqin_gpr_encode(out, 64u, &hdr, body, sizeof(body));
    assert(n == 32);
    return (size_t)n;
}

static size_t make_map_reply(uint8_t out[64], uint32_t dst_port, uint32_t token, uint32_t handle)
{
    uint8_t body[4];
    wr_le32(body, handle);
    LiuqinGprPacket hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.dst_domain = LIUQIN_GPR_DOMAIN_APPS;
    hdr.src_domain = LIUQIN_GPR_DOMAIN_ADSP;
    hdr.src_port = LIUQIN_AR_IID_APM;
    hdr.dst_port = dst_port;
    hdr.token = token;
    hdr.opcode = LIUQIN_APM_OP_RSP_MEM_MAP;
    const int32_t n = liuqin_gpr_encode(out, 64u, &hdr, body, sizeof(body));
    assert(n == 28);
    return (size_t)n;
}

static void test_spf_playback_and_capture_state_machines(void)
{
    uint8_t pkt[LIUQIN_GPR_MAX_PACKET];
    uint8_t rsp[64];
    LiuqinGprPacket dec;

    /* PRM clock & HW vote packet checks (TER_TDM_IBIT = 0x204 @ 6.144 MHz). */
    const int32_t clk_n = liuqin_spf_build_prm_clock(pkt, sizeof(pkt), 0x2001u, 11u,
                                                     LIUQIN_PRM_CLK_TER_TDM_IBIT, LIUQIN_TERT_TDM_SCLK_HZ);
    assert(clk_n > (int32_t)LIUQIN_GPR_HEADER_BYTES);
    assert(liuqin_gpr_decode(pkt, (size_t)clk_n, &dec) == LIUQIN_GPR_OK);
    assert(dec.opcode == LIUQIN_PRM_OP_REQUEST && dec.dst_port == LIUQIN_AR_IID_PRM);
    assert(rd_le32(dec.payload + 36u) == LIUQIN_PRM_CLK_TER_TDM_IBIT);
    assert(rd_le32(dec.payload + 40u) == 6144000u);

    const int32_t vote_n = liuqin_spf_build_prm_vote(pkt, sizeof(pkt), 0x2002u, 12u, LIUQIN_PRM_HW_CORE_LPASS, true);
    assert(vote_n > (int32_t)LIUQIN_GPR_HEADER_BYTES);
    assert(liuqin_gpr_decode(pkt, (size_t)vote_n, &dec) == LIUQIN_GPR_OK);
    assert(dec.opcode == LIUQIN_PRM_OP_REQUEST);

    /* 1. Playback stream: 48 kHz 24-bit 4-ch TERTIARY_TDM_RX_0 */
    const LiuqinAudioFormat pb_fmt = { 48000u, 24u, 4u, 0x0Fu };
    LiuqinSpfStream pb;
    assert(liuqin_spf_stream_init(&pb, LIUQIN_SPF_ROLE_PLAYBACK_QUAD_TDM, 0x2001u, &pb_fmt) == 0);
    assert(pb.state == LIUQIN_SPF_IDLE);

    /* Reject out-of-order transitions from IDLE. */
    assert(liuqin_spf_build_prepare(&pb, pkt, sizeof(pkt)) < 0);
    assert(liuqin_spf_build_start(&pb, pkt, sizeof(pkt)) < 0);
    assert(liuqin_spf_build_stop(&pb, pkt, sizeof(pkt)) < 0);
    assert(liuqin_spf_build_close(&pb, pkt, sizeof(pkt)) < 0);
    assert(liuqin_spf_build_data_write(&pb, 0u, 1920u, pkt, sizeof(pkt)) < 0);

    /* IDLE -> OPENED */
    int32_t n = liuqin_spf_build_open(&pb, pkt, sizeof(pkt));
    assert(n > (int32_t)LIUQIN_GPR_HEADER_BYTES && pb.awaiting_reply);
    /* Wrong token ignored without advancing state. */
    size_t rn = make_basic_reply(rsp, 0x2001u, pb.pending_token + 99u, LIUQIN_APM_OP_GRAPH_OPEN, 0u);
    assert(liuqin_spf_handle_response(&pb, rsp, rn) == 0 && pb.state == LIUQIN_SPF_IDLE);
    rn = make_basic_reply(rsp, 0x2001u, pb.pending_token, LIUQIN_APM_OP_GRAPH_OPEN, 0u);
    assert(liuqin_spf_handle_response(&pb, rsp, rn) == 1 && pb.state == LIUQIN_SPF_OPENED);

    /* Cannot PREPARE before CONFIGURE. */
    assert(liuqin_spf_build_prepare(&pb, pkt, sizeof(pkt)) < 0);

    /* CONFIGURE: verify exact liuqin Tertiary TDM payload parameters. */
    n = liuqin_spf_build_configure(&pb, pkt, sizeof(pkt));
    assert(n > (int32_t)LIUQIN_GPR_HEADER_BYTES);
    assert(liuqin_gpr_decode(pkt, (size_t)n, &dec) == LIUQIN_GPR_OK);
    assert(dec.opcode == LIUQIN_APM_OP_SET_CFG);
    assert(rd_le32(dec.payload + 20u) == LIUQIN_AR_PID_TDM_INTF_CFG);
    assert(rd_le32(dec.payload + 32u) == LIUQIN_AR_LPAIF_TYPE_LPAIF);
    assert(rd_le32(dec.payload + 36u) == LIUQIN_AR_TDM_INTF_TERTIARY);
    assert(rd_le32(dec.payload + 44u) == 0x0Fu); /* slot_mask */
    rn = make_basic_reply(rsp, 0x2001u, pb.pending_token, LIUQIN_APM_OP_SET_CFG, 0u);
    assert(liuqin_spf_handle_response(&pb, rsp, rn) == 1 && pb.configured);

    /* MEM_MAP */
    n = liuqin_spf_build_mem_map(&pb, 0x9FE00000ULL, 65536u, pkt, sizeof(pkt));
    assert(n > (int32_t)LIUQIN_GPR_HEADER_BYTES);
    rn = make_map_reply(rsp, 0x2001u, pb.pending_token, 0xCAFE0001u);
    assert(liuqin_spf_handle_response(&pb, rsp, rn) == 1 && pb.mem_handle == 0xCAFE0001u);

    /* OPENED -> PREPARED */
    n = liuqin_spf_build_prepare(&pb, pkt, sizeof(pkt));
    assert(n > (int32_t)LIUQIN_GPR_HEADER_BYTES);
    rn = make_basic_reply(rsp, 0x2001u, pb.pending_token, LIUQIN_APM_OP_GRAPH_PREPARE, 0u);
    assert(liuqin_spf_handle_response(&pb, rsp, rn) == 1 && pb.state == LIUQIN_SPF_PREPARED);

    /* PREPARED -> RUNNING */
    n = liuqin_spf_build_start(&pb, pkt, sizeof(pkt));
    assert(n > (int32_t)LIUQIN_GPR_HEADER_BYTES);
    rn = make_basic_reply(rsp, 0x2001u, pb.pending_token, LIUQIN_APM_OP_GRAPH_START, 0u);
    assert(liuqin_spf_handle_response(&pb, rsp, rn) == 1 && pb.state == LIUQIN_SPF_RUNNING);

    /* DATA_WRITE valid in RUNNING; DATA_READ rejected on playback; OOB rejected. */
    n = liuqin_spf_build_data_write(&pb, 0u, 3840u, pkt, sizeof(pkt));
    assert(n > (int32_t)LIUQIN_GPR_HEADER_BYTES);
    assert(liuqin_gpr_decode(pkt, (size_t)n, &dec) == LIUQIN_GPR_OK);
    assert(dec.opcode == LIUQIN_DATA_OP_WRITE_V2 && dec.dst_port == LIUQIN_AR_IID_PB_SHMEM);
    assert(liuqin_spf_build_data_read(&pb, 0u, 3840u, pkt, sizeof(pkt)) < 0);
    assert(liuqin_spf_build_data_write(&pb, 65536u, 4u, pkt, sizeof(pkt)) < 0);

    /* RUNNING -> STOPPED -> MEM_UNMAP -> CLOSED */
    assert(liuqin_spf_build_close(&pb, pkt, sizeof(pkt)) < 0);
    n = liuqin_spf_build_stop(&pb, pkt, sizeof(pkt));
    assert(n > (int32_t)LIUQIN_GPR_HEADER_BYTES);
    rn = make_basic_reply(rsp, 0x2001u, pb.pending_token, LIUQIN_APM_OP_GRAPH_STOP, 0u);
    assert(liuqin_spf_handle_response(&pb, rsp, rn) == 1 && pb.state == LIUQIN_SPF_STOPPED);

    n = liuqin_spf_build_mem_unmap(&pb, pkt, sizeof(pkt));
    assert(n > (int32_t)LIUQIN_GPR_HEADER_BYTES);
    rn = make_basic_reply(rsp, 0x2001u, pb.pending_token, LIUQIN_APM_OP_MEM_UNMAP, 0u);
    assert(liuqin_spf_handle_response(&pb, rsp, rn) == 1 && pb.mem_handle == 0u);

    n = liuqin_spf_build_close(&pb, pkt, sizeof(pkt));
    assert(n > (int32_t)LIUQIN_GPR_HEADER_BYTES);
    rn = make_basic_reply(rsp, 0x2001u, pb.pending_token, LIUQIN_APM_OP_GRAPH_CLOSE, 0u);
    assert(liuqin_spf_handle_response(&pb, rsp, rn) == 1 && pb.state == LIUQIN_SPF_CLOSED);

    assert(liuqin_spf_stream_reset(&pb) == 0 && pb.state == LIUQIN_SPF_IDLE);

    /* 2. Capture stream: WCD9380 48 kHz 16-bit mono AMIC1 -> TX_CODEC_DMA_TX_3 */
    const LiuqinAudioFormat cap_fmt = { 48000u, 16u, 1u, LIUQIN_WCD9380_DEFAULT_CH_MASK };
    LiuqinSpfStream cap;
    assert(liuqin_spf_stream_init(&cap, LIUQIN_SPF_ROLE_CAPTURE_WCD9380, 0x2002u, &cap_fmt) == 0);

    n = liuqin_spf_build_open(&cap, pkt, sizeof(pkt));
    assert(n > (int32_t)LIUQIN_GPR_HEADER_BYTES);
    rn = make_basic_reply(rsp, 0x2002u, cap.pending_token, LIUQIN_APM_OP_GRAPH_OPEN, 0u);
    assert(liuqin_spf_handle_response(&cap, rsp, rn) == 1 && cap.state == LIUQIN_SPF_OPENED);

    n = liuqin_spf_build_configure(&cap, pkt, sizeof(pkt));
    assert(n > (int32_t)LIUQIN_GPR_HEADER_BYTES);
    assert(liuqin_gpr_decode(pkt, (size_t)n, &dec) == LIUQIN_GPR_OK);
    assert(rd_le32(dec.payload + 20u) == LIUQIN_AR_PID_CODEC_DMA_INTF_CFG);
    assert(rd_le32(dec.payload + 32u) == LIUQIN_AR_LPAIF_TYPE_RXTX);
    assert(rd_le32(dec.payload + 36u) == LIUQIN_AR_CODEC_DMA_TX3);
    assert(rd_le32(dec.payload + 40u) == 0x01u);
    rn = make_basic_reply(rsp, 0x2002u, cap.pending_token, LIUQIN_APM_OP_SET_CFG, 0u);
    assert(liuqin_spf_handle_response(&cap, rsp, rn) == 1);

    n = liuqin_spf_build_mem_map(&cap, 0x9FE20000ULL, 32768u, pkt, sizeof(pkt));
    assert(n > (int32_t)LIUQIN_GPR_HEADER_BYTES);
    rn = make_map_reply(rsp, 0x2002u, cap.pending_token, 0xBEEF0002u);
    assert(liuqin_spf_handle_response(&cap, rsp, rn) == 1);

    n = liuqin_spf_build_prepare(&cap, pkt, sizeof(pkt));
    rn = make_basic_reply(rsp, 0x2002u, cap.pending_token, LIUQIN_APM_OP_GRAPH_PREPARE, 0u);
    assert(liuqin_spf_handle_response(&cap, rsp, rn) == 1 && cap.state == LIUQIN_SPF_PREPARED);

    n = liuqin_spf_build_start(&cap, pkt, sizeof(pkt));
    rn = make_basic_reply(rsp, 0x2002u, cap.pending_token, LIUQIN_APM_OP_GRAPH_START, 0u);
    assert(liuqin_spf_handle_response(&cap, rsp, rn) == 1 && cap.state == LIUQIN_SPF_RUNNING);

    n = liuqin_spf_build_data_read(&cap, 0u, 960u, pkt, sizeof(pkt));
    assert(n > (int32_t)LIUQIN_GPR_HEADER_BYTES);
    assert(liuqin_spf_build_data_write(&cap, 0u, 960u, pkt, sizeof(pkt)) < 0);

    /* Non-zero DSP error status moves stream cleanly to FAULT. */
    n = liuqin_spf_build_stop(&cap, pkt, sizeof(pkt));
    rn = make_basic_reply(rsp, 0x2002u, cap.pending_token, LIUQIN_APM_OP_GRAPH_STOP, 0x00000003u);
    assert(liuqin_spf_handle_response(&cap, rsp, rn) < 0 && cap.state == LIUQIN_SPF_FAULT);
    assert(liuqin_spf_build_start(&cap, pkt, sizeof(pkt)) < 0);
    assert(liuqin_spf_stream_reset(&cap) == 0 && cap.state == LIUQIN_SPF_IDLE);
}

static void test_qtimer_19p2mhz_rt_pacing_10000_ticks(void)
{
    /* Exact 400 ticks/frame at 48 kHz on SM8475 19.2 MHz QTimer. */
    assert(liuqin_qtimer_frames_to_ticks(1u, 48000u, LIUQIN_QTIMER_HZ) == 400ULL);
    assert(liuqin_qtimer_frames_to_ticks(240u, 48000u, LIUQIN_QTIMER_HZ) == 96000ULL);
    assert(liuqin_qtimer_frames_to_ticks(480u, 48000u, LIUQIN_QTIMER_HZ) == 192000ULL);
    assert(liuqin_qtimer_frames_to_ticks(7680u, 48000u, LIUQIN_QTIMER_HZ) == 3072000ULL);
    assert(liuqin_qtimer_ticks_to_frames(1920000000ULL, 48000u, LIUQIN_QTIMER_HZ) == 4800000ULL);

    /* 10,000 ticks @ 10 ms (480 frames/period): ZERO cumulative drift. */
    const uint64_t start_ticks = 0x123456789ABCULL;
    LiuqinRtAudioPacer p;
    assert(liuqin_rt_pacer_init(&p, start_ticks, LIUQIN_QTIMER_HZ, 48000u,
                                LIUQIN_AUDIO_RING_FRAMES, LIUQIN_AUDIO_PERIOD_10MS_FRAMES,
                                LIUQIN_AUDIO_PERIOD_10MS_FRAMES,
                                LIUQIN_AUDIO_RING_FRAMES - LIUQIN_AUDIO_SAFETY_FRAMES) == 0);

    for (uint64_t i = 1ULL; i <= 10000ULL; ++i) {
        const uint64_t deadline = liuqin_rt_pacer_next_deadline(&p);
        assert(deadline == start_ticks + i * 192000ULL);
        /* Producer stays 4 periods (1920 frames) ahead of consumer (well inside watermarks). */
        const uint64_t producer = p.consumer_frames + 1920ULL;
        const uint32_t health = liuqin_rt_pacer_step(&p, deadline, producer);
        assert((health & (LIUQIN_RT_UNDERRUN | LIUQIN_RT_OVERRUN | LIUQIN_RT_LATE_WAKE)) == 0u);
    }
    assert(p.period_index == 10000ULL);
    assert(p.consumer_frames == 4800000ULL);
    assert(p.wrap_count == 625ULL); /* 4,800,000 / 7,680 == 625 exact */
    assert(p.zero_anchor_frames == 4800000ULL);
    assert(p.zero_anchor_ticks == start_ticks + 1920000000ULL); /* ZERO ticks drift! */
    assert(p.underrun_count == 0ULL && p.overrun_count == 0ULL && p.late_wake_count == 0ULL);
    assert(p.max_jitter_ticks == 0ULL);

    /* 10,000 ticks @ 5 ms (240 frames/period): ZERO cumulative drift. */
    LiuqinRtAudioPacer p5;
    assert(liuqin_rt_pacer_init(&p5, 1000000ULL, LIUQIN_QTIMER_HZ, 48000u,
                                LIUQIN_AUDIO_RING_FRAMES, LIUQIN_AUDIO_PERIOD_5MS_FRAMES,
                                LIUQIN_AUDIO_PERIOD_5MS_FRAMES,
                                LIUQIN_AUDIO_RING_FRAMES - LIUQIN_AUDIO_SAFETY_FRAMES) == 0);
    for (uint64_t i = 1ULL; i <= 10000ULL; ++i) {
        const uint64_t deadline = liuqin_rt_pacer_next_deadline(&p5);
        assert(deadline == 1000000ULL + i * 96000ULL);
        const uint32_t h = liuqin_rt_pacer_step(&p5, deadline, p5.consumer_frames + 960ULL);
        assert((h & (LIUQIN_RT_UNDERRUN | LIUQIN_RT_OVERRUN | LIUQIN_RT_LATE_WAKE)) == 0u);
    }
    assert(p5.wrap_count == 312ULL && p5.zero_anchor_ticks == 1000000ULL + 312ULL * 3072000ULL);

    /* Non-integer ticks/frame (44.1 kHz, 256-frame periods) over 10,000 ticks: < 1 tick drift. */
    LiuqinRtAudioPacer p44;
    assert(liuqin_rt_pacer_init(&p44, 50000ULL, LIUQIN_QTIMER_HZ, 44100u, 8192u, 256u, 256u, 7680u) == 0);
    for (uint64_t i = 1ULL; i <= 10000ULL; ++i) {
        const uint64_t d = liuqin_rt_pacer_next_deadline(&p44);
        const uint32_t h = liuqin_rt_pacer_step(&p44, d, p44.consumer_frames + 1024ULL);
        assert((h & (LIUQIN_RT_UNDERRUN | LIUQIN_RT_OVERRUN | LIUQIN_RT_LATE_WAKE)) == 0u);
    }
    const uint64_t d_end = liuqin_rt_pacer_deadline_for_period(&p44, 10000ULL);
    /* Exact value: 10000 * 256 * 19200000 / 44100 = 1114557823.129... -> 1114557823 */
    assert(d_end == 50000ULL + 1114557823ULL);

    /* Watermark underrun, overrun, and late-wake fault detection. */
    uint32_t buf_frames = 0u;
    assert((liuqin_rt_pacer_check_watermarks(&p, p.consumer_frames + 100ULL, &buf_frames) & LIUQIN_RT_UNDERRUN) != 0u);
    assert(buf_frames == 100u);
    assert((liuqin_rt_pacer_check_watermarks(&p, p.consumer_frames + 7500ULL, &buf_frames) & LIUQIN_RT_OVERRUN) != 0u);
    assert(buf_frames == 7500u);

    const uint64_t late_now = liuqin_rt_pacer_next_deadline(&p) + 250000ULL; /* > 192,000 ticks late */
    const uint32_t fault_h = liuqin_rt_pacer_step(&p, late_now, p.consumer_frames); /* 0 buffered = underrun */
    assert((fault_h & LIUQIN_RT_UNDERRUN) != 0u);
    assert((fault_h & LIUQIN_RT_LATE_WAKE) != 0u);
    assert(p.underrun_count == 1ULL && p.late_wake_count == 1ULL);
}

int main(void)
{
    test_cs35l41_topology_and_gain_safety();
    test_gpr_codec_and_bounds();
    test_spf_playback_and_capture_state_machines();
    test_qtimer_19p2mhz_rt_pacing_10000_ticks();
    puts("PASS [C11]: CS35L41 4-amp 0dB/thermal/cal/ramp/quad + GPRv2 bounds + SPF playback/WCD9380 capture + 19.2MHz RT 10k-tick zero-drift");
    return 0;
}
'''

CXX17_TEST_SRC = r'''
#include <cassert>
#include <cstdio>
#include <cstring>

#include "LiuqinCs35l41.h"
#include "LiuqinAudioReach.h"

struct LiuqinAudioHostShell {
    LiuqinCs35l41QuadState amps{};
    LiuqinSpfStream playback{};
    LiuqinSpfStream capture{};
    LiuqinRtAudioPacer playbackPacer{};
};

extern "C" int liuqin_audio_host_shell_init(LiuqinAudioHostShell *sh, uint64_t start_ticks);

int main()
{
    LiuqinAudioHostShell sh{};
    assert(liuqin_audio_host_shell_init(&sh, 0x400000ULL) == 0);
    assert(sh.amps.muted);
    assert(sh.playback.state == LIUQIN_SPF_IDLE);
    assert(sh.capture.state == LIUQIN_SPF_IDLE);
    assert(liuqin_cs35l41_route_is_balanced(&sh.amps.route));

    /* Verify C++17 quad overdrive clamping and thermal shutdown through quad_recompute_gain. */
    sh.amps.muted = false;
    sh.amps.requested_dig_mdb = 9000; /* +9.0 dB forbidden */
    assert(liuqin_cs35l41_quad_recompute_gain(&sh.amps) == LIUQIN_CS35L41_UNCAL_MAX_DIG_MDB);
    sh.amps.max_temp_mc = 96000;
    assert(liuqin_cs35l41_quad_recompute_gain(&sh.amps) == CS35L41_DIG_VOL_MIN_MDB);
    assert(sh.amps.muted && sh.amps.thermal_fault_muted);

    /* Verify 19.2 MHz pacing deadline from C++17 host shell. */
    const uint64_t d10000 = liuqin_rt_pacer_deadline_for_period(&sh.playbackPacer, 10000ULL);
    assert(d10000 == 0x400000ULL + 1920000000ULL);

    std::puts("PASS [C++17]: LiuqinAudioDriver host shell + CS35L41/AudioReach C++17 ABI and safety checks");
    return 0;
}
'''


def run_suite(cc: str, cxx: str, root: Path, tag: str) -> None:
    ar_c = AUDIO_DIR / 'LiuqinAudioReach.c'
    drv_cpp = AUDIO_DIR / 'LiuqinAudioDriver.cpp'

    c11_src = root / f'test_c11_{tag}.c'
    c11_exe = root / f'test_c11_{tag}'
    c11_src.write_text(C11_TEST_SRC, encoding='utf-8')

    subprocess.run(
        [
            cc, '-std=c11', '-Wall', '-Wextra', '-Werror',
            '-fsanitize=address,undefined', '-g',
            f'-I{AUDIO_DIR}',
            str(ar_c),
            str(c11_src),
            '-o', str(c11_exe),
        ],
        check=True,
    )
    subprocess.run([str(c11_exe)], check=True)

    ar_obj = root / f'ar_{tag}.o'
    cxx_src = root / f'test_cxx17_{tag}.cpp'
    cxx_exe = root / f'test_cxx17_{tag}'
    cxx_src.write_text(CXX17_TEST_SRC, encoding='utf-8')

    subprocess.run(
        [
            cc, '-std=c11', '-Wall', '-Wextra', '-Werror',
            '-fsanitize=address,undefined', '-g',
            f'-I{AUDIO_DIR}',
            '-c', str(ar_c),
            '-o', str(ar_obj),
        ],
        check=True,
    )
    subprocess.run(
        [
            cxx, '-std=c++17', '-Wall', '-Wextra', '-Werror',
            '-fsanitize=address,undefined', '-g',
            f'-I{AUDIO_DIR}',
            str(drv_cpp),
            str(cxx_src),
            str(ar_obj),
            '-o', str(cxx_exe),
        ],
        check=True,
    )
    subprocess.run([str(cxx_exe)], check=True)


def verify_clang_compile(root: Path) -> None:
    ar_c = AUDIO_DIR / 'LiuqinAudioReach.c'
    drv_cpp = AUDIO_DIR / 'LiuqinAudioDriver.cpp'
    c11_src = root / 'test_c11_clang.c'
    cxx_src = root / 'test_cxx17_clang.cpp'
    c11_src.write_text(C11_TEST_SRC, encoding='utf-8')
    cxx_src.write_text(CXX17_TEST_SRC, encoding='utf-8')

    for src, out in ((ar_c, root / 'clang_ar.o'), (c11_src, root / 'clang_c11.o')):
        subprocess.run(
            ['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', f'-I{AUDIO_DIR}', '-c', str(src), '-o', str(out)],
            check=True,
        )
    for src, out in ((drv_cpp, root / 'clang_drv.o'), (cxx_src, root / 'clang_cxx17.o')):
        subprocess.run(
            ['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', f'-I{AUDIO_DIR}', '-c', str(src), '-o', str(out)],
            check=True,
        )
    print('PASS [clang/clang++]: C11 + C++17 -Wall -Wextra -Werror compile verification')


def main() -> int:
    with tempfile.TemporaryDirectory(prefix='liuqin-audio-test-') as tmp:
        root = Path(tmp)
        run_suite('cc', 'c++', root, 'default')
        if shutil.which('clang') and shutil.which('clang++'):
            verify_clang_compile(root)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
