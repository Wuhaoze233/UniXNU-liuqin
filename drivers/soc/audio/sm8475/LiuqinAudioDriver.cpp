// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / cape) ADSP AudioReach + 4x CS35L41
// Quad Speaker + WCD9380 Microphone XNU kernel driver foundation.
//
// Keeps static __DATA minimal (runtime state heap-allocated on start) so XNU
// standalone __DATA remains well under 0x284000, matching LiuqinBluetooth.cpp
// and LiuqinBacklight.cpp.
//
// Verified hardware topology (sm8475-xiaomi-liuqin.dts + sm8450.dtsi):
//   - ADSP PAS1:       0x03000000, carveout 0x9FD00000 + 0x03100000 (49 MiB)
//   - 4x CS35L41 amps: i2c15 @ 0x00880000 (TL=0x43, TR=0x40),
//                      i2c17 @ 0x00888000 (BR=0x40, BL=0x41), 400 kHz, QUP2 wrap @ 0x008C0000
//   - Tertiary TDM:    TERTIARY_TDM_RX_0, 48 kHz 4x32-bit 24-bit WL (gpio121..124, PRM 0x204)
//   - WCD9380 mic:     reset gpio43, swr1@0x03210000, swr2@0x033B0000, TX_CODEC_DMA_TX_3
//   - QTimer timebase: 19,200,000 Hz (400 ticks/frame @ 48 kHz exact, zero drift)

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
#include <stdint.h>
#include <string.h>

#include "LiuqinCs35l41.h"
#include "LiuqinAudioReach.h"

extern "C" {
void thread_set_thread_name(thread_t th, const char *name);
}

namespace {

constexpr size_t kGccMapBytes     = 0x00070000u;
constexpr size_t kQup2MapBytes    = 0x00002000u;
constexpr size_t kI2cSeMapBytes   = 0x00004000u;
constexpr size_t kTlmmMapBytes    = 0x00080000u; // covers gpios 0..127 (amp rst/irq + TDM 121..124)
constexpr uint32_t kAudioClientPortPlayback = 0x2001u;
constexpr uint32_t kAudioClientPortCapture  = 0x2002u;

struct MmioRegion {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *va = nullptr;
};

struct AudioDriverState {
    IOLock *lock = nullptr;
    IOService *service = nullptr;
    MmioRegion gcc, qup2, i2c15, i2c17, tlmm, adspPas;

    LiuqinCs35l41QuadState amps{};
    LiuqinSpfStream playback{};
    LiuqinSpfStream capture{};
    LiuqinRtAudioPacer playbackPacer{};
    LiuqinRtAudioPacer capturePacer{};

    uint32_t pending = 0u;
    uint32_t rotationDeg = 0u;
    bool mmioReady = false;
    bool enabled = false;
};

AudioDriverState *gAudio = nullptr;
uint32_t gAudioStarted = 0u;

inline uint64_t qtimerHz()
{
    uint64_t hz = 0ULL;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    return hz ? hz : LIUQIN_QTIMER_HZ;
}

bool mapRegion(MmioRegion &r, uint64_t base, size_t bytes)
{
    if (r.va) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(base, bytes);
    r.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    r.va = r.map ? reinterpret_cast<volatile uint32_t *>(r.map->getVirtualAddress()) : nullptr;
    return r.va != nullptr;
}

void setNumberProp(IORegistryEntry *entry, const char *key, uint64_t value, unsigned bits)
{
    if (!entry || !key) return;
    if (OSNumber *num = OSNumber::withNumber(value, bits)) {
        entry->setProperty(key, num);
        num->release();
    }
}

void wakeWorker()
{
    if (!gAudio) return;
    __atomic_store_n(&gAudio->pending, 1u, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(&gAudio->pending));
}

bool publishAudioService(uint64_t hz)
{
    if (!gAudio || gAudio->service) return gAudio && gAudio->service != nullptr;
    IOService *svc = new IOService;
    if (!svc || !svc->init()) {
        if (svc) svc->release();
        return false;
    }
    svc->setName("liuqin-audio");
    svc->setProperty("model", "Xiaomi-Pad-6-Pro");
    svc->setProperty("compatible", "xiaomi,liuqin-audio");
    svc->setProperty("speakers", "4x Cirrus Logic CS35L41 (i2c15:0x43,0x40 i2c17:0x40,0x41)");
    svc->setProperty("microphone", "Qualcomm WCD9380 (swr1/swr2 TX_CODEC_DMA_TX_3)");
    svc->setProperty("transport-playback", "TERTIARY_TDM_RX_0");
    svc->setProperty("transport-capture", "TX_CODEC_DMA_TX_3");
    svc->setProperty("calibrated", gAudio->amps.cal.all_calibrated ? kOSBooleanTrue : kOSBooleanFalse);
    setNumberProp(svc, "adsp-carveout-base", LIUQIN_ADSP_CARVEOUT_BASE, 64u);
    setNumberProp(svc, "adsp-carveout-size", LIUQIN_ADSP_CARVEOUT_SIZE, 32u);
    setNumberProp(svc, "q6apm-smmu-sid", LIUQIN_Q6APM_SMMU_SID, 32u);
    setNumberProp(svc, "qtimer-hz", hz, 64u);
    setNumberProp(svc, "hard-gain-ceiling-mdb", static_cast<uint64_t>(LIUQIN_CS35L41_HARD_MAX_DIG_MDB), 32u);
    setNumberProp(svc, "speaker-rotation-deg", gAudio->rotationDeg, 32u);

    IOService *platform = IOService::getPlatform();
    if (!platform || !svc->attach(platform)) {
        svc->release();
        return false;
    }
    gAudio->service = svc;
    svc->registerService();
    return true;
}

bool initAudioState()
{
    if (!gAudio) return false;
    gAudio->lock = IOLockAlloc();
    if (!gAudio->lock) return false;

    uint32_t rotArg = 0u;
    if (PE_parse_boot_argn("liuqin-audio-rot", &rotArg, sizeof(rotArg))) {
        gAudio->rotationDeg = rotArg;
    }

    liuqin_cs35l41_quad_init(&gAudio->amps);
    gAudio->amps.route = liuqin_cs35l41_route_for_rotation(gAudio->rotationDeg);
    gAudio->rotationDeg = gAudio->amps.route.degrees;

    const LiuqinAudioFormat pbFmt = {
        LIUQIN_AUDIO_DEFAULT_RATE_HZ,
        24u,
        LIUQIN_CS35L41_AMP_COUNT,
        LIUQIN_TERT_TDM_SLOT_MASK,
    };
    const LiuqinAudioFormat capFmt = {
        LIUQIN_AUDIO_DEFAULT_RATE_HZ,
        16u,
        1u,
        LIUQIN_WCD9380_DEFAULT_CH_MASK,
    };
    if (liuqin_spf_stream_init(&gAudio->playback, LIUQIN_SPF_ROLE_PLAYBACK_QUAD_TDM,
                               kAudioClientPortPlayback, &pbFmt) != 0 ||
        liuqin_spf_stream_init(&gAudio->capture, LIUQIN_SPF_ROLE_CAPTURE_WCD9380,
                               kAudioClientPortCapture, &capFmt) != 0) {
        printf("LQ103 AUDIO spf stream init failed\n");
        return false;
    }

    const uint64_t hz = qtimerHz();
    const uint64_t now = mach_absolute_time();
    if (liuqin_rt_pacer_init(&gAudio->playbackPacer, now, hz, LIUQIN_AUDIO_DEFAULT_RATE_HZ,
                             LIUQIN_AUDIO_RING_FRAMES, LIUQIN_AUDIO_PERIOD_10MS_FRAMES,
                             LIUQIN_AUDIO_PERIOD_10MS_FRAMES,
                             LIUQIN_AUDIO_RING_FRAMES - LIUQIN_AUDIO_SAFETY_FRAMES) != 0 ||
        liuqin_rt_pacer_init(&gAudio->capturePacer, now, hz, LIUQIN_AUDIO_DEFAULT_RATE_HZ,
                             LIUQIN_AUDIO_RING_FRAMES, LIUQIN_AUDIO_PERIOD_10MS_FRAMES,
                             LIUQIN_AUDIO_PERIOD_10MS_FRAMES,
                             LIUQIN_AUDIO_RING_FRAMES - LIUQIN_AUDIO_SAFETY_FRAMES) != 0) {
        printf("LQ103 AUDIO RT pacer init failed hz=%llu\n", (unsigned long long)hz);
        return false;
    }

    // Map hardware control blocks read-safe; actual I2C amp unmute remains gated
    // behind ADSP GLINK ready + speaker-protection calibration verification.
    gAudio->mmioReady = mapRegion(gAudio->gcc, LIUQIN_GCC_BASE, kGccMapBytes) &&
                        mapRegion(gAudio->qup2, LIUQIN_QUP2_WRAPPER_BASE, kQup2MapBytes) &&
                        mapRegion(gAudio->i2c15, LIUQIN_I2C15_BASE, kI2cSeMapBytes) &&
                        mapRegion(gAudio->i2c17, LIUQIN_I2C17_BASE, kI2cSeMapBytes) &&
                        mapRegion(gAudio->tlmm, LIUQIN_TLMM_BASE, kTlmmMapBytes) &&
                        mapRegion(gAudio->adspPas, LIUQIN_ADSP_PAS_BASE, LIUQIN_ADSP_PAS_SIZE);

    const bool pub = publishAudioService(hz);
    gAudio->enabled = true;

    // Pre-build an SPF state query packet to confirm zero-allocation GPR framing on boot.
    uint8_t probePkt[LIUQIN_GPR_HEADER_BYTES];
    const int32_t probeLen = liuqin_spf_build_get_state(probePkt, sizeof(probePkt),
                                                        kAudioClientPortPlayback, 1u);
    printf("LQ103 AUDIO ready mmio=%u pub=%u qtimer=%llu probe=%d rot=%u cal=%u ceil_mdb=%d\n",
           gAudio->mmioReady ? 1u : 0u,
           pub ? 1u : 0u,
           (unsigned long long)hz,
           static_cast<int>(probeLen),
           gAudio->rotationDeg,
           gAudio->amps.cal.all_calibrated ? 1u : 0u,
           static_cast<int>(liuqin_cs35l41_clamp_dig_gain_mdb(
               0, gAudio->amps.cal.all_calibrated, gAudio->amps.max_temp_mc, 0u, nullptr)));
    return true;
}

void audioWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "liuqin-audio");
    if (!initAudioState()) {
        printf("LQ103 AUDIO init failed\n");
        thread_terminate(current_thread());
        return;
    }

    for (;;) {
        assert_wait(reinterpret_cast<event_t>(&gAudio->pending), THREAD_UNINT);
        if (__atomic_exchange_n(&gAudio->pending, 0u, __ATOMIC_ACQ_REL)) {
            clear_wait(current_thread(), THREAD_AWAKENED);
        } else {
            thread_block(THREAD_CONTINUE_NULL);
        }

        IOLockLock(gAudio->lock);
        const int32_t applied = liuqin_cs35l41_quad_recompute_gain(&gAudio->amps);
        const bool muted = gAudio->amps.muted;
        const bool fault = gAudio->amps.thermal_fault_muted;
        const int32_t tempMc = gAudio->amps.max_temp_mc;
        IOLockUnlock(gAudio->lock);

        if (fault) {
            printf("LQ103 AUDIO thermal/fault protection active: forced mute (temp_mc=%d)\n",
                   static_cast<int>(tempMc));
        } else {
            (void)applied;
            (void)muted;
        }
    }
}

} // namespace

extern "C" void liuqin_audio_start(void)
{
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gAudioStarted, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }
    uint32_t enableArg = 1u;
    (void)PE_parse_boot_argn("liuqin-audio", &enableArg, sizeof(enableArg));
    if (enableArg == 0u) {
        printf("LQ103 AUDIO disabled by boot-arg liuqin-audio=0\n");
        return;
    }
    gAudio = new AudioDriverState;
    if (!gAudio) {
        printf("LQ103 AUDIO oom\n");
        return;
    }
    thread_t th = nullptr;
    if (kernel_thread_start(audioWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        printf("LQ103 AUDIO worker start failed\n");
    }
}

extern "C" int liuqin_audio_set_volume_mdb(int32_t target_mdb)
{
    if (!gAudio || !gAudio->lock || !gAudio->enabled) return -1;
    IOLockLock(gAudio->lock);
    gAudio->amps.requested_dig_mdb = target_mdb;
    const int32_t applied = liuqin_cs35l41_quad_recompute_gain(&gAudio->amps);
    IOLockUnlock(gAudio->lock);
    wakeWorker();
    return static_cast<int>(applied);
}

extern "C" int liuqin_audio_set_mute(bool muted)
{
    if (!gAudio || !gAudio->lock || !gAudio->enabled) return -1;
    IOLockLock(gAudio->lock);
    gAudio->amps.muted = muted || gAudio->amps.thermal_fault_muted;
    (void)liuqin_cs35l41_quad_recompute_gain(&gAudio->amps);
    const bool finalMuted = gAudio->amps.muted;
    IOLockUnlock(gAudio->lock);
    wakeWorker();
    return finalMuted ? 1 : 0;
}

extern "C" int liuqin_audio_set_rotation(uint32_t degrees)
{
    if (!gAudio || !gAudio->lock || !gAudio->enabled) return -1;
    IOLockLock(gAudio->lock);
    gAudio->amps.route = liuqin_cs35l41_route_for_rotation(degrees);
    gAudio->rotationDeg = gAudio->amps.route.degrees;
    const int appliedDeg = static_cast<int>(gAudio->rotationDeg);
    IOLockUnlock(gAudio->lock);
    return appliedDeg;
}

extern "C" void liuqin_audio_update_temperature_mc(int32_t temp_mc)
{
    if (!gAudio || !gAudio->lock || !gAudio->enabled) return;
    IOLockLock(gAudio->lock);
    gAudio->amps.max_temp_mc = temp_mc;
    (void)liuqin_cs35l41_quad_recompute_gain(&gAudio->amps);
    IOLockUnlock(gAudio->lock);
    wakeWorker();
}

#else /* !KERNEL: host compilation facade for C++17 verification tests */

#include <stdint.h>
#include <string.h>

#include "LiuqinCs35l41.h"
#include "LiuqinAudioReach.h"

struct LiuqinAudioHostShell {
    LiuqinCs35l41QuadState amps{};
    LiuqinSpfStream playback{};
    LiuqinSpfStream capture{};
    LiuqinRtAudioPacer playbackPacer{};
};

extern "C" int liuqin_audio_host_shell_init(LiuqinAudioHostShell *sh, uint64_t start_ticks)
{
    if (!sh) return -1;
    liuqin_cs35l41_quad_init(&sh->amps);
    const LiuqinAudioFormat pbFmt = {
        LIUQIN_AUDIO_DEFAULT_RATE_HZ, 24u, LIUQIN_CS35L41_AMP_COUNT, LIUQIN_TERT_TDM_SLOT_MASK
    };
    const LiuqinAudioFormat capFmt = {
        LIUQIN_AUDIO_DEFAULT_RATE_HZ, 16u, 1u, LIUQIN_WCD9380_DEFAULT_CH_MASK
    };
    if (liuqin_spf_stream_init(&sh->playback, LIUQIN_SPF_ROLE_PLAYBACK_QUAD_TDM, 0x2001u, &pbFmt) != 0) {
        return -1;
    }
    if (liuqin_spf_stream_init(&sh->capture, LIUQIN_SPF_ROLE_CAPTURE_WCD9380, 0x2002u, &capFmt) != 0) {
        return -1;
    }
    return liuqin_rt_pacer_init(&sh->playbackPacer, start_ticks, LIUQIN_QTIMER_HZ,
                                LIUQIN_AUDIO_DEFAULT_RATE_HZ, LIUQIN_AUDIO_RING_FRAMES,
                                LIUQIN_AUDIO_PERIOD_10MS_FRAMES, LIUQIN_AUDIO_PERIOD_10MS_FRAMES,
                                LIUQIN_AUDIO_RING_FRAMES - LIUQIN_AUDIO_SAFETY_FRAMES);
}

#endif /* KERNEL */
