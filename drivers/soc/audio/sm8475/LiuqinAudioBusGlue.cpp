// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / cape) Phase 2 Register-Level Bus Glue.
//
// Wires:
//   - QcomIpcc       (SM8475 MPROC IPCC @ 0x0ED18000, size 0x1000, GIC_SPI 229)
//   - QcomSmem       (SM8475 SMEM v12 @ 0x80900000, size 0x200000, items 478/479/480)
//   - QcomGlinkSmem  (APPS <-> ADSP circular-FIFO GLINK edge: "adsp_apps", "PMIC_RTR_ADSP_APPS")
//   - GeniI2c + LiuqinCs35l41Bus (i2c15@0x00880000 TL=0x43/TR=0x40, i2c17@0x00888000 BR=0x40/BL=0x41)
//
// Compiles cleanly under arm64e-apple-ios27.0 (-mkernel -Werror) using ONLY standard
// XNU Kernel.framework headers, and under freestanding C++17 host test harnesses.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#if defined(__has_include)
#if __has_include("QcomIpcc.h")
#include "QcomIpcc.h"
#else
#include "../../../common/ipc/QcomIpcc.h"
#endif
#if __has_include("QcomSmem.h")
#include "QcomSmem.h"
#else
#include "../../../common/ipc/QcomSmem.h"
#endif
#if __has_include("QcomGlinkSmem.h")
#include "QcomGlinkSmem.h"
#else
#include "../../../common/ipc/QcomGlinkSmem.h"
#endif
#if __has_include("LiuqinPmicGlink.h")
#include "LiuqinPmicGlink.h"
#else
#include "../../power/sm8475/LiuqinPmicGlink.h"
#endif
#else
#include "QcomIpcc.h"
#include "QcomSmem.h"
#include "QcomGlinkSmem.h"
#include "LiuqinPmicGlink.h"
#endif

#include "LiuqinAudioReach.h"
#include "LiuqinCs35l41Bus.h"
}

#ifdef KERNEL

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>

extern "C" {
void thread_set_thread_name(thread_t th, const char *name);
int liuqin_power_manager_feed_glink(const uint8_t *frame, size_t len,
                                    LiuqinPmicParsedEvent *event_out) __attribute__((weak_import));
}

namespace {

constexpr size_t kGccMapBytes   = 0x00070000u;
constexpr size_t kI2cSeMapBytes = 0x00004000u;

/* Verified SM8450/SM8475 400 kHz Fast-Mode GENI I2C timing from 19.2 MHz XO
 * (drivers/i2c/busses/i2c-qcom-geni.c: geni_i2c_clk_map_19p2mhz). */
constexpr uint32_t kGeni400kClkCfg      = (2u << 4) | 1u;
constexpr uint32_t kGeni400kSclCounters = (5u << 20) | (11u << 10) | 22u;

struct MmioRegion {
    IOMemoryMap *map = nullptr;
    uintptr_t va = 0u;

    bool mapRange(uint64_t phys, size_t bytes) {
        if (va != 0u) return true;
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, bytes);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mem) mem->release();
        va = map ? map->getVirtualAddress() : 0u;
        return va != 0u;
    }
};

uint32_t mmioRead32(void *ctx, uint32_t off)
{
    const uintptr_t base = reinterpret_cast<uintptr_t>(ctx);
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

void mmioWrite32(void *ctx, uint32_t off, uint32_t val)
{
    const uintptr_t base = reinterpret_cast<uintptr_t>(ctx);
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

void kernelDelayUs(void *, uint32_t us)
{
    if (us > 0u) {
        IODelay(us);
    }
}

void setNumberProp(IORegistryEntry *entry, const char *key, uint64_t value, unsigned bits)
{
    if (!entry || !key) return;
    if (OSNumber *num = OSNumber::withNumber(value, bits)) {
        entry->setProperty(key, num);
        num->release();
    }
}

struct AudioBusState {
    IOLock *lock = nullptr;
    IOService *service = nullptr;

    MmioRegion gcc{};
    MmioRegion ipccMmio{};
    MmioRegion smemMmio{};
    MmioRegion i2c15Mmio{};
    MmioRegion i2c17Mmio{};

    QcomIpcc ipcc{};
    QcomSmemRegion smem{};
    QcomSmemGlinkXprt glinkXprt{};
    QcomGlinkIpccKick ipccKick{};
    QcomGlinkSmem glink{};
    LiuqinCs35l41Bus cs35Bus{};
    LiuqinSpfStream gprStream{};

    int gprChannel = -1;
    int pmicChannel = -1;

    uint32_t pending = 0u;
    uint32_t gprRxFrames = 0u;
    uint32_t pmicRxFrames = 0u;
    bool ipccReady = false;
    bool glinkReady = false;
    bool ampsReady = false;
};

AudioBusState *gAudioBus = nullptr;
uint32_t gAudioBusStarted = 0u;

void onGlinkRx(void *ctx, int handle, const char *name, const uint8_t *data, size_t len)
{
    AudioBusState *st = reinterpret_cast<AudioBusState *>(ctx);
    if (!st || !name || !data || len == 0u) return;

    if (handle == st->pmicChannel || strcmp(name, QCOM_GLINK_CHAN_PMIC_ADSP) == 0) {
        st->pmicRxFrames++;
        if (liuqin_power_manager_feed_glink != nullptr) {
            (void)liuqin_power_manager_feed_glink(data, len, nullptr);
        }
    } else if (handle == st->gprChannel || strcmp(name, QCOM_GLINK_CHAN_ADSP_AUDIO_GPR) == 0) {
        st->gprRxFrames++;
        (void)liuqin_spf_handle_response(&st->gprStream, data, len);
    }
}

void onGlinkEvent(void *ctx, QcomGlinkEventKind kind, int handle, const char *name, uint32_t)
{
    AudioBusState *st = reinterpret_cast<AudioBusState *>(ctx);
    if (!st) return;

    if (kind == QCOM_GLINK_EVT_LINK_UP) {
        (void)qcom_glink_smem_open_channel(&st->glink, QCOM_GLINK_CHAN_ADSP_AUDIO_GPR,
                                           onGlinkRx, st, &st->gprChannel);
        (void)qcom_glink_smem_open_channel(&st->glink, QCOM_GLINK_CHAN_PMIC_ADSP,
                                           onGlinkRx, st, &st->pmicChannel);
    } else if (kind == QCOM_GLINK_EVT_REMOTE_OPEN && name != nullptr) {
        if (strcmp(name, QCOM_GLINK_CHAN_ADSP_AUDIO_GPR) == 0) {
            (void)qcom_glink_smem_open_channel(&st->glink, name, onGlinkRx, st, &st->gprChannel);
        } else if (strcmp(name, QCOM_GLINK_CHAN_PMIC_ADSP) == 0) {
            (void)qcom_glink_smem_open_channel(&st->glink, name, onGlinkRx, st, &st->pmicChannel);
        }
    } else if (kind == QCOM_GLINK_EVT_CHANNEL_OPEN && handle >= 0 && name != nullptr) {
        for (unsigned i = 0u; i < QCOM_GLINK_MAX_LOCAL_INTENTS; ++i) {
            (void)qcom_glink_smem_queue_rx_intent(&st->glink, handle,
                                                  QCOM_GLINK_INTENT_BUF_SIZE, true, nullptr);
        }
    }
}

bool prepareQup2ClocksAndGeni(uintptr_t gccVa, uintptr_t seVa, uint32_t voteBit, uint32_t haltOff)
{
    if (!gccVa || !seVa) return false;
    const uint32_t voteMask = LIUQIN_GCC_WRAP2_COMMON_BITS | voteBit;
    uint32_t cur = mmioRead32(reinterpret_cast<void *>(gccVa), LIUQIN_GCC_VOTE2_OFF);
    if ((cur & voteMask) != voteMask) {
        mmioWrite32(reinterpret_cast<void *>(gccVa), LIUQIN_GCC_VOTE2_OFF, cur | voteMask);
    }

    const uint32_t halt = mmioRead32(reinterpret_cast<void *>(gccVa), haltOff);
    if ((halt & 2u) == 0u) {
        for (unsigned tries = 0u; tries < 2000u; ++tries) {
            if ((mmioRead32(reinterpret_cast<void *>(gccVa), haltOff) & (1u << 31)) == 0u) {
                break;
            }
            IODelay(10u);
        }
    }

    /* Preserve bootloader GENI timing if active; otherwise initialize FIFO mode at 400 kHz. */
    if ((mmioRead32(reinterpret_cast<void *>(seVa), GENI_CLK_CFG) & 1u) == 0u) {
        const GeniIo io = { mmioRead32, mmioWrite32, reinterpret_cast<void *>(seVa) };
        geni_i2c_se_init(&io);
        mmioWrite32(reinterpret_cast<void *>(seVa), GENI_CLK_SEL, 0u);
        mmioWrite32(reinterpret_cast<void *>(seVa), GENI_CLK_CFG, kGeni400kClkCfg);
        mmioWrite32(reinterpret_cast<void *>(seVa), GENI_SCL_COUNTERS, kGeni400kSclCounters);
    }
    return true;
}

bool publishBusService(AudioBusState *st)
{
    if (!st || st->service) return st && st->service != nullptr;
    IOService *svc = new IOService;
    if (!svc || !svc->init()) {
        if (svc) svc->release();
        return false;
    }
    svc->setName("liuqin-audio-bus");
    svc->setProperty("compatible", "xiaomi,liuqin-sm8475-bus");
    svc->setProperty("ipcc-ready", st->ipccReady ? kOSBooleanTrue : kOSBooleanFalse);
    svc->setProperty("glink-ready", st->glinkReady ? kOSBooleanTrue : kOSBooleanFalse);
    svc->setProperty("cs35l41-ready", st->ampsReady ? kOSBooleanTrue : kOSBooleanFalse);
    setNumberProp(svc, "ipcc-base", QCOM_IPCC_SM8475_MPROC_BASE, 64u);
    setNumberProp(svc, "smem-base", QCOM_SMEM_SM8475_PHYS_BASE, 64u);
    setNumberProp(svc, "i2c15-base", LIUQIN_I2C15_BASE, 64u);
    setNumberProp(svc, "i2c17-base", LIUQIN_I2C17_BASE, 64u);

    IOService *platform = IOService::getPlatform();
    if (!platform || !svc->attach(platform)) {
        svc->release();
        return false;
    }
    st->service = svc;
    svc->registerService();
    return true;
}

bool initBusState(AudioBusState *st)
{
    st->lock = IOLockAlloc();
    if (!st->lock) return false;

    const LiuqinAudioFormat pbFmt = {
        LIUQIN_AUDIO_DEFAULT_RATE_HZ, 24u, LIUQIN_CS35L41_AMP_COUNT, LIUQIN_TERT_TDM_SLOT_MASK
    };
    (void)liuqin_spf_stream_init(&st->gprStream, LIUQIN_SPF_ROLE_PLAYBACK_QUAD_TDM, 0x2001u, &pbFmt);

    /* 1. Map & initialize SM8475 IPCC (0x0ED18000, GIC_SPI 229). */
    if (st->ipccMmio.mapRange(QCOM_IPCC_SM8475_MPROC_BASE, QCOM_IPCC_SM8475_MMIO_SIZE)) {
        const QcomIpccIo ipccIo = {
            mmioRead32, mmioWrite32, reinterpret_cast<void *>(st->ipccMmio.va)
        };
        if (qcom_ipcc_init(&st->ipcc, &ipccIo, QCOM_IPCC_SM8475_MPROC_BASE) == QCOM_IPCC_OK) {
            (void)qcom_ipcc_enable_signal(&st->ipcc, QCOM_IPCC_CLIENT_LPASS,
                                          QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP);
            st->ipccReady = true;
        }
    }

    /* 2. Map SMEM v12 (0x80900000 + 2 MiB) & bind APPS <-> ADSP GLINK items 478/479/480. */
    if (st->ipccReady &&
        st->smemMmio.mapRange(QCOM_SMEM_SM8475_PHYS_BASE, QCOM_SMEM_SM8475_SIZE)) {
        if (qcom_smem_init(&st->smem, reinterpret_cast<void *>(st->smemMmio.va),
                           QCOM_SMEM_SM8475_SIZE, QCOM_SMEM_SM8475_PHYS_BASE) == QCOM_SMEM_OK &&
            qcom_smem_find_glink_xprt(&st->smem, QCOM_SMEM_HOST_APPS,
                                      QCOM_SMEM_HOST_ADSP, &st->glinkXprt) == QCOM_SMEM_OK) {
            st->ipccKick.ipcc = &st->ipcc;
            st->ipccKick.client_id = QCOM_IPCC_CLIENT_LPASS;
            st->ipccKick.signal_id = QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP;

            QcomGlinkSmemConfig gcfg{};
            gcfg.role = QCOM_GLINK_ROLE_APPS;
            gcfg.local_features = QCOM_GLINK_FEATURE_INTENT_REUSE;
            gcfg.reset_local_ptrs = true;
            gcfg.kick_fn = qcom_glink_smem_ipcc_kick;
            gcfg.kick_ctx = &st->ipccKick;
            gcfg.default_rx_cb = onGlinkRx;
            gcfg.default_rx_ctx = st;
            gcfg.evt_cb = onGlinkEvent;
            gcfg.evt_ctx = st;

            if (qcom_glink_smem_init(&st->glink, &st->glinkXprt, &gcfg) == QCOM_GLINK_OK) {
                (void)qcom_glink_smem_start(&st->glink);
                st->glinkReady = true;
            }
        }
    }

    /* 3. Map GCC + i2c15 (0x00880000) + i2c17 (0x00888000), probe & configure 4x CS35L41 (MUTED). */
    if (st->gcc.mapRange(LIUQIN_GCC_BASE, kGccMapBytes) &&
        st->i2c15Mmio.mapRange(LIUQIN_I2C15_BASE, kI2cSeMapBytes) &&
        st->i2c17Mmio.mapRange(LIUQIN_I2C17_BASE, kI2cSeMapBytes)) {
        (void)prepareQup2ClocksAndGeni(st->gcc.va, st->i2c15Mmio.va,
                                       LIUQIN_I2C15_GCC_VOTE2_BIT, LIUQIN_I2C15_GCC_HALT_OFF);
        (void)prepareQup2ClocksAndGeni(st->gcc.va, st->i2c17Mmio.va,
                                       LIUQIN_I2C17_GCC_VOTE2_BIT, LIUQIN_I2C17_GCC_HALT_OFF);

        const GeniIo io15 = { mmioRead32, mmioWrite32, reinterpret_cast<void *>(st->i2c15Mmio.va) };
        const GeniIo io17 = { mmioRead32, mmioWrite32, reinterpret_cast<void *>(st->i2c17Mmio.va) };

        if (liuqin_cs35l41_bus_init(&st->cs35Bus, &io15, &io17, kernelDelayUs, nullptr) ==
                LIUQIN_CS35L41_BUS_OK &&
            liuqin_cs35l41_bus_probe_all(&st->cs35Bus) == LIUQIN_CS35L41_BUS_OK &&
            liuqin_cs35l41_bus_configure_all(&st->cs35Bus, LIUQIN_CS35L41_ANALOG_GAIN_UNCAL_MAX) ==
                LIUQIN_CS35L41_BUS_OK) {
            st->ampsReady = true;
        }
    }

    const bool pub = publishBusService(st);
    printf("LQ103 AUDIO_BUS ready ipcc=%u glink=%u cs35l41=%u pub=%u\n",
           st->ipccReady ? 1u : 0u,
           st->glinkReady ? 1u : 0u,
           st->ampsReady ? 1u : 0u,
           pub ? 1u : 0u);
    return true;
}

void busWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "liuqin-audio-bus");
    if (!gAudioBus || !initBusState(gAudioBus)) {
        printf("LQ103 AUDIO_BUS init failed\n");
        thread_terminate(current_thread());
        return;
    }

    for (;;) {
        assert_wait(reinterpret_cast<event_t>(&gAudioBus->pending), THREAD_UNINT);
        if (__atomic_exchange_n(&gAudioBus->pending, 0u, __ATOMIC_ACQ_REL)) {
            clear_wait(current_thread(), THREAD_AWAKENED);
        } else {
            thread_block(THREAD_CONTINUE_NULL);
        }

        IOLockLock(gAudioBus->lock);
        if (gAudioBus->ipccReady) {
            uint16_t cid = 0u;
            uint16_t sid = 0u;
            while (qcom_ipcc_pop_recv(&gAudioBus->ipcc, &cid, &sid, true) == 1) {
                if (cid == QCOM_IPCC_CLIENT_LPASS &&
                    sid == QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP &&
                    gAudioBus->glinkReady) {
                    (void)qcom_glink_smem_poll_rx(&gAudioBus->glink, 32u);
                }
            }
        }
        IOLockUnlock(gAudioBus->lock);
    }
}

} // namespace

extern "C" void liuqin_audio_bus_start(void)
{
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gAudioBusStarted, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }
    uint32_t enableArg = 1u;
    (void)PE_parse_boot_argn("liuqin-audio-bus", &enableArg, sizeof(enableArg));
    if (enableArg == 0u) {
        printf("LQ103 AUDIO_BUS disabled by boot-arg liuqin-audio-bus=0\n");
        return;
    }
    gAudioBus = new AudioBusState;
    if (!gAudioBus) {
        printf("LQ103 AUDIO_BUS oom\n");
        return;
    }
    thread_t th = nullptr;
    if (kernel_thread_start(busWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        printf("LQ103 AUDIO_BUS worker start failed\n");
    }
}

extern "C" int liuqin_audio_bus_poll(void)
{
    if (!gAudioBus || !gAudioBus->lock) return -1;
    IOLockLock(gAudioBus->lock);
    int processed = 0;
    if (gAudioBus->ipccReady) {
        uint16_t cid = 0u;
        uint16_t sid = 0u;
        while (qcom_ipcc_pop_recv(&gAudioBus->ipcc, &cid, &sid, true) == 1) {
            if (gAudioBus->glinkReady) {
                const int n = qcom_glink_smem_poll_rx(&gAudioBus->glink, 32u);
                if (n > 0) processed += n;
            }
        }
    }
    if (gAudioBus->glinkReady) {
        const int n = qcom_glink_smem_poll_rx(&gAudioBus->glink, 32u);
        if (n > 0) processed += n;
    }
    IOLockUnlock(gAudioBus->lock);
    return processed;
}

extern "C" int liuqin_audio_bus_send_gpr(const uint8_t *pkt, size_t len)
{
    if (!gAudioBus || !gAudioBus->lock || !pkt || len == 0u) return -1;
    IOLockLock(gAudioBus->lock);
    const int rc = (gAudioBus->glinkReady && gAudioBus->gprChannel >= 0)
                       ? qcom_glink_smem_send(&gAudioBus->glink, gAudioBus->gprChannel, pkt, len)
                       : QCOM_GLINK_ERR_NOT_OPEN;
    IOLockUnlock(gAudioBus->lock);
    return rc;
}

extern "C" int liuqin_audio_bus_send_pmic(const uint8_t *pkt, size_t len)
{
    if (!gAudioBus || !gAudioBus->lock || !pkt || len == 0u) return -1;
    IOLockLock(gAudioBus->lock);
    const int rc = (gAudioBus->glinkReady && gAudioBus->pmicChannel >= 0)
                       ? qcom_glink_smem_send(&gAudioBus->glink, gAudioBus->pmicChannel, pkt, len)
                       : QCOM_GLINK_ERR_NOT_OPEN;
    IOLockUnlock(gAudioBus->lock);
    return rc;
}

extern "C" int liuqin_audio_bus_set_volume_mdb(int32_t target_mdb, bool muted)
{
    if (!gAudioBus || !gAudioBus->lock) return -1;
    IOLockLock(gAudioBus->lock);
    const int rc = gAudioBus->ampsReady
                       ? liuqin_cs35l41_bus_set_volume_mdb(&gAudioBus->cs35Bus, target_mdb, muted)
                       : LIUQIN_CS35L41_BUS_ERR_NOT_READY;
    IOLockUnlock(gAudioBus->lock);
    return rc;
}

extern "C" int liuqin_audio_bus_emergency_mute(void)
{
    if (!gAudioBus || !gAudioBus->lock) return -1;
    IOLockLock(gAudioBus->lock);
    const int rc = gAudioBus->cs35Bus.initialized
                       ? liuqin_cs35l41_bus_emergency_mute_all(&gAudioBus->cs35Bus)
                       : LIUQIN_CS35L41_BUS_ERR_UNINIT;
    IOLockUnlock(gAudioBus->lock);
    return rc;
}

extern "C" int liuqin_audio_bus_handle_amp_irq(uint32_t amp_idx)
{
    if (!gAudioBus || !gAudioBus->lock) return -1;
    IOLockLock(gAudioBus->lock);
    LiuqinCs35l41IrqReport rep{};
    const int rc = gAudioBus->cs35Bus.initialized
                       ? liuqin_cs35l41_bus_handle_irq(&gAudioBus->cs35Bus, amp_idx, &rep)
                       : LIUQIN_CS35L41_BUS_ERR_UNINIT;
    IOLockUnlock(gAudioBus->lock);
    if (rc == LIUQIN_CS35L41_BUS_OK && rep.critical_fault) {
        printf("LQ103 AUDIO_BUS CS35L41[%u] critical fault=0x%x -> emergency muted\n",
               static_cast<unsigned>(amp_idx), static_cast<unsigned>(rep.fault_flags));
    }
    return rc;
}

#else /* !KERNEL: freestanding C++17 host integration facade */

struct LiuqinAudioBusHostShell {
    QcomIpcc ipcc;
    QcomSmemRegion smem;
    QcomSmemGlinkXprt glinkXprt;
    QcomGlinkIpccKick ipccKick;
    QcomGlinkSmem glink;
    LiuqinCs35l41Bus cs35Bus;
    LiuqinSpfStream gprStream;
    LiuqinPmicBatteryState pmicState;

    int gprChannel;
    int pmicChannel;
    uint32_t gprRxCount;
    uint32_t pmicRxCount;
    int lastGprRc;
    int lastPmicRc;
};

namespace {

void hostGlinkRx(void *ctx, int handle, const char *name, const uint8_t *data, size_t len)
{
    auto *sh = reinterpret_cast<LiuqinAudioBusHostShell *>(ctx);
    if (!sh || !name || !data || len == 0u) return;

    if (handle == sh->pmicChannel || strcmp(name, QCOM_GLINK_CHAN_PMIC_ADSP) == 0) {
        sh->pmicRxCount++;
        sh->lastPmicRc = liuqin_pmic_parse_message(&sh->pmicState, data, len, nullptr);
    } else if (handle == sh->gprChannel || strcmp(name, QCOM_GLINK_CHAN_ADSP_AUDIO_GPR) == 0) {
        sh->gprRxCount++;
        sh->lastGprRc = liuqin_spf_handle_response(&sh->gprStream, data, len);
    }
}

void hostGlinkEvt(void *ctx, QcomGlinkEventKind kind, int handle, const char *name, uint32_t)
{
    auto *sh = reinterpret_cast<LiuqinAudioBusHostShell *>(ctx);
    if (!sh) return;

    if (kind == QCOM_GLINK_EVT_LINK_UP) {
        (void)qcom_glink_smem_open_channel(&sh->glink, QCOM_GLINK_CHAN_ADSP_AUDIO_GPR,
                                           hostGlinkRx, sh, &sh->gprChannel);
        (void)qcom_glink_smem_open_channel(&sh->glink, QCOM_GLINK_CHAN_PMIC_ADSP,
                                           hostGlinkRx, sh, &sh->pmicChannel);
    } else if (kind == QCOM_GLINK_EVT_REMOTE_OPEN && name != nullptr) {
        if (strcmp(name, QCOM_GLINK_CHAN_ADSP_AUDIO_GPR) == 0) {
            (void)qcom_glink_smem_open_channel(&sh->glink, name, hostGlinkRx, sh, &sh->gprChannel);
        } else if (strcmp(name, QCOM_GLINK_CHAN_PMIC_ADSP) == 0) {
            (void)qcom_glink_smem_open_channel(&sh->glink, name, hostGlinkRx, sh, &sh->pmicChannel);
        }
    } else if (kind == QCOM_GLINK_EVT_CHANNEL_OPEN && handle >= 0 && name != nullptr) {
        for (unsigned i = 0u; i < QCOM_GLINK_MAX_LOCAL_INTENTS; ++i) {
            (void)qcom_glink_smem_queue_rx_intent(&sh->glink, handle,
                                                  QCOM_GLINK_INTENT_BUF_SIZE, true, nullptr);
        }
    }
}

} // namespace

extern "C" int liuqin_audio_bus_host_init(
    LiuqinAudioBusHostShell *sh,
    const QcomIpccIo *ipcc_io,
    void *smem_buf,
    size_t smem_size,
    const GeniIo *i2c15_io,
    const GeniIo *i2c17_io
)
{
    if (!sh || !ipcc_io || !smem_buf || !i2c15_io || !i2c17_io) return -1;
    memset(sh, 0, sizeof(*sh));
    sh->gprChannel = -1;
    sh->pmicChannel = -1;

    liuqin_pmic_state_init(&sh->pmicState);
    const LiuqinAudioFormat pbFmt = {
        LIUQIN_AUDIO_DEFAULT_RATE_HZ, 24u, LIUQIN_CS35L41_AMP_COUNT, LIUQIN_TERT_TDM_SLOT_MASK
    };
    if (liuqin_spf_stream_init(&sh->gprStream, LIUQIN_SPF_ROLE_PLAYBACK_QUAD_TDM, 0x2001u, &pbFmt) != 0) {
        return -2;
    }
    if (qcom_ipcc_init(&sh->ipcc, ipcc_io, QCOM_IPCC_SM8475_MPROC_BASE) != QCOM_IPCC_OK) {
        return -3;
    }
    if (qcom_ipcc_enable_signal(&sh->ipcc, QCOM_IPCC_CLIENT_LPASS,
                                QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP) != QCOM_IPCC_OK) {
        return -4;
    }
    if (qcom_smem_init(&sh->smem, smem_buf, smem_size, QCOM_SMEM_SM8475_PHYS_BASE) != QCOM_SMEM_OK) {
        return -5;
    }
    if (qcom_smem_find_glink_xprt(&sh->smem, QCOM_SMEM_HOST_APPS, QCOM_SMEM_HOST_ADSP,
                                  &sh->glinkXprt) != QCOM_SMEM_OK) {
        return -6;
    }

    sh->ipccKick.ipcc = &sh->ipcc;
    sh->ipccKick.client_id = QCOM_IPCC_CLIENT_LPASS;
    sh->ipccKick.signal_id = QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP;

    QcomGlinkSmemConfig gcfg{};
    gcfg.role = QCOM_GLINK_ROLE_APPS;
    gcfg.local_features = QCOM_GLINK_FEATURE_INTENT_REUSE;
    gcfg.reset_local_ptrs = true;
    gcfg.kick_fn = qcom_glink_smem_ipcc_kick;
    gcfg.kick_ctx = &sh->ipccKick;
    gcfg.default_rx_cb = hostGlinkRx;
    gcfg.default_rx_ctx = sh;
    gcfg.evt_cb = hostGlinkEvt;
    gcfg.evt_ctx = sh;

    if (qcom_glink_smem_init(&sh->glink, &sh->glinkXprt, &gcfg) != QCOM_GLINK_OK) {
        return -7;
    }
    if (qcom_glink_smem_start(&sh->glink) != QCOM_GLINK_OK) {
        return -8;
    }
    if (liuqin_cs35l41_bus_init(&sh->cs35Bus, i2c15_io, i2c17_io, nullptr, nullptr) !=
            LIUQIN_CS35L41_BUS_OK) {
        return -9;
    }
    if (liuqin_cs35l41_bus_probe_all(&sh->cs35Bus) != LIUQIN_CS35L41_BUS_OK) {
        return -10;
    }
    if (liuqin_cs35l41_bus_configure_all(&sh->cs35Bus, LIUQIN_CS35L41_ANALOG_GAIN_UNCAL_MAX) !=
            LIUQIN_CS35L41_BUS_OK) {
        return -11;
    }
    return 0;
}

extern "C" int liuqin_audio_bus_host_poll(LiuqinAudioBusHostShell *sh)
{
    if (!sh) return -1;
    uint16_t cid = 0u;
    uint16_t sid = 0u;
    while (qcom_ipcc_pop_recv(&sh->ipcc, &cid, &sid, true) == 1) {
        (void)cid;
        (void)sid;
    }
    return qcom_glink_smem_poll_rx(&sh->glink, 32u);
}

#endif /* KERNEL */
