#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile and execute C11/C++17 ASAN/UBSAN host tests for SM8475 Phase 2 power drivers.

Verifies:
  1. Direct cross-check of SM8475 ADSP PAS1 reserved-memory (0x9fd00000 + 0x3100000)
     against boards/liuqin/liuqin.dts (plus dtc/fdtget if available) and boards/liuqin/board.toml.
  2. LiuqinPmicGlink.c/.h: pmic_glink_hdr & BATTMGR v1/v2 request builders, response and
     notification parsers, 67W fast charge, charge-limit cap, IOPMPowerSource snapshot,
     and strict malformed/truncated packet rejection.
  3. LiuqinPowerPolicy.h: ADSP PAS1 carveout & ELF32 segment bounds/overlap validation,
     SM8475 3-cluster CPU DVFS/thermal hysteresis/LPM/boot-first-minute throttle, and
     platform-sleep=1 inhibit locks, wake-source arbitration, and PSCI encoding.
  4. LiuqinPowerManager.cpp: C++17 integrated runtime test + -DKERNEL=1 compile check
     against XNU 12377.121.6 Kernel.framework header stubs under -Wall -Wextra -Werror.
"""
from __future__ import annotations

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[2]
POWER_DIR = ROOT / 'drivers/soc/power/sm8475'
LIUQIN_DTS = ROOT / 'boards/liuqin/liuqin.dts'
BOARD_TOML = ROOT / 'boards/liuqin/board.toml'


def extract_dts_adsp_region() -> tuple[int, int]:
    """Parse adsp_region reg from boards/liuqin/liuqin.dts and cross-check board.toml & dtc."""
    dts_text = LIUQIN_DTS.read_text(encoding='utf-8')
    m = re.search(
        r'adsp_region:\s*adsp@([0-9a-fA-F]+)\s*\{[^}]*reg\s*=\s*<\s*0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)\s*>;',
        dts_text,
        re.DOTALL,
    )
    assert m is not None, f'Failed to parse adsp_region from {LIUQIN_DTS}'
    unit_addr = int(m.group(1), 16)
    base = (int(m.group(2), 16) << 32) | int(m.group(3), 16)
    size = (int(m.group(4), 16) << 32) | int(m.group(5), 16)
    assert base == unit_addr, f'DTS unit address 0x{unit_addr:x} != reg base 0x{base:x}'

    board = tomllib.loads(BOARD_TOML.read_text(encoding='utf-8'))
    assert board['audio']['adsp_carveout_base'] == base, (
        f"board.toml adsp_carveout_base 0x{board['audio']['adsp_carveout_base']:x} != DTS 0x{base:x}"
    )
    assert board['audio']['adsp_carveout_size'] == size, (
        f"board.toml adsp_carveout_size 0x{board['audio']['adsp_carveout_size']:x} != DTS 0x{size:x}"
    )

    if shutil.which('dtc') and shutil.which('fdtget'):
        with tempfile.TemporaryDirectory(prefix='liuqin-power-dtb-') as dtb_tmp:
            dtb = Path(dtb_tmp) / 'liuqin.dtb'
            subprocess.run(
                [
                    'dtc', '-I', 'dts', '-O', 'dtb', '-W', 'no-unit_address_vs_reg',
                    '-i', str(LIUQIN_DTS.parent),
                    '-o', str(dtb),
                    str(LIUQIN_DTS),
                ],
                check=True,
                capture_output=True,
            )
            cells = [
                int(tok, 16)
                for tok in subprocess.check_output(
                    ['fdtget', '-t', 'x', str(dtb), '/reserved-memory/adsp@9fd00000', 'reg'],
                    text=True,
                ).strip().split()
            ]
            assert len(cells) == 4
            dtb_base = (cells[0] << 32) | cells[1]
            dtb_size = (cells[2] << 32) | cells[3]
            assert dtb_base == base and dtb_size == size

    return base, size


C11_TEST_SRC = r'''
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "LiuqinPmicGlink.h"
#include "LiuqinPowerPolicy.h"

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t rd32(const uint8_t *p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void build_prop_resp(uint8_t out[LIUQIN_PMIC_PROP_MSG_SIZE],
                            uint32_t opcode, uint32_t prop, uint32_t value, int32_t result)
{
    memset(out, 0, LIUQIN_PMIC_PROP_MSG_SIZE);
    wr32(out + 0, LIUQIN_PMIC_GLINK_OWNER_BATTMGR);
    wr32(out + 4, LIUQIN_PMIC_GLINK_TYPE_REQ_RESP);
    wr32(out + 8, opcode);
    wr32(out + 12, prop);
    wr32(out + 16, value);
    wr32(out + 20, (uint32_t)result);
}

static void test_pmic_request_builders_and_helpers(void)
{
    /* Verify SM8475 +1 property shift after BATT_CONSTANT_CHARGE_CURRENT (12). */
    assert(liuqin_pmic_sm8475_fw_prop(0u) == 0u);
    assert(liuqin_pmic_sm8475_fw_prop(11u) == 11u);
    assert(liuqin_pmic_sm8475_fw_prop(12u) == LIUQIN_BATT_PROP_TEMP);
    assert(liuqin_pmic_sm8475_fw_prop(16u) == LIUQIN_BATT_PROP_CHG_FULL_DESIGN);
    assert(liuqin_pmic_sm8475_fw_prop(18u) == LIUQIN_BATT_PROP_MODEL_NAME);
    assert(liuqin_pmic_sm8475_host_prop(LIUQIN_BATT_PROP_TEMP) == 12u);
    assert(liuqin_pmic_sm8475_host_prop(LIUQIN_BATT_PROP_CHG_CTRL_LIM) == 10u);

    /* Unit conversions: deciKelvin & centi-C -> signed 0.1 degC. */
    int32_t dc = 0;
    assert(liuqin_pmic_deci_kelvin_to_deci_c(2982u, &dc) && dc == 250);
    assert(liuqin_pmic_deci_kelvin_to_deci_c(2732u, &dc) && dc == 0);
    assert(liuqin_pmic_deci_kelvin_to_deci_c(2632u, &dc) && dc == -100);
    assert(!liuqin_pmic_deci_kelvin_to_deci_c(2331u, &dc));
    assert(!liuqin_pmic_deci_kelvin_to_deci_c(3633u, &dc));
    assert(!liuqin_pmic_deci_kelvin_to_deci_c(2982u, NULL));

    assert(liuqin_pmic_centi_c_to_deci_c(3256, &dc) && dc == 326);
    assert(liuqin_pmic_centi_c_to_deci_c(-556, &dc) && dc == -56);
    assert(!liuqin_pmic_centi_c_to_deci_c(-4001, &dc));
    assert(!liuqin_pmic_centi_c_to_deci_c(9001, &dc));

    /* Request builders & wire validation. */
    uint8_t buf[64];
    size_t len = 0u;
    assert(liuqin_pmic_build_enable_notify(buf, sizeof(buf), 0u, 1u, 100u, &len) == LIUQIN_PMIC_OK);
    assert(len == LIUQIN_PMIC_ENABLE_NOTIFY_SIZE);
    assert(rd32(buf + 0) == LIUQIN_PMIC_GLINK_OWNER_BATTMGR);
    assert(rd32(buf + 4) == LIUQIN_PMIC_GLINK_TYPE_REQ_RESP);
    assert(rd32(buf + 8) == LIUQIN_BATTMGR_OP_REQUEST_NOTIFICATION);
    assert(rd32(buf + 20) == 1u && rd32(buf + 24) == 100u);
    assert(liuqin_pmic_build_enable_notify(buf, 10u, 0u, 1u, 100u, &len) == LIUQIN_PMIC_ERR_BUF_TOO_SMALL);
    assert(liuqin_pmic_build_enable_notify(buf, sizeof(buf), 0u, 80u, 50u, &len) == LIUQIN_PMIC_ERR_OUT_OF_RANGE);

    assert(liuqin_pmic_build_bat_info_req(buf, sizeof(buf), 0u, &len) == LIUQIN_PMIC_OK);
    assert(len == LIUQIN_PMIC_REQ_UPDATE_SIZE && rd32(buf + 8) == LIUQIN_BATTMGR_OP_BAT_INFO);

    assert(liuqin_pmic_build_bat_status_req(buf, sizeof(buf), 0u, &len) == LIUQIN_PMIC_OK);
    assert(len == LIUQIN_PMIC_REQ_UPDATE_SIZE && rd32(buf + 8) == LIUQIN_BATTMGR_OP_BAT_STATUS);

    assert(liuqin_pmic_build_chg_ctrl_limit_req(buf, sizeof(buf), 12u, 15u, &len) == LIUQIN_PMIC_OK);
    assert(len == LIUQIN_PMIC_PROP_MSG_SIZE);
    assert(rd32(buf + 8) == LIUQIN_BATTMGR_OP_BAT_PROPERTY_SET);
    assert(rd32(buf + 16) == LIUQIN_BATT_PROP_CHG_CTRL_LIM && rd32(buf + 20) == 12u);
    assert(liuqin_pmic_build_chg_ctrl_limit_req(buf, sizeof(buf), 16u, 15u, &len) == LIUQIN_PMIC_ERR_OUT_OF_RANGE);

    assert(liuqin_pmic_build_fcc_req(buf, sizeof(buf), 6000000u, &len) == LIUQIN_PMIC_OK);
    assert(rd32(buf + 16) == LIUQIN_BATT_PROP_CONST_CHG_CURR && rd32(buf + 20) == 6000000u);
    assert(liuqin_pmic_build_fcc_req(buf, sizeof(buf), 100000u, &len) == LIUQIN_PMIC_ERR_OUT_OF_RANGE);
    assert(liuqin_pmic_build_fcc_req(buf, sizeof(buf), 20000000u, &len) == LIUQIN_PMIC_ERR_OUT_OF_RANGE);

    assert(liuqin_pmic_build_usb_icl_req(buf, sizeof(buf), 500000u, &len) == LIUQIN_PMIC_OK);
    assert(rd32(buf + 8) == LIUQIN_BATTMGR_OP_USB_PROPERTY_SET && rd32(buf + 16) == LIUQIN_USB_PROP_INPUT_CURR_LIMIT);
    assert(liuqin_pmic_build_usb_icl_req(buf, sizeof(buf), 50000u, &len) == LIUQIN_PMIC_ERR_OUT_OF_RANGE);
}

static void test_pmic_v1_mwh_charging_discharging_full(void)
{
    LiuqinPmicBatteryState st;
    liuqin_pmic_state_init(&st);

    /* Construct v1 BATTMGR_BAT_INFO (740-byte extended variant, unit=mWh). */
    uint8_t info[LIUQIN_PMIC_V1_INFO_SIZE_EXT];
    memset(info, 0, sizeof(info));
    wr32(info + 0, LIUQIN_PMIC_GLINK_OWNER_BATTMGR);
    wr32(info + 4, LIUQIN_PMIC_GLINK_TYPE_REQ_RESP);
    wr32(info + 8, LIUQIN_BATTMGR_OP_BAT_INFO);
    uint8_t *p = info + 12u;
    wr32(p + 0, LIUQIN_V1_UNIT_MWH);
    wr32(p + 4, 33454u);  /* design_capacity: 8600 mAh * 3.89 V = 33454 mWh */
    wr32(p + 8, 32116u);  /* last_full_capacity: ~96% health */
    wr32(p + 16, 3890u);  /* design_voltage: 3890 mV */
    wr32(p + 28, 42u);    /* cycle_count */
    /* Pascal-style model_number string */
    p[68] = 6u;
    memcpy(p + 69, "BM81HQ", 6u);
    memcpy(p + 196, "SN-LIUQIN-01", 12u);
    memcpy(p + 580, "LIP", 3u);

    LiuqinPmicParsedEvent evt;
    assert(liuqin_pmic_parse_message(&st, info, sizeof(info), &evt) == LIUQIN_PMIC_OK);
    assert(evt.kind == LIUQIN_PMIC_EVT_V1_INFO);
    assert(strcmp(st.model_number, "BM81HQ") == 0);
    assert(strcmp(st.serial_number, "SN-LIUQIN-01") == 0);
    assert(strcmp(st.chemistry, "LIP") == 0);

    /* Case A: Discharging at 8000 mW, 4000 mV -> -2000 mA, 31.0 C (3042 dK). */
    uint8_t status[LIUQIN_PMIC_V1_STATUS_SIZE];
    memset(status, 0, sizeof(status));
    wr32(status + 0, LIUQIN_PMIC_GLINK_OWNER_BATTMGR);
    wr32(status + 4, LIUQIN_PMIC_GLINK_TYPE_REQ_RESP);
    wr32(status + 8, LIUQIN_BATTMGR_OP_BAT_STATUS);
    wr32(status + 12, LIUQIN_V1_BAT_STATE_DISCHARGING);
    wr32(status + 16, 16058u); /* 50% of 32116 mWh */
    wr32(status + 20, 8000u);  /* 8000 mW */
    wr32(status + 24, 4000u);  /* 4000 mV */
    wr32(status + 28, LIUQIN_V1_PWR_STATE_DISCHARGING);
    wr32(status + 32, LIUQIN_V1_CHG_SRC_NONE);
    wr32(status + 36, 3042u);  /* 304.2 K = 31.0 C */

    assert(liuqin_pmic_parse_message(&st, status, sizeof(status), &evt) == LIUQIN_PMIC_OK);
    assert(evt.kind == LIUQIN_PMIC_EVT_V1_STATUS);

    /* Add v1 discharge time (5400 s = 90 min). */
    uint8_t tmsg[LIUQIN_PMIC_TIME_RESP_SIZE];
    wr32(tmsg + 0, LIUQIN_PMIC_GLINK_OWNER_BATTMGR);
    wr32(tmsg + 4, LIUQIN_PMIC_GLINK_TYPE_REQ_RESP);
    wr32(tmsg + 8, LIUQIN_BATTMGR_OP_BAT_DISCHARGE_TIME);
    wr32(tmsg + 12, 5400u);
    assert(liuqin_pmic_parse_message(&st, tmsg, sizeof(tmsg), &evt) == LIUQIN_PMIC_OK);

    LiuqinPowerSourceSnapshot snap;
    assert(liuqin_pmic_build_snapshot(&st, &snap) == LIUQIN_PMIC_OK);
    assert(snap.present && snap.soc_known && snap.soc_pct == 50u);
    assert(!snap.external_connected && !snap.is_charging && snap.discharging && !snap.fully_charged);
    assert(snap.voltage_mv == 4000u);
    assert(snap.current_ma == -2000 && snap.power_mw == -8000);
    assert(snap.temp_valid && snap.temp_deci_c == 310);
    assert(snap.design_capacity_mah == 8600u);
    assert(snap.health_pct == 96u && snap.health_good);
    assert(snap.cycle_count == 42u);
    assert(snap.time_to_empty_min == 90);

    /* Case B: Fast charging on AC at 44000 mW, 4400 mV -> +10000 mA. */
    wr32(status + 12, LIUQIN_V1_BAT_STATE_CHARGING);
    wr32(status + 16, 22481u); /* 70% */
    wr32(status + 20, 44000u); /* 44 W */
    wr32(status + 24, 4400u);  /* 4400 mV */
    wr32(status + 28, LIUQIN_V1_PWR_STATE_ONLINE | LIUQIN_V1_PWR_STATE_CHARGING);
    wr32(status + 32, LIUQIN_V1_CHG_SRC_AC);
    wr32(status + 36, 3112u);  /* 38.0 C */
    assert(liuqin_pmic_parse_message(&st, status, sizeof(status), &evt) == LIUQIN_PMIC_OK);
    assert(liuqin_pmic_build_snapshot(&st, &snap) == LIUQIN_PMIC_OK);
    assert(snap.external_connected && snap.is_charging && !snap.discharging && snap.fast_charging);
    assert(snap.soc_pct == 70u && snap.current_ma == 10000 && snap.power_mw == 44000);
    assert(snap.temp_valid && snap.temp_deci_c == 380);

    /* Case C: Full on AC (100%). */
    wr32(status + 12, 0u);
    wr32(status + 16, 32116u);
    wr32(status + 20, 0u);
    wr32(status + 24, 4450u);
    wr32(status + 28, LIUQIN_V1_PWR_STATE_ONLINE);
    wr32(status + 32, LIUQIN_V1_CHG_SRC_AC);
    assert(liuqin_pmic_parse_message(&st, status, sizeof(status), &evt) == LIUQIN_PMIC_OK);
    assert(liuqin_pmic_build_snapshot(&st, &snap) == LIUQIN_PMIC_OK);
    assert(snap.external_connected && !snap.is_charging && snap.fully_charged && snap.soc_pct == 100u);
}

static void test_pmic_v2_67w_fast_charge_limit_and_notifications(void)
{
    LiuqinPmicBatteryState st;
    liuqin_pmic_state_init(&st);
    uint8_t msg[LIUQIN_PMIC_PROP_MSG_SIZE];
    LiuqinPmicParsedEvent evt;

    /* Feed SM8475 liuqin 67W MiPPS fast-charge telemetry. */
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_PRESENT, 1u, 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_STATUS, LIUQIN_PSY_STATUS_CHARGING, 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_HEALTH, LIUQIN_PSY_HEALTH_GOOD, 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_CAPACITY, 7950u, 0); /* 80% rounded */
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_VOLT_NOW, 4380000u, 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    /* Qualcomm ADSP discharge-positive -> negative uA while charging (-11000000 uA = +11000 mA). */
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_CURR_NOW, (uint32_t)(-11000000), 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_TEMP, 3650u, 0); /* 36.50 C */
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_CHG_FULL_DESIGN, 8600000u, 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_CHG_FULL, 8428000u, 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_CHG_COUNTER, 6742u, 0); /* mAh */
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_CYCLE_COUNT, 18u, 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_TTF_AVG, 1200u, 0); /* 20 min */
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);

    build_prop_resp(msg, LIUQIN_BATTMGR_OP_USB_PROPERTY_GET, LIUQIN_USB_PROP_ONLINE, 1u, 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_USB_PROPERTY_GET, LIUQIN_USB_PROP_VOLT_NOW, 11000000u, 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_USB_PROPERTY_GET, LIUQIN_USB_PROP_CURR_MAX, 6100000u, 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_USB_PROPERTY_GET, LIUQIN_USB_PROP_ADAP_TYPE, LIUQIN_USB_ADAP_PD_PPS, 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_XM_PROPERTY_GET, LIUQIN_XM_PROP_POWER_MAX, 67u, 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_XM_PROPERTY_GET, LIUQIN_XM_PROP_FASTCHG_MODE, 1u, 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);

    /* SET ack for BATT_CHG_CTRL_LIM = 6 */
    build_prop_resp(msg, LIUQIN_BATTMGR_OP_BAT_PROPERTY_SET, LIUQIN_BATT_PROP_CHG_CTRL_LIM, 6u, 0);
    assert(liuqin_pmic_parse_message(&st, msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
    assert(evt.kind == LIUQIN_PMIC_EVT_V2_BAT_PROP_SET_ACK);

    LiuqinPowerSourceSnapshot snap;
    assert(liuqin_pmic_build_snapshot(&st, &snap) == LIUQIN_PMIC_OK);
    assert(snap.present && snap.external_connected && snap.is_charging && snap.fast_charging);
    assert(snap.soc_pct == 80u && snap.voltage_mv == 4380u && snap.current_ma == 11000);
    assert(snap.temp_valid && snap.temp_deci_c == 365);
    assert(snap.design_capacity_mah == 8600u && snap.full_charge_capacity_mah == 8428u);
    assert(snap.remaining_capacity_mah == 6742u && snap.health_pct == 98u && snap.health_good);
    assert(snap.cycle_count == 18u && snap.time_to_full_min == 20);
    assert(snap.adapter_watts == 67u && snap.adapter_mv == 11000u && snap.adapter_ma == 6100u);
    assert(snap.adapter_family_code == LIUQIN_IOPS_FAMILY_USBC_BRICK);
    assert(snap.chg_ctrl_level == 6u);

    /* Engage 80% charge-limit cap -> charge_inhibited=true, is_charging=false. */
    assert(liuqin_pmic_set_charge_limit_cap(&st, 55u) == LIUQIN_PMIC_ERR_OUT_OF_RANGE);
    assert(liuqin_pmic_set_charge_limit_cap(&st, 96u) == LIUQIN_PMIC_ERR_OUT_OF_RANGE);
    assert(liuqin_pmic_set_charge_limit_cap(&st, 80u) == LIUQIN_PMIC_OK);
    assert(liuqin_pmic_build_snapshot(&st, &snap) == LIUQIN_PMIC_OK);
    assert(snap.charge_limit_pct == 80u && snap.charge_inhibited && !snap.is_charging);

    /* Valid and invalid BATTMGR_NOTIFICATION frames. */
    uint8_t notif[LIUQIN_PMIC_NOTIF_SIZE];
    wr32(notif + 0, LIUQIN_PMIC_GLINK_OWNER_BATTMGR);
    wr32(notif + 4, LIUQIN_PMIC_GLINK_TYPE_NOTIFY);
    wr32(notif + 8, LIUQIN_BATTMGR_OP_NOTIFICATION);
    wr32(notif + 12, LIUQIN_BATTMGR_NOTIF_USB_PROPERTY);
    assert(liuqin_pmic_parse_message(&st, notif, sizeof(notif), &evt) == LIUQIN_PMIC_OK);
    assert(evt.kind == LIUQIN_PMIC_EVT_NOTIFICATION && st.last_notification == LIUQIN_BATTMGR_NOTIF_USB_PROPERTY);

    wr32(notif + 12, 0xDEADu);
    assert(liuqin_pmic_parse_message(&st, notif, sizeof(notif), &evt) == LIUQIN_PMIC_ERR_UNKNOWN_NOTIF);
}

static void test_pmic_malformed_and_edge_cases(void)
{
    LiuqinPmicBatteryState st;
    liuqin_pmic_state_init(&st);
    LiuqinPmicParsedEvent evt;
    uint8_t buf[64];
    memset(buf, 0, sizeof(buf));

    /* NULL & truncated headers. */
    assert(liuqin_pmic_parse_message(NULL, buf, 24u, &evt) == LIUQIN_PMIC_ERR_NULL);
    assert(liuqin_pmic_parse_message(&st, NULL, 24u, &evt) == LIUQIN_PMIC_ERR_NULL);
    assert(liuqin_pmic_parse_message(&st, buf, 11u, &evt) == LIUQIN_PMIC_ERR_TRUNCATED);

    /* Wrong owner (USBC instead of BATTMGR). */
    wr32(buf + 0, LIUQIN_PMIC_GLINK_OWNER_USBC);
    wr32(buf + 4, LIUQIN_PMIC_GLINK_TYPE_REQ_RESP);
    wr32(buf + 8, LIUQIN_BATTMGR_OP_BAT_STATUS);
    assert(liuqin_pmic_parse_message(&st, buf, 40u, &evt) == LIUQIN_PMIC_ERR_BAD_OWNER);

    /* Wrong opcode & truncated v1 status. */
    wr32(buf + 0, LIUQIN_PMIC_GLINK_OWNER_BATTMGR);
    wr32(buf + 8, 0xFFu);
    assert(liuqin_pmic_parse_message(&st, buf, 24u, &evt) == LIUQIN_PMIC_ERR_BAD_OPCODE);
    wr32(buf + 8, LIUQIN_BATTMGR_OP_BAT_STATUS);
    assert(liuqin_pmic_parse_message(&st, buf, 39u, &evt) == LIUQIN_PMIC_ERR_BAD_LENGTH);

    /* Corrupted v1 status: charging AND discharging set simultaneously. */
    wr32(buf + 12, LIUQIN_V1_BAT_STATE_CHARGING | LIUQIN_V1_BAT_STATE_DISCHARGING);
    assert(liuqin_pmic_parse_message(&st, buf, LIUQIN_PMIC_V1_STATUS_SIZE, &evt) == LIUQIN_PMIC_ERR_MALFORMED);

    /* Seed valid voltage, then send non-zero FW result -> must NOT clobber cached voltage. */
    uint8_t good[LIUQIN_PMIC_PROP_MSG_SIZE];
    build_prop_resp(good, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_VOLT_NOW, 4120000u, 0);
    assert(liuqin_pmic_parse_message(&st, good, sizeof(good), &evt) == LIUQIN_PMIC_OK);

    uint8_t fw_err[LIUQIN_PMIC_PROP_MSG_SIZE];
    build_prop_resp(fw_err, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_VOLT_NOW, 0u, -5);
    assert(liuqin_pmic_parse_message(&st, fw_err, sizeof(fw_err), &evt) == LIUQIN_PMIC_ERR_FW_RESULT);
    assert(st.v2_voltage_uv == 4120000u && st.fw_errors == 1u);

    /* INT32_MIN current must not trigger UBSAN signed negation overflow. */
    build_prop_resp(good, LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_CURR_NOW, (uint32_t)INT32_MIN, 0);
    assert(liuqin_pmic_parse_message(&st, good, sizeof(good), &evt) == LIUQIN_PMIC_OK);
    LiuqinPowerSourceSnapshot snap;
    assert(liuqin_pmic_build_snapshot(&st, &snap) == LIUQIN_PMIC_OK);
    assert(snap.current_ma > 2000000);
}

static size_t build_test_elf32(uint8_t *buf, size_t cap, uint16_t machine,
                               const LiuqinAdspSegment *segs, uint16_t phnum)
{
    const size_t total = LIUQIN_ELF32_EHDR_SIZE + (size_t)phnum * LIUQIN_ELF32_PHDR_SIZE;
    assert(total <= cap);
    memset(buf, 0, total);
    buf[0] = 0x7Fu; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F';
    buf[4] = LIUQIN_ELFCLASS32;
    buf[5] = LIUQIN_ELFDATA2LSB;
    buf[6] = 1u;
    wr16(buf + 16, 2u); /* ET_EXEC */
    wr16(buf + 18, machine);
    wr32(buf + 20, 1u);
    wr32(buf + 28, LIUQIN_ELF32_EHDR_SIZE);
    wr16(buf + 40, LIUQIN_ELF32_EHDR_SIZE);
    wr16(buf + 42, LIUQIN_ELF32_PHDR_SIZE);
    wr16(buf + 44, phnum);

    for (uint16_t i = 0u; i < phnum; ++i) {
        uint8_t *ph = buf + LIUQIN_ELF32_EHDR_SIZE + (size_t)i * LIUQIN_ELF32_PHDR_SIZE;
        wr32(ph + 0, segs[i].type);
        wr32(ph + 4, (uint32_t)segs[i].offset);
        wr32(ph + 8, (uint32_t)segs[i].paddr);
        wr32(ph + 12, (uint32_t)segs[i].paddr);
        wr32(ph + 16, (uint32_t)segs[i].filesz);
        wr32(ph + 20, (uint32_t)segs[i].memsz);
        wr32(ph + 24, segs[i].flags);
        wr32(ph + 28, 0x1000u);
    }
    return total;
}

static void test_adsp_pas1_dts_and_elf_validation(void)
{
    /* Cross-check header constants directly against boards/liuqin/liuqin.dts! */
    assert(LIUQIN_ADSP_CARVEOUT_BASE == DTS_ADSP_BASE);
    assert(LIUQIN_ADSP_CARVEOUT_SIZE == DTS_ADSP_SIZE);
    assert(liuqin_adsp_carveout_valid(DTS_ADSP_BASE, DTS_ADSP_SIZE));
    assert(!liuqin_adsp_carveout_valid(DTS_ADSP_BASE + 0x1000ULL, DTS_ADSP_SIZE));
    assert(!liuqin_adsp_carveout_valid(DTS_ADSP_BASE, DTS_ADSP_SIZE + 0x100000ULL));

    uint8_t elf[4096];
    LiuqinAdspValidationResult res;

    /* Valid fixed-address Hexagon ADSP PAS1 split-MDT image inside [0x9FD00000, 0xA2E00000). */
    const LiuqinAdspSegment good_segs[] = {
        { LIUQIN_PT_LOAD, LIUQIN_QCOM_MDT_TYPE_HASH, 0x1000u, 0x0u, 0x2000u, 0x2000u },
        { LIUQIN_PT_LOAD, 0x5u, 0x3000u, 0x9FD00000ULL, 0x800000u, 0x1000000u },
        { LIUQIN_PT_LOAD, 0x6u, 0x803000u, 0xA0D00000ULL, 0x1000000u, 0x2000000u },
    };
    size_t elf_len = build_test_elf32(elf, sizeof(elf), LIUQIN_EM_QDSP6, good_segs, 3u);
    assert(liuqin_adsp_validate_elf32(elf, elf_len, DTS_ADSP_BASE, DTS_ADSP_SIZE, true, &res) == LIUQIN_ADSP_OK);
    assert(res.loadable_segments == 2u && res.hash_segments == 1u && !res.relocatable);
    assert(res.min_paddr == 0x9FD00000ULL && res.max_paddr == 0xA2D00000ULL);
    assert(res.image_span == 0x03000000ULL);

    /* Valid relocatable ADSP ELF spanning 32 MiB (< 49 MiB carveout). */
    const LiuqinAdspSegment reloc_segs[] = {
        { LIUQIN_PT_LOAD, LIUQIN_QCOM_MDT_RELOCATABLE | 0x5u, 0x1000u, 0x10000000ULL, 0x400000u, 0x1000000u },
        { LIUQIN_PT_LOAD, LIUQIN_QCOM_MDT_RELOCATABLE | 0x6u, 0x401000u, 0x11000000ULL, 0x800000u, 0x1000000u },
    };
    elf_len = build_test_elf32(elf, sizeof(elf), LIUQIN_EM_QDSP6, reloc_segs, 2u);
    assert(liuqin_adsp_validate_elf32(elf, elf_len, DTS_ADSP_BASE, DTS_ADSP_SIZE, true, &res) == LIUQIN_ADSP_OK);
    assert(res.relocatable && res.image_span == 0x02000000ULL);

    /* Reject segment exceeding carveout end (0xA2E00000). */
    const LiuqinAdspSegment oob_segs[] = {
        { LIUQIN_PT_LOAD, 0x5u, 0x1000u, 0xA2000000ULL, 0x100000u, 0x00F00000u }, /* ends at 0xA2F00000 */
    };
    elf_len = build_test_elf32(elf, sizeof(elf), LIUQIN_EM_QDSP6, oob_segs, 1u);
    assert(liuqin_adsp_validate_elf32(elf, elf_len, DTS_ADSP_BASE, DTS_ADSP_SIZE, true, &res) ==
           LIUQIN_ADSP_ERR_OUT_OF_CARVEOUT);

    /* Reject overlapping loadable segments before TZ PAS auth. */
    const LiuqinAdspSegment overlap_segs[] = {
        { LIUQIN_PT_LOAD, 0x5u, 0x1000u, 0x9FD00000ULL, 0x200000u, 0x400000u },
        { LIUQIN_PT_LOAD, 0x6u, 0x201000u, 0xA0000000ULL, 0x100000u, 0x200000u },
    };
    elf_len = build_test_elf32(elf, sizeof(elf), LIUQIN_EM_QDSP6, overlap_segs, 2u);
    assert(liuqin_adsp_validate_elf32(elf, elf_len, DTS_ADSP_BASE, DTS_ADSP_SIZE, true, &res) ==
           LIUQIN_ADSP_ERR_SEGMENT_OVERLAP);

    /* Reject filesz > memsz, wrong machine, bad magic, and monolithic OOB file offset. */
    const LiuqinAdspSegment bad_filesz[] = {
        { LIUQIN_PT_LOAD, 0x5u, 0x1000u, 0x9FD00000ULL, 0x20000u, 0x10000u },
    };
    elf_len = build_test_elf32(elf, sizeof(elf), LIUQIN_EM_QDSP6, bad_filesz, 1u);
    assert(liuqin_adsp_validate_elf32(elf, elf_len, DTS_ADSP_BASE, DTS_ADSP_SIZE, true, &res) ==
           LIUQIN_ADSP_ERR_FILESZ_GT_MEMSZ);

    elf_len = build_test_elf32(elf, sizeof(elf), 183u /* EM_AARCH64 */, good_segs, 3u);
    assert(liuqin_adsp_validate_elf32(elf, elf_len, DTS_ADSP_BASE, DTS_ADSP_SIZE, true, &res) ==
           LIUQIN_ADSP_ERR_ELF_MACHINE);

    elf_len = build_test_elf32(elf, sizeof(elf), LIUQIN_EM_QDSP6, good_segs, 3u);
    assert(liuqin_adsp_validate_elf32(elf, elf_len, DTS_ADSP_BASE, DTS_ADSP_SIZE, false /* monolithic */, &res) ==
           LIUQIN_ADSP_ERR_FILE_OFFSET_OOB);

    elf[0] = 0x00u;
    assert(liuqin_adsp_validate_elf32(elf, elf_len, DTS_ADSP_BASE, DTS_ADSP_SIZE, true, &res) ==
           LIUQIN_ADSP_ERR_ELF_MAGIC);

    /* Direct segment-level uint64 wraparound rejection. */
    const LiuqinAdspSegment wrap_seg[] = {
        { LIUQIN_PT_LOAD, LIUQIN_QCOM_MDT_RELOCATABLE, 0u, UINT64_MAX - 0x1000ULL, 0u, 0x4000ULL },
    };
    assert(liuqin_adsp_validate_segments(wrap_seg, 1u, DTS_ADSP_BASE, DTS_ADSP_SIZE, &res) ==
           LIUQIN_ADSP_ERR_ADDR_OVERFLOW);
}

static void test_sm8475_dvfs_thermal_lpm_and_boot_throttle(void)
{
    LiuqinDvfsState st;
    liuqin_dvfs_init(&st);
    LiuqinDvfsDecision dec;

    /* 1. Boot-first-minute background load throttle (uptime 15s < 60s). */
    LiuqinDvfsInput in = {
        .soc_temp_deci_c = 550,
        .skin_temp_deci_c = 320,
        .batt_temp_deci_c = 310,
        .power_mode = LIUQIN_POWER_MODE_AUTO,
        .uptime_ms = 15000ULL,
        .on_ac = false,
        .battery_soc_known = true,
        .battery_soc_pct = 80u,
    };
    liuqin_dvfs_evaluate(&st, &in, &dec);
    assert(dec.thermal_level == LIUQIN_THERMAL_NOMINAL);
    assert(dec.boot_throttle_active && !dec.lpm_active && !dec.low_batt_cap_active);
    assert(dec.cap_khz[LIUQIN_CPU_CLUSTER_SILVER] == 1804800u);
    assert(dec.cap_khz[LIUQIN_CPU_CLUSTER_GOLD] == 2265600u);
    assert(dec.cap_khz[LIUQIN_CPU_CLUSTER_PRIME] == 2419200u);
    assert(dec.chg_ctrl_level == 0u);

    /* 2. Past 60s -> full SM8475 nominal clocks (all multiples of 19.2 MHz). */
    in.uptime_ms = 65000ULL;
    liuqin_dvfs_evaluate(&st, &in, &dec);
    assert(!dec.boot_throttle_active);
    assert(dec.cap_khz[LIUQIN_CPU_CLUSTER_SILVER] == LIUQIN_SILVER_MAX_KHZ);
    assert(dec.cap_khz[LIUQIN_CPU_CLUSTER_GOLD] == LIUQIN_GOLD_MAX_KHZ);
    assert(dec.cap_khz[LIUQIN_CPU_CLUSTER_PRIME] == LIUQIN_PRIME_MAX_KHZ);
    for (uint32_t c = 0u; c < LIUQIN_CPU_CLUSTER_COUNT; ++c) {
        assert((dec.cap_khz[c] % LIUQIN_CPU_XO_KHZ) == 0u);
    }

    /* 3. Low Power Mode caps. */
    in.power_mode = LIUQIN_POWER_MODE_LOW_POWER;
    liuqin_dvfs_evaluate(&st, &in, &dec);
    assert(dec.lpm_active);
    assert(dec.cap_khz[LIUQIN_CPU_CLUSTER_SILVER] == 1651200u);
    assert(dec.cap_khz[LIUQIN_CPU_CLUSTER_GOLD] == 1996800u);
    assert(dec.cap_khz[LIUQIN_CPU_CLUSTER_PRIME] == 2054400u);

    /* 4. Thermal escalation & hysteresis check. */
    in.power_mode = LIUQIN_POWER_MODE_AUTO;
    in.batt_temp_deci_c = 435; /* >= 43.0 C -> HEAVY (L2) */
    liuqin_dvfs_evaluate(&st, &in, &dec);
    assert(dec.thermal_level == LIUQIN_THERMAL_HEAVY && dec.chg_ctrl_level == 10u);
    assert(dec.cap_khz[LIUQIN_CPU_CLUSTER_PRIME] == 2054400u);

    /* Drop to 41.5 C (still >= 41.0 C clear threshold) -> hysteresis holds HEAVY! */
    in.batt_temp_deci_c = 415;
    liuqin_dvfs_evaluate(&st, &in, &dec);
    assert(dec.thermal_level == LIUQIN_THERMAL_HEAVY);

    /* Drop to 40.5 C (< 41.0 C clear for L2, >= 38.0 C clear for L1) -> steps down to MODERATE! */
    in.batt_temp_deci_c = 405;
    liuqin_dvfs_evaluate(&st, &in, &dec);
    assert(dec.thermal_level == LIUQIN_THERMAL_MODERATE && dec.chg_ctrl_level == 5u);

    /* Critical battery / SoC temperature -> CRITICAL (L4), Silver floor preserved! */
    in.soc_temp_deci_c = 1060;
    liuqin_dvfs_evaluate(&st, &in, &dec);
    assert(dec.thermal_level == LIUQIN_THERMAL_CRITICAL && dec.chg_ctrl_level == 15u);
    assert(dec.cap_khz[LIUQIN_CPU_CLUSTER_SILVER] == LIUQIN_SILVER_FLOOR_KHZ);
    assert(dec.cap_khz[LIUQIN_CPU_CLUSTER_GOLD] == 883200u);
    assert(dec.cap_khz[LIUQIN_CPU_CLUSTER_PRIME] == 1171200u);

    /* Cool all sensors below clear thresholds -> returns to NOMINAL. */
    in.soc_temp_deci_c = 600;
    in.skin_temp_deci_c = 340;
    in.batt_temp_deci_c = 340;
    liuqin_dvfs_evaluate(&st, &in, &dec);
    assert(dec.thermal_level == LIUQIN_THERMAL_NOMINAL);

    /* Low-battery emergency cap at 4% on battery (lifted when on AC). */
    in.battery_soc_pct = 4u;
    in.on_ac = false;
    liuqin_dvfs_evaluate(&st, &in, &dec);
    assert(dec.low_batt_cap_active && dec.cap_khz[LIUQIN_CPU_CLUSTER_PRIME] == 1497600u);
    in.on_ac = true;
    liuqin_dvfs_evaluate(&st, &in, &dec);
    assert(!dec.low_batt_cap_active && dec.cap_khz[LIUQIN_CPU_CLUSTER_PRIME] == LIUQIN_PRIME_MAX_KHZ);
}

static void test_platform_sleep_inhibits_wake_and_psci(void)
{
    /* PSCI power_state encoding & validation against SM8475 DTS states. */
    uint32_t encoded = 0u;
    assert(liuqin_psci_encode_power_state(0x4u, 0u, true, &encoded) && encoded == LIUQIN_PSCI_STATE_CPU_PC);
    assert(liuqin_psci_encode_power_state(0x44u, 1u, true, &encoded) && encoded == LIUQIN_PSCI_STATE_CLUSTER_PC0);
    assert(liuqin_psci_encode_power_state(0xC344u, 1u, true, &encoded) && encoded == LIUQIN_PSCI_STATE_CLUSTER_PC1);
    assert(liuqin_psci_validate_power_state(LIUQIN_PSCI_STATE_WFI_RET));
    assert(liuqin_psci_validate_power_state(LIUQIN_PSCI_STATE_CPU_PC));
    assert(liuqin_psci_validate_power_state(LIUQIN_PSCI_STATE_CLUSTER_PC0));
    assert(liuqin_psci_validate_power_state(LIUQIN_PSCI_STATE_CLUSTER_PC1));
    assert(!liuqin_psci_validate_power_state(0x80000004u)); /* reserved bit 31 set */
    assert(!liuqin_psci_validate_power_state(0x43000004u)); /* power_level == 3 invalid */
    assert(!liuqin_psci_validate_power_state(0x40000000u)); /* powerdown with state_id == 0 */
    assert(!liuqin_psci_encode_power_state(0u, 0u, true, &encoded));
    assert(!liuqin_psci_encode_power_state(0x4u, 3u, true, &encoded));

    assert(liuqin_psci_validate_system_suspend(LIUQIN_PSCI_SYSTEM_SUSPEND_64, 0x8E8000000ULL, 0u));
    assert(!liuqin_psci_validate_system_suspend(LIUQIN_PSCI_CPU_SUSPEND_64, 0x8E8000000ULL, 0u));
    assert(!liuqin_psci_validate_system_suspend(LIUQIN_PSCI_SYSTEM_SUSPEND_64, 0x8E8000100ULL, 0u)); /* unaligned */
    assert(!liuqin_psci_validate_system_suspend(LIUQIN_PSCI_SYSTEM_SUSPEND_64, 0x8E8000000ULL, 0xFEu)); /* CPUs online */

    /* Hall lid TLMM GPIO 10 INTR_CFG logic. */
    const uint32_t saved_cfg = (3u << 5) | (3u << 2) | 1u;
    const uint32_t closed_cfg = liuqin_sleep_lid_intr_cfg(saved_cfg, true, true);
    assert((closed_cfg & LIUQIN_TLMM_INTR_ENABLE) != 0u);
    assert((closed_cfg & LIUQIN_TLMM_INTR_POLARITY) != 0u);
    assert((closed_cfg & LIUQIN_TLMM_INTR_DETECT_MASK) == 0u); /* level-high */
    assert((liuqin_sleep_lid_intr_cfg(saved_cfg, false, true) & LIUQIN_TLMM_INTR_ENABLE) == 0u);
    assert((liuqin_sleep_lid_intr_cfg(saved_cfg, true, false) & LIUQIN_TLMM_INTR_ENABLE) == 0u);

    /* Disabled when platform-sleep=0. */
    LiuqinSleepSequencer seq;
    liuqin_sleep_init(&seq, false);
    assert(liuqin_sleep_begin(&seq, true, true, 0u, 0x8E8000000ULL, NULL, NULL) == LIUQIN_SLEEP_REJECT_DISABLED);

    /* Enabled with platform-sleep=1. */
    liuqin_sleep_init(&seq, true);

    /* Reject when active DMA / USB / display inhibit locks are held. */
    liuqin_sleep_inhibit_acquire(&seq, LIUQIN_SLEEP_INHIBIT_DMA | LIUQIN_SLEEP_INHIBIT_USB | LIUQIN_SLEEP_INHIBIT_DISPLAY);
    assert(liuqin_sleep_begin(&seq, true, true, 0u, 0x8E8000000ULL, NULL, NULL) == LIUQIN_SLEEP_REJECT_INHIBITED);
    liuqin_sleep_inhibit_release(&seq, LIUQIN_SLEEP_INHIBIT_DMA | LIUQIN_SLEEP_INHIBIT_USB);
    assert(liuqin_sleep_begin(&seq, true, true, 0u, 0x8E8000000ULL, NULL, NULL) == LIUQIN_SLEEP_REJECT_INHIBITED);
    liuqin_sleep_inhibit_release(&seq, LIUQIN_SLEEP_INHIBIT_DISPLAY);

    /* Reject if no wake source armed or only Hall lid armed while lid is open. */
    liuqin_sleep_set_wake_sources(&seq, LIUQIN_WAKE_NONE);
    assert(liuqin_sleep_begin(&seq, true, true, 0u, 0x8E8000000ULL, NULL, NULL) == LIUQIN_SLEEP_REJECT_NO_WAKE_SRC);
    liuqin_sleep_set_wake_sources(&seq, LIUQIN_WAKE_HALL_LID);
    assert(liuqin_sleep_begin(&seq, true, false /* lid open */, 0u, 0x8E8000000ULL, NULL, NULL) ==
           LIUQIN_SLEEP_REJECT_NO_WAKE_SRC);

    /* Reject SYSTEM_SUSPEND if secondary CPUs online or resume entry invalid. */
    liuqin_sleep_set_wake_sources(&seq, LIUQIN_WAKE_DEFAULT_MASK);
    assert(liuqin_sleep_begin(&seq, true, true, 0x02u, 0x8E8000000ULL, NULL, NULL) == LIUQIN_SLEEP_REJECT_CPUS_ONLINE);
    assert(liuqin_sleep_begin(&seq, true, true, 0u, 0x0ULL, NULL, NULL) == LIUQIN_SLEEP_REJECT_BAD_ENTRY);

    /* Successful SYSTEM_SUSPEND + wake arbitration (Power Key > Hall Lid > USB-C VBUS > WoWLAN). */
    uint32_t psci_fn = 0u, psci_state = 0u, primary = 0u;
    assert(liuqin_sleep_begin(&seq, true, true, 0u, 0x8E8000000ULL, &psci_fn, &psci_state) == LIUQIN_SLEEP_ALLOW);
    assert(seq.state == LIUQIN_SLEEP_SUSPENDED);
    assert(psci_fn == LIUQIN_PSCI_SYSTEM_SUSPEND_64 && psci_state == LIUQIN_PSCI_STATE_CLUSTER_PC1);

    /* Un-armed wake source (RTC timer) does not wake. */
    assert(!liuqin_sleep_handle_wake(&seq, LIUQIN_WAKE_RTC_TIMER, &primary));
    assert(seq.state == LIUQIN_SLEEP_SUSPENDED);

    /* Simultaneous Power Key + USB-C VBUS -> Power Key wins priority and sets swallow_power_key. */
    assert(liuqin_sleep_handle_wake(&seq, LIUQIN_WAKE_USBC_VBUS | LIUQIN_WAKE_POWER_KEY, &primary));
    assert(primary == LIUQIN_WAKE_POWER_KEY && seq.state == LIUQIN_SLEEP_AWAKE && seq.wake_count == 1u);
    assert(!liuqin_sleep_swallow_power_key(&seq, true));   /* wake press swallowed */
    assert(!liuqin_sleep_swallow_power_key(&seq, false));  /* release clears swallow */
    assert(liuqin_sleep_swallow_power_key(&seq, true));    /* subsequent press reported normally */

    /* Second cycle: lid open at entry -> Hall Lid masked out, WoWLAN wakes cleanly. */
    assert(liuqin_sleep_begin(&seq, false, false /* lid open */, 0u, 0u, &psci_fn, &psci_state) == LIUQIN_SLEEP_ALLOW);
    assert(psci_fn == LIUQIN_PSCI_CPU_SUSPEND_64);
    assert(!liuqin_sleep_handle_wake(&seq, LIUQIN_WAKE_HALL_LID, &primary));
    assert(liuqin_sleep_handle_wake(&seq, LIUQIN_WAKE_WOWLAN, &primary));
    assert(primary == LIUQIN_WAKE_WOWLAN && seq.wake_count == 2u);

    /* Abort path cleanly returns to AWAKE. */
    assert(liuqin_sleep_begin(&seq, true, true, 0u, 0x8E8000000ULL, &psci_fn, &psci_state) == LIUQIN_SLEEP_ALLOW);
    liuqin_sleep_abort(&seq);
    assert(seq.state == LIUQIN_SLEEP_AWAKE);
}

int main(void)
{
    test_pmic_request_builders_and_helpers();
    test_pmic_v1_mwh_charging_discharging_full();
    test_pmic_v2_67w_fast_charge_limit_and_notifications();
    test_pmic_malformed_and_edge_cases();
    test_adsp_pas1_dts_and_elf_validation();
    test_sm8475_dvfs_thermal_lpm_and_boot_throttle();
    test_platform_sleep_inhibits_wake_and_psci();
    puts("PASS [C11 ASAN/UBSAN]: SM8475 PMIC GLINK v1/v2, ADSP PAS1 ELF bounds, 3-cluster DVFS/thermal, platform-sleep=1");
    return 0;
}
'''

CPP17_TEST_SRC = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern "C" {
#include "LiuqinPmicGlink.h"
#include "LiuqinPowerPolicy.h"

int liuqin_power_manager_start(bool platform_sleep_enabled, uint32_t charge_limit_pct);
int liuqin_power_manager_feed_glink(const uint8_t *frame, size_t len, LiuqinPmicParsedEvent *event_out);
int liuqin_power_manager_validate_adsp(const uint8_t *elf, size_t len, uint64_t region_base,
                                       uint64_t region_size, bool split_mdt,
                                       LiuqinAdspValidationResult *result_out);
int liuqin_power_manager_update_thermal(int32_t soc_deci_c, int32_t skin_deci_c,
                                        int32_t batt_deci_c, uint64_t uptime_ms,
                                        LiuqinDvfsDecision *decision_out);
int liuqin_power_manager_set_mode(uint32_t mode);
int liuqin_power_manager_set_charge_limit(uint32_t limit_pct);
void liuqin_power_manager_inhibit_acquire(uint32_t inhibit_mask);
void liuqin_power_manager_inhibit_release(uint32_t inhibit_mask);
void liuqin_power_manager_set_wake_sources(uint32_t wake_mask);
int liuqin_power_manager_prepare_sleep(bool deep_system_suspend, bool lid_closed,
                                       uint32_t secondary_online_mask,
                                       uint64_t resume_entry_paddr,
                                       uint32_t *out_psci_fn,
                                       uint32_t *out_psci_power_state);
bool liuqin_power_manager_handle_wake(uint32_t raw_wake_mask, uint32_t *out_primary_wake);
int liuqin_power_manager_snapshot(LiuqinPowerSourceSnapshot *out);
int liuqin_power_manager_last_dvfs(LiuqinDvfsDecision *out);
}

static void wr16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

static void feed_prop(uint32_t opcode, uint32_t prop, uint32_t val) {
    uint8_t msg[LIUQIN_PMIC_PROP_MSG_SIZE] = {};
    wr32(msg + 0, LIUQIN_PMIC_GLINK_OWNER_BATTMGR);
    wr32(msg + 4, LIUQIN_PMIC_GLINK_TYPE_REQ_RESP);
    wr32(msg + 8, opcode);
    wr32(msg + 12, prop);
    wr32(msg + 16, val);
    wr32(msg + 20, 0u);
    LiuqinPmicParsedEvent evt = {};
    assert(liuqin_power_manager_feed_glink(msg, sizeof(msg), &evt) == LIUQIN_PMIC_OK);
}

int main() {
    assert(liuqin_power_manager_start(true, 85u) == 0);

    /* Validate minimal Hexagon ADSP ELF against DTS carveout. */
    uint8_t elf[LIUQIN_ELF32_EHDR_SIZE + LIUQIN_ELF32_PHDR_SIZE] = {};
    elf[0] = 0x7Fu; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
    elf[4] = LIUQIN_ELFCLASS32; elf[5] = LIUQIN_ELFDATA2LSB; elf[6] = 1u;
    wr16(elf + 18, LIUQIN_EM_QDSP6);
    wr32(elf + 28, LIUQIN_ELF32_EHDR_SIZE);
    wr16(elf + 42, LIUQIN_ELF32_PHDR_SIZE);
    wr16(elf + 44, 1u);
    uint8_t *ph = elf + LIUQIN_ELF32_EHDR_SIZE;
    wr32(ph + 0, LIUQIN_PT_LOAD);
    wr32(ph + 12, static_cast<uint32_t>(DTS_ADSP_BASE));
    wr32(ph + 16, 0x200000u);
    wr32(ph + 20, 0x800000u);
    wr32(ph + 24, 0x5u);

    LiuqinAdspValidationResult adsp = {};
    assert(liuqin_power_manager_validate_adsp(elf, sizeof(elf), DTS_ADSP_BASE, DTS_ADSP_SIZE, true, &adsp) ==
           LIUQIN_ADSP_OK);
    assert(adsp.loadable_segments == 1u);

    /* Feed battery telemetry and verify snapshot & thermal integration. */
    feed_prop(LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_PRESENT, 1u);
    feed_prop(LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_STATUS, LIUQIN_PSY_STATUS_CHARGING);
    feed_prop(LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_CAPACITY, 8500u); /* 85% hits 85% limit */
    feed_prop(LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_VOLT_NOW, 4350000u);
    feed_prop(LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_CURR_NOW, static_cast<uint32_t>(-4500000));
    feed_prop(LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET, LIUQIN_BATT_PROP_TEMP, 4400u); /* 44.0 C */
    feed_prop(LIUQIN_BATTMGR_OP_USB_PROPERTY_GET, LIUQIN_USB_PROP_ONLINE, 1u);
    feed_prop(LIUQIN_BATTMGR_OP_XM_PROPERTY_GET, LIUQIN_XM_PROP_POWER_MAX, 67u);

    LiuqinPowerSourceSnapshot snap = {};
    assert(liuqin_power_manager_snapshot(&snap) == 0);
    assert(snap.external_connected && snap.charge_inhibited && !snap.is_charging && snap.adapter_watts == 67u);

    /* Thermal evaluation pulls batt temp (44.0 C -> HEAVY) automatically when LIUQIN_TEMP_NONE passed. */
    LiuqinDvfsDecision dvfs = {};
    assert(liuqin_power_manager_update_thermal(720, 390, LIUQIN_TEMP_NONE, 90000ULL, &dvfs) == 0);
    assert(dvfs.thermal_level == LIUQIN_THERMAL_HEAVY && dvfs.chg_ctrl_level == 10u);

    /* Sleep sequencer gating via LiuqinPowerManager C++ shell. */
    liuqin_power_manager_inhibit_acquire(LIUQIN_SLEEP_INHIBIT_USB);
    uint32_t fn = 0u, ps = 0u, wake = 0u;
    assert(liuqin_power_manager_prepare_sleep(true, true, 0u, 0x8E8000000ULL, &fn, &ps) ==
           LIUQIN_SLEEP_REJECT_INHIBITED);
    liuqin_power_manager_inhibit_release(LIUQIN_SLEEP_INHIBIT_USB);
    assert(liuqin_power_manager_prepare_sleep(true, true, 0u, 0x8E8000000ULL, &fn, &ps) ==
           LIUQIN_SLEEP_ALLOW);
    assert(fn == LIUQIN_PSCI_SYSTEM_SUSPEND_64 && ps == LIUQIN_PSCI_STATE_CLUSTER_PC1);
    assert(liuqin_power_manager_handle_wake(LIUQIN_WAKE_HALL_LID | LIUQIN_WAKE_USBC_VBUS, &wake));
    assert(wake == LIUQIN_WAKE_HALL_LID);

    puts("PASS [C++17 ASAN/UBSAN]: LiuqinPowerManager end-to-end ADSP + PMIC GLINK + DVFS + platform-sleep=1");
    return 0;
}
'''

# Faithful minimal XNU 12377.121.6 Kernel.framework header stubs for offline -DKERNEL=1 syntax/type verification.
XNU_KERNEL_STUBS: dict[str, str] = {
    'IOKit/IODeviceMemory.h': '#pragma once\n',
    'IOKit/IOLib.h': '#pragma once\n#include <stdint.h>\nextern "C" int printf(const char *, ...);\n',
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
        'class OSBoolean : public OSObject {};\n'
        'extern OSBoolean * const kOSBooleanTrue;\n'
        'extern OSBoolean * const kOSBooleanFalse;\n'
    ),
    'libkern/c++/OSNumber.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSObject.h>\n'
        'class OSNumber : public OSObject {\n'
        'public:\n'
        '    static OSNumber *withNumber(unsigned long long, unsigned int);\n'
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
        '};\n'
    ),
    'IOKit/IOService.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSDictionary.h>\n'
        'class IOService : public OSObject {\n'
        'public:\n'
        '    using OSObject::init;\n'
        '    virtual bool init(OSDictionary *dictionary) { (void)dictionary; return true; }\n'
        '    virtual void registerService(uint32_t = 0) {}\n'
        '};\n'
    ),
    'IOKit/pwr_mgt/IOPM.h': (
        '#pragma once\n'
        '#define kIOPMPSDesignCapacityKey "DesignCapacity"\n'
        '#define kIOPMPSBatteryHealthKey "BatteryHealth"\n'
        '#define kIOPMPSBatteryTemperatureKey "Temperature"\n'
        '#define kIOPMPSAdapterDetailsKey "AdapterDetails"\n'
        '#define kIOPMPSAdapterDetailsWattsKey "Watts"\n'
        '#define kIOPMPSAdapterDetailsFamilyKey "FamilyCode"\n'
        '#define kIOPMPSAdapterDetailsAmperageKey "Current"\n'
        '#define kIOPMPSAdapterDetailsVoltage "AdapterVoltage"\n'
    ),
    'IOKit/pwr_mgt/IOPMPowerSource.h': (
        '#pragma once\n'
        '#include <IOKit/IOService.h>\n'
        '#include <IOKit/pwr_mgt/IOPM.h>\n'
        '#include <libkern/c++/OSSymbol.h>\n'
        'class IOPMPowerSource : public IOService {\n'
        'public:\n'
        '    virtual bool init(void) override { return true; }\n'
        '    virtual void free(void) override {}\n'
        '    virtual void updateStatus(void) {}\n'
        'protected:\n'
        '    void setExternalConnected(bool);\n'
        '    void setExternalChargeCapable(bool);\n'
        '    void setBatteryInstalled(bool);\n'
        '    void setIsCharging(bool);\n'
        '    void setAtWarnLevel(bool);\n'
        '    void setAtCriticalLevel(bool);\n'
        '    void setCurrentCapacity(unsigned int);\n'
        '    void setMaxCapacity(unsigned int);\n'
        '    void setTimeRemaining(int);\n'
        '    void setAmperage(int);\n'
        '    void setVoltage(unsigned int);\n'
        '    void setCycleCount(unsigned int);\n'
        '    void setAdapterInfo(int);\n'
        '    void setSerial(OSSymbol *);\n'
        '    void setPSProperty(const OSSymbol *, OSObject *);\n'
        '};\n'
    ),
    'kern/clock.h': '#pragma once\n',
    'kern/thread.h': '#pragma once\n',
    'mach/mach_time.h': (
        '#pragma once\n'
        '#include <stdint.h>\n'
        'extern "C" uint64_t mach_absolute_time(void);\n'
        'extern "C" void absolutetime_to_nanoseconds(uint64_t, uint64_t *);\n'
    ),
    'pexpert/pexpert.h': (
        '#pragma once\n'
        '#include <stdbool.h>\n'
        'extern "C" bool PE_parse_boot_argn(const char *, void *, int);\n'
    ),
    'sys/errno.h': '#pragma once\n#include <errno.h>\n',
}


def main() -> int:
    adsp_base, adsp_size = extract_dts_adsp_region()
    dts_defs = [
        f'-DDTS_ADSP_BASE=0x{adsp_base:x}ULL',
        f'-DDTS_ADSP_SIZE=0x{adsp_size:x}ULL',
    ]

    with tempfile.TemporaryDirectory(prefix='liuqin-power-test-') as tmp:
        root = Path(tmp)

        # 1. C11 ASAN/UBSAN host test (cc) + optional clang -c warning audit
        c11_src = root / 'test_power_c11.c'
        c11_src.write_text(C11_TEST_SRC, encoding='utf-8')
        c11_exe = root / 'test_power_c11'
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                *dts_defs,
                f'-I{POWER_DIR}',
                str(POWER_DIR / 'LiuqinPmicGlink.c'),
                str(c11_src),
                '-o', str(c11_exe),
            ],
            check=True,
        )
        subprocess.run([str(c11_exe)], check=True)
        if shutil.which('clang'):
            subprocess.run(
                [
                    'clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    f'-I{POWER_DIR}',
                    '-c', str(POWER_DIR / 'LiuqinPmicGlink.c'),
                    '-o', str(root / 'LiuqinPmicGlink.clang.o'),
                ],
                check=True,
            )

        # 2. C++17 ASAN/UBSAN integrated test linking LiuqinPmicGlink.c + LiuqinPowerManager.cpp
        cpp_src = root / 'test_power_cpp17.cpp'
        cpp_src.write_text(CPP17_TEST_SRC, encoding='utf-8')
        pmic_obj = root / 'pmic_cc.o'
        mgr_obj = root / 'mgr_cxx.o'
        cpp_exe = root / 'test_power_cpp17'
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{POWER_DIR}',
                '-c', str(POWER_DIR / 'LiuqinPmicGlink.c'),
                '-o', str(pmic_obj),
            ],
            check=True,
        )
        subprocess.run(
            [
                'c++', '-std=c++17', '-fno-exceptions', '-fno-rtti',
                '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                '-fsanitize=address,undefined', '-g',
                f'-I{POWER_DIR}',
                '-c', str(POWER_DIR / 'LiuqinPowerManager.cpp'),
                '-o', str(mgr_obj),
            ],
            check=True,
        )
        subprocess.run(
            [
                'c++', '-std=c++17', '-fno-exceptions', '-fno-rtti',
                '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                *dts_defs,
                f'-I{POWER_DIR}',
                str(pmic_obj), str(mgr_obj), str(cpp_src),
                '-o', str(cpp_exe),
            ],
            check=True,
        )
        subprocess.run([str(cpp_exe)], check=True)

        # 3. Verify -DKERNEL=1 compilation of LiuqinPowerManager.cpp against XNU 12377 header stubs
        stub_dir = root / 'xnu-stubs'
        for rel, content in XNU_KERNEL_STUBS.items():
            dst = stub_dir / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text(content, encoding='utf-8')
        kernel_compilers = ['c++']
        if shutil.which('clang++'):
            kernel_compilers.append('clang++')
        for k_cxx in kernel_compilers:
            subprocess.run(
                [
                    k_cxx, '-std=c++17', '-DKERNEL=1', '-fno-exceptions', '-fno-rtti',
                    '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                    '-isystem', str(stub_dir), f'-I{POWER_DIR}',
                    '-c', str(POWER_DIR / 'LiuqinPowerManager.cpp'),
                    '-o', str(root / f'LiuqinPowerManager.kernel.{k_cxx}.o'),
                ],
                check=True,
            )
            print(f'PASS [-DKERNEL=1 {k_cxx}]: LiuqinPowerManager.cpp compiled cleanly against XNU 12377 stubs')

    print(
        f'PASS: SM8475 Phase 2 power suite verified '
        f'(DTS ADSP=0x{adsp_base:x}+0x{adsp_size:x})'
    )
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
