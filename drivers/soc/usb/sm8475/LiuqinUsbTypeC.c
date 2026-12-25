/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Qualcomm SM8475 (Xiaomi Pad 6 Pro, liuqin) USB 3.0 + Type-C + DisplayPort Alt Mode
 * Implementation: PMIC GLINK ALTMODE/UCSI codec, FSA4480 (0x42) & NXP eUSB2 (0x4f)
 * GeniI2c drivers, DP 1.4 link calculator, and DWC3/QMP/MDSS-DP sequencer.
 *
 * Pure ISO C11, zero dynamic allocation, zero floating point.
 */
#include "LiuqinUsbTypeC.h"

#include <string.h>

#define LIUQIN_I2C_POLL_LIMIT 2000u

/* =========================================================================
 * Verified liuqin NXP eUSB2 Repeater (0x4f) DTS Override Tables
 *
 * Source: yzddmr6/linux-sm8450-liuqin arch/arm64/boot/dts/qcom/sm8475-xiaomi-liuqin.dts:823-837
 *   &i2c5 (0x00994000, 100 kHz):
 *     nxp_eusb2_repeater: eusb2-repeater@4f {
 *         compatible = "nxp,eusb2-repeater";
 *         vdd18-supply = <&pm8350_s10>;
 *         vdd3-supply  = <&pm8350_l2>;
 *         reset-gpios  = <&pm8350c_gpios 7 GPIO_ACTIVE_HIGH>;
 *         qcom,param-override-seq      = <0x40 0x06  0x00 0x07  0x63 0x08  0x03 0x0a>;
 *         qcom,param-override-seq-host = <0x40 0x06  0x21 0x07  0x64 0x08  0x03 0x0a>;
 *     };
 * Note: phy-qcom-i2c-eusb2-repeater.c:128 writes (reg = seq[i+1], val = seq[i]).
 * ========================================================================= */

static const LiuqinEusb2RegPair kLiuqinEusb2DeviceSeq[] = {
    { LIUQIN_NXP_EUSB2_REG_USB2_RX_CONTROL,  0x40u },
    { LIUQIN_NXP_EUSB2_REG_USB2_TX_CONTROL1, 0x00u },
    { LIUQIN_NXP_EUSB2_REG_USB2_TX_CONTROL2, 0x63u },
    { LIUQIN_NXP_EUSB2_REG_USB2_TUNE_0A,     0x03u },
};

static const LiuqinEusb2RegPair kLiuqinEusb2HostSeq[] = {
    { LIUQIN_NXP_EUSB2_REG_USB2_RX_CONTROL,  0x40u },
    { LIUQIN_NXP_EUSB2_REG_USB2_TX_CONTROL1, 0x21u },
    { LIUQIN_NXP_EUSB2_REG_USB2_TX_CONTROL2, 0x64u },
    { LIUQIN_NXP_EUSB2_REG_USB2_TUNE_0A,     0x03u },
};

/* =========================================================================
 * Little-Endian & MMIO / Delay Helpers
 * ========================================================================= */

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0]) | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p)
{
    return ((uint64_t)rd_le32(p)) | ((uint64_t)rd_le32(p + 4u) << 32);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wr_le64(uint8_t *p, uint64_t v)
{
    wr_le32(p, (uint32_t)(v & 0xffffffffu));
    wr_le32(p + 4u, (uint32_t)(v >> 32));
}

static void call_delay(LiuqinUsbDelayUsFn delay_us, void *ctx, uint32_t us)
{
    if (delay_us && us > 0u) {
        delay_us(ctx, us);
    }
}

static bool mmio_valid(const LiuqinUsbMmioIo *io)
{
    return io != NULL && io->read != NULL && io->write != NULL;
}

static uint32_t mmio_rd(const LiuqinUsbMmioIo *io, uint32_t reg)
{
    return mmio_valid(io) ? io->read(io->ctx, reg) : 0u;
}

static void mmio_wr(const LiuqinUsbMmioIo *io, uint32_t reg, uint32_t val)
{
    if (mmio_valid(io)) {
        io->write(io->ctx, reg, val);
    }
}

static void mmio_setbits(const LiuqinUsbMmioIo *io, uint32_t reg, uint32_t mask)
{
    if (mmio_valid(io)) {
        const uint32_t cur = io->read(io->ctx, reg);
        io->write(io->ctx, reg, cur | mask);
    }
}

static void mmio_clrbits(const LiuqinUsbMmioIo *io, uint32_t reg, uint32_t mask)
{
    if (mmio_valid(io)) {
        const uint32_t cur = io->read(io->ctx, reg);
        io->write(io->ctx, reg, cur & ~mask);
    }
}

/* =========================================================================
 * PMIC GLINK ALTMODE Codec (pmic_glink_altmode.c)
 * ========================================================================= */

static bool altmode_owner_valid(uint32_t owner)
{
    return owner == LIUQIN_USBC_GLINK_OWNER_USBC_PAN ||
           owner == LIUQIN_USBC_GLINK_OWNER_USBC;
}

static bool altmode_is_dp_svid(uint16_t svid)
{
    return svid == LIUQIN_USB_TYPEC_DP_SID || svid == LIUQIN_USB_TYPEC_DP_SID_ALT;
}

/*
 * Verified liuqin orientation mapping (pmic_glink_altmode.c:293-313):
 *   0 -> NORMAL, 1 -> REVERSE, 2 (or any other value) -> NONE (disconnect).
 */
static LiuqinTypeCOrientation decode_altmode_orientation(uint8_t raw)
{
    if (raw == 0u) {
        return LIUQIN_TYPEC_ORIENTATION_NORMAL;
    }
    if (raw == 1u) {
        return LIUQIN_TYPEC_ORIENTATION_REVERSE;
    }
    return LIUQIN_TYPEC_ORIENTATION_NONE;
}

static int build_altmode_write_req(uint8_t *buf, size_t cap, uint32_t owner_id,
                                   uint32_t cmd, uint32_t arg, size_t *out_len)
{
    if (!buf || !out_len) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (!altmode_owner_valid(owner_id)) {
        return LIUQIN_USB_ERR_BAD_OWNER;
    }
    if (cap < LIUQIN_ALTMODE_WRITE_REQ_SIZE) {
        return LIUQIN_USB_ERR_BUF_TOO_SMALL;
    }
    memset(buf, 0, LIUQIN_ALTMODE_WRITE_REQ_SIZE);
    wr_le32(buf + 0u, owner_id);
    wr_le32(buf + 4u, LIUQIN_USBC_GLINK_TYPE_REQ_RESP);
    wr_le32(buf + 8u, LIUQIN_ALTMODE_OP_WRITE_REQ);
    wr_le32(buf + 12u, cmd);
    wr_le32(buf + 16u, arg);
    wr_le32(buf + 20u, 0u);
    *out_len = LIUQIN_ALTMODE_WRITE_REQ_SIZE;
    return LIUQIN_USB_OK;
}

int liuqin_altmode_build_pan_enable(uint8_t *buf, size_t cap, uint32_t owner_id, size_t *out_len)
{
    if (owner_id == 0u) {
        owner_id = LIUQIN_USBC_GLINK_OWNER_USBC_PAN;
    }
    return build_altmode_write_req(buf, cap, owner_id, LIUQIN_ALTMODE_CMD_PAN_EN, 0u, out_len);
}

int liuqin_altmode_build_pan_ack(uint8_t *buf, size_t cap, uint32_t owner_id,
                                 uint32_t port, size_t *out_len)
{
    if (port >= LIUQIN_ALTMODE_MAX_PORTS) {
        return LIUQIN_USB_ERR_BAD_PORT;
    }
    if (owner_id == 0u) {
        owner_id = LIUQIN_USBC_GLINK_OWNER_USBC_PAN;
    }
    return build_altmode_write_req(buf, cap, owner_id, LIUQIN_ALTMODE_CMD_PAN_ACK, port, out_len);
}

int liuqin_altmode_parse_frame(const uint8_t *buf, size_t len, bool *in_out_dp_connected,
                               LiuqinAltmodeEvent *out_evt)
{
    if (!buf || !out_evt) {
        return LIUQIN_USB_ERR_NULL;
    }
    memset(out_evt, 0, sizeof(*out_evt));
    if (len < LIUQIN_USBC_GLINK_HDR_SIZE) {
        return LIUQIN_USB_ERR_TRUNCATED;
    }

    const uint32_t owner = rd_le32(buf + 0u);
    const uint32_t type = rd_le32(buf + 4u);
    const uint32_t raw_opcode = rd_le32(buf + 8u);
    const uint32_t opcode = raw_opcode & 0xffu;
    const uint16_t svid = (uint16_t)((raw_opcode >> 16) & 0xffffu);

    if (!altmode_owner_valid(owner)) {
        return LIUQIN_USB_ERR_BAD_OWNER;
    }

    out_evt->owner = owner;
    out_evt->opcode = opcode;
    out_evt->svid = svid;

    if (opcode == LIUQIN_ALTMODE_OP_WRITE_REQ) {
        if (type != LIUQIN_USBC_GLINK_TYPE_REQ_RESP) {
            return LIUQIN_USB_ERR_BAD_TYPE;
        }
        if (len > LIUQIN_ALTMODE_WRITE_REQ_SIZE) {
            return LIUQIN_USB_ERR_BAD_LENGTH;
        }
        out_evt->kind = LIUQIN_ALTMODE_EVT_WRITE_ACK;
        return LIUQIN_USB_OK;
    }

    if (opcode == LIUQIN_ALTMODE_OP_NOTIFY_IND) {
        if (type != LIUQIN_USBC_GLINK_TYPE_NOTIFY && type != LIUQIN_USBC_GLINK_TYPE_REQ_RESP) {
            return LIUQIN_USB_ERR_BAD_TYPE;
        }
        if (len != LIUQIN_ALTMODE_NOTIFY_SIZE) {
            return LIUQIN_USB_ERR_BAD_LENGTH;
        }
        const uint8_t *payload = buf + LIUQIN_USBC_GLINK_HDR_SIZE;
        const uint8_t port = payload[0];
        const uint8_t raw_orient = payload[1];
        const uint8_t dpam_byte = payload[8];
        const uint8_t dpam = (uint8_t)(dpam_byte & LIUQIN_DPAM_MODE_MASK);

        if (port >= LIUQIN_ALTMODE_MAX_PORTS) {
            return LIUQIN_USB_ERR_BAD_PORT;
        }
        if (dpam > (uint8_t)LIUQIN_DP_PIN_F) {
            return LIUQIN_USB_ERR_UNSUPPORTED;
        }

        out_evt->kind = LIUQIN_ALTMODE_EVT_NOTIFY;
        out_evt->port = port;
        out_evt->orientation = decode_altmode_orientation(raw_orient);
        out_evt->is_dp = altmode_is_dp_svid(svid);
        out_evt->dp_pin = (LiuqinDpPinAssignment)dpam;
        out_evt->safe_mode = (dpam == (uint8_t)LIUQIN_DP_PIN_NONE);
        out_evt->hpd_state = (dpam_byte & LIUQIN_DPAM_HPD_STATE_BIT) != 0u;
        out_evt->hpd_irq = (dpam_byte & LIUQIN_DPAM_HPD_IRQ_BIT) != 0u;
        out_evt->dp_connected = out_evt->is_dp && !out_evt->safe_mode && out_evt->hpd_state;

        if (in_out_dp_connected) {
            out_evt->dp_connect_edge = (out_evt->dp_connected != *in_out_dp_connected);
            *in_out_dp_connected = out_evt->dp_connected;
        } else {
            out_evt->dp_connect_edge = out_evt->dp_connected;
        }
        return LIUQIN_USB_OK;
    }

    if (opcode == LIUQIN_ALTMODE_OP_SC8180X_NOTIFY) {
        if (type != LIUQIN_USBC_GLINK_TYPE_NOTIFY && type != LIUQIN_USBC_GLINK_TYPE_REQ_RESP) {
            return LIUQIN_USB_ERR_BAD_TYPE;
        }
        if (len != LIUQIN_ALTMODE_SC8180X_NOTIFY_SIZE) {
            return LIUQIN_USB_ERR_BAD_LENGTH;
        }
        const uint32_t notif = rd_le32(buf + LIUQIN_USBC_GLINK_HDR_SIZE);
        const uint8_t port = (uint8_t)(notif & LIUQIN_SC8180X_PORT_MASK);
        const uint8_t raw_orient = (uint8_t)((notif & LIUQIN_SC8180X_ORIENTATION_MASK) >> 8);
        const uint8_t mux = (uint8_t)((notif & LIUQIN_SC8180X_MUX_MASK) >> 16);
        const uint8_t mode = (uint8_t)((notif & LIUQIN_SC8180X_MODE_MASK) >> 24);
        const bool hpd_state = (notif & LIUQIN_SC8180X_HPD_STATE_MASK) != 0u;
        const bool hpd_irq = (notif & LIUQIN_SC8180X_HPD_IRQ_MASK) != 0u;

        if (port >= LIUQIN_ALTMODE_MAX_PORTS) {
            return LIUQIN_USB_ERR_BAD_PORT;
        }

        const bool is_dp = (mux == 2u);
        LiuqinDpPinAssignment dp_pin = LIUQIN_DP_PIN_NONE;
        bool safe_mode = true;
        if (is_dp) {
            if (mode == 0x3fu) {
                safe_mode = true;
                dp_pin = LIUQIN_DP_PIN_NONE;
            } else if (mode < 6u) {
                safe_mode = false;
                dp_pin = (LiuqinDpPinAssignment)(mode + 1u);
            } else {
                return LIUQIN_USB_ERR_UNSUPPORTED;
            }
        }

        out_evt->kind = LIUQIN_ALTMODE_EVT_NOTIFY;
        out_evt->port = port;
        out_evt->svid = is_dp ? LIUQIN_USB_TYPEC_DP_SID : 0u;
        out_evt->orientation = decode_altmode_orientation(raw_orient);
        out_evt->is_dp = is_dp;
        out_evt->dp_pin = dp_pin;
        out_evt->safe_mode = safe_mode;
        out_evt->hpd_state = hpd_state;
        out_evt->hpd_irq = hpd_irq;
        out_evt->dp_connected = is_dp && !safe_mode && hpd_state;

        if (in_out_dp_connected) {
            out_evt->dp_connect_edge = (out_evt->dp_connected != *in_out_dp_connected);
            *in_out_dp_connected = out_evt->dp_connected;
        } else {
            out_evt->dp_connect_edge = out_evt->dp_connected;
        }
        return LIUQIN_USB_OK;
    }

    return LIUQIN_USB_ERR_BAD_OPCODE;
}

/* =========================================================================
 * PMIC GLINK UCSI Codec (ucsi_glink.c & ucsi.h)
 * ========================================================================= */

int liuqin_ucsi_build_read_buf_req(uint8_t *buf, size_t cap, size_t *out_len)
{
    if (!buf || !out_len) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (cap < LIUQIN_UCSI_READ_REQ_SIZE) {
        return LIUQIN_USB_ERR_BUF_TOO_SMALL;
    }
    wr_le32(buf + 0u, LIUQIN_USBC_GLINK_OWNER_USBC);
    wr_le32(buf + 4u, LIUQIN_USBC_GLINK_TYPE_REQ_RESP);
    wr_le32(buf + 8u, LIUQIN_UCSI_OP_READ_BUF);
    *out_len = LIUQIN_UCSI_READ_REQ_SIZE;
    return LIUQIN_USB_OK;
}

int liuqin_ucsi_build_write_buf_req(uint8_t *buf, size_t cap, size_t ucsi_offset,
                                    const uint8_t *payload, size_t payload_len,
                                    size_t *out_len)
{
    if (!buf || !out_len || (payload_len > 0u && !payload)) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (ucsi_offset > LIUQIN_UCSI_BUF_SIZE ||
        payload_len > (LIUQIN_UCSI_BUF_SIZE - ucsi_offset)) {
        return LIUQIN_USB_ERR_INVALID_ARG;
    }
    if (cap < LIUQIN_UCSI_WRITE_REQ_SIZE) {
        return LIUQIN_USB_ERR_BUF_TOO_SMALL;
    }
    memset(buf, 0, LIUQIN_UCSI_WRITE_REQ_SIZE);
    wr_le32(buf + 0u, LIUQIN_USBC_GLINK_OWNER_USBC);
    wr_le32(buf + 4u, LIUQIN_USBC_GLINK_TYPE_REQ_RESP);
    wr_le32(buf + 8u, LIUQIN_UCSI_OP_WRITE_BUF);
    if (payload_len > 0u) {
        memcpy(buf + LIUQIN_USBC_GLINK_HDR_SIZE + ucsi_offset, payload, payload_len);
    }
    *out_len = LIUQIN_UCSI_WRITE_REQ_SIZE;
    return LIUQIN_USB_OK;
}

int liuqin_ucsi_build_control_cmd(uint8_t *buf, size_t cap, uint64_t control_cmd, size_t *out_len)
{
    uint8_t raw[8];
    wr_le64(raw, control_cmd);
    return liuqin_ucsi_build_write_buf_req(buf, cap, LIUQIN_UCSI_OFF_CONTROL, raw, sizeof(raw),
                                           out_len);
}

void liuqin_ucsi_decode_cci(uint32_t raw_cci, LiuqinUcsiCci *out_cci)
{
    if (!out_cci) {
        return;
    }
    memset(out_cci, 0, sizeof(*out_cci));
    out_cci->raw = raw_cci;
    out_cci->connector_change = (uint8_t)((raw_cci >> 1) & 0x7fu);
    out_cci->data_length = (uint8_t)((raw_cci >> 8) & 0xffu);
    out_cci->not_supported = (raw_cci & LIUQIN_UCSI_CCI_NOT_SUPPORTED) != 0u;
    out_cci->cancel_complete = (raw_cci & LIUQIN_UCSI_CCI_CANCEL_COMPLETE) != 0u;
    out_cci->reset_complete = (raw_cci & LIUQIN_UCSI_CCI_RESET_COMPLETE) != 0u;
    out_cci->busy = (raw_cci & LIUQIN_UCSI_CCI_BUSY) != 0u;
    out_cci->ack_complete = (raw_cci & LIUQIN_UCSI_CCI_ACK_COMPLETE) != 0u;
    out_cci->error = (raw_cci & LIUQIN_UCSI_CCI_ERROR) != 0u;
    out_cci->command_complete = (raw_cci & LIUQIN_UCSI_CCI_COMMAND_COMPLETE) != 0u;
}

int liuqin_ucsi_parse_frame(const uint8_t *buf, size_t len, LiuqinUcsiEvent *out_evt)
{
    if (!buf || !out_evt) {
        return LIUQIN_USB_ERR_NULL;
    }
    memset(out_evt, 0, sizeof(*out_evt));
    if (len < LIUQIN_USBC_GLINK_HDR_SIZE) {
        return LIUQIN_USB_ERR_TRUNCATED;
    }

    const uint32_t owner = rd_le32(buf + 0u);
    const uint32_t type = rd_le32(buf + 4u);
    const uint32_t opcode = rd_le32(buf + 8u);

    if (owner != LIUQIN_USBC_GLINK_OWNER_USBC) {
        return LIUQIN_USB_ERR_BAD_OWNER;
    }

    if (opcode == LIUQIN_UCSI_OP_READ_BUF) {
        if (type != LIUQIN_USBC_GLINK_TYPE_REQ_RESP) {
            return LIUQIN_USB_ERR_BAD_TYPE;
        }
        if (len != LIUQIN_UCSI_READ_RESP_SIZE) {
            return LIUQIN_USB_ERR_BAD_LENGTH;
        }
        const uint8_t *ubuf = buf + LIUQIN_USBC_GLINK_HDR_SIZE;
        const uint32_t ret_code = rd_le32(ubuf + LIUQIN_UCSI_BUF_SIZE);
        out_evt->kind = LIUQIN_UCSI_EVT_READ_RESP;
        out_evt->fw_ret_code = ret_code;
        if (ret_code != 0u) {
            return LIUQIN_USB_ERR_FW_ERROR;
        }
        memcpy(out_evt->buf.raw, ubuf, LIUQIN_UCSI_BUF_SIZE);
        out_evt->buf.version = rd_le16(ubuf + LIUQIN_UCSI_OFF_VERSION);
        liuqin_ucsi_decode_cci(rd_le32(ubuf + LIUQIN_UCSI_OFF_CCI), &out_evt->buf.cci);
        out_evt->buf.control = rd_le64(ubuf + LIUQIN_UCSI_OFF_CONTROL);
        memcpy(out_evt->buf.message_in, ubuf + LIUQIN_UCSI_OFF_MESSAGE_IN,
               LIUQIN_UCSI_MESSAGE_IN_SIZE);
        memcpy(out_evt->buf.message_out, ubuf + LIUQIN_UCSI_OFF_MESSAGE_OUT,
               LIUQIN_UCSI_MESSAGE_OUT_SIZE);
        return LIUQIN_USB_OK;
    }

    if (opcode == LIUQIN_UCSI_OP_WRITE_BUF) {
        if (type != LIUQIN_USBC_GLINK_TYPE_REQ_RESP) {
            return LIUQIN_USB_ERR_BAD_TYPE;
        }
        if (len != LIUQIN_UCSI_WRITE_RESP_SIZE) {
            return LIUQIN_USB_ERR_BAD_LENGTH;
        }
        const uint32_t ret_code = rd_le32(buf + LIUQIN_USBC_GLINK_HDR_SIZE);
        out_evt->kind = LIUQIN_UCSI_EVT_WRITE_RESP;
        out_evt->fw_ret_code = ret_code;
        return (ret_code == 0u) ? LIUQIN_USB_OK : LIUQIN_USB_ERR_FW_ERROR;
    }

    if (opcode == LIUQIN_UCSI_OP_NOTIFY_IND) {
        if (type != LIUQIN_USBC_GLINK_TYPE_NOTIFY && type != LIUQIN_USBC_GLINK_TYPE_REQ_RESP) {
            return LIUQIN_USB_ERR_BAD_TYPE;
        }
        if (len != LIUQIN_UCSI_NOTIFY_IND_SIZE) {
            return LIUQIN_USB_ERR_BAD_LENGTH;
        }
        out_evt->kind = LIUQIN_UCSI_EVT_NOTIFY_IND;
        out_evt->notify_value = rd_le32(buf + 12u);
        out_evt->notify_receiver = rd_le32(buf + 16u);
        return LIUQIN_USB_OK;
    }

    return LIUQIN_USB_ERR_BAD_OPCODE;
}

int liuqin_ucsi_decode_connector_status(const uint8_t message_in[LIUQIN_UCSI_MESSAGE_IN_SIZE],
                                        bool default_host_on_none,
                                        LiuqinUcsiConnectorStatus *out_status)
{
    if (!message_in || !out_status) {
        return LIUQIN_USB_ERR_NULL;
    }
    memset(out_status, 0, sizeof(*out_status));

    const uint32_t w0 = rd_le32(message_in + 0u);
    const uint32_t w1 = rd_le32(message_in + 4u);
    const uint8_t b8 = message_in[8];

    out_status->status_change = (uint16_t)(w0 & 0xffffu);
    out_status->pwr_opmode = (uint8_t)((w0 >> 16) & 0x7u);
    out_status->connected = ((w0 >> 19) & 1u) != 0u;
    out_status->pwr_role = ((w0 >> 20) & 1u) ? LIUQIN_USB_PWR_SOURCE : LIUQIN_USB_PWR_SINK;
    out_status->partner_flags = (uint8_t)((w0 >> 21) & 0xffu);
    out_status->partner_type = (LiuqinUcsiPartnerType)((w0 >> 29) & 0x7u);
    out_status->rdo = w1;
    out_status->bc_status = (uint8_t)(b8 & 0x3u);

    out_status->audio_accessory =
        out_status->connected && (out_status->partner_type == LIUQIN_UCSI_PARTNER_AUDIO);

    /* Exact Linux ucsi_partner_change() data role mapping (ucsi.c:1107-1145). */
    LiuqinUsbDataRole raw_role = LIUQIN_USB_ROLE_NONE;
    if (out_status->connected &&
        (out_status->partner_flags & LIUQIN_UCSI_PARTNER_FLAG_USB) != 0u) {
        if (out_status->partner_type == LIUQIN_UCSI_PARTNER_UFP ||
            out_status->partner_type == LIUQIN_UCSI_PARTNER_CABLE_AND_UFP) {
            raw_role = LIUQIN_USB_ROLE_HOST;
        } else if (out_status->partner_type == LIUQIN_UCSI_PARTNER_DFP) {
            raw_role = LIUQIN_USB_ROLE_DEVICE;
        }
    }
    out_status->raw_data_role = raw_role;

    /*
     * Verified liuqin DTS role-switch-default-mode = "host" fallback:
     * When ADSP UCSI clears PARTNER_FLAG_USB on certain DP/HDMI docks,
     * falling back to HOST prevents tearing down xHCI underneath USB2/USB3.
     */
    if (raw_role != LIUQIN_USB_ROLE_NONE) {
        out_status->effective_data_role = raw_role;
    } else if (default_host_on_none && !out_status->audio_accessory) {
        out_status->effective_data_role = LIUQIN_USB_ROLE_HOST;
    } else {
        out_status->effective_data_role = LIUQIN_USB_ROLE_NONE;
    }

    return LIUQIN_USB_OK;
}

/* =========================================================================
 * Shared GeniI2c 8-Bit Register Transfer Helpers
 * ========================================================================= */

static int wait_geni_xfer(GeniI2c *g, LiuqinUsbDelayUsFn delay_us, void *delay_ctx)
{
    for (unsigned phase = 0u; phase < 4u; ++phase) {
        for (uint32_t i = 0u; i < LIUQIN_I2C_POLL_LIMIT; ++i) {
            const int st = geni_i2c_poll(g);
            if (st == GeniDone) {
                return LIUQIN_USB_OK;
            }
            if (st == GeniFailed) {
                return LIUQIN_USB_ERR_I2C_XFER;
            }
            call_delay(delay_us, delay_ctx, 5u);
        }
        if (geni_i2c_timeout(g) == GeniFailed) {
            return LIUQIN_USB_ERR_I2C_XFER;
        }
    }
    return LIUQIN_USB_ERR_I2C_XFER;
}

static int i2c_write_reg8(GeniI2c *g, uint8_t addr, uint8_t reg, uint8_t val,
                          LiuqinUsbDelayUsFn delay_us, void *delay_ctx)
{
    if (!g) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (geni_i2c_busy(g)) {
        return LIUQIN_USB_ERR_I2C_XFER;
    }
    g->address = addr;
    if (geni_i2c_start_write(g, reg, val) != 0) {
        return LIUQIN_USB_ERR_I2C_XFER;
    }
    return wait_geni_xfer(g, delay_us, delay_ctx);
}

static int i2c_read_reg8(GeniI2c *g, uint8_t addr, uint8_t reg, uint8_t *out_val,
                         LiuqinUsbDelayUsFn delay_us, void *delay_ctx)
{
    if (!g || !out_val) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (geni_i2c_busy(g)) {
        return LIUQIN_USB_ERR_I2C_XFER;
    }
    g->address = addr;
    if (geni_i2c_start_read(g, reg) != 0) {
        return LIUQIN_USB_ERR_I2C_XFER;
    }
    const int rc = wait_geni_xfer(g, delay_us, delay_ctx);
    if (rc == LIUQIN_USB_OK) {
        *out_val = g->data;
    }
    return rc;
}

/* =========================================================================
 * FSA4480 (0x42 on i2c5) Type-C SBU/AUX & Audio Mux Driver
 * ========================================================================= */

static int fsa4480_write_defaults(LiuqinFsa4480 *fsa)
{
    static const LiuqinEusb2RegPair defaults[] = {
        { LIUQIN_FSA4480_REG_SLOW_L,       0x00u },
        { LIUQIN_FSA4480_REG_SLOW_R,       0x00u },
        { LIUQIN_FSA4480_REG_SLOW_MIC,     0x00u },
        { LIUQIN_FSA4480_REG_SLOW_SENSE,   0x00u },
        { LIUQIN_FSA4480_REG_SLOW_GND,     0x00u },
        { LIUQIN_FSA4480_REG_DELAY_L_R,    0x00u },
        { LIUQIN_FSA4480_REG_DELAY_L_MIC,  0x00u },
        { LIUQIN_FSA4480_REG_DELAY_L_SENSE,0x00u },
        { LIUQIN_FSA4480_REG_DELAY_L_AGND, LIUQIN_FSA4480_DELAY_L_AGND_DEFAULT },
    };
    for (size_t i = 0u; i < (sizeof(defaults) / sizeof(defaults[0])); ++i) {
        const int rc = i2c_write_reg8(fsa->i2c, fsa->i2c_addr, defaults[i].reg,
                                      defaults[i].value, fsa->delay_us, fsa->delay_ctx);
        if (rc != LIUQIN_USB_OK) {
            return rc;
        }
    }

    const uint8_t safe_sel = LIUQIN_FSA4480_SEL_USB;
    const uint8_t safe_en = LIUQIN_FSA4480_ENABLE_DEVICE | LIUQIN_FSA4480_ENABLE_USB;
    int rc = i2c_write_reg8(fsa->i2c, fsa->i2c_addr, LIUQIN_FSA4480_REG_SWITCH_SELECT,
                            safe_sel, fsa->delay_us, fsa->delay_ctx);
    if (rc != LIUQIN_USB_OK) {
        return rc;
    }
    rc = i2c_write_reg8(fsa->i2c, fsa->i2c_addr, LIUQIN_FSA4480_REG_SWITCH_ENABLE,
                        safe_en, fsa->delay_us, fsa->delay_ctx);
    if (rc != LIUQIN_USB_OK) {
        return rc;
    }
    fsa->cur_select = safe_sel;
    fsa->cur_enable = safe_en;
    fsa->mode = LIUQIN_FSA4480_MODE_SAFE_USB;
    fsa->orientation = LIUQIN_TYPEC_ORIENTATION_NONE;
    return LIUQIN_USB_OK;
}

int liuqin_fsa4480_init(LiuqinFsa4480 *fsa, GeniI2c *i2c, uint8_t i2c_addr,
                        bool swap_sbu_lanes, LiuqinUsbDelayUsFn delay_us, void *delay_ctx)
{
    if (!fsa || !i2c) {
        return LIUQIN_USB_ERR_NULL;
    }
    memset(fsa, 0, sizeof(*fsa));
    fsa->i2c = i2c;
    fsa->delay_us = delay_us;
    fsa->delay_ctx = delay_ctx;
    fsa->i2c_addr = (i2c_addr != 0u) ? i2c_addr : LIUQIN_FSA4480_I2C_ADDR;
    fsa->swap_sbu_lanes = swap_sbu_lanes;

    uint8_t dev_id = 0u;
    int rc = i2c_read_reg8(fsa->i2c, fsa->i2c_addr, LIUQIN_FSA4480_REG_DEVICE_ID,
                           &dev_id, fsa->delay_us, fsa->delay_ctx);
    if (rc != LIUQIN_USB_OK) {
        return rc;
    }

    fsa->device_id = dev_id;
    fsa->vendor_id = (uint8_t)((dev_id >> 6) & 0x3u);
    fsa->version_id = (uint8_t)((dev_id >> 3) & 0x7u);
    fsa->rev_id = (uint8_t)(dev_id & 0x7u);

    rc = fsa4480_write_defaults(fsa);
    if (rc != LIUQIN_USB_OK) {
        return rc;
    }

    (void)i2c_read_reg8(fsa->i2c, fsa->i2c_addr, LIUQIN_FSA4480_REG_SWITCH_STATUS0,
                        &fsa->last_status0, fsa->delay_us, fsa->delay_ctx);
    (void)i2c_read_reg8(fsa->i2c, fsa->i2c_addr, LIUQIN_FSA4480_REG_SWITCH_STATUS1,
                        &fsa->last_status1, fsa->delay_us, fsa->delay_ctx);
    fsa->initialized = true;
    return LIUQIN_USB_OK;
}

int liuqin_fsa4480_set_route(LiuqinFsa4480 *fsa, LiuqinFsa4480Mode mode,
                             LiuqinTypeCOrientation orientation)
{
    if (!fsa) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (!fsa->initialized) {
        return LIUQIN_USB_ERR_UNINIT;
    }

    bool reverse = (orientation == LIUQIN_TYPEC_ORIENTATION_REVERSE);
    if (fsa->swap_sbu_lanes) {
        reverse = !reverse;
    }

    uint8_t enable = LIUQIN_FSA4480_ENABLE_DEVICE;
    uint8_t sel = 0u;

    switch (mode) {
    case LIUQIN_FSA4480_MODE_SAFE_USB:
        enable |= LIUQIN_FSA4480_ENABLE_USB;
        sel = LIUQIN_FSA4480_SEL_USB;
        break;
    case LIUQIN_FSA4480_MODE_DP_ONLY:
        enable |= LIUQIN_FSA4480_ENABLE_SBU;
        if (reverse) {
            sel = LIUQIN_FSA4480_SEL_SBU_REVERSE;
        }
        break;
    case LIUQIN_FSA4480_MODE_DP_AND_USB:
        enable |= LIUQIN_FSA4480_ENABLE_USB | LIUQIN_FSA4480_ENABLE_SBU;
        sel = LIUQIN_FSA4480_SEL_USB;
        if (reverse) {
            sel |= LIUQIN_FSA4480_SEL_SBU_REVERSE;
        }
        break;
    case LIUQIN_FSA4480_MODE_AUDIO_ACCESSORY:
        enable |= LIUQIN_FSA4480_ENABLE_USB | LIUQIN_FSA4480_ENABLE_AGND;
        sel = 0u;
        break;
    default:
        return LIUQIN_USB_ERR_UNSUPPORTED;
    }

    /*
     * Strict break-before-make (fsa4480.c:122-129):
     * Disable SBU outputs and wait >=35 us before reprogramming SWITCH_SELECT.
     */
    if ((fsa->cur_enable & LIUQIN_FSA4480_ENABLE_SBU) != 0u) {
        const uint8_t bbm_en = (uint8_t)(fsa->cur_enable & (uint8_t)(~LIUQIN_FSA4480_ENABLE_SBU));
        const int rc = i2c_write_reg8(fsa->i2c, fsa->i2c_addr, LIUQIN_FSA4480_REG_SWITCH_ENABLE,
                                      bbm_en, fsa->delay_us, fsa->delay_ctx);
        if (rc != LIUQIN_USB_OK) {
            return rc;
        }
        fsa->cur_enable = bbm_en;
        fsa->bbm_count++;
        call_delay(fsa->delay_us, fsa->delay_ctx, LIUQIN_FSA4480_SBU_OFF_DELAY_US);
    }

    int rc = i2c_write_reg8(fsa->i2c, fsa->i2c_addr, LIUQIN_FSA4480_REG_SWITCH_SELECT,
                            sel, fsa->delay_us, fsa->delay_ctx);
    if (rc != LIUQIN_USB_OK) {
        return rc;
    }
    rc = i2c_write_reg8(fsa->i2c, fsa->i2c_addr, LIUQIN_FSA4480_REG_SWITCH_ENABLE,
                        enable, fsa->delay_us, fsa->delay_ctx);
    if (rc != LIUQIN_USB_OK) {
        return rc;
    }

    if ((enable & LIUQIN_FSA4480_ENABLE_AGND) != 0u) {
        rc = i2c_write_reg8(fsa->i2c, fsa->i2c_addr, LIUQIN_FSA4480_REG_FUNCTION_ENABLE,
                            LIUQIN_FSA4480_AUTO_JACK_DETECT, fsa->delay_us, fsa->delay_ctx);
        if (rc != LIUQIN_USB_OK) {
            return rc;
        }
    }

    if ((enable & LIUQIN_FSA4480_ENABLE_SBU) != 0u) {
        call_delay(fsa->delay_us, fsa->delay_ctx, LIUQIN_FSA4480_SBU_ON_DELAY_US);
    }

    (void)i2c_read_reg8(fsa->i2c, fsa->i2c_addr, LIUQIN_FSA4480_REG_SWITCH_STATUS0,
                        &fsa->last_status0, fsa->delay_us, fsa->delay_ctx);
    (void)i2c_read_reg8(fsa->i2c, fsa->i2c_addr, LIUQIN_FSA4480_REG_SWITCH_STATUS1,
                        &fsa->last_status1, fsa->delay_us, fsa->delay_ctx);

    fsa->cur_select = sel;
    fsa->cur_enable = enable;
    fsa->mode = mode;
    fsa->orientation = orientation;
    fsa->switch_count++;
    return LIUQIN_USB_OK;
}

int liuqin_fsa4480_reset(LiuqinFsa4480 *fsa)
{
    if (!fsa) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (!fsa->initialized) {
        return LIUQIN_USB_ERR_UNINIT;
    }

    int rc = i2c_write_reg8(fsa->i2c, fsa->i2c_addr, LIUQIN_FSA4480_REG_RESET,
                            0x01u, fsa->delay_us, fsa->delay_ctx);
    if (rc != LIUQIN_USB_OK) {
        return rc;
    }
    call_delay(fsa->delay_us, fsa->delay_ctx, LIUQIN_FSA4480_RESET_DELAY_US);
    fsa->reset_count++;
    return fsa4480_write_defaults(fsa);
}

/* =========================================================================
 * NXP eUSB2 Repeater (0x4f on i2c5) Driver
 * ========================================================================= */

int liuqin_eusb2_init(LiuqinNxpEusb2 *rptr, GeniI2c *i2c, uint8_t i2c_addr,
                      LiuqinUsbDelayUsFn delay_us, void *delay_ctx)
{
    if (!rptr || !i2c) {
        return LIUQIN_USB_ERR_NULL;
    }
    memset(rptr, 0, sizeof(*rptr));
    rptr->i2c = i2c;
    rptr->delay_us = delay_us;
    rptr->delay_ctx = delay_ctx;
    rptr->i2c_addr = (i2c_addr != 0u) ? i2c_addr : LIUQIN_NXP_EUSB2_I2C_ADDR;

    int rc = i2c_read_reg8(rptr->i2c, rptr->i2c_addr, LIUQIN_NXP_EUSB2_REG_REVISION_ID,
                           &rptr->revision_id, rptr->delay_us, rptr->delay_ctx);
    if (rc != LIUQIN_USB_OK) {
        return rc;
    }
    (void)i2c_read_reg8(rptr->i2c, rptr->i2c_addr, LIUQIN_NXP_EUSB2_REG_CHIP_ID_0,
                        &rptr->chip_id[0], rptr->delay_us, rptr->delay_ctx);
    (void)i2c_read_reg8(rptr->i2c, rptr->i2c_addr, LIUQIN_NXP_EUSB2_REG_CHIP_ID_1,
                        &rptr->chip_id[1], rptr->delay_us, rptr->delay_ctx);
    (void)i2c_read_reg8(rptr->i2c, rptr->i2c_addr, LIUQIN_NXP_EUSB2_REG_CHIP_ID_2,
                        &rptr->chip_id[2], rptr->delay_us, rptr->delay_ctx);
    (void)i2c_read_reg8(rptr->i2c, rptr->i2c_addr, LIUQIN_NXP_EUSB2_REG_DEVICE_STATUS,
                        &rptr->device_status, rptr->delay_us, rptr->delay_ctx);

    rptr->tuned_role = LIUQIN_USB_ROLE_NONE;
    rptr->initialized = true;
    return LIUQIN_USB_OK;
}

int liuqin_eusb2_soft_reset(LiuqinNxpEusb2 *rptr)
{
    if (!rptr) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (!rptr->initialized) {
        return LIUQIN_USB_ERR_UNINIT;
    }

    int rc = i2c_write_reg8(rptr->i2c, rptr->i2c_addr, LIUQIN_NXP_EUSB2_REG_RESET_CONTROL,
                            LIUQIN_NXP_EUSB2_RESET_ASSERT, rptr->delay_us, rptr->delay_ctx);
    if (rc != LIUQIN_USB_OK) {
        return rc;
    }
    rptr->reg_writes++;
    call_delay(rptr->delay_us, rptr->delay_ctx, 1000u);

    rc = i2c_write_reg8(rptr->i2c, rptr->i2c_addr, LIUQIN_NXP_EUSB2_REG_RESET_CONTROL,
                        LIUQIN_NXP_EUSB2_RESET_DEASSERT, rptr->delay_us, rptr->delay_ctx);
    if (rc != LIUQIN_USB_OK) {
        return rc;
    }
    rptr->reg_writes++;
    rptr->reset_count++;
    rptr->tuned_role = LIUQIN_USB_ROLE_NONE;

    (void)i2c_read_reg8(rptr->i2c, rptr->i2c_addr, LIUQIN_NXP_EUSB2_REG_DEVICE_STATUS,
                        &rptr->device_status, rptr->delay_us, rptr->delay_ctx);
    return LIUQIN_USB_OK;
}

int liuqin_eusb2_apply_overrides(LiuqinNxpEusb2 *rptr, const LiuqinEusb2RegPair *pairs,
                                 size_t count)
{
    if (!rptr || (count > 0u && !pairs)) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (!rptr->initialized) {
        return LIUQIN_USB_ERR_UNINIT;
    }

    for (size_t i = 0u; i < count; ++i) {
        const int rc = i2c_write_reg8(rptr->i2c, rptr->i2c_addr, pairs[i].reg,
                                      pairs[i].value, rptr->delay_us, rptr->delay_ctx);
        if (rc != LIUQIN_USB_OK) {
            return rc;
        }
        rptr->reg_writes++;
    }
    return LIUQIN_USB_OK;
}

int liuqin_eusb2_set_role(LiuqinNxpEusb2 *rptr, LiuqinUsbDataRole role)
{
    if (!rptr) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (!rptr->initialized) {
        return LIUQIN_USB_ERR_UNINIT;
    }

    int rc = LIUQIN_USB_OK;
    if (role == LIUQIN_USB_ROLE_HOST) {
        rc = liuqin_eusb2_apply_overrides(rptr, kLiuqinEusb2HostSeq,
                                          sizeof(kLiuqinEusb2HostSeq) /
                                              sizeof(kLiuqinEusb2HostSeq[0]));
    } else if (role == LIUQIN_USB_ROLE_DEVICE) {
        rc = liuqin_eusb2_apply_overrides(rptr, kLiuqinEusb2DeviceSeq,
                                          sizeof(kLiuqinEusb2DeviceSeq) /
                                              sizeof(kLiuqinEusb2DeviceSeq[0]));
    } else if (role == LIUQIN_USB_ROLE_NONE) {
        rptr->tuned_role = LIUQIN_USB_ROLE_NONE;
        return LIUQIN_USB_OK;
    } else {
        return LIUQIN_USB_ERR_INVALID_ARG;
    }

    if (rc == LIUQIN_USB_OK) {
        rptr->tuned_role = role;
    }
    return rc;
}

/* =========================================================================
 * DisplayPort 1.4 Bandwidth Validation & Link Training Selection
 * ========================================================================= */

uint64_t liuqin_dp_effective_bandwidth_kbps(LiuqinDpLinkRate rate, uint8_t lanes)
{
    if ((lanes != 1u && lanes != 2u && lanes != 4u) ||
        (rate != LIUQIN_DP_RATE_RBR && rate != LIUQIN_DP_RATE_HBR &&
         rate != LIUQIN_DP_RATE_HBR2 && rate != LIUQIN_DP_RATE_HBR3)) {
        return 0u;
    }
    /* DP 1.4 uses 8b/10b coding: 8 payload bits per symbol clock kHz per lane. */
    return (uint64_t)rate * 8u * (uint64_t)lanes;
}

uint64_t liuqin_dp_required_bandwidth_kbps(const LiuqinDpVideoMode *mode)
{
    if (!mode || mode->pixel_clock_khz == 0u) {
        return 0u;
    }
    if (mode->dsc_bpp_x16 > 0u) {
        return (((uint64_t)mode->pixel_clock_khz * (uint64_t)mode->dsc_bpp_x16) + 15u) / 16u;
    }
    if (mode->bpp == 0u) {
        return 0u;
    }
    return (uint64_t)mode->pixel_clock_khz * (uint64_t)mode->bpp;
}

uint8_t liuqin_dp_rate_to_dpcd(LiuqinDpLinkRate rate)
{
    switch (rate) {
    case LIUQIN_DP_RATE_RBR:  return 0x06u;
    case LIUQIN_DP_RATE_HBR:  return 0x0au;
    case LIUQIN_DP_RATE_HBR2: return 0x14u;
    case LIUQIN_DP_RATE_HBR3: return 0x1eu;
    default:                  return 0x00u;
    }
}

uint8_t liuqin_dp_rate_to_qmp_vco_div(LiuqinDpLinkRate rate)
{
    /* Exact QSERDES_V6_DP_PHY_VCO_DIV table (phy-qcom-qmp-combo.c:2932-2948). */
    switch (rate) {
    case LIUQIN_DP_RATE_RBR:  return 0x1u;
    case LIUQIN_DP_RATE_HBR:  return 0x1u;
    case LIUQIN_DP_RATE_HBR2: return 0x2u;
    case LIUQIN_DP_RATE_HBR3: return 0x0u;
    default:                  return 0x1u;
    }
}

static void populate_dp_link_cfg(const LiuqinDpVideoMode *mode,
                                 LiuqinDpLinkRate rate,
                                 uint8_t lanes,
                                 uint64_t req_kbps,
                                 uint64_t eff_kbps,
                                 LiuqinDpLinkConfig *out_cfg)
{
    memset(out_cfg, 0, sizeof(*out_cfg));
    out_cfg->link_rate = rate;
    out_cfg->dpcd_link_bw = liuqin_dp_rate_to_dpcd(rate);
    out_cfg->lane_count = lanes;
    out_cfg->qmp_vco_div = liuqin_dp_rate_to_qmp_vco_div(rate);
    out_cfg->required_kbps = req_kbps;
    out_cfg->effective_kbps = eff_kbps;
    out_cfg->nvid = 0x8000u;
    out_cfg->mvid = (uint32_t)(((uint64_t)mode->pixel_clock_khz * 0x8000ULL) / (uint64_t)rate);
    out_cfg->tu_size = 64u;
    uint32_t tu_valid = (uint32_t)(((req_kbps * 64ULL) + eff_kbps - 1ULL) / eff_kbps);
    if (tu_valid == 0u) {
        tu_valid = 1u;
    }
    if (tu_valid > 64u) {
        tu_valid = 64u;
    }
    out_cfg->tu_valid_symbols = tu_valid;
}

int liuqin_dp_select_link_config(const LiuqinDpVideoMode *mode,
                                 uint8_t max_phy_lanes,
                                 uint8_t sink_max_lanes,
                                 LiuqinDpLinkRate sink_max_rate,
                                 LiuqinDpLinkConfig *out_cfg)
{
    if (!mode || !out_cfg) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (mode->width == 0u || mode->height == 0u || mode->pixel_clock_khz == 0u ||
        (mode->bpp == 0u && mode->dsc_bpp_x16 == 0u)) {
        return LIUQIN_USB_ERR_INVALID_ARG;
    }

    uint8_t avail_lanes = max_phy_lanes < sink_max_lanes ? max_phy_lanes : sink_max_lanes;
    if (avail_lanes > 4u) {
        avail_lanes = 4u;
    }
    if (avail_lanes == 0u || sink_max_rate == LIUQIN_DP_RATE_NONE) {
        return LIUQIN_USB_ERR_NO_BANDWIDTH;
    }

    const uint64_t req_kbps = liuqin_dp_required_bandwidth_kbps(mode);
    if (req_kbps == 0u) {
        return LIUQIN_USB_ERR_INVALID_ARG;
    }

    static const LiuqinDpLinkRate rates[] = {
        LIUQIN_DP_RATE_RBR,
        LIUQIN_DP_RATE_HBR,
        LIUQIN_DP_RATE_HBR2,
        LIUQIN_DP_RATE_HBR3,
    };
    static const uint8_t lane_choices[] = { 1u, 2u, 4u };

    /* Pick lowest link rate (lowest EMI & power) and fewest lanes that satisfy bandwidth. */
    for (size_t r = 0u; r < (sizeof(rates) / sizeof(rates[0])); ++r) {
        if (rates[r] > sink_max_rate) {
            break;
        }
        for (size_t l = 0u; l < (sizeof(lane_choices) / sizeof(lane_choices[0])); ++l) {
            if (lane_choices[l] > avail_lanes) {
                break;
            }
            const uint64_t eff_kbps = liuqin_dp_effective_bandwidth_kbps(rates[r], lane_choices[l]);
            if (eff_kbps >= req_kbps) {
                populate_dp_link_cfg(mode, rates[r], lane_choices[l], req_kbps, eff_kbps, out_cfg);
                return LIUQIN_USB_OK;
            }
        }
    }

    return LIUQIN_USB_ERR_NO_BANDWIDTH;
}

int liuqin_dp_link_train_step_down(const LiuqinDpLinkConfig *current_cfg,
                                   uint64_t min_required_kbps,
                                   LiuqinDpLinkConfig *out_next_cfg)
{
    if (!current_cfg || !out_next_cfg) {
        return LIUQIN_USB_ERR_NULL;
    }

    LiuqinDpLinkRate next_rate = LIUQIN_DP_RATE_NONE;
    switch (current_cfg->link_rate) {
    case LIUQIN_DP_RATE_HBR3: next_rate = LIUQIN_DP_RATE_HBR2; break;
    case LIUQIN_DP_RATE_HBR2: next_rate = LIUQIN_DP_RATE_HBR;  break;
    case LIUQIN_DP_RATE_HBR:  next_rate = LIUQIN_DP_RATE_RBR;  break;
    default:                  return LIUQIN_USB_ERR_NO_BANDWIDTH;
    }

    const uint64_t eff_kbps = liuqin_dp_effective_bandwidth_kbps(next_rate, current_cfg->lane_count);
    if (eff_kbps == 0u || eff_kbps < min_required_kbps) {
        return LIUQIN_USB_ERR_NO_BANDWIDTH;
    }

    *out_next_cfg = *current_cfg;
    out_next_cfg->link_rate = next_rate;
    out_next_cfg->dpcd_link_bw = liuqin_dp_rate_to_dpcd(next_rate);
    out_next_cfg->qmp_vco_div = liuqin_dp_rate_to_qmp_vco_div(next_rate);
    out_next_cfg->effective_kbps = eff_kbps;
    if (current_cfg->nvid > 0u && current_cfg->link_rate > 0u) {
        /* Scale MVID proportionally to the stepped-down symbol clock. */
        out_next_cfg->mvid = (uint32_t)(((uint64_t)current_cfg->mvid *
                                         (uint64_t)current_cfg->link_rate) /
                                        (uint64_t)next_rate);
    }
    uint32_t tu_valid = (uint32_t)(((out_next_cfg->required_kbps * 64ULL) + eff_kbps - 1ULL) / eff_kbps);
    if (tu_valid == 0u) {
        tu_valid = 1u;
    }
    if (tu_valid > 64u) {
        tu_valid = 64u;
    }
    out_next_cfg->tu_valid_symbols = tu_valid;
    return LIUQIN_USB_OK;
}

/* =========================================================================
 * SM8475 DWC3 + QMP Combo PHY + MDSS DP Lane-Split & Role-Switch Sequencer
 * ========================================================================= */

LiuqinUsbCTopology liuqin_usbc_resolve_topology(const LiuqinAltmodeEvent *alt_evt,
                                                const LiuqinUcsiConnectorStatus *ucsi_status)
{
    if (ucsi_status && ucsi_status->audio_accessory) {
        return LIUQIN_USBC_TOPO_AUDIO_ACCESSORY;
    }
    if (alt_evt && alt_evt->is_dp && !alt_evt->safe_mode) {
        switch (alt_evt->dp_pin) {
        case LIUQIN_DP_PIN_C:
        case LIUQIN_DP_PIN_E:
        case LIUQIN_DP_PIN_A:
            return LIUQIN_USBC_TOPO_DP_4LANE;
        case LIUQIN_DP_PIN_D:
        case LIUQIN_DP_PIN_F:
        case LIUQIN_DP_PIN_B:
            return LIUQIN_USBC_TOPO_COMBO_PIN_D;
        default:
            break;
        }
    }
    if (ucsi_status && !ucsi_status->connected) {
        return LIUQIN_USBC_TOPO_DISCONNECTED;
    }
    if (alt_evt && alt_evt->orientation == LIUQIN_TYPEC_ORIENTATION_NONE &&
        (!ucsi_status || !ucsi_status->connected)) {
        return LIUQIN_USBC_TOPO_DISCONNECTED;
    }
    return LIUQIN_USBC_TOPO_USB_ONLY;
}

static void topology_lane_split(LiuqinUsbCTopology topo, uint8_t *usb3_lanes, uint8_t *dp_lanes)
{
    switch (topo) {
    case LIUQIN_USBC_TOPO_USB_ONLY:
        *usb3_lanes = 4u;
        *dp_lanes = 0u;
        break;
    case LIUQIN_USBC_TOPO_COMBO_PIN_D:
        *usb3_lanes = 2u;
        *dp_lanes = 2u;
        break;
    case LIUQIN_USBC_TOPO_DP_4LANE:
        *usb3_lanes = 0u;
        *dp_lanes = 4u;
        break;
    case LIUQIN_USBC_TOPO_AUDIO_ACCESSORY:
    case LIUQIN_USBC_TOPO_DISCONNECTED:
    default:
        *usb3_lanes = 0u;
        *dp_lanes = 0u;
        break;
    }
}

static LiuqinFsa4480Mode fsa_mode_for_topology(LiuqinUsbCTopology topo)
{
    switch (topo) {
    case LIUQIN_USBC_TOPO_DP_4LANE:        return LIUQIN_FSA4480_MODE_DP_ONLY;
    case LIUQIN_USBC_TOPO_COMBO_PIN_D:     return LIUQIN_FSA4480_MODE_DP_AND_USB;
    case LIUQIN_USBC_TOPO_AUDIO_ACCESSORY: return LIUQIN_FSA4480_MODE_AUDIO_ACCESSORY;
    case LIUQIN_USBC_TOPO_USB_ONLY:
    case LIUQIN_USBC_TOPO_DISCONNECTED:
    default:                               return LIUQIN_FSA4480_MODE_SAFE_USB;
    }
}

static void seq_teardown_dp(LiuqinUsbDpSequencer *seq)
{
    if (seq->dp_mainlink_active) {
        mmio_wr(&seq->dp_io, LIUQIN_DP_REG_STATE_CTRL, LIUQIN_DP_STATE_CTRL_PUSH_IDLE);
        mmio_wr(&seq->dp_io, LIUQIN_DP_REG_MAINLINK_CTRL, 0u);
        seq->dp_mainlink_active = false;
    }
    if (seq->dp_phy_powered) {
        mmio_wr(&seq->dp_io, LIUQIN_DP_REG_AUX_CTRL, 0u);
        mmio_wr(&seq->qmp_io, LIUQIN_QMP_DP_PHY_PD_CTL, 0u);
        seq->dp_phy_powered = false;
    }
    memset(&seq->active_dp_link, 0, sizeof(seq->active_dp_link));
}

static void seq_teardown_usb3(LiuqinUsbDpSequencer *seq)
{
    mmio_setbits(&seq->qmp_io, LIUQIN_QMP_PCS_SW_RESET, 1u);
    mmio_wr(&seq->qmp_io, LIUQIN_QMP_PCS_POWER_DOWN_CONTROL, 0u);
    mmio_setbits(&seq->dwc3_io, LIUQIN_DWC3_REG_GUSB3PIPECTL0,
                 LIUQIN_DWC3_GUSB3PIPECTL_PHYSOFTRST);
}

static void seq_program_dwc3_role(LiuqinUsbDpSequencer *seq, LiuqinUsbDataRole role)
{
    const LiuqinUsbDataRole effective =
        (role == LIUQIN_USB_ROLE_NONE && seq->default_role_host)
            ? LIUQIN_USB_ROLE_HOST
            : role;

    /* QSCRATCH VBUS override: asserted in DEVICE mode, cleared in HOST/NONE (dwc3-qcom.c:125). */
    if (effective == LIUQIN_USB_ROLE_DEVICE) {
        mmio_setbits(&seq->qscratch_io, LIUQIN_QSCRATCH_REG_SS_PHY_CTRL,
                     LIUQIN_QSCRATCH_LANE0_PWR_PRESENT);
        mmio_setbits(&seq->qscratch_io, LIUQIN_QSCRATCH_REG_HS_PHY_CTRL,
                     LIUQIN_QSCRATCH_UTMI_OTG_VBUS_VALID | LIUQIN_QSCRATCH_SW_SESSVLD_SEL);
    } else {
        mmio_clrbits(&seq->qscratch_io, LIUQIN_QSCRATCH_REG_SS_PHY_CTRL,
                     LIUQIN_QSCRATCH_LANE0_PWR_PRESENT);
        mmio_clrbits(&seq->qscratch_io, LIUQIN_QSCRATCH_REG_HS_PHY_CTRL,
                     LIUQIN_QSCRATCH_UTMI_OTG_VBUS_VALID | LIUQIN_QSCRATCH_SW_SESSVLD_SEL);
    }

    uint32_t prtcap = LIUQIN_DWC3_GCTL_PRTCAP_HOST;
    if (effective == LIUQIN_USB_ROLE_DEVICE) {
        prtcap = LIUQIN_DWC3_GCTL_PRTCAP_DEVICE;
    } else if (effective == LIUQIN_USB_ROLE_NONE) {
        prtcap = LIUQIN_DWC3_GCTL_PRTCAP_OTG;
    }

    uint32_t gctl = mmio_rd(&seq->dwc3_io, LIUQIN_DWC3_REG_GCTL);
    gctl &= ~LIUQIN_DWC3_GCTL_PRTCAP_MASK;
    gctl |= (prtcap << LIUQIN_DWC3_GCTL_PRTCAP_SHIFT);
    mmio_wr(&seq->dwc3_io, LIUQIN_DWC3_REG_GCTL, gctl);

    /* Release PHY soft resets once role & QMP mux are settled. */
    mmio_clrbits(&seq->dwc3_io, LIUQIN_DWC3_REG_GUSB2PHYCFG0,
                 LIUQIN_DWC3_GUSB2PHYCFG_PHYSOFTRST);
    mmio_clrbits(&seq->dwc3_io, LIUQIN_DWC3_REG_GUSB3PIPECTL0,
                 LIUQIN_DWC3_GUSB3PIPECTL_PHYSOFTRST);
}

static void seq_program_qmp_combo(LiuqinUsbDpSequencer *seq,
                                  uint8_t usb3_lanes,
                                  uint8_t dp_lanes,
                                  LiuqinTypeCOrientation orient)
{
    /*
     * Honor liuqin unplug quirk (pmic_glink_altmode.c:303-313, phy-qcom-qmp-combo.c:4060):
     * Preserve latched orientation on ORIENTATION_NONE so we do not power-cycle COM
     * underneath a running xHCI on cable disconnect.
     */
    if (orient != LIUQIN_TYPEC_ORIENTATION_NONE) {
        seq->qmp_latched_orientation = orient;
    }
    const bool reverse = (seq->qmp_latched_orientation == LIUQIN_TYPEC_ORIENTATION_REVERSE);

    uint32_t phy_mode = 0u;
    if (usb3_lanes > 0u) {
        phy_mode |= LIUQIN_QMP_MODE_USB3;
    }
    if (dp_lanes > 0u) {
        phy_mode |= LIUQIN_QMP_MODE_DP;
    }

    if (phy_mode == 0u) {
        return;
    }

    mmio_setbits(&seq->qmp_io, LIUQIN_QMP_DP_COM_POWER_DOWN_CTRL, LIUQIN_QMP_COM_SW_PWRDN_BIT);
    mmio_setbits(&seq->qmp_io, LIUQIN_QMP_DP_COM_RESET_OVRD_CTRL,
                 LIUQIN_QMP_RST_SW_DPPHY_RESET_MUX | LIUQIN_QMP_RST_SW_DPPHY_RESET |
                 LIUQIN_QMP_RST_SW_USB3PHY_RESET_MUX | LIUQIN_QMP_RST_SW_USB3PHY_RESET);

    uint32_t typec_ctrl = LIUQIN_QMP_TYPEC_SW_PORTSELECT_MUX;
    if (reverse) {
        typec_ctrl |= LIUQIN_QMP_TYPEC_SW_PORTSELECT_VAL;
    }
    mmio_wr(&seq->qmp_io, LIUQIN_QMP_DP_COM_TYPEC_CTRL, typec_ctrl);
    mmio_wr(&seq->qmp_io, LIUQIN_QMP_DP_COM_PHY_MODE_CTRL, phy_mode);

    /* Deassert both soft resets, then hold DP PHY reset deasserted under SW MUX
     * (liuqin 4nm PHY quirk: phy-qcom-qmp-combo.c:3317). */
    mmio_clrbits(&seq->qmp_io, LIUQIN_QMP_DP_COM_RESET_OVRD_CTRL,
                 LIUQIN_QMP_RST_SW_DPPHY_RESET_MUX | LIUQIN_QMP_RST_SW_DPPHY_RESET |
                 LIUQIN_QMP_RST_SW_USB3PHY_RESET_MUX | LIUQIN_QMP_RST_SW_USB3PHY_RESET);
    if (dp_lanes > 0u) {
        mmio_setbits(&seq->qmp_io, LIUQIN_QMP_DP_COM_RESET_OVRD_CTRL,
                     LIUQIN_QMP_RST_SW_DPPHY_RESET_MUX);
    }

    mmio_clrbits(&seq->qmp_io, LIUQIN_QMP_DP_COM_SWI_CTRL, 0x03u);
    mmio_clrbits(&seq->qmp_io, LIUQIN_QMP_DP_COM_SW_RESET, LIUQIN_QMP_COM_SW_RESET_BIT);

    if (usb3_lanes > 0u) {
        mmio_wr(&seq->qmp_io, LIUQIN_QMP_PCS_POWER_DOWN_CONTROL, 1u);
        mmio_clrbits(&seq->qmp_io, LIUQIN_QMP_PCS_SW_RESET, 1u);
        mmio_wr(&seq->qmp_io, LIUQIN_QMP_PCS_START_CONTROL, 0x03u);
    }

    if (dp_lanes > 0u) {
        /* Exact lane power-up bitmask (phy-qcom-qmp-combo.c:2907-2920). */
        uint32_t pd_ctl = LIUQIN_DP_PHY_PD_PWRDN | LIUQIN_DP_PHY_PD_AUX_PWRDN |
                          LIUQIN_DP_PHY_PD_PLL_PWRDN | LIUQIN_DP_PHY_PD_CLAMP_EN;
        if (dp_lanes == 4u || reverse) {
            pd_ctl |= LIUQIN_DP_PHY_PD_LANE_0_1_PWRDN;
        }
        if (dp_lanes == 4u || !reverse) {
            pd_ctl |= LIUQIN_DP_PHY_PD_LANE_2_3_PWRDN;
        }
        mmio_wr(&seq->qmp_io, LIUQIN_QMP_DP_PHY_PD_CTL, pd_ctl);
        mmio_wr(&seq->qmp_io, LIUQIN_QMP_DP_PHY_MODE,
                reverse ? LIUQIN_DP_PHY_MODE_REVERSE : LIUQIN_DP_PHY_MODE_NORMAL);
        mmio_wr(&seq->dp_io, LIUQIN_DP_REG_AUX_CTRL, LIUQIN_DP_AUX_CTRL_ENABLE);
        /* Logical-to-physical DP lane map (normal: 0,1,2,3 = 0xe4; reverse: 3,2,1,0 = 0x1b). */
        mmio_wr(&seq->dp_io, LIUQIN_DP_REG_LANE_MAPPING, reverse ? 0x1bu : 0xe4u);
        seq->dp_phy_powered = true;
    }
}

int liuqin_usbdp_seq_init(LiuqinUsbDpSequencer *seq,
                          const GeniIo *i2c5_io,
                          const LiuqinUsbMmioIo *dwc3_io,
                          const LiuqinUsbMmioIo *qscratch_io,
                          const LiuqinUsbMmioIo *qmp_io,
                          const LiuqinUsbMmioIo *dp_io,
                          bool swap_sbu_lanes,
                          bool default_role_host,
                          LiuqinUsbDelayUsFn delay_us,
                          void *delay_ctx)
{
    if (!seq) {
        return LIUQIN_USB_ERR_NULL;
    }
    memset(seq, 0, sizeof(*seq));
    seq->default_role_host = default_role_host;
    seq->delay_us = delay_us;
    seq->delay_ctx = delay_ctx;
    seq->teardown_before_reconfig_ok = true;

    if (dwc3_io)     seq->dwc3_io = *dwc3_io;
    if (qscratch_io) seq->qscratch_io = *qscratch_io;
    if (qmp_io)      seq->qmp_io = *qmp_io;
    if (dp_io)       seq->dp_io = *dp_io;

    if (i2c5_io) {
        if (geni_i2c_prepare(&seq->i2c5, i2c5_io, LIUQIN_FSA4480_I2C_ADDR, NULL) != 0) {
            return LIUQIN_USB_ERR_I2C_PREPARE;
        }
        int rc = liuqin_fsa4480_init(&seq->fsa4480, &seq->i2c5, LIUQIN_FSA4480_I2C_ADDR,
                                     swap_sbu_lanes, delay_us, delay_ctx);
        if (rc != LIUQIN_USB_OK) {
            return rc;
        }
        rc = liuqin_eusb2_init(&seq->eusb2, &seq->i2c5, LIUQIN_NXP_EUSB2_I2C_ADDR,
                               delay_us, delay_ctx);
        if (rc != LIUQIN_USB_OK) {
            return rc;
        }
        seq->has_i2c5 = true;
    }

    seq->topology = LIUQIN_USBC_TOPO_DISCONNECTED;
    seq->orientation = LIUQIN_TYPEC_ORIENTATION_NONE;
    seq->qmp_latched_orientation = LIUQIN_TYPEC_ORIENTATION_NORMAL;
    seq->usb_role = default_role_host ? LIUQIN_USB_ROLE_HOST : LIUQIN_USB_ROLE_NONE;

    /* Apply initial default USB role tuning if host mode is default on liuqin. */
    if (seq->has_i2c5 && seq->usb_role != LIUQIN_USB_ROLE_NONE) {
        const int rc = liuqin_eusb2_set_role(&seq->eusb2, seq->usb_role);
        if (rc != LIUQIN_USB_OK) {
            return rc;
        }
    }
    if (mmio_valid(&seq->dwc3_io) || mmio_valid(&seq->qscratch_io)) {
        seq_program_dwc3_role(seq, seq->usb_role);
    }

    seq->initialized = true;
    return LIUQIN_USB_OK;
}

int liuqin_usbdp_seq_apply(LiuqinUsbDpSequencer *seq,
                           LiuqinUsbCTopology target_topology,
                           LiuqinTypeCOrientation target_orientation,
                           LiuqinUsbDataRole target_usb_role,
                           bool hpd_high)
{
    if (!seq) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (!seq->initialized) {
        return LIUQIN_USB_ERR_UNINIT;
    }

    uint8_t next_usb3_lanes = 0u;
    uint8_t next_dp_lanes = 0u;
    topology_lane_split(target_topology, &next_usb3_lanes, &next_dp_lanes);

    const LiuqinUsbDataRole effective_role =
        (target_usb_role == LIUQIN_USB_ROLE_NONE && seq->default_role_host &&
         target_topology != LIUQIN_USBC_TOPO_AUDIO_ACCESSORY)
            ? LIUQIN_USB_ROLE_HOST
            : target_usb_role;

    const bool topo_changed = (target_topology != seq->topology);
    const bool orient_changed = (target_orientation != LIUQIN_TYPEC_ORIENTATION_NONE &&
                                 target_orientation != seq->orientation);
    const bool role_changed = (effective_role != seq->usb_role);
    const bool hpd_changed = (hpd_high != seq->hpd_high);

    /*
     * Verified liuqin HPD-IRQ stability guard (pmic_glink_altmode.c:265-275):
     * Repeated HPD-IRQ notifications with unchanged topology/orientation/role/HPD
     * must not reset the FSA4480 SBU switch, QMP COM block, or DWC3 controller.
     */
    if (!topo_changed && !orient_changed && !role_changed && !hpd_changed) {
        return LIUQIN_USB_OK;
    }

    const bool need_dp_teardown =
        (seq->dp_mainlink_active || seq->dp_phy_powered) &&
        (topo_changed || orient_changed || next_dp_lanes == 0u || !hpd_high);
    const bool need_usb3_teardown =
        (seq->usb3_lanes > 0u) &&
        (next_usb3_lanes != seq->usb3_lanes || orient_changed || role_changed);
    const bool need_phy_reconfig =
        topo_changed || orient_changed || (next_dp_lanes > 0u && !seq->dp_phy_powered);

    /* Phase 1: Strict teardown BEFORE any mux/PHY/role reconfiguration. */
    if (need_dp_teardown || need_usb3_teardown) {
        if (need_dp_teardown) {
            seq_teardown_dp(seq);
        }
        if (need_usb3_teardown) {
            seq_teardown_usb3(seq);
        }
        seq->teardown_count++;
    }

    /* Phase 2: Reconfigure I2C5 FSA4480 SBU/Audio mux & NXP eUSB2 repeater. */
    if (seq->has_i2c5) {
        const LiuqinFsa4480Mode target_fsa = fsa_mode_for_topology(target_topology);
        if (topo_changed || orient_changed || seq->fsa4480.mode != target_fsa) {
            const int rc = liuqin_fsa4480_set_route(&seq->fsa4480, target_fsa, target_orientation);
            if (rc != LIUQIN_USB_OK) {
                return rc;
            }
        }
        if (effective_role != seq->eusb2.tuned_role) {
            const int erc = liuqin_eusb2_set_role(&seq->eusb2, effective_role);
            if (erc != LIUQIN_USB_OK) {
                return erc;
            }
        }
    }

    /* Phase 3: Reconfigure QMP Combo PHY lane split & DWC3 role. */
    if (need_phy_reconfig) {
        seq_program_qmp_combo(seq, next_usb3_lanes, next_dp_lanes, target_orientation);
    }
    if (role_changed || need_usb3_teardown || topo_changed) {
        seq_program_dwc3_role(seq, effective_role);
    }

    if (hpd_changed) {
        seq->hpd_edge_count++;
    }
    if (role_changed) {
        seq->role_switch_count++;
    }

    seq->topology = target_topology;
    seq->orientation = target_orientation;
    seq->usb_role = effective_role;
    seq->usb3_lanes = next_usb3_lanes;
    seq->dp_lanes = next_dp_lanes;
    seq->hpd_high = hpd_high;
    seq->reconfig_count++;
    seq->teardown_before_reconfig_ok = true;

    return LIUQIN_USB_OK;
}

int liuqin_usbdp_seq_configure_dp_mode(LiuqinUsbDpSequencer *seq,
                                       const LiuqinDpVideoMode *mode,
                                       uint8_t sink_max_lanes,
                                       LiuqinDpLinkRate sink_max_rate,
                                       LiuqinDpLinkConfig *out_cfg)
{
    if (!seq || !mode) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (!seq->initialized) {
        return LIUQIN_USB_ERR_UNINIT;
    }
    if (seq->dp_lanes == 0u || !seq->hpd_high || !seq->dp_phy_powered) {
        return LIUQIN_USB_ERR_BAD_STATE;
    }

    LiuqinDpLinkConfig cfg;
    const int rc = liuqin_dp_select_link_config(mode, seq->dp_lanes, sink_max_lanes,
                                                sink_max_rate, &cfg);
    if (rc != LIUQIN_USB_OK) {
        return rc;
    }

    /* Tear down previous mainlink cleanly before retraining to a new mode. */
    if (seq->dp_mainlink_active) {
        mmio_wr(&seq->dp_io, LIUQIN_DP_REG_STATE_CTRL, LIUQIN_DP_STATE_CTRL_PUSH_IDLE);
        mmio_wr(&seq->dp_io, LIUQIN_DP_REG_MAINLINK_CTRL, 0u);
        seq->dp_mainlink_active = false;
        seq->teardown_count++;
    }

    /* Program QMP DP VCO divider & MDSS DP configuration + mainlink enable. */
    mmio_wr(&seq->qmp_io, LIUQIN_QMP_DP_PHY_VCO_DIV, cfg.qmp_vco_div);
    const uint32_t lane_field = (uint32_t)(cfg.lane_count - 1u) << 4;
    const uint32_t dp_cfg_reg = lane_field | (1u << 6) | (1u << 0); /* enhanced framing + sync clk */
    mmio_wr(&seq->dp_io, LIUQIN_DP_REG_CONFIGURATION_CTRL, dp_cfg_reg);
    mmio_wr(&seq->dp_io, LIUQIN_DP_REG_MAINLINK_CTRL, LIUQIN_DP_MAINLINK_CTRL_ENABLE);
    mmio_wr(&seq->dp_io, LIUQIN_DP_REG_STATE_CTRL, LIUQIN_DP_STATE_CTRL_SEND_VIDEO);

    seq->active_dp_link = cfg;
    seq->dp_mainlink_active = true;
    if (out_cfg) {
        *out_cfg = cfg;
    }
    return LIUQIN_USB_OK;
}

int liuqin_usbdp_seq_handle_altmode(LiuqinUsbDpSequencer *seq,
                                    const LiuqinAltmodeEvent *evt,
                                    LiuqinUsbDataRole usb_role)
{
    if (!seq || !evt) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (!seq->initialized) {
        return LIUQIN_USB_ERR_UNINIT;
    }
    if (evt->kind != LIUQIN_ALTMODE_EVT_NOTIFY) {
        return LIUQIN_USB_OK;
    }

    seq->dp_pin = evt->dp_pin;
    const LiuqinUsbCTopology target_topo = liuqin_usbc_resolve_topology(evt, NULL);
    return liuqin_usbdp_seq_apply(seq, target_topo, evt->orientation, usb_role, evt->dp_connected);
}

int liuqin_usbdp_seq_disconnect(LiuqinUsbDpSequencer *seq)
{
    if (!seq) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (!seq->initialized) {
        return LIUQIN_USB_ERR_UNINIT;
    }

    seq->dp_pin = LIUQIN_DP_PIN_NONE;
    int rc = liuqin_usbdp_seq_apply(seq, LIUQIN_USBC_TOPO_DISCONNECTED,
                                    LIUQIN_TYPEC_ORIENTATION_NONE,
                                    LIUQIN_USB_ROLE_NONE, false);
    if (rc != LIUQIN_USB_OK) {
        return rc;
    }
    if (seq->has_i2c5) {
        rc = liuqin_fsa4480_reset(&seq->fsa4480);
        if (rc != LIUQIN_USB_OK) {
            return rc;
        }
    }
    return LIUQIN_USB_OK;
}
