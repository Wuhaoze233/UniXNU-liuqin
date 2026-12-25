/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "LiuqinCs35l41Bus.h"

#include <string.h>

#define CS35L41_BUS_DEFAULT_POLL_LIMIT  2000u
#define CS35L41_BUS_DEFAULT_OTP_POLLS   100u

static void bus_delay_us(const LiuqinCs35l41Bus *bus, uint32_t us)
{
    if (bus && bus->delay_us && us > 0u) {
        bus->delay_us(bus->delay_ctx, us);
    }
}

static GeniI2c *select_geni_for_amp(LiuqinCs35l41Bus *bus, uint32_t amp_idx, const LiuqinCs35l41AmpDesc **out_desc)
{
    const LiuqinCs35l41AmpDesc *desc = liuqin_cs35l41_amp_desc(amp_idx);
    if (!desc) return NULL;
    if (out_desc) *out_desc = desc;
    return (desc->i2c_bus == LIUQIN_I2C_BUS_15) ? &bus->bus_i2c15 : &bus->bus_i2c17;
}

static int wait_geni_transfer(LiuqinCs35l41Bus *bus, GeniI2c *g)
{
    const uint32_t limit = bus->xfer_poll_limit ? bus->xfer_poll_limit : CS35L41_BUS_DEFAULT_POLL_LIMIT;
    for (unsigned phase = 0u; phase < 4u; ++phase) {
        for (uint32_t i = 0u; i < limit; ++i) {
            const int st = geni_i2c_poll(g);
            if (st == GeniDone) return LIUQIN_CS35L41_BUS_OK;
            if (st == GeniFailed) return LIUQIN_CS35L41_BUS_ERR_I2C_XFER;
            bus_delay_us(bus, 10u);
        }
        if (geni_i2c_timeout(g) == GeniFailed) {
            return LIUQIN_CS35L41_BUS_ERR_I2C_XFER;
        }
    }
    return LIUQIN_CS35L41_BUS_ERR_I2C_XFER;
}

/* Raw unlocked BE32 I2C register write (used internally only after safety verification). */
static int raw_reg_write(LiuqinCs35l41Bus *bus, uint32_t amp_idx, uint32_t reg, uint32_t val)
{
    const LiuqinCs35l41AmpDesc *desc = NULL;
    GeniI2c *g = select_geni_for_amp(bus, amp_idx, &desc);
    if (!g) return LIUQIN_CS35L41_BUS_ERR_BAD_AMP;
    if (geni_i2c_busy(g)) return LIUQIN_CS35L41_BUS_ERR_I2C_XFER;

    uint8_t frame[8];
    liuqin_cs35l41_put_be32(frame + 0u, reg);
    liuqin_cs35l41_put_be32(frame + 4u, val);

    g->address = desc->i2c_addr;
    if (geni_i2c_start_write_bytes(g, frame, 8u) != 0) {
        return LIUQIN_CS35L41_BUS_ERR_I2C_XFER;
    }
    const int rc = wait_geni_transfer(bus, g);
    if (rc == LIUQIN_CS35L41_BUS_OK) {
        bus->reg_writes++;
    }
    return rc;
}

uint32_t liuqin_cs35l41_hw_irq1_to_policy_flags(uint32_t hw_status1)
{
    uint32_t policy = 0u;
    if ((hw_status1 & CS35L41_BUS_IRQ1_AMP_SHORT_ERR) != 0u) {
        policy |= CS35L41_IRQ1_AMP_SHORT_ERR;
    }
    if ((hw_status1 & CS35L41_BUS_IRQ1_BST_SHORT_ERR) != 0u) {
        policy |= CS35L41_IRQ1_BST_SHORT_ERR;
    }
    if ((hw_status1 & (CS35L41_BUS_IRQ1_BST_OVP_ERR | CS35L41_BUS_IRQ1_BST_DCM_UVP_ERR)) != 0u) {
        policy |= CS35L41_IRQ1_BST_OVP_ERR;
    }
    if ((hw_status1 & CS35L41_BUS_IRQ1_TEMP_ERR) != 0u) {
        policy |= CS35L41_IRQ1_TEMP_ERR;
    }
    if ((hw_status1 & CS35L41_BUS_IRQ1_TEMP_WARN) != 0u) {
        policy |= CS35L41_IRQ1_TEMP_WARN;
    }
    return policy;
}

int liuqin_cs35l41_bus_init(
    LiuqinCs35l41Bus *bus,
    const GeniIo *i2c15_io,
    const GeniIo *i2c17_io,
    LiuqinCs35l41DelayUsFn delay_us,
    void *delay_ctx
)
{
    if (!bus || !i2c15_io || !i2c17_io) return LIUQIN_CS35L41_BUS_ERR_NULL;

    memset(bus, 0, sizeof(*bus));
    bus->delay_us = delay_us;
    bus->delay_ctx = delay_ctx;
    bus->xfer_poll_limit = CS35L41_BUS_DEFAULT_POLL_LIMIT;
    bus->otp_poll_limit = CS35L41_BUS_DEFAULT_OTP_POLLS;
    liuqin_cs35l41_quad_init(&bus->quad);

    const LiuqinCs35l41AmpDesc *tl = liuqin_cs35l41_amp_desc(LIUQIN_AMP_TL);
    const LiuqinCs35l41AmpDesc *br = liuqin_cs35l41_amp_desc(LIUQIN_AMP_BR);

    if (geni_i2c_prepare(&bus->bus_i2c15, i2c15_io, tl->i2c_addr, NULL) != 0) {
        return LIUQIN_CS35L41_BUS_ERR_I2C_PREPARE;
    }
    if (geni_i2c_prepare(&bus->bus_i2c17, i2c17_io, br->i2c_addr, NULL) != 0) {
        return LIUQIN_CS35L41_BUS_ERR_I2C_PREPARE;
    }

    bus->initialized = true;
    return LIUQIN_CS35L41_BUS_OK;
}

int liuqin_cs35l41_bus_reg_read(
    LiuqinCs35l41Bus *bus,
    uint32_t amp_idx,
    uint32_t reg,
    uint32_t *out_val
)
{
    if (!bus || !out_val) return LIUQIN_CS35L41_BUS_ERR_NULL;
    if (!bus->initialized) return LIUQIN_CS35L41_BUS_ERR_UNINIT;

    const LiuqinCs35l41AmpDesc *desc = NULL;
    GeniI2c *g = select_geni_for_amp(bus, amp_idx, &desc);
    if (!g) return LIUQIN_CS35L41_BUS_ERR_BAD_AMP;
    if (geni_i2c_busy(g)) return LIUQIN_CS35L41_BUS_ERR_I2C_XFER;

    uint8_t addr_be[4];
    liuqin_cs35l41_put_be32(addr_be, reg);

    g->address = desc->i2c_addr;
    if (geni_i2c_start_read_bytes(g, addr_be, 4u, 4u) != 0) {
        return LIUQIN_CS35L41_BUS_ERR_I2C_XFER;
    }
    const int rc = wait_geni_transfer(bus, g);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

    /* GeniI2c packs the 4 wire bytes into g->rx with wire byte 0 in bits [7:0]. */
    uint8_t wire[4];
    wire[0] = (uint8_t)(g->rx & 0xFFu);
    wire[1] = (uint8_t)((g->rx >> 8) & 0xFFu);
    wire[2] = (uint8_t)((g->rx >> 16) & 0xFFu);
    wire[3] = (uint8_t)((g->rx >> 24) & 0xFFu);
    *out_val = liuqin_cs35l41_get_be32(wire);
    bus->reg_reads++;
    return LIUQIN_CS35L41_BUS_OK;
}

static int validate_safe_register_write(LiuqinCs35l41Bus *bus, uint32_t reg, uint32_t val)
{
    if (reg == CS35L41_BUS_REG_AMP_DIG_VOL_CTRL) {
        if (!liuqin_cs35l41_validate_dig_vol_reg(val)) {
            bus->unsafe_gain_rejects++;
            return LIUQIN_CS35L41_BUS_ERR_UNSAFE_GAIN;
        }
        bool is_muted = false;
        const int32_t mdb = liuqin_cs35l41_decode_dig_vol_mdb(val, &is_muted);
        if (!is_muted) {
            bool force_mute = false;
            const uint32_t irq_any = liuqin_cs35l41_quad_combined_irq1(&bus->quad);
            const int32_t ceiling = liuqin_cs35l41_clamp_dig_gain_mdb(
                LIUQIN_CS35L41_HARD_MAX_DIG_MDB,
                bus->quad.cal.all_calibrated,
                bus->quad.max_temp_mc,
                irq_any,
                &force_mute
            );
            if (force_mute || bus->quad.thermal_fault_muted) {
                bus->unsafe_gain_rejects++;
                return LIUQIN_CS35L41_BUS_ERR_FAULT_LOCKED;
            }
            if (mdb > ceiling) {
                bus->unsafe_gain_rejects++;
                return LIUQIN_CS35L41_BUS_ERR_UNSAFE_GAIN;
            }
        }
    } else if (reg == CS35L41_BUS_REG_AMP_GAIN_CTRL) {
        const uint32_t req_analog = (val & CS35L41_BUS_AMP_GAIN_PCM_MASK) >>
                                    CS35L41_BUS_AMP_GAIN_PCM_SHIFT;
        const uint32_t max_analog = liuqin_cs35l41_clamp_analog_gain(
            LIUQIN_CS35L41_ANALOG_GAIN_HW_MAX,
            bus->quad.cal.all_calibrated
        );
        if (req_analog > max_analog) {
            bus->unsafe_gain_rejects++;
            return LIUQIN_CS35L41_BUS_ERR_UNSAFE_GAIN;
        }
    }
    return LIUQIN_CS35L41_BUS_OK;
}

int liuqin_cs35l41_bus_reg_write(
    LiuqinCs35l41Bus *bus,
    uint32_t amp_idx,
    uint32_t reg,
    uint32_t val
)
{
    if (!bus) return LIUQIN_CS35L41_BUS_ERR_NULL;
    if (!bus->initialized) return LIUQIN_CS35L41_BUS_ERR_UNINIT;
    if (amp_idx >= LIUQIN_CS35L41_AMP_COUNT) return LIUQIN_CS35L41_BUS_ERR_BAD_AMP;

    const int safe_rc = validate_safe_register_write(bus, reg, val);
    if (safe_rc != LIUQIN_CS35L41_BUS_OK) return safe_rc;

    return raw_reg_write(bus, amp_idx, reg, val);
}

int liuqin_cs35l41_bus_reg_update(
    LiuqinCs35l41Bus *bus,
    uint32_t amp_idx,
    uint32_t reg,
    uint32_t mask,
    uint32_t val
)
{
    uint32_t cur = 0u;
    const int rrc = liuqin_cs35l41_bus_reg_read(bus, amp_idx, reg, &cur);
    if (rrc != LIUQIN_CS35L41_BUS_OK) return rrc;
    const uint32_t next = (cur & ~mask) | (val & mask);
    return liuqin_cs35l41_bus_reg_write(bus, amp_idx, reg, next);
}

static int test_key_unlock(LiuqinCs35l41Bus *bus, uint32_t amp_idx)
{
    int rc = liuqin_cs35l41_bus_reg_write(bus, amp_idx, CS35L41_BUS_REG_TEST_KEY_CTL, 0x00000055u);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    return liuqin_cs35l41_bus_reg_write(bus, amp_idx, CS35L41_BUS_REG_TEST_KEY_CTL, 0x000000AAu);
}

static int test_key_lock(LiuqinCs35l41Bus *bus, uint32_t amp_idx)
{
    int rc = liuqin_cs35l41_bus_reg_write(bus, amp_idx, CS35L41_BUS_REG_TEST_KEY_CTL, 0x000000CCu);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    return liuqin_cs35l41_bus_reg_write(bus, amp_idx, CS35L41_BUS_REG_TEST_KEY_CTL, 0x00000033u);
}

int liuqin_cs35l41_bus_probe_amp(LiuqinCs35l41Bus *bus, uint32_t amp_idx)
{
    if (!bus) return LIUQIN_CS35L41_BUS_ERR_NULL;
    if (!bus->initialized) return LIUQIN_CS35L41_BUS_ERR_UNINIT;
    if (amp_idx >= LIUQIN_CS35L41_AMP_COUNT) return LIUQIN_CS35L41_BUS_ERR_BAD_AMP;

    bus->hw[amp_idx].probed = false;
    bus->hw[amp_idx].configured = false;

    /* 1. Wait for OTP_BOOT_DONE (bit 1) in IRQ1_RAW_STATUS4 (0x0001009C) or IRQ1_STATUS4. */
    const uint32_t polls = bus->otp_poll_limit ? bus->otp_poll_limit : CS35L41_BUS_DEFAULT_OTP_POLLS;
    bool otp_done = false;
    for (uint32_t i = 0u; i < polls; ++i) {
        uint32_t raw4 = 0u;
        uint32_t st4 = 0u;
        int rc = liuqin_cs35l41_bus_reg_read(bus, amp_idx, CS35L41_BUS_REG_IRQ1_RAW_STATUS4, &raw4);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
        if ((raw4 & CS35L41_BUS_IRQ4_OTP_BOOT_DONE) != 0u) {
            otp_done = true;
            break;
        }
        rc = liuqin_cs35l41_bus_reg_read(bus, amp_idx, CS35L41_BUS_REG_IRQ1_STATUS4, &st4);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
        if ((st4 & CS35L41_BUS_IRQ4_OTP_BOOT_DONE) != 0u) {
            otp_done = true;
            break;
        }
        bus_delay_us(bus, 1000u);
    }
    if (!otp_done) return LIUQIN_CS35L41_BUS_ERR_OTP_TIMEOUT;

    /* 2. Check IRQ1_STATUS3 for OTP_BOOT_ERR (bit 31). */
    uint32_t st3 = 0u;
    int rc = liuqin_cs35l41_bus_reg_read(bus, amp_idx, CS35L41_BUS_REG_IRQ1_STATUS3, &st3);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    if ((st3 & CS35L41_BUS_IRQ3_OTP_BOOT_ERR) != 0u) {
        return LIUQIN_CS35L41_BUS_ERR_OTP_ERR;
    }

    /* 3. Read DEVID (0x00000000) & REVID (0x00000004), matching cs35l41.c:1436-1459. */
    uint32_t devid = 0u;
    uint32_t revid = 0u;
    rc = liuqin_cs35l41_bus_reg_read(bus, amp_idx, CS35L41_BUS_REG_DEVID, &devid);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_read(bus, amp_idx, CS35L41_BUS_REG_REVID, &revid);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

    const uint32_t mtl_revid = revid & CS35L41_BUS_MTLREVID_MASK;
    const uint32_t expected_id = (mtl_revid & 1u) ? CS35L41_BUS_CHIP_ID_R : CS35L41_BUS_CHIP_ID;
    if (devid != expected_id) {
        return LIUQIN_CS35L41_BUS_ERR_BAD_DEVID;
    }

    bus->hw[amp_idx].devid = devid;
    bus->hw[amp_idx].revid = revid;
    bus->hw[amp_idx].probed = true;
    return LIUQIN_CS35L41_BUS_OK;
}

int liuqin_cs35l41_bus_probe_all(LiuqinCs35l41Bus *bus)
{
    if (!bus) return LIUQIN_CS35L41_BUS_ERR_NULL;
    for (uint32_t i = 0u; i < LIUQIN_CS35L41_AMP_COUNT; ++i) {
        const int rc = liuqin_cs35l41_bus_probe_amp(bus, i);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    }
    return LIUQIN_CS35L41_BUS_OK;
}

int liuqin_cs35l41_bus_configure_amp(
    LiuqinCs35l41Bus *bus,
    uint32_t amp_idx,
    uint32_t analog_gain_idx
)
{
    if (!bus) return LIUQIN_CS35L41_BUS_ERR_NULL;
    if (!bus->initialized) return LIUQIN_CS35L41_BUS_ERR_UNINIT;
    if (amp_idx >= LIUQIN_CS35L41_AMP_COUNT) return LIUQIN_CS35L41_BUS_ERR_BAD_AMP;
    if (!bus->hw[amp_idx].probed) return LIUQIN_CS35L41_BUS_ERR_NOT_READY;

    const LiuqinCs35l41AmpDesc *amp = liuqin_cs35l41_amp_desc(amp_idx);
    const uint32_t safe_analog = liuqin_cs35l41_clamp_analog_gain(
        analog_gain_idx, bus->quad.cal.all_calibrated
    );
    const uint32_t mute_vol = liuqin_cs35l41_encode_dig_vol_reg(
        CS35L41_DIG_VOL_MIN_MDB, bus->quad.ramp_rate, true
    );
    const uint32_t ipk_code = ((amp->boost_ipk_ma - 1600u) / 50u) + 0x10u; /* 4000 mA -> 0x40 */

    int rc = LIUQIN_CS35L41_BUS_OK;

    /* 1. Safe muted power-off baseline + fail-closed DSP1 bypass. */
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_AMP_DIG_VOL_CTRL,
        CS35L41_DIG_VOL_PCM_MASK | CS35L41_DIG_VOL_RAMP_MASK, mute_vol);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

    rc = liuqin_cs35l41_bus_reg_write(bus, amp_idx, CS35L41_BUS_REG_PWR_CTRL1, 0u);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_write(bus, amp_idx, CS35L41_BUS_REG_PWR_CTRL2, 0u);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

    rc = test_key_unlock(bus, amp_idx);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_write(bus, amp_idx, CS35L41_BUS_REG_BSTCVRT_DCM_CTRL, 0x00000051u);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_write(bus, amp_idx, CS35L41_BUS_REG_DSP1_CCM_CORE_CTRL, 0u);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = test_key_lock(bus, amp_idx);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

    /* 2. Internal boost: 4000 mA / 1000 nH / 15 uF (verified sm8475-xiaomi-liuqin.dts). */
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_BSTCVRT_VCTRL2,
        CS35L41_BUS_BST_CTL_SEL_MASK, CS35L41_BUS_BST_CTL_SEL_CLASSH);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_BSTCVRT_COEFF,
        0x0000FFFFu, CS35L41_BUS_BST_COEFF_1000NH_15UF);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_BSTCVRT_SLOPE_LBST,
        0x0000FF03u, CS35L41_BUS_BST_SLOPE_LBST_1000NH);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_BSTCVRT_PEAK_CUR,
        CS35L41_BUS_BST_IPK_MASK, ipk_code & CS35L41_BUS_BST_IPK_MASK);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_PWR_CTRL2,
        CS35L41_PWR_CTRL2_BST_EN_MASK, CS35L41_PWR_CTRL2_BST_EN_INTERNAL);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

    /* 3. Board pinmux: asp-sdout-hiz=3, GPIO2 push-pull active-low INTB (src-select=4, out_en=1). */
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_SP_HIZ_CTRL,
        CS35L41_BUS_ASP_HIZ_MASK, amp->asp_sdout_hiz & CS35L41_BUS_ASP_HIZ_MASK);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_GPIO2_CTRL1,
        CS35L41_BUS_GPIO_POL_MASK | CS35L41_BUS_GPIO_DIR_MASK, 0u);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_GPIO_PAD_CONTROL,
        CS35L41_BUS_GPIO2_CTRL_MASK,
        ((uint32_t)amp->gpio2_src_select & 7u) << CS35L41_BUS_GPIO2_CTRL_SHIFT);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

    /* 4. Clocking: 48 kHz global FS, 6.144 MHz SCLK PLL sequence (cs35l41.c:891-907, 929-941). */
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_GLOBAL_CLK_CTRL,
        CS35L41_BUS_GLOBAL_FS_MASK, CS35L41_BUS_GLOBAL_FS_48KHZ);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_PLL_CLK_CTRL,
        CS35L41_BUS_PLL_OPENLOOP_MASK, CS35L41_BUS_PLL_OPENLOOP_MASK);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_PLL_CLK_CTRL,
        CS35L41_BUS_REFCLK_FREQ_MASK,
        CS35L41_PLL_CLK_6P144MHZ << CS35L41_BUS_REFCLK_FREQ_SHIFT);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_PLL_CLK_CTRL,
        CS35L41_BUS_PLL_CLK_EN_MASK, 0u);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_PLL_CLK_CTRL,
        CS35L41_BUS_PLL_CLK_SEL_MASK, CS35L41_BUS_PLLSRC_SCLK);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_PLL_CLK_CTRL,
        CS35L41_BUS_PLL_OPENLOOP_MASK, 0u);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_PLL_CLK_CTRL,
        CS35L41_BUS_PLL_CLK_EN_MASK, CS35L41_BUS_PLL_CLK_EN_MASK);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_write(
        bus, amp_idx, CS35L41_BUS_REG_TST_FS_MON0, CS35L41_FS_MON_6P144MHZ);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

    /* 5. Tertiary TDM RX: DSP_A (fmt=0), 4x32-bit physical slots, 24-bit WL, slot 0..3. */
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_SP_FORMAT,
        CS35L41_BUS_SP_FORMAT_CFG_MASK,
        (uint32_t)LIUQIN_TERT_TDM_SLOT_WIDTH << CS35L41_BUS_ASP_WIDTH_RX_SHIFT);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_SP_RX_WL,
        CS35L41_BUS_ASP_RX_WL_MASK, LIUQIN_TERT_TDM_WORD_BITS);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_SP_FRAME_RX_SLOT,
        CS35L41_BUS_ASP_RX1_SLOT_MASK, amp->tdm_slot & CS35L41_BUS_ASP_RX1_SLOT_MASK);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_DAC_PCM1_SRC,
        CS35L41_BUS_ASP_SOURCE_MASK, CS35L41_DAC_SRC_ASPRX1);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

    /* 6. Clamped analog gain (AMP_GAIN_CTRL 0x6C04) + unmask critical fault IRQs. */
    rc = liuqin_cs35l41_bus_reg_update(
        bus, amp_idx, CS35L41_BUS_REG_AMP_GAIN_CTRL,
        CS35L41_BUS_AMP_GAIN_PCM_MASK, safe_analog << CS35L41_BUS_AMP_GAIN_PCM_SHIFT);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_write(
        bus, amp_idx, CS35L41_BUS_REG_IRQ1_MASK1, CS35L41_BUS_IRQ1_MASK_DEFAULT);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

    bus->quad.analog_gain_idx = safe_analog;
    bus->hw[amp_idx].configured = true;
    return LIUQIN_CS35L41_BUS_OK;
}

int liuqin_cs35l41_bus_configure_all(LiuqinCs35l41Bus *bus, uint32_t analog_gain_idx)
{
    if (!bus) return LIUQIN_CS35L41_BUS_ERR_NULL;
    for (uint32_t i = 0u; i < LIUQIN_CS35L41_AMP_COUNT; ++i) {
        const int rc = liuqin_cs35l41_bus_configure_amp(bus, i, analog_gain_idx);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    }
    return LIUQIN_CS35L41_BUS_OK;
}

int liuqin_cs35l41_bus_load_calibration(
    LiuqinCs35l41Bus *bus,
    const uint8_t *blob,
    size_t len
)
{
    if (!bus || !blob) return LIUQIN_CS35L41_BUS_ERR_NULL;
    if (!bus->initialized) return LIUQIN_CS35L41_BUS_ERR_UNINIT;

    LiuqinCs35l41CalRecord parsed;
    if (!liuqin_cs35l41_cal_parse(blob, len, &parsed)) {
        return LIUQIN_CS35L41_BUS_ERR_BAD_CAL;
    }
    bus->quad.cal = parsed;
    (void)liuqin_cs35l41_quad_recompute_gain(&bus->quad);
    return LIUQIN_CS35L41_BUS_OK;
}

static bool all_amps_ready(const LiuqinCs35l41Bus *bus)
{
    for (uint32_t i = 0u; i < LIUQIN_CS35L41_AMP_COUNT; ++i) {
        if (!bus->hw[i].probed || !bus->hw[i].configured) return false;
    }
    return true;
}

int liuqin_cs35l41_bus_set_volume_mdb(
    LiuqinCs35l41Bus *bus,
    int32_t requested_mdb,
    bool muted
)
{
    if (!bus) return LIUQIN_CS35L41_BUS_ERR_NULL;
    if (!bus->initialized) return LIUQIN_CS35L41_BUS_ERR_UNINIT;
    if (!all_amps_ready(bus)) return LIUQIN_CS35L41_BUS_ERR_NOT_READY;

    bus->quad.requested_dig_mdb = requested_mdb;
    bus->quad.muted = muted || bus->quad.thermal_fault_muted;
    const int32_t applied = liuqin_cs35l41_quad_recompute_gain(&bus->quad);
    const bool final_muted = bus->quad.muted || bus->quad.thermal_fault_muted;

    const uint32_t vol_reg = liuqin_cs35l41_encode_dig_vol_reg(
        applied, bus->quad.ramp_rate, final_muted
    );

    for (uint32_t i = 0u; i < LIUQIN_CS35L41_AMP_COUNT; ++i) {
        const int rc = liuqin_cs35l41_bus_reg_update(
            bus, i, CS35L41_BUS_REG_AMP_DIG_VOL_CTRL,
            CS35L41_DIG_VOL_PCM_MASK | CS35L41_DIG_VOL_RAMP_MASK, vol_reg);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    }
    return LIUQIN_CS35L41_BUS_OK;
}

int liuqin_cs35l41_bus_update_temperature_mc(LiuqinCs35l41Bus *bus, int32_t temp_mc)
{
    if (!bus) return LIUQIN_CS35L41_BUS_ERR_NULL;
    if (!bus->initialized) return LIUQIN_CS35L41_BUS_ERR_UNINIT;

    bus->quad.max_temp_mc = temp_mc;
    (void)liuqin_cs35l41_quad_recompute_gain(&bus->quad);
    if (bus->quad.thermal_fault_muted) {
        return liuqin_cs35l41_bus_emergency_mute_all(bus);
    }
    if (all_amps_ready(bus) && bus->quad.powered) {
        return liuqin_cs35l41_bus_set_volume_mdb(bus, bus->quad.requested_dig_mdb, bus->quad.muted);
    }
    return LIUQIN_CS35L41_BUS_OK;
}

static int apply_pup_pdn_patch(LiuqinCs35l41Bus *bus, uint32_t amp_idx, bool power_up)
{
    int rc = test_key_unlock(bus, amp_idx);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    rc = liuqin_cs35l41_bus_reg_write(
        bus, amp_idx, CS35L41_BUS_REG_PUP_PDN_PATCH,
        power_up ? 0x002F1AA0u : 0x002F1AA3u);
    if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    return test_key_lock(bus, amp_idx);
}

int liuqin_cs35l41_bus_unmute_all(LiuqinCs35l41Bus *bus, int32_t target_mdb)
{
    if (!bus) return LIUQIN_CS35L41_BUS_ERR_NULL;
    if (!bus->initialized) return LIUQIN_CS35L41_BUS_ERR_UNINIT;
    if (!all_amps_ready(bus)) return LIUQIN_CS35L41_BUS_ERR_NOT_READY;

    bool force_mute = false;
    const uint32_t irq_any = liuqin_cs35l41_quad_combined_irq1(&bus->quad);
    const int32_t safe_mdb = liuqin_cs35l41_clamp_dig_gain_mdb(
        target_mdb, bus->quad.cal.all_calibrated, bus->quad.max_temp_mc, irq_any, &force_mute
    );
    if (force_mute || bus->quad.thermal_fault_muted) {
        bus->quad.thermal_fault_muted = true;
        bus->quad.muted = true;
        return LIUQIN_CS35L41_BUS_ERR_FAULT_LOCKED;
    }

    const uint32_t mask = CS35L41_DIG_VOL_PCM_MASK | CS35L41_DIG_VOL_RAMP_MASK;
    const uint32_t mute_reg = liuqin_cs35l41_encode_dig_vol_reg(
        CS35L41_DIG_VOL_MIN_MDB, bus->quad.ramp_rate, true
    );
    const uint32_t target_reg = liuqin_cs35l41_encode_dig_vol_reg(
        safe_mdb, bus->quad.ramp_rate, false
    );

    for (uint32_t i = 0u; i < LIUQIN_CS35L41_AMP_COUNT; ++i) {
        int rc = liuqin_cs35l41_bus_reg_update(
            bus, i, CS35L41_BUS_REG_AMP_DIG_VOL_CTRL, mask, mute_reg);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

        rc = liuqin_cs35l41_bus_reg_update(
            bus, i, CS35L41_BUS_REG_SP_ENABLES,
            CS35L41_SP_ENABLES_ASP_RX1_EN, CS35L41_SP_ENABLES_ASP_RX1_EN);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

        rc = apply_pup_pdn_patch(bus, i, true);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

        rc = liuqin_cs35l41_bus_reg_update(
            bus, i, CS35L41_BUS_REG_PWR_CTRL1,
            CS35L41_PWR_CTRL1_GLOBAL_EN, CS35L41_PWR_CTRL1_GLOBAL_EN);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

        bus_delay_us(bus, 5000u);
        (void)liuqin_cs35l41_bus_reg_write(
            bus, i, CS35L41_BUS_REG_IRQ1_STATUS1, CS35L41_BUS_IRQ1_PUP_DONE);

        rc = liuqin_cs35l41_bus_reg_update(
            bus, i, CS35L41_BUS_REG_PWR_CTRL2,
            CS35L41_PWR_CTRL2_AMP_EN | CS35L41_PWR_CTRL2_BST_EN_MASK,
            CS35L41_PWR_CTRL2_AMP_EN | CS35L41_PWR_CTRL2_BST_EN_INTERNAL);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

        rc = liuqin_cs35l41_bus_reg_update(
            bus, i, CS35L41_BUS_REG_AMP_DIG_VOL_CTRL, mask, target_reg);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    }

    bus_delay_us(bus, liuqin_cs35l41_ramp_delay_ms(bus->quad.ramp_rate) * 1000u);
    bus->quad.requested_dig_mdb = target_mdb;
    bus->quad.applied_dig_mdb = safe_mdb;
    bus->quad.muted = false;
    bus->quad.powered = true;
    return LIUQIN_CS35L41_BUS_OK;
}

int liuqin_cs35l41_bus_mute_all(LiuqinCs35l41Bus *bus)
{
    if (!bus) return LIUQIN_CS35L41_BUS_ERR_NULL;
    if (!bus->initialized) return LIUQIN_CS35L41_BUS_ERR_UNINIT;
    if (!all_amps_ready(bus)) return LIUQIN_CS35L41_BUS_ERR_NOT_READY;

    const uint32_t mask = CS35L41_DIG_VOL_PCM_MASK | CS35L41_DIG_VOL_RAMP_MASK;
    const uint32_t mute_reg = liuqin_cs35l41_encode_dig_vol_reg(
        CS35L41_DIG_VOL_MIN_MDB, bus->quad.ramp_rate, true
    );

    /* Ramp all 4 amps down to MUTE first, wait full ramp duration, then disable stages. */
    for (uint32_t i = 0u; i < LIUQIN_CS35L41_AMP_COUNT; ++i) {
        const int rc = liuqin_cs35l41_bus_reg_update(
            bus, i, CS35L41_BUS_REG_AMP_DIG_VOL_CTRL, mask, mute_reg);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    }
    bus_delay_us(bus, liuqin_cs35l41_ramp_delay_ms(bus->quad.ramp_rate) * 1000u);

    for (uint32_t i = 0u; i < LIUQIN_CS35L41_AMP_COUNT; ++i) {
        int rc = liuqin_cs35l41_bus_reg_update(
            bus, i, CS35L41_BUS_REG_PWR_CTRL2, CS35L41_PWR_CTRL2_AMP_EN, 0u);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

        rc = liuqin_cs35l41_bus_reg_update(
            bus, i, CS35L41_BUS_REG_PWR_CTRL1, CS35L41_PWR_CTRL1_GLOBAL_EN, 0u);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

        bus_delay_us(bus, 5000u);
        (void)liuqin_cs35l41_bus_reg_write(
            bus, i, CS35L41_BUS_REG_IRQ1_STATUS1, CS35L41_BUS_IRQ1_PDN_DONE);

        rc = apply_pup_pdn_patch(bus, i, false);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

        rc = liuqin_cs35l41_bus_reg_update(
            bus, i, CS35L41_BUS_REG_SP_ENABLES, CS35L41_SP_ENABLES_ASP_RX1_EN, 0u);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
    }

    bus->quad.applied_dig_mdb = CS35L41_DIG_VOL_MIN_MDB;
    bus->quad.muted = true;
    bus->quad.powered = false;
    return LIUQIN_CS35L41_BUS_OK;
}

int liuqin_cs35l41_bus_emergency_mute_all(LiuqinCs35l41Bus *bus)
{
    if (!bus) return LIUQIN_CS35L41_BUS_ERR_NULL;
    if (!bus->initialized) return LIUQIN_CS35L41_BUS_ERR_UNINIT;

    const uint32_t instant_mute = liuqin_cs35l41_encode_dig_vol_reg(
        CS35L41_DIG_VOL_MIN_MDB, (uint8_t)LIUQIN_CS35L41_RAMP_OFF, true
    );

    int first_err = LIUQIN_CS35L41_BUS_OK;
    for (uint32_t i = 0u; i < LIUQIN_CS35L41_AMP_COUNT; ++i) {
        const int r1 = raw_reg_write(bus, i, CS35L41_BUS_REG_AMP_DIG_VOL_CTRL, instant_mute);
        const int r2 = raw_reg_write(bus, i, CS35L41_BUS_REG_PWR_CTRL2, 0u);
        const int r3 = raw_reg_write(bus, i, CS35L41_BUS_REG_PWR_CTRL1, 0u);
        if (first_err == LIUQIN_CS35L41_BUS_OK) {
            if (r1 != LIUQIN_CS35L41_BUS_OK) first_err = r1;
            else if (r2 != LIUQIN_CS35L41_BUS_OK) first_err = r2;
            else if (r3 != LIUQIN_CS35L41_BUS_OK) first_err = r3;
        }
    }

    bus->quad.thermal_fault_muted = true;
    bus->quad.muted = true;
    bus->quad.powered = false;
    bus->quad.applied_dig_mdb = CS35L41_DIG_VOL_MIN_MDB;
    bus->emergency_mute_count++;
    return first_err;
}

static void release_hw_error(LiuqinCs35l41Bus *bus, uint32_t amp_idx, uint32_t irq_bit, uint32_t rls_bit)
{
    (void)raw_reg_write(bus, amp_idx, CS35L41_BUS_REG_IRQ1_STATUS1, irq_bit);
    (void)raw_reg_write(bus, amp_idx, CS35L41_BUS_REG_PROTECT_REL_ERR_IGN, 0u);
    (void)raw_reg_write(bus, amp_idx, CS35L41_BUS_REG_PROTECT_REL_ERR_IGN, rls_bit);
    (void)raw_reg_write(bus, amp_idx, CS35L41_BUS_REG_PROTECT_REL_ERR_IGN, 0u);
}

int liuqin_cs35l41_bus_handle_irq(
    LiuqinCs35l41Bus *bus,
    uint32_t amp_idx,
    LiuqinCs35l41IrqReport *out_report
)
{
    if (!bus) return LIUQIN_CS35L41_BUS_ERR_NULL;
    if (!bus->initialized) return LIUQIN_CS35L41_BUS_ERR_UNINIT;
    if (amp_idx >= LIUQIN_CS35L41_AMP_COUNT) return LIUQIN_CS35L41_BUS_ERR_BAD_AMP;

    LiuqinCs35l41IrqReport rep;
    memset(&rep, 0, sizeof(rep));

    for (uint32_t i = 0u; i < 4u; ++i) {
        int rc = liuqin_cs35l41_bus_reg_read(
            bus, amp_idx, CS35L41_BUS_REG_IRQ1_STATUS1 + (i * 4u), &rep.status[i]);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;
        rc = liuqin_cs35l41_bus_reg_read(
            bus, amp_idx, CS35L41_BUS_REG_IRQ1_MASK1 + (i * 4u), &rep.mask[i]);
        if (rc != LIUQIN_CS35L41_BUS_OK) return rc;

        rep.active[i] = rep.status[i] & ~rep.mask[i];
        bus->hw[amp_idx].last_irq1[i] = rep.status[i];
    }

    const uint32_t s1_faults = rep.status[0] & CS35L41_BUS_IRQ1_CRITICAL_FAULTS;
    const bool s3_fault = (rep.status[2] & CS35L41_BUS_IRQ3_OTP_BOOT_ERR) != 0u;
    rep.fault_flags = s1_faults;

    if (s1_faults != 0u || s3_fault) {
        rep.critical_fault = true;
        bus->hw[amp_idx].fault_count++;
        bus->quad.latched_irq1[amp_idx] |= liuqin_cs35l41_hw_irq1_to_policy_flags(s1_faults);
        if (s3_fault) {
            bus->quad.latched_irq1[amp_idx] |= CS35L41_IRQ1_AMP_SHORT_ERR;
        }
        (void)liuqin_cs35l41_quad_recompute_gain(&bus->quad);

        /* Immediately mute & power-down ALL 4 amps before releasing the hardware IRQ line. */
        (void)liuqin_cs35l41_bus_emergency_mute_all(bus);
        rep.emergency_muted = true;

        if ((s1_faults & CS35L41_BUS_IRQ1_AMP_SHORT_ERR) != 0u) {
            release_hw_error(bus, amp_idx, CS35L41_BUS_IRQ1_AMP_SHORT_ERR, CS35L41_BUS_ERR_RLS_AMP_SHORT);
        }
        if ((s1_faults & CS35L41_BUS_IRQ1_TEMP_ERR) != 0u) {
            release_hw_error(bus, amp_idx, CS35L41_BUS_IRQ1_TEMP_ERR, CS35L41_BUS_ERR_RLS_TEMP_ERR);
        }
        if ((s1_faults & CS35L41_BUS_IRQ1_TEMP_WARN) != 0u) {
            release_hw_error(bus, amp_idx, CS35L41_BUS_IRQ1_TEMP_WARN, CS35L41_BUS_ERR_RLS_TEMP_WARN);
        }
        if ((s1_faults & CS35L41_BUS_IRQ1_BST_SHORT_ERR) != 0u) {
            release_hw_error(bus, amp_idx, CS35L41_BUS_IRQ1_BST_SHORT_ERR, CS35L41_BUS_ERR_RLS_BST_SHORT);
        }
        if ((s1_faults & CS35L41_BUS_IRQ1_BST_OVP_ERR) != 0u) {
            release_hw_error(bus, amp_idx, CS35L41_BUS_IRQ1_BST_OVP_ERR, CS35L41_BUS_ERR_RLS_BST_OVP);
        }
        if ((s1_faults & CS35L41_BUS_IRQ1_BST_DCM_UVP_ERR) != 0u) {
            release_hw_error(bus, amp_idx, CS35L41_BUS_IRQ1_BST_DCM_UVP_ERR, CS35L41_BUS_ERR_RLS_BST_UVP);
        }
    }

    if ((rep.active[3] & CS35L41_BUS_IRQ4_OTP_BOOT_DONE) != 0u) {
        (void)liuqin_cs35l41_bus_reg_update(
            bus, amp_idx, CS35L41_BUS_REG_IRQ1_MASK4,
            CS35L41_BUS_IRQ4_OTP_BOOT_DONE, CS35L41_BUS_IRQ4_OTP_BOOT_DONE);
    }
    if ((rep.active[2] & CS35L41_BUS_IRQ3_PLL_LOCK) != 0u) {
        (void)raw_reg_write(bus, amp_idx, CS35L41_BUS_REG_IRQ1_STATUS3, CS35L41_BUS_IRQ3_PLL_LOCK);
    }

    if (out_report) *out_report = rep;
    return LIUQIN_CS35L41_BUS_OK;
}

int liuqin_cs35l41_bus_clear_faults(LiuqinCs35l41Bus *bus)
{
    if (!bus) return LIUQIN_CS35L41_BUS_ERR_NULL;
    if (!bus->initialized) return LIUQIN_CS35L41_BUS_ERR_UNINIT;

    for (uint32_t i = 0u; i < LIUQIN_CS35L41_AMP_COUNT; ++i) {
        bus->quad.latched_irq1[i] = 0u;
    }
    bus->quad.thermal_fault_muted = false;
    (void)liuqin_cs35l41_quad_recompute_gain(&bus->quad);
    return LIUQIN_CS35L41_BUS_OK;
}
