/*
 * o1audio.c — Xiaomi Pad 7S Pro (violin / XRING O1) Native Windows 11 ARM64
 *             PortCls WaveRT + Topology Speaker Driver (v1.0.1.0)
 *
 * Binds to ACPI\XRNG0A01, registers native Windows audio endpoints via portcls.sys:
 *   - WaveRT subdevice ("Wave"): 48 kHz / 16-bit / Stereo PCM render + event notification
 *   - Topology subdevice ("Topology"): Internal Speaker (KSNODETYPE_SPEAKER) +
 *     Hardware Volume (-64 dB..0 dB mapped to CS35L43 [-79.0 dB..-15.0 dB] anti-burn ceiling) +
 *     Hardware Mute + Jack Description
 *   - IAdapterPowerManagement: unconditionally mutes all 6x CS35L43 on D3/sleep/shutdown
 *
 * Audio Hardware Path (live-verified on violin):
 *   - HiFi5 ADSP (0x41680000 -> 0x47D80000, VoteMng M1 ch2, PERI_IPC1_NS ch5)
 *   - Shared DDR PCM ring at 0x49290000 (MmWriteCombined, 8 x 3840 B = 20 ms periods)
 *   - TDM7/TDM8 (I2S7/I2S8 on LPIS_IOM func 2) -> 6x Cirrus Logic CS35L43 on I2C0/I2C1
 *
 * Pure freestanding C11, -mgeneral-regs-only, 0 SIMD/FP instructions.
 */

#include <stddef.h>
#include <stdint.h>

#include "o1audio_portcls_abi.h"
#include "o1audio_violin_core.h"

/* =========================================================================
 * NT Kernel Imports (Verified ARM64 Windows 11 26100/26200)
 * ========================================================================= */

__declspec(dllimport) PVOID    ExAllocatePool2(ULONGLONG Flags, SIZE_T NumberOfBytes, ULONG Tag);
__declspec(dllimport) void     ExFreePoolWithTag(PVOID P, ULONG Tag);
__declspec(dllimport) ULONG    ExSetTimerResolution(ULONG DesiredTime, BOOLEAN SetResolution);
__declspec(dllimport) KEVENT  *IoCreateSynchronizationEvent(PUNICODE_STRING EventName, HANDLE *EventHandle);
__declspec(dllimport) KIRQL    KeAcquireSpinLockRaiseToDpc(KSPIN_LOCK *SpinLock);
__declspec(dllimport) NTSTATUS KeDelayExecutionThread(char WaitMode, BOOLEAN Alertable, LARGE_INTEGER *Interval);
__declspec(dllimport) void     KeInitializeEvent(KEVENT *Event, ULONG Type, BOOLEAN State);
__declspec(dllimport) void     KeInitializeMutex(KMUTEX *Mutex, ULONG Level);
__declspec(dllimport) void     KeInitializeSpinLock(KSPIN_LOCK *SpinLock);
__declspec(dllimport) LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *PerformanceFrequency);
__declspec(dllimport) LONG     KeReleaseMutex(KMUTEX *Mutex, BOOLEAN Wait);
__declspec(dllimport) void     KeReleaseSpinLock(KSPIN_LOCK *SpinLock, KIRQL NewIrql);
__declspec(dllimport) LONG     KeSetEvent(KEVENT *Event, LONG Increment, BOOLEAN Wait);
__declspec(dllimport) void     KeStallExecutionProcessor(ULONG Microseconds);
__declspec(dllimport) NTSTATUS KeWaitForSingleObject(PVOID Object, ULONG WaitReason, char WaitMode,
                                                     BOOLEAN Alertable, LARGE_INTEGER *Timeout);
__declspec(dllimport) PVOID    MmMapIoSpace(ULONGLONG PhysicalAddress, SIZE_T NumberOfBytes, ULONG CacheType);
__declspec(dllimport) void     MmUnmapIoSpace(PVOID BaseAddress, SIZE_T NumberOfBytes);
__declspec(dllimport) void     ObDereferenceObject(PVOID Object);
__declspec(dllimport) NTSTATUS ObReferenceObjectByHandle(HANDLE Handle, ACCESS_MASK DesiredAccess,
                                                         PVOID ObjectType, char AccessMode,
                                                         PVOID *Object, PVOID HandleInformation);
__declspec(dllimport) NTSTATUS PsCreateSystemThread(HANDLE *ThreadHandle, ULONG DesiredAccess,
                                                    POBJECT_ATTRIBUTES ObjectAttributes,
                                                    HANDLE ProcessHandle, PVOID ClientId,
                                                    PKSTART_ROUTINE StartRoutine, PVOID StartContext);
__declspec(dllimport) NTSTATUS PsTerminateSystemThread(NTSTATUS ExitStatus);
__declspec(dllimport) void     RtlInitUnicodeString(PUNICODE_STRING DestinationString, const WCHAR *SourceString);
__declspec(dllimport) NTSTATUS ZwClose(HANDLE Handle);

#define O1A_POOL_TAG 0x41314F56U /* 'VO1A' */

/* =========================================================================
 * Freestanding Memory & Atomic Helpers (0 SIMD/FP)
 * ========================================================================= */

static void v_memzero(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = 0u;
}

static void v_memcpy(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
}

void *memset(void *dst, int v, size_t n) {
    volatile uint8_t *b = (volatile uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) b[i] = (uint8_t)v;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    v_memcpy(dst, src, n);
    return dst;
}

static inline LONG a_inc32(volatile LONG *p) {
    return __atomic_add_fetch(p, 1, __ATOMIC_ACQ_REL);
}

static inline LONG a_dec32(volatile LONG *p) {
    return __atomic_sub_fetch(p, 1, __ATOMIC_ACQ_REL);
}

static inline LONG a_xchg32(volatile LONG *p, LONG v) {
    return __atomic_exchange_n(p, v, __ATOMIC_ACQ_REL);
}

static inline LONG a_load32(const volatile LONG *p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static inline void a_store32(volatile LONG *p, LONG v) {
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}

/* =========================================================================
 * Guarded MMIO
 * ========================================================================= */

typedef struct {
    volatile uint8_t *va;
    SIZE_T            len;
    uint32_t          safe_limit;
} O1V_MMIO;

static int v_map(O1V_MMIO *m, uint64_t pa, SIZE_T len, uint32_t safe_limit) {
    m->va = (volatile uint8_t *)MmMapIoSpace(pa, len, (ULONG)MmNonCached);
    m->len = m->va ? len : 0u;
    m->safe_limit = m->va ? safe_limit : 0u;
    return m->va != NULL;
}

static void v_unmap(O1V_MMIO *m) {
    if (m->va) {
        MmUnmapIoSpace((PVOID)m->va, m->len);
        m->va = NULL;
        m->len = 0u;
        m->safe_limit = 0u;
    }
}

static inline uint32_t v_rd32(const O1V_MMIO *m, uint32_t off) {
    if (!m || !m->va || off + 4u > m->safe_limit) return 0xDEAD0600u;
    uint32_t val = *(const volatile uint32_t *)(m->va + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return val;
}

static inline void v_wr32(const O1V_MMIO *m, uint32_t off, uint32_t val) {
    if (!m || !m->va || off + 4u > m->safe_limit) return;
    __asm__ volatile("dsb st" ::: "memory");
    *(volatile uint32_t *)(m->va + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

/* =========================================================================
 * Adapter & Subdevice Contexts
 * ========================================================================= */

#define O1A_SAMPLE_RATE         48000U
#define O1A_CHANNELS            2U
#define O1A_BITS_PER_SAMPLE     16U
#define O1A_BLOCK_ALIGN         4U
#define O1A_BYTES_PER_SEC       (O1A_SAMPLE_RATE * O1A_BLOCK_ALIGN) /* 192000 */
#define O1A_ADSP_PERIOD_FRAMES  960U                                /* 20 ms */
#define O1A_ADSP_PERIOD_BYTES   (O1A_ADSP_PERIOD_FRAMES * 4U)       /* 3840 B */
#define O1A_ADSP_PERIODS        8U                                  /* 160 ms ring */
#define O1A_ADSP_PREFILL        2U                                  /* 40 ms prefill */
#define O1A_ADSP_DDR_PA         0x49290000ULL
#define O1A_ADSP_DDR_SIZE       65536U

#define O1A_VOL_MIN_DB_FIXED    (-45 * 65536) /* -45.0 dB (ideal Windows audio-taper dynamic range) */
#define O1A_VOL_MAX_DB_FIXED    (0)           /*   0.0 dB -> -9.0 dB on CS35L43 */
#define O1A_VOL_STEP_DB_FIXED   (16384)       /*   0.25 dB fine step */
#define O1A_VOL_DEFAULT_FIXED   (-12 * 65536) /* -12.0 dB -> -21.0 dB on CS35L43 */

#define O1A_MAX_NOTIF_EVENTS    8U

typedef struct _O1AUDIO_ADAPTER O1AUDIO_ADAPTER;
typedef struct _O1WAVE_STREAM   O1WAVE_STREAM;

typedef struct _O1MINIPORT_WAVE {
    const IMiniportWaveRTVtbl *lpVtbl;
    volatile LONG              refCount;
    O1AUDIO_ADAPTER           *adapter;
    PPORTWAVERT                port;
} O1MINIPORT_WAVE;

typedef struct _O1MINIPORT_TOPO {
    const IMiniportTopologyVtbl *lpVtbl;
    volatile LONG                refCount;
    O1AUDIO_ADAPTER             *adapter;
    PPORTTOPOLOGY                port;
} O1MINIPORT_TOPO;

typedef struct _O1POWER_MGMT {
    const IAdapterPowerManagementVtbl *lpVtbl;
    volatile LONG                      refCount;
    O1AUDIO_ADAPTER                   *adapter;
} O1POWER_MGMT;

struct _O1WAVE_STREAM {
    const IMiniportWaveRTStreamNotificationVtbl *lpVtbl;
    volatile LONG       refCount;
    O1AUDIO_ADAPTER    *adapter;
    PPORTWAVERTSTREAM   portStream;

    PMDL                mdl;
    uint8_t            *waveVa;
    ULONG               waveBufSize;
    ULONG               notifCount;

    KSSTATE             state;
    KSPIN_LOCK          lock;
    ULONGLONG           playOffset;
    ULONGLONG           writeOffset;

    PKEVENT             notifEvents[O1A_MAX_NOTIF_EVENTS];
    ULONG               notifEventCount;

    HANDLE              threadHandle;
    PVOID               threadObj;
    KEVENT              wakeEvent;
    KEVENT              idleEvent;
    volatile LONG       threadStop;
    volatile LONG       streamRunning;
    int                 timerBoosted;

    uint8_t             adspStage[O1A_ADSP_PERIOD_BYTES];
    ULONG               adspStageFill;
    uint32_t            adspWrPeriods;
};

struct _O1AUDIO_ADAPTER {
    PDEVICE_OBJECT      fdo;
    KMUTEX              hwLock;
    int                 hwMapped;
    int                 hwReady;
    int                 hwStreaming;
    int                 ampsPowered;
    volatile LONG       faultTripped;

    O1V_MMIO            blks[O1V_BLK_COUNT];
    O1V_MMIO            perirIoc;
    O1V_MMIO            gpioPeri;
    O1V_MMIO            i2c0;
    O1V_MMIO            i2c1;
    uint32_t            lastAbrtSrc;

    volatile uint8_t   *adspDdrVa;
    uint32_t            adspDdrPa;

    HANDLE              spmiSyncHandle;
    KEVENT             *spmiSyncEvent;
    O1VOps              ops;

    /* Shared Topology volume / mute state (atomic-safe) */
    volatile LONG       winVolFixed[2];
    volatile LONG       muted;
    volatile LONG       volDirty;

    /* Embedded subdevice objects */
    O1MINIPORT_WAVE     miniWave;
    O1MINIPORT_TOPO     miniTopo;
    O1POWER_MGMT        powerMgmt;
    O1WAVE_STREAM      *activeStream;
};

static O1AUDIO_ADAPTER  g_adapter;
static PDRIVER_DISPATCH g_origPnpDispatch = NULL;
static PDRIVER_DISPATCH g_origShutdownDispatch = NULL;

/* Map Windows 1/65536 dB [-64 dB..0 dB] to CS35L43 eighth-dB [-632..-120],
 * strictly clamped to hard anti-burn ceiling CS35L43_DIG_VOL_SAFE_MAX_8DB (-15.0 dB). */
static int32_t o1_win_vol_to_cs35l43_8db(LONG win_fixed) {
    if (win_fixed > O1A_VOL_MAX_DB_FIXED) win_fixed = O1A_VOL_MAX_DB_FIXED;
    if (win_fixed < O1A_VOL_MIN_DB_FIXED) win_fixed = O1A_VOL_MIN_DB_FIXED;
    int32_t rel8 = (int32_t)(win_fixed / 8192);
    int32_t hw8 = CS35L43_DIG_VOL_SAFE_MAX_8DB + rel8;
    if (hw8 > CS35L43_DIG_VOL_SAFE_MAX_8DB) hw8 = CS35L43_DIG_VOL_SAFE_MAX_8DB;
    if (hw8 < -816) hw8 = -816;
    return hw8;
}

static int32_t o1_adapter_cur_vol_8db(const O1AUDIO_ADAPTER *a) {
    LONG l = a_load32(&a->winVolFixed[0]);
    LONG r = a_load32(&a->winVolFixed[1]);
    LONG avg = (l / 2) + (r / 2);
    return o1_win_vol_to_cs35l43_8db(avg);
}

/* =========================================================================
 * Hardware Ops Callbacks (Proven Live on Xiaomi Pad 7S Pro)
 * ========================================================================= */

static void v_delay_us(void *ctx, uint32_t us) {
    (void)ctx;
    if (us >= 2000u) {
        LARGE_INTEGER li;
        li.QuadPart = -((LONGLONG)us * 10LL);
        (void)KeDelayExecutionThread(0, 0, &li);
    } else if (us > 0u) {
        KeStallExecutionProcessor(us);
    }
}

static uint32_t cb_mmio_rd32(void *ctx, O1VBlk blk, uint32_t off) {
    O1AUDIO_ADAPTER *e = (O1AUDIO_ADAPTER *)ctx;
    if (blk >= O1V_BLK_COUNT || !o1v_mmio_offset_safe(blk, off)) return 0xDEAD0600u;
    return v_rd32(&e->blks[blk], off);
}

static void cb_mmio_wr32(void *ctx, O1VBlk blk, uint32_t off, uint32_t val) {
    O1AUDIO_ADAPTER *e = (O1AUDIO_ADAPTER *)ctx;
    if (blk >= O1V_BLK_COUNT || !o1v_mmio_offset_safe(blk, off)) return;
    v_wr32(&e->blks[blk], off, val);
}

static int cb_gpio_set(void *ctx, uint32_t gpio, int high) {
    O1AUDIO_ADAPTER *e = (O1AUDIO_ADAPTER *)ctx;
    uint32_t bank_off = 0u, bit = 0u;
    if (gpio >= 81u && gpio <= 112u)       { bank_off = 0x000u; bit = gpio - 81u; }
    else if (gpio >= 113u && gpio <= 144u) { bank_off = 0x080u; bit = gpio - 113u; }
    else if (gpio >= 145u && gpio <= 170u) { bank_off = 0x100u; bit = gpio - 145u; }
    else return -1;

    uint32_t sub = bit & 15u;
    uint32_t dr_off = bank_off + ((bit < 16u) ? 0x08u : 0x0Cu);
    uint32_t dr_val = (1u << (sub + 16u)) | (high ? (1u << sub) : 0u);
    v_wr32(&e->gpioPeri, dr_off, dr_val);
    uint32_t ddr = v_rd32(&e->gpioPeri, bank_off + 0x04u);
    v_wr32(&e->gpioPeri, bank_off + 0x04u, ddr | (1u << bit));
    return 0;
}

static int dw_i2c_set_en(const O1V_MMIO *b, int en) {
    v_wr32(b, 0x6Cu, en ? 1u : 0u);
    for (uint32_t i = 0; i < 400u; ++i) {
        if ((v_rd32(b, 0x9Cu) & 1u) == (uint32_t)(en ? 1u : 0u)) return 1;
        KeStallExecutionProcessor(10u);
    }
    return 0;
}

static int dw_i2c_xfer_raw(O1AUDIO_ADAPTER *e, const O1V_MMIO *b, uint8_t addr7,
                           const uint8_t *tx, uint32_t tx_len,
                           uint8_t *rx, uint32_t rx_len)
{
    e->lastAbrtSrc = 0u;
    if (!b || !b->va) return -1;
    if (v_rd32(b, 0xFCu) != 0x44570140u) return -2;
    for (uint32_t i = 0; i < 2000u; ++i) {
        if ((v_rd32(b, 0x70u) & 0x21u) == 0u) break;
        KeStallExecutionProcessor(10u);
    }
    if (!dw_i2c_set_en(b, 0)) return -3;
    v_wr32(b, 0x30u, 0u);
    v_wr32(b, 0x00u, 0x65u); /* Fast Master 400kHz + Restart + SlaveDis */
    v_wr32(b, 0x1Cu, 0x58u);
    v_wr32(b, 0x20u, 0xA4u);
    v_wr32(b, 0x04u, (uint32_t)(addr7 & 0x7Fu));
    (void)v_rd32(b, 0x9Cu);
    (void)v_rd32(b, 0x40u);
    if (!dw_i2c_set_en(b, 1)) return -4;
    for (uint32_t i = 0; i < 64u && v_rd32(b, 0x78u) != 0u; ++i) (void)v_rd32(b, 0x10u);

    int aborted = 0;
    for (uint32_t i = 0; i < tx_len; ++i) {
        uint32_t wait = 0u;
        while ((v_rd32(b, 0x70u) & (1u << 1)) == 0u && wait < 2000u) {
            if (v_rd32(b, 0x34u) & (1u << 6)) { e->lastAbrtSrc = v_rd32(b, 0x80u); (void)v_rd32(b, 0x54u); aborted = 1; break; }
            KeStallExecutionProcessor(10u);
            wait++;
        }
        if (aborted || wait >= 2000u) { aborted = 1; break; }
        uint32_t cmd = (uint32_t)tx[i];
        if (rx_len == 0u && i + 1u == tx_len) cmd |= 0x200u;
        v_wr32(b, 0x10u, cmd);
    }

    uint32_t r_issued = 0u, r_got = 0u, elapsed = 0u;
    while (!aborted && r_got < rx_len && elapsed < 30000u) {
        if (v_rd32(b, 0x34u) & (1u << 6)) { e->lastAbrtSrc = v_rd32(b, 0x80u); (void)v_rd32(b, 0x54u); aborted = 1; break; }
        while (r_issued < rx_len && (r_issued - r_got) < 8u) {
            uint32_t cmd = 0x100u;
            if (r_issued == 0u) cmd |= 0x400u;
            if (r_issued + 1u == rx_len) cmd |= 0x200u;
            v_wr32(b, 0x10u, cmd);
            r_issued++;
        }
        int got = 0;
        while (r_got < rx_len && (v_rd32(b, 0x70u) & (1u << 3))) {
            rx[r_got++] = (uint8_t)(v_rd32(b, 0x10u) & 0xFFu);
            got = 1;
        }
        if (!got && r_got < rx_len) { KeStallExecutionProcessor(10u); elapsed += 10u; }
    }

    int ok = 0;
    if (!aborted && r_got == rx_len) {
        for (uint32_t s = 0; s < 2500u; ++s) {
            uint32_t raw = v_rd32(b, 0x34u);
            if (raw & (1u << 6)) { e->lastAbrtSrc = v_rd32(b, 0x80u); (void)v_rd32(b, 0x54u); break; }
            uint32_t st = v_rd32(b, 0x70u);
            if ((raw & (1u << 9)) && (st & (1u << 5)) == 0u) { ok = 1; break; }
            KeStallExecutionProcessor(10u);
        }
    }
    if (!ok && e->lastAbrtSrc == 0u) e->lastAbrtSrc = v_rd32(b, 0x80u) | (v_rd32(b, 0x70u) << 16);
    (void)v_rd32(b, 0x40u);
    (void)dw_i2c_set_en(b, 0);
    return ok ? 0 : -5;
}

static int cb_i2c_rd32_be(void *ctx, uint8_t bus, uint8_t addr7, uint32_t reg32, uint32_t *out) {
    O1AUDIO_ADAPTER *e = (O1AUDIO_ADAPTER *)ctx;
    if (!out || !o1v_i2c_allowed(bus, addr7)) return -1;
    const O1V_MMIO *b = (bus == 0u) ? &e->i2c0 : &e->i2c1;
    uint8_t tx[4] = {
        (uint8_t)(reg32 >> 24), (uint8_t)(reg32 >> 16),
        (uint8_t)(reg32 >> 8),  (uint8_t)(reg32)
    };
    uint8_t rx[4] = { 0, 0, 0, 0 };
    int rc = dw_i2c_xfer_raw(e, b, addr7, tx, 4u, rx, 4u);
    if (rc == 0) {
        *out = ((uint32_t)rx[0] << 24) | ((uint32_t)rx[1] << 16) |
               ((uint32_t)rx[2] << 8)  | ((uint32_t)rx[3]);
    }
    return rc;
}

static int cb_i2c_wr32_be(void *ctx, uint8_t bus, uint8_t addr7, uint32_t reg32, uint32_t val) {
    O1AUDIO_ADAPTER *e = (O1AUDIO_ADAPTER *)ctx;
    if (!o1v_i2c_allowed(bus, addr7)) return -1;
    const O1V_MMIO *b = (bus == 0u) ? &e->i2c0 : &e->i2c1;
    uint8_t tx[8] = {
        (uint8_t)(reg32 >> 24), (uint8_t)(reg32 >> 16),
        (uint8_t)(reg32 >> 8),  (uint8_t)(reg32),
        (uint8_t)(val >> 24),   (uint8_t)(val >> 16),
        (uint8_t)(val >> 8),    (uint8_t)(val)
    };
    return dw_i2c_xfer_raw(e, b, addr7, tx, 8u, NULL, 0u);
}

static int v_enable_i2c_clk(O1AUDIO_ADAPTER *e, uint32_t bit) {
    uint32_t mask = 1u << bit;
    O1V_MMIO *crg = &e->blks[O1V_BLK_PERI_CRG];
    if ((v_rd32(crg, 0x018u) & mask) == 0u) v_wr32(crg, 0x010u, mask);
    if ((v_rd32(crg, 0x028u) & mask) == 0u) v_wr32(crg, 0x020u, mask);
    if ((v_rd32(crg, 0x118u) & mask) == 0u) v_wr32(crg, 0x110u, mask);
    if ((v_rd32(crg, 0x128u) & mask) == 0u) v_wr32(crg, 0x120u, mask);
    KeStallExecutionProcessor(100u);
    uint32_t all = v_rd32(crg, 0x018u) & v_rd32(crg, 0x028u) &
                   v_rd32(crg, 0x118u) & v_rd32(crg, 0x128u);
    return (all & mask) != 0u;
}

static void v_spmi_lock(O1AUDIO_ADAPTER *e) {
    if (e->spmiSyncEvent) {
        LARGE_INTEGER to;
        to.QuadPart = -5000000LL;
        (void)KeWaitForSingleObject(e->spmiSyncEvent, 0, 0, 0, &to);
    }
}

static void v_spmi_unlock(O1AUDIO_ADAPTER *e) {
    if (e->spmiSyncEvent) (void)KeSetEvent(e->spmiSyncEvent, 0, 0);
}

static int v_send_adsp_msg(O1AUDIO_ADAPTER *e, const uint8_t *msg, uint32_t len) {
    int rc = o1v_ipc_ring_put(&e->ops, msg, len);
    if (rc != 0) return rc;
    return o1v_ipcm_send_doorbell(&e->ops, msg, len);
}

/* =========================================================================
 * Hardware Bringup (Probe, ADSP Boot, I2S7/I2S8 Mux, Stream Start/Stop)
 * ========================================================================= */

static void v_hw_bringup_locked(O1AUDIO_ADAPTER *e) {
    if (!e->hwMapped) return;

    /* 1. Enable PMIC mldo8 via NS SPMI Ch1 under O1SpmiFfaSync */
    uint8_t mldo[4] = { 0, 0, 0, 0 };
    v_spmi_lock(e);
    if (o1v_spmi_read(&e->ops, O1V_SPMI_USID_MPMIC, O1V_SPMI_REG_MLDO8_EN, mldo, 4u) == 0) {
        if ((mldo[0] & 1u) == 0u) {
            (void)o1v_spmi_write1(&e->ops, O1V_SPMI_USID_MPMIC, O1V_SPMI_REG_MLDO8_EN, (uint8_t)(mldo[0] | 1u));
        }
    }
    v_spmi_unlock(e);
    v_delay_us(e, 2000u);

    /* 2. Enable I2C0/I2C1 clocks & PRJ-060 safe (<0x800) pinmux */
    (void)v_enable_i2c_clk(e, 0u);
    (void)v_enable_i2c_clk(e, 1u);

    static const uint32_t ioc_i2c_offs[4] = {
        O1V_PERIR_IOC_I2C0_SCL, O1V_PERIR_IOC_I2C0_SDA,
        O1V_PERIR_IOC_I2C1_SCL, O1V_PERIR_IOC_I2C1_SDA
    };
    for (int i = 0; i < 4; ++i) {
        uint32_t v = v_rd32(&e->perirIoc, ioc_i2c_offs[i]);
        v_wr32(&e->perirIoc, ioc_i2c_offs[i], (v & ~0xFFu) | 0x10u);
    }

    uint32_t v;
    v = cb_mmio_rd32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO155);          cb_mmio_wr32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO155,          (v & ~7u) | 0u);
    v = cb_mmio_rd32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO109);          cb_mmio_wr32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO109,          (v & ~7u) | 0u);
    v = cb_mmio_rd32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO110);          cb_mmio_wr32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO110,          (v & ~7u) | 0u);
    v = cb_mmio_rd32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO122);          cb_mmio_wr32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO122,          (v & ~7u) | 0u);
    v = cb_mmio_rd32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO116_I2C0_SCL); cb_mmio_wr32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO116_I2C0_SCL, (v & ~7u) | 1u);
    v = cb_mmio_rd32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO117_I2C0_SDA); cb_mmio_wr32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO117_I2C0_SDA, (v & ~7u) | 1u);
    v = cb_mmio_rd32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO120_I2C1_SCL); cb_mmio_wr32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO120_I2C1_SCL, (v & ~7u) | 1u);
    v = cb_mmio_rd32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO121_I2C1_SDA); cb_mmio_wr32(e, O1V_BLK_PERI_IOM, O1V_PERI_IOM_GPIO121_I2C1_SDA, (v & ~7u) | 1u);

    /* 3. Enable level shifters + reset pulse & unconditionally mute all 6x CS35L43 */
    (void)cb_gpio_set(e, O1V_GPIO_AMP_EN0, 1);
    (void)cb_gpio_set(e, O1V_GPIO_AMP_EN1, 1);
    (void)cb_gpio_set(e, O1V_GPIO_AMP_EN2, 1);
    (void)cb_gpio_set(e, O1V_GPIO_AMP_RESET, 0);
    v_delay_us(e, 2500u);
    (void)cb_gpio_set(e, O1V_GPIO_AMP_RESET, 1);
    v_delay_us(e, 5000u);
    o1v_cs35l43_mute_all(&e->ops);
    e->ampsPowered = 0;

    /* 4. Mux I2S7 (GPIO_041..044) & I2S8 (GPIO_045..048) to func 2 on LPIS_IOM (<0x800 safe) */
    for (uint32_t i = 0; i < 4u; ++i) {
        uint32_t off7 = O1V_LPIS_IOM_I2S7_BASE + i * 4u;
        uint32_t off8 = O1V_LPIS_IOM_I2S8_BASE + i * 4u;
        uint32_t v7 = cb_mmio_rd32(e, O1V_BLK_LPIS_IOM, off7);
        uint32_t v8 = cb_mmio_rd32(e, O1V_BLK_LPIS_IOM, off8);
        cb_mmio_wr32(e, O1V_BLK_LPIS_IOM, off7, (v7 & ~7u) | 2u);
        cb_mmio_wr32(e, O1V_BLK_LPIS_IOM, off8, (v8 & ~7u) | 2u);
    }

    /* 5. Idempotent HiFi5 ADSP boot (skip copy if already running with a0 in {1,2}) */
    uint32_t a0 = cb_mmio_rd32(e, O1V_BLK_LPIS_ACTRL, O1V_LPIS_ACTRL_ADSP_STATUS);
    if (a0 != 1u && a0 != 2u) {
        o1v_ipc_ring_init(&e->ops);
        volatile uint64_t *src = (volatile uint64_t *)MmMapIoSpace(O1V_PA_ADSP_IMG, O1V_ADSP_IMG_SIZE, 0u);
        volatile uint64_t *dst = (volatile uint64_t *)MmMapIoSpace(O1V_PA_ADSP_RUN, O1V_ADSP_IMG_SIZE, 0u);
        if (src && dst && (src[0] & 0xFFFFFFFFULL) != 0ULL) {
            uint32_t nq = O1V_ADSP_IMG_SIZE / 8u;
            for (uint32_t i = 0; i < nq; ++i) dst[i] = src[i];
            __asm__ volatile("dsb sy" ::: "memory");
            MmUnmapIoSpace((PVOID)src, O1V_ADSP_IMG_SIZE);
            MmUnmapIoSpace((PVOID)dst, O1V_ADSP_IMG_SIZE);

            cb_mmio_wr32(e, O1V_BLK_LPIS_ACTRL, O1V_LPIS_ACTRL_ADSP_VOTE, 1u);
            uint32_t ack = 0u;
            if (o1v_vote_asp(&e->ops, 1u, &ack) == 0) {
                for (uint32_t ms = 0; ms < 1000u; ++ms) {
                    a0 = cb_mmio_rd32(e, O1V_BLK_LPIS_ACTRL, O1V_LPIS_ACTRL_ADSP_STATUS);
                    if (a0 == 1u || a0 == 2u) break;
                    v_delay_us(e, 2000u);
                }
            }
        } else {
            if (src) MmUnmapIoSpace((PVOID)src, O1V_ADSP_IMG_SIZE);
            if (dst) MmUnmapIoSpace((PVOID)dst, O1V_ADSP_IMG_SIZE);
        }
    }

    (void)o1v_ipc_rx_drain(&e->ops, NULL);
    e->hwReady = (a0 == 1u || a0 == 2u) ? 1 : 0;
}

static NTSTATUS v_hw_init(O1AUDIO_ADAPTER *e) {
    if (e->hwMapped) return STATUS_SUCCESS;

    int ok = 1;
    ok &= v_map(&e->blks[O1V_BLK_PERI_CRG],   O1V_PA_PERI_CRG,      0x1000u, 0x800u);
    ok &= v_map(&e->blks[O1V_BLK_PERI_IOM],   O1V_PA_PERI_IOM,      0x1000u, 0x800u);
    ok &= v_map(&e->blks[O1V_BLK_LPIS_IOM],   O1V_PA_LPIS_IOM,      0x1000u, 0x800u);
    ok &= v_map(&e->blks[O1V_BLK_LPIS_ACTRL], O1V_PA_LPIS_ACTRL,    0x1000u, 0x1000u);
    ok &= v_map(&e->blks[O1V_BLK_VOTE_MNG],   O1V_PA_VOTE_MNG_M1,   0x1000u, 0x1000u);
    ok &= v_map(&e->blks[O1V_BLK_IPC1_NS],    O1V_PA_PERI_IPC1_NS,  0x1000u, 0x1000u);
    ok &= v_map(&e->blks[O1V_BLK_SPMI],       O1V_PA_SPMI,          0x1000u, 0x1000u);
    ok &= v_map(&e->blks[O1V_BLK_IPC_RING],   O1V_PA_ADSP_IPC_RING, O1V_ADSP_IPC_RING_SIZE, O1V_ADSP_IPC_RING_SIZE);
    ok &= v_map(&e->perirIoc,                 0xEC139000ULL,        0x1000u, 0x800u);
    ok &= v_map(&e->gpioPeri,                 O1V_PA_GPIO_PERI,     0x1000u, 0x1000u);
    ok &= v_map(&e->i2c0,                     O1V_PA_I2C0,          0x1000u, 0x1000u);
    ok &= v_map(&e->i2c1,                     O1V_PA_I2C1,          0x1000u, 0x1000u);

    /* Persistent shared DDR stream buffer at rsv_mem_adsp_share 0x49290000 (MmWriteCombined) */
    e->adspDdrVa = (volatile uint8_t *)MmMapIoSpace(O1A_ADSP_DDR_PA, O1A_ADSP_DDR_SIZE, (ULONG)MmWriteCombined);
    e->adspDdrPa = (uint32_t)O1A_ADSP_DDR_PA;
    ok &= (e->adspDdrVa != NULL);

    if (!ok) {
        if (e->adspDdrVa) { MmUnmapIoSpace((PVOID)e->adspDdrVa, O1A_ADSP_DDR_SIZE); e->adspDdrVa = NULL; }
        for (int i = 0; i < O1V_BLK_COUNT; ++i) v_unmap(&e->blks[i]);
        v_unmap(&e->perirIoc); v_unmap(&e->gpioPeri); v_unmap(&e->i2c0); v_unmap(&e->i2c1);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    UNICODE_STRING spmiName;
    RtlInitUnicodeString(&spmiName, L"\\BaseNamedObjects\\O1SpmiFfaSync");
    e->spmiSyncEvent = IoCreateSynchronizationEvent(&spmiName, &e->spmiSyncHandle);

    e->ops.ctx         = e;
    e->ops.mmio_rd32   = cb_mmio_rd32;
    e->ops.mmio_wr32   = cb_mmio_wr32;
    e->ops.i2c_rd32_be = cb_i2c_rd32_be;
    e->ops.i2c_wr32_be = cb_i2c_wr32_be;
    e->ops.gpio_set    = cb_gpio_set;
    e->ops.delay_us    = v_delay_us;

    e->hwMapped = 1;
    v_hw_bringup_locked(e);
    return STATUS_SUCCESS;
}

static void v_hw_stream_stop_locked(O1AUDIO_ADAPTER *e) {
    if (!e->hwMapped) return;
    o1v_cs35l43_mute_all(&e->ops);
    e->ampsPowered = 0;
    if (e->hwStreaming) {
        uint8_t cmd_msg[8];
        o1v_build_stream_cmd8(cmd_msg, 3u, 9u); /* stop/pause */
        (void)v_send_adsp_msg(e, cmd_msg, sizeof(cmd_msg));
        v_delay_us(e, 8000u);
        o1v_build_stream_cmd8(cmd_msg, 1u, 0u); /* shutdown */
        (void)v_send_adsp_msg(e, cmd_msg, sizeof(cmd_msg));
        v_delay_us(e, 5000u);
        (void)o1v_ipc_rx_drain(&e->ops, NULL);
        e->hwStreaming = 0;
    }
}

static int v_hw_stream_start_locked(O1AUDIO_ADAPTER *e, uint32_t *init_wr_periods) {
    if (!e->hwMapped || !e->adspDdrVa) return -1;
    if (!e->hwReady) {
        v_hw_bringup_locked(e);
        if (!e->hwReady) return -2;
    }
    if (e->hwStreaming) v_hw_stream_stop_locked(e);
    a_store32(&e->faultTripped, 0);

    /* Zero 64 KiB shared DDR using aligned 32-bit stores */
    volatile uint32_t *zbuf = (volatile uint32_t *)e->adspDdrVa;
    for (uint32_t i = 0; i < (O1A_ADSP_DDR_SIZE / 4u); ++i) zbuf[i] = 0u;

    uint32_t hdr_pa  = e->adspDdrPa;
    uint32_t ring_pa = hdr_pa + 0x20u;
    uint32_t prefill = O1A_ADSP_PREFILL; /* 2 periods = 40 ms initial silence */

    /* Write header carefully: byte-by-byte for unaligned +0x09..+0x0C */
    *(volatile uint32_t *)(e->adspDdrVa + 0x04u) = prefill;
    e->adspDdrVa[0x09u] = (uint8_t)(O1A_ADSP_PERIOD_BYTES & 0xFFu);
    e->adspDdrVa[0x0Au] = (uint8_t)((O1A_ADSP_PERIOD_BYTES >> 8) & 0xFFu);
    e->adspDdrVa[0x0Bu] = (uint8_t)((O1A_ADSP_PERIOD_BYTES >> 16) & 0xFFu);
    e->adspDdrVa[0x0Cu] = (uint8_t)((O1A_ADSP_PERIOD_BYTES >> 24) & 0xFFu);
    __asm__ volatile("dsb sy" ::: "memory");

    (void)o1v_ipc_rx_drain(&e->ops, NULL);

    uint8_t startup_msg[129];
    o1v_build_stream_startup(startup_msg, hdr_pa, ring_pa, O1A_ADSP_PERIOD_BYTES, (uint16_t)O1A_ADSP_PERIODS);
    if (v_send_adsp_msg(e, startup_msg, sizeof(startup_msg)) != 0) return -3;
    v_delay_us(e, 15000u);
    (void)o1v_ipc_rx_drain(&e->ops, NULL);

    uint8_t cmd_msg[8];
    o1v_build_stream_cmd8(cmd_msg, 3u, 3u); /* start */
    if (v_send_adsp_msg(e, cmd_msg, sizeof(cmd_msg)) != 0) return -4;
    v_delay_us(e, 15000u);
    (void)o1v_ipc_rx_drain(&e->ops, NULL);

    e->hwStreaming = 1;
    if (init_wr_periods) *init_wr_periods = prefill;

    /* Enable 6x CS35L43 if not muted, strictly clamped <= -15.0 dB */
    if (!a_load32(&e->muted)) {
        int32_t vol8 = o1_adapter_cur_vol_8db(e);
        for (uint32_t i = 0; i < O1AUD_VIOLIN_AMP_COUNT; ++i) {
            (void)o1v_cs35l43_enable_one_safe(&e->ops, O1V_AMPS[i].bus, O1V_AMPS[i].addr7,
                                              O1V_AMPS[i].slot, vol8);
        }
        e->ampsPowered = 1;
    } else {
        o1v_cs35l43_mute_all(&e->ops);
        e->ampsPowered = 0;
    }
    a_store32(&e->volDirty, 0);
    return 0;
}

static void v_hw_apply_volume_locked(O1AUDIO_ADAPTER *e) {
    if (!e->hwMapped || !e->hwStreaming || a_load32(&e->faultTripped)) return;
    if (a_load32(&e->muted)) {
        if (e->ampsPowered) {
            for (uint32_t i = 0; i < O1AUD_VIOLIN_AMP_COUNT; ++i) {
                (void)cb_i2c_wr32_be(e, O1V_AMPS[i].bus, O1V_AMPS[i].addr7,
                                     CS35L43_REG_AMP_DIG_VOL, CS35L43_DIG_VOL_MUTE_VAL);
            }
        }
        return;
    }
    int32_t vol8 = o1_adapter_cur_vol_8db(e);
    if (!e->ampsPowered) {
        for (uint32_t i = 0; i < O1AUD_VIOLIN_AMP_COUNT; ++i) {
            (void)o1v_cs35l43_enable_one_safe(&e->ops, O1V_AMPS[i].bus, O1V_AMPS[i].addr7,
                                              O1V_AMPS[i].slot, vol8);
        }
        e->ampsPowered = 1;
    } else {
        uint32_t reg_val = o1v_cs35l43_encode_safe_vol(vol8);
        for (uint32_t i = 0; i < O1AUD_VIOLIN_AMP_COUNT; ++i) {
            (void)cb_i2c_wr32_be(e, O1V_AMPS[i].bus, O1V_AMPS[i].addr7,
                                 CS35L43_REG_AMP_DIG_VOL, reg_val);
        }
    }
}

static void v_hw_cleanup(O1AUDIO_ADAPTER *e) {
    (void)KeWaitForSingleObject(&e->hwLock, 0, 0, 0, NULL);
    if (e->hwMapped) {
        v_hw_stream_stop_locked(e);
        if (e->adspDdrVa) {
            MmUnmapIoSpace((PVOID)e->adspDdrVa, O1A_ADSP_DDR_SIZE);
            e->adspDdrVa = NULL;
        }
        for (int i = 0; i < O1V_BLK_COUNT; ++i) v_unmap(&e->blks[i]);
        v_unmap(&e->perirIoc);
        v_unmap(&e->gpioPeri);
        v_unmap(&e->i2c0);
        v_unmap(&e->i2c1);
        if (e->spmiSyncHandle) {
            ZwClose(e->spmiSyncHandle);
            e->spmiSyncHandle = NULL;
            e->spmiSyncEvent = NULL;
        }
        e->hwMapped = 0;
        e->hwReady = 0;
    }
    (void)KeReleaseMutex(&e->hwLock, 0);
}

/* =========================================================================
 * WaveRT Real-Time PCM Pump Thread (QPC-paced, 4 ms tick, 20 ms ADSP ring)
 * ========================================================================= */

static void o1_push_adsp_period(O1WAVE_STREAM *s) {
    O1AUDIO_ADAPTER *e = s->adapter;
    if (!e->adspDdrVa || !e->hwStreaming) return;

    uint32_t slot = s->adspWrPeriods % O1A_ADSP_PERIODS;
    volatile uint32_t *dst = (volatile uint32_t *)(e->adspDdrVa + 0x20u + slot * O1A_ADSP_PERIOD_BYTES);
    const uint32_t *src = (const uint32_t *)s->adspStage;
    const uint32_t nwords = O1A_ADSP_PERIOD_BYTES / 4u;
    for (uint32_t i = 0; i < nwords; ++i) dst[i] = src[i];

    __asm__ volatile("dsb sy" ::: "memory");
    s->adspWrPeriods++;
    *(volatile uint32_t *)(e->adspDdrVa + 0x04u) = s->adspWrPeriods;
    __asm__ volatile("dsb sy" ::: "memory");

    (void)o1v_ipc_rx_drain(&e->ops, NULL);
}

static void o1_pump_thread_proc(PVOID ctx) {
    O1WAVE_STREAM *s = (O1WAVE_STREAM *)ctx;
    O1AUDIO_ADAPTER *e = s->adapter;

    while (!a_load32(&s->threadStop)) {
        if (!a_load32(&s->streamRunning)) {
            KeSetEvent(&s->idleEvent, 0, 0);
            LARGE_INTEGER to;
            to.QuadPart = -500000LL; /* 50 ms */
            (void)KeWaitForSingleObject(&s->wakeEvent, 0, 0, 0, &to);
            continue;
        }

        /* Active streaming loop */
        LARGE_INTEGER qpcFreq, qpcStart;
        qpcStart = KeQueryPerformanceCounter(&qpcFreq);
        if (qpcFreq.QuadPart <= 0) qpcFreq.QuadPart = 10000000LL;

        ULONGLONG runBytes = 0ULL;
        ULONGLONG lastNotifIdx = 0ULL;
        uint32_t  periodsSent = 0u;
        s->adspStageFill = 0u;

        while (a_load32(&s->streamRunning) && !a_load32(&s->threadStop)) {
            LARGE_INTEGER sleepLi;
            sleepLi.QuadPart = -40000LL; /* 4 ms */
            (void)KeDelayExecutionThread(0, 0, &sleepLi);

            if (!a_load32(&s->streamRunning) || a_load32(&s->threadStop)) break;

            LARGE_INTEGER qpcNow = KeQueryPerformanceCounter(NULL);
            ULONGLONG dt = (qpcNow.QuadPart > qpcStart.QuadPart)
                           ? (ULONGLONG)(qpcNow.QuadPart - qpcStart.QuadPart)
                           : 0ULL;
            /* Avoid 64-bit overflow: split seconds + remainder */
            ULONGLONG freq = (ULONGLONG)qpcFreq.QuadPart;
            ULONGLONG wholeSec = dt / freq;
            ULONGLONG remTicks = dt % freq;
            ULONGLONG targetFrames = wholeSec * O1A_SAMPLE_RATE + (remTicks * O1A_SAMPLE_RATE) / freq;
            ULONGLONG targetBytes = targetFrames * O1A_BLOCK_ALIGN;

            if (targetBytes > runBytes) {
                ULONGLONG delta = targetBytes - runBytes;
                if (delta > 15360ULL) { /* Cap catch-up to 80 ms to avoid burst stall */
                    delta = 15360ULL;
                    runBytes = targetBytes - delta;
                }

                ULONG bufSz = s->waveBufSize;
                uint8_t *va = s->waveVa;
                int mutedNow = (a_load32(&e->muted) != 0) || (a_load32(&e->faultTripped) != 0);

                KIRQL irql = KeAcquireSpinLockRaiseToDpc(&s->lock);
                ULONGLONG playPos = s->playOffset;
                KeReleaseSpinLock(&s->lock, irql);

                ULONGLONG rem = delta;
                while (rem > 0ULL && va && bufSz >= O1A_BLOCK_ALIGN) {
                    ULONG space = O1A_ADSP_PERIOD_BYTES - s->adspStageFill;
                    ULONG take = (rem < (ULONGLONG)space) ? (ULONG)rem : space;

                    /* Copy cyclically from WaveRT buffer into 3840-byte ADSP staging period */
                    ULONG copied = 0u;
                    while (copied < take) {
                        ULONG off = (ULONG)(playPos % bufSz);
                        ULONG contig = bufSz - off;
                        ULONG n = (take - copied < contig) ? (take - copied) : contig;
                        if (mutedNow) {
                            v_memzero(&s->adspStage[s->adspStageFill + copied], n);
                        } else {
                            v_memcpy(&s->adspStage[s->adspStageFill + copied], va + off, n);
                        }
                        playPos = (playPos + n) % bufSz;
                        copied += n;
                    }
                    s->adspStageFill += take;
                    rem -= take;

                    if (s->adspStageFill == O1A_ADSP_PERIOD_BYTES) {
                        o1_push_adsp_period(s);
                        s->adspStageFill = 0u;
                        periodsSent++;
                    }
                }
                runBytes += delta;

                /* Publish updated WaveRT play/write cursors & snapshot notification events */
                PKEVENT evCopy[O1A_MAX_NOTIF_EVENTS];
                ULONG evCnt = 0u;
                int shouldNotify = 0;

                irql = KeAcquireSpinLockRaiseToDpc(&s->lock);
                s->playOffset = playPos;
                if (bufSz > 0u) {
                    /* Write cursor slightly ahead (10 ms = 1920 B) or 1/2 buffer if smaller */
                    ULONG lead = (bufSz >= 3840u) ? 1920u : (bufSz / 2u);
                    s->writeOffset = (playPos + lead) % bufSz;
                }
                if (s->notifCount > 0u && bufSz > 0u) {
                    ULONG periodBytes = bufSz / s->notifCount;
                    if (periodBytes > 0u) {
                        ULONGLONG idx = runBytes / (ULONGLONG)periodBytes;
                        if (idx > lastNotifIdx) {
                            lastNotifIdx = idx;
                            shouldNotify = 1;
                            evCnt = s->notifEventCount;
                            for (ULONG k = 0; k < evCnt && k < O1A_MAX_NOTIF_EVENTS; ++k) {
                                evCopy[k] = s->notifEvents[k];
                            }
                        }
                    }
                }
                KeReleaseSpinLock(&s->lock, irql);

                if (shouldNotify) {
                    for (ULONG k = 0; k < evCnt; ++k) {
                        if (evCopy[k]) (void)KeSetEvent(evCopy[k], 0, 0);
                    }
                }
            }

            /* Apply pending Topology volume/mute changes cleanly on PASSIVE_LEVEL */
            if (a_xchg32(&e->volDirty, 0) != 0) {
                (void)KeWaitForSingleObject(&e->hwLock, 0, 0, 0, NULL);
                v_hw_apply_volume_locked(e);
                (void)KeReleaseMutex(&e->hwLock, 0);
            }

            /* Every ~200 ms (10 ADSP periods), check CS35L43 critical fault bits */
            if (periodsSent >= 10u && !a_load32(&e->faultTripped)) {
                periodsSent = 0u;
                (void)KeWaitForSingleObject(&e->hwLock, 0, 0, 0, NULL);
                if (e->hwStreaming && e->ampsPowered) {
                    for (uint32_t i = 0; i < O1AUD_VIOLIN_AMP_COUNT; ++i) {
                        uint32_t irq = 0u;
                        if (cb_i2c_rd32_be(e, O1V_AMPS[i].bus, O1V_AMPS[i].addr7,
                                           CS35L43_REG_IRQ1_STATUS1, &irq) == 0) {
                            if (irq & CS35L43_FAULT_CRIT_MASK) {
                                a_store32(&e->faultTripped, 1);
                                o1v_cs35l43_mute_all(&e->ops);
                                e->ampsPowered = 0;
                                break;
                            }
                        }
                    }
                }
                (void)KeReleaseMutex(&e->hwLock, 0);
            }
        }
        KeSetEvent(&s->idleEvent, 0, 0);
    }

    KeSetEvent(&s->idleEvent, 0, 0);
    (void)PsTerminateSystemThread(STATUS_SUCCESS);
}

static void o1_stream_stop_pump(O1WAVE_STREAM *s, int reset_pos) {
    O1AUDIO_ADAPTER *e = s->adapter;
    if (a_load32(&s->streamRunning)) {
        KeInitializeEvent(&s->idleEvent, 0 /* NotificationEvent */, 0);
        a_store32(&s->streamRunning, 0);
        KeSetEvent(&s->wakeEvent, 0, 0);
        LARGE_INTEGER to;
        to.QuadPart = -10000000LL; /* 1 s max */
        (void)KeWaitForSingleObject(&s->idleEvent, 0, 0, 0, &to);
    }
    if (s->timerBoosted) {
        (void)ExSetTimerResolution(5000u, 0);
        s->timerBoosted = 0;
    }
    (void)KeWaitForSingleObject(&e->hwLock, 0, 0, 0, NULL);
    v_hw_stream_stop_locked(e);
    (void)KeReleaseMutex(&e->hwLock, 0);

    if (reset_pos) {
        KIRQL irql = KeAcquireSpinLockRaiseToDpc(&s->lock);
        s->playOffset = 0ULL;
        s->writeOffset = 0ULL;
        KeReleaseSpinLock(&s->lock, irql);
    }
}

/* =========================================================================
 * IMiniportWaveRTStream + IMiniportWaveRTStreamNotification Implementation
 * ========================================================================= */

static int o1_validate_format(PKSDATAFORMAT fmt) {
    if (!fmt || fmt->FormatSize < sizeof(KSDATAFORMAT_WAVEFORMATEX)) return 0;
    if (!o1_guid_eq(&fmt->MajorFormat, &O1_KSDATAFORMAT_TYPE_AUDIO)) return 0;
    if (!o1_guid_eq(&fmt->SubFormat, &O1_KSDATAFORMAT_SUBTYPE_PCM)) return 0;
    if (!o1_guid_eq(&fmt->Specifier, &O1_KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)) return 0;

    const KSDATAFORMAT_WAVEFORMATEX *wf = (const KSDATAFORMAT_WAVEFORMATEX *)fmt;
    const WAVEFORMATEX *w = &wf->WaveFormatEx;
    if (w->nChannels != O1A_CHANNELS || w->nSamplesPerSec != O1A_SAMPLE_RATE || w->wBitsPerSample != O1A_BITS_PER_SAMPLE) {
        return 0;
    }
    if (w->wFormatTag == WAVE_FORMAT_PCM) return 1;
    if (w->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->FormatSize >= sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE)) {
        const KSDATAFORMAT_WAVEFORMATEXTENSIBLE *wfe = (const KSDATAFORMAT_WAVEFORMATEXTENSIBLE *)fmt;
        if (o1_guid_eq(&wfe->WaveFormatExt.SubFormat, &O1_KSDATAFORMAT_SUBTYPE_PCM)) return 1;
    }
    return 0;
}

static NTSTATUS Stream_QueryInterface(PVOID This, REFIID riid, PVOID *ppv) {
    if (!ppv) return E_POINTER;
    *ppv = NULL;
    O1WAVE_STREAM *s = (O1WAVE_STREAM *)This;
    if (o1_is_iunknown(riid) ||
        o1_guid_eq(riid, &O1_IID_IMiniportWaveRTStream) ||
        o1_guid_eq(riid, &O1_IID_IMiniportWaveRTStreamNotification)) {
        *ppv = s;
        a_inc32(&s->refCount);
        return STATUS_SUCCESS;
    }
    return E_NOINTERFACE;
}

static ULONG Stream_AddRef(PVOID This) {
    O1WAVE_STREAM *s = (O1WAVE_STREAM *)This;
    return (ULONG)a_inc32(&s->refCount);
}

static ULONG Stream_Release(PVOID This) {
    O1WAVE_STREAM *s = (O1WAVE_STREAM *)This;
    LONG r = a_dec32(&s->refCount);
    if (r == 0) {
        o1_stream_stop_pump(s, 1);
        if (s->threadObj) {
            a_store32(&s->threadStop, 1);
            KeSetEvent(&s->wakeEvent, 0, 0);
            LARGE_INTEGER to;
            to.QuadPart = -20000000LL; /* 2 s */
            (void)KeWaitForSingleObject(s->threadObj, 0, 0, 0, &to);
            ObDereferenceObject(s->threadObj);
            s->threadObj = NULL;
        }
        if (s->threadHandle) {
            (void)ZwClose(s->threadHandle);
            s->threadHandle = NULL;
        }
        if (s->waveVa && s->mdl && s->portStream) {
            s->portStream->lpVtbl->UnmapAllocatedPages(s->portStream, s->waveVa, s->mdl);
            s->portStream->lpVtbl->FreePagesFromMdl(s->portStream, s->mdl);
            s->waveVa = NULL;
            s->mdl = NULL;
        }
        if (s->portStream) {
            s->portStream->lpVtbl->Release(s->portStream);
            s->portStream = NULL;
        }
        if (s->adapter && s->adapter->activeStream == s) {
            s->adapter->activeStream = NULL;
        }
        ExFreePoolWithTag(s, O1A_POOL_TAG);
    }
    return (ULONG)r;
}

static NTSTATUS Stream_SetFormat(PVOID This, PKSDATAFORMAT DataFormat) {
    (void)This;
    return o1_validate_format(DataFormat) ? STATUS_SUCCESS : STATUS_NO_MATCH;
}

static NTSTATUS Stream_SetState(PVOID This, KSSTATE State) {
    O1WAVE_STREAM *s = (O1WAVE_STREAM *)This;
    O1AUDIO_ADAPTER *e = s->adapter;

    if (State == s->state) return STATUS_SUCCESS;

    if (State == KSSTATE_RUN) {
        if (!s->waveVa || s->waveBufSize < O1A_BLOCK_ALIGN) return STATUS_INVALID_DEVICE_STATE;

        (void)KeWaitForSingleObject(&e->hwLock, 0, 0, 0, NULL);
        uint32_t wrp = O1A_ADSP_PREFILL;
        int rc = v_hw_stream_start_locked(e, &wrp);
        (void)KeReleaseMutex(&e->hwLock, 0);
        if (rc != 0) return STATUS_UNSUCCESSFUL;

        s->adspWrPeriods = wrp;
        if (!s->timerBoosted) {
            (void)ExSetTimerResolution(5000u, 1);
            s->timerBoosted = 1;
        }
        KeInitializeEvent(&s->idleEvent, 0, 0);
        a_store32(&s->streamRunning, 1);
        KeSetEvent(&s->wakeEvent, 0, 0);
    } else if (State == KSSTATE_PAUSE || State == KSSTATE_ACQUIRE || State == KSSTATE_STOP) {
        o1_stream_stop_pump(s, (State == KSSTATE_STOP) ? 1 : 0);
    }

    s->state = State;
    return STATUS_SUCCESS;
}

static NTSTATUS Stream_GetPosition(PVOID This, PKSAUDIO_POSITION Position) {
    if (!Position) return STATUS_INVALID_PARAMETER;
    O1WAVE_STREAM *s = (O1WAVE_STREAM *)This;
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&s->lock);
    Position->PlayOffset  = s->playOffset;
    Position->WriteOffset = s->writeOffset;
    KeReleaseSpinLock(&s->lock, irql);
    return STATUS_SUCCESS;
}

static NTSTATUS Stream_AllocateInternal(O1WAVE_STREAM *s, ULONG NotificationCount,
                                        ULONG RequestedSize, PMDL *AudioBufferMdl,
                                        ULONG *ActualSize, ULONG *OffsetFromFirstPage,
                                        MEMORY_CACHING_TYPE *CacheType)
{
    if (!AudioBufferMdl || !ActualSize || !OffsetFromFirstPage || !CacheType || !s->portStream) {
        return STATUS_INVALID_PARAMETER;
    }
    if (s->mdl) {
        o1_stream_stop_pump(s, 1);
        if (s->waveVa) s->portStream->lpVtbl->UnmapAllocatedPages(s->portStream, s->waveVa, s->mdl);
        s->portStream->lpVtbl->FreePagesFromMdl(s->portStream, s->mdl);
        s->waveVa = NULL;
        s->mdl = NULL;
        s->waveBufSize = 0u;
    }

    /* Round RequestedSize cleanly to frame & notification-count alignment */
    ULONG align = O1A_BLOCK_ALIGN;
    if (NotificationCount > 0u) align = NotificationCount * O1A_BLOCK_ALIGN;
    ULONG actual = RequestedSize;
    if (actual < 3840u) actual = 3840u;        /* min 20 ms */
    if (actual > 262144u) actual = 262144u;    /* max 256 KiB */
    actual = ((actual + align - 1u) / align) * align;
    SIZE_T allocBytes = (SIZE_T)((actual + 4095u) & ~4095u);

    PHYSICAL_ADDRESS highAddr;
    highAddr.QuadPart = 0xFFFFFFFFFFFFFFFFLL;
    PMDL mdl = s->portStream->lpVtbl->AllocatePagesForMdl(s->portStream, highAddr, allocBytes);
    if (!mdl) return STATUS_INSUFFICIENT_RESOURCES;

    uint8_t *va = (uint8_t *)s->portStream->lpVtbl->MapAllocatedPages(s->portStream, mdl, MmCached);
    if (!va) {
        s->portStream->lpVtbl->FreePagesFromMdl(s->portStream, mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    v_memzero(va, allocBytes);

    s->mdl = mdl;
    s->waveVa = va;
    s->waveBufSize = actual;
    s->notifCount = NotificationCount;
    s->playOffset = 0ULL;
    s->writeOffset = 0ULL;

    *AudioBufferMdl = mdl;
    *ActualSize = actual;
    *OffsetFromFirstPage = 0u;
    *CacheType = MmCached;
    return STATUS_SUCCESS;
}

static NTSTATUS Stream_AllocateAudioBuffer(PVOID This, ULONG RequestedSize, PMDL *AudioBufferMdl,
                                           ULONG *ActualSize, ULONG *OffsetFromFirstPage,
                                           MEMORY_CACHING_TYPE *CacheType)
{
    return Stream_AllocateInternal((O1WAVE_STREAM *)This, 0u, RequestedSize, AudioBufferMdl,
                                   ActualSize, OffsetFromFirstPage, CacheType);
}

static void Stream_FreeAudioBuffer(PVOID This, PMDL AudioBufferMdl, ULONG BufferSize) {
    (void)BufferSize;
    O1WAVE_STREAM *s = (O1WAVE_STREAM *)This;
    o1_stream_stop_pump(s, 1);
    if (AudioBufferMdl && s->portStream) {
        if (s->waveVa && s->mdl == AudioBufferMdl) {
            s->portStream->lpVtbl->UnmapAllocatedPages(s->portStream, s->waveVa, AudioBufferMdl);
            s->waveVa = NULL;
        }
        s->portStream->lpVtbl->FreePagesFromMdl(s->portStream, AudioBufferMdl);
        if (s->mdl == AudioBufferMdl) {
            s->mdl = NULL;
            s->waveBufSize = 0u;
        }
    }
}

static void Stream_GetHWLatency(PVOID This, KSRTAUDIO_HWLATENCY *hwLatency) {
    (void)This;
    if (hwLatency) {
        hwLatency->FifoSize     = O1A_ADSP_PERIOD_BYTES; /* 3840 B = 20 ms */
        hwLatency->ChipsetDelay = 0u;
        hwLatency->CodecDelay   = 20u;
    }
}

static NTSTATUS Stream_GetPositionRegister(PVOID This, KSRTAUDIO_HWREGISTER *Register) {
    (void)This; (void)Register;
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS Stream_GetClockRegister(PVOID This, KSRTAUDIO_HWREGISTER *Register) {
    (void)This; (void)Register;
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS Stream_AllocateBufferWithNotification(PVOID This, ULONG NotificationCount,
                                                      ULONG RequestedSize, PMDL *AudioBufferMdl,
                                                      ULONG *ActualSize, ULONG *OffsetFromFirstPage,
                                                      MEMORY_CACHING_TYPE *CacheType)
{
    if (NotificationCount == 0u || NotificationCount > 16u) return STATUS_INVALID_PARAMETER;
    return Stream_AllocateInternal((O1WAVE_STREAM *)This, NotificationCount, RequestedSize,
                                   AudioBufferMdl, ActualSize, OffsetFromFirstPage, CacheType);
}

static void Stream_FreeBufferWithNotification(PVOID This, PMDL AudioBufferMdl, ULONG BufferSize) {
    Stream_FreeAudioBuffer(This, AudioBufferMdl, BufferSize);
}

static NTSTATUS Stream_RegisterNotificationEvent(PVOID This, PKEVENT NotificationEvent) {
    if (!NotificationEvent) return STATUS_INVALID_PARAMETER;
    O1WAVE_STREAM *s = (O1WAVE_STREAM *)This;
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&s->lock);
    for (ULONG i = 0; i < s->notifEventCount; ++i) {
        if (s->notifEvents[i] == NotificationEvent) {
            KeReleaseSpinLock(&s->lock, irql);
            return STATUS_SUCCESS;
        }
    }
    if (s->notifEventCount >= O1A_MAX_NOTIF_EVENTS) {
        KeReleaseSpinLock(&s->lock, irql);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    s->notifEvents[s->notifEventCount++] = NotificationEvent;
    KeReleaseSpinLock(&s->lock, irql);
    return STATUS_SUCCESS;
}

static NTSTATUS Stream_UnregisterNotificationEvent(PVOID This, PKEVENT NotificationEvent) {
    if (!NotificationEvent) return STATUS_INVALID_PARAMETER;
    O1WAVE_STREAM *s = (O1WAVE_STREAM *)This;
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&s->lock);
    for (ULONG i = 0; i < s->notifEventCount; ++i) {
        if (s->notifEvents[i] == NotificationEvent) {
            for (ULONG j = i + 1u; j < s->notifEventCount; ++j) {
                s->notifEvents[j - 1u] = s->notifEvents[j];
            }
            s->notifEventCount--;
            s->notifEvents[s->notifEventCount] = NULL;
            break;
        }
    }
    KeReleaseSpinLock(&s->lock, irql);
    return STATUS_SUCCESS;
}

static const IMiniportWaveRTStreamNotificationVtbl g_StreamVtbl = {
    Stream_QueryInterface,
    Stream_AddRef,
    Stream_Release,
    Stream_SetFormat,
    Stream_SetState,
    Stream_GetPosition,
    Stream_AllocateAudioBuffer,
    Stream_FreeAudioBuffer,
    Stream_GetHWLatency,
    Stream_GetPositionRegister,
    Stream_GetClockRegister,
    Stream_AllocateBufferWithNotification,
    Stream_FreeBufferWithNotification,
    Stream_RegisterNotificationEvent,
    Stream_UnregisterNotificationEvent
};

/* =========================================================================
 * WaveRT Filter Descriptor & IMiniportWaveRT Implementation
 * ========================================================================= */

static KSDATARANGE_AUDIO g_WavePinDataRangesStream[] = {
    {
        {
            {
                sizeof(KSDATARANGE_AUDIO),
                0u,
                0u,
                0u,
                /* MajorFormat */ { 0x73647561u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } },
                /* SubFormat   */ { 0x00000001u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } },
                /* Specifier   */ { 0x05589F81u, 0xC356u, 0x11CEu, { 0xBFu, 0x01u, 0x00u, 0xAAu, 0x00u, 0x55u, 0x59u, 0x5Au } }
            }
        },
        O1A_CHANNELS,
        O1A_BITS_PER_SAMPLE,
        O1A_BITS_PER_SAMPLE,
        O1A_SAMPLE_RATE,
        O1A_SAMPLE_RATE
    }
};

static const PKSDATARANGE g_WavePinDataRangePtrsStream[] = {
    (PKSDATARANGE)&g_WavePinDataRangesStream[0]
};

static KSDATARANGE g_PinDataRangesAnalog[] = {
    {
        {
            sizeof(KSDATARANGE),
            0u,
            0u,
            0u,
            /* MajorFormat */ { 0x73647561u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } },
            /* SubFormat   */ { 0x6DBA3190u, 0x67BDu, 0x11CFu, { 0xA0u, 0xF7u, 0x00u, 0x20u, 0xAFu, 0xD1u, 0x56u, 0xE4u } },
            /* Specifier   */ { 0x0F6417D6u, 0xC318u, 0x11D0u, { 0xA4u, 0x3Fu, 0x00u, 0xA0u, 0xC9u, 0x22u, 0x31u, 0x96u } }
        }
    }
};

static const PKSDATARANGE g_PinDataRangePtrsAnalog[] = {
    &g_PinDataRangesAnalog[0]
};

static const PCPIN_DESCRIPTOR g_WavePins[] = {
    /* Pin 0: Wave Render Sink */
    {
        1u, 1u, 0u,
        NULL,
        {
            0u, NULL,
            0u, NULL,
            1u, g_WavePinDataRangePtrsStream,
            KSPIN_DATAFLOW_IN,
            KSPIN_COMMUNICATION_SINK,
            &O1_KSCATEGORY_AUDIO,
            NULL,
            { 0LL }
        }
    },
    /* Pin 1: Wave Bridge Output -> Topology Pin 0 */
    {
        0u, 0u, 0u,
        NULL,
        {
            0u, NULL,
            0u, NULL,
            1u, g_PinDataRangePtrsAnalog,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_NONE,
            &O1_KSCATEGORY_AUDIO,
            NULL,
            { 0LL }
        }
    }
};

static const PCNODE_DESCRIPTOR g_WaveNodes[] = {
    { 0u, NULL, &O1_KSNODETYPE_DAC, NULL }
};

static const PCCONNECTION_DESCRIPTOR g_WaveConnections[] = {
    { KSFILTER_NODE, 0u, 0u, 1u },
    { 0u, 0u, KSFILTER_NODE, 1u }
};

static const GUID g_WaveCategories[] = {
    { 0x6994AD04u, 0x93EFu, 0x11D0u, { 0xA3u, 0xCCu, 0x00u, 0xA0u, 0xC9u, 0x22u, 0x31u, 0x96u } }, /* AUDIO */
    { 0x65E8773Eu, 0x8F56u, 0x11D0u, { 0xA3u, 0xB9u, 0x00u, 0xA0u, 0xC9u, 0x22u, 0x31u, 0x96u } }, /* RENDER */
    { 0xEB115FFCu, 0x10C8u, 0x4964u, { 0x83u, 0x1Du, 0x6Du, 0xCBu, 0x02u, 0xE6u, 0xF2u, 0x3Fu } }  /* REALTIME */
};

static PCFILTER_DESCRIPTOR g_WaveFilterDesc = {
    0u,
    NULL,
    sizeof(PCPIN_DESCRIPTOR),
    2u,
    g_WavePins,
    sizeof(PCNODE_DESCRIPTOR),
    1u,
    g_WaveNodes,
    2u,
    g_WaveConnections,
    3u,
    g_WaveCategories
};

static NTSTATUS Wave_QueryInterface(PVOID This, REFIID riid, PVOID *ppv) {
    if (!ppv) return E_POINTER;
    *ppv = NULL;
    O1MINIPORT_WAVE *w = (O1MINIPORT_WAVE *)This;
    if (o1_is_iunknown(riid) || o1_guid_eq(riid, &O1_IID_IMiniport) || o1_guid_eq(riid, &O1_IID_IMiniportWaveRT)) {
        *ppv = w;
        a_inc32(&w->refCount);
        return STATUS_SUCCESS;
    }
    return E_NOINTERFACE;
}

static ULONG Wave_AddRef(PVOID This) {
    O1MINIPORT_WAVE *w = (O1MINIPORT_WAVE *)This;
    return (ULONG)a_inc32(&w->refCount);
}

static ULONG Wave_Release(PVOID This) {
    O1MINIPORT_WAVE *w = (O1MINIPORT_WAVE *)This;
    LONG r = a_dec32(&w->refCount);
    if (r == 0 && w->port) {
        w->port->lpVtbl->Release(w->port);
        w->port = NULL;
    }
    return (ULONG)r;
}

static NTSTATUS Wave_GetDescription(PVOID This, PPCFILTER_DESCRIPTOR *Description) {
    (void)This;
    if (!Description) return STATUS_INVALID_PARAMETER;
    *Description = &g_WaveFilterDesc;
    return STATUS_SUCCESS;
}

static NTSTATUS Wave_DataRangeIntersection(PVOID This, ULONG PinId, PKSDATARANGE DataRange,
                                           PKSDATARANGE MatchingDataRange, ULONG OutputBufferLength,
                                           PVOID ResultantFormat, ULONG *ResultantFormatLength)
{
    (void)This; (void)MatchingDataRange;
    if (PinId != 0u || !DataRange || !ResultantFormatLength) return STATUS_INVALID_PARAMETER;
    if (!o1_guid_eq(&DataRange->MajorFormat, &O1_KSDATAFORMAT_TYPE_AUDIO)) return STATUS_NO_MATCH;

    /* Check KSDATARANGE_AUDIO constraints if provided */
    if (DataRange->FormatSize >= sizeof(KSDATARANGE_AUDIO)) {
        const KSDATARANGE_AUDIO *a = (const KSDATARANGE_AUDIO *)DataRange;
        if (a->MaximumChannels < O1A_CHANNELS ||
            a->MinimumBitsPerSample > O1A_BITS_PER_SAMPLE || a->MaximumBitsPerSample < O1A_BITS_PER_SAMPLE ||
            a->MinimumSampleFrequency > O1A_SAMPLE_RATE   || a->MaximumSampleFrequency < O1A_SAMPLE_RATE) {
            return STATUS_NO_MATCH;
        }
    }

    const ULONG need = (ULONG)sizeof(KSDATAFORMAT_WAVEFORMATEX);
    *ResultantFormatLength = need;
    if (OutputBufferLength == 0u) return STATUS_BUFFER_OVERFLOW;
    if (OutputBufferLength < need || !ResultantFormat) return STATUS_BUFFER_TOO_SMALL;

    KSDATAFORMAT_WAVEFORMATEX *out = (KSDATAFORMAT_WAVEFORMATEX *)ResultantFormat;
    v_memzero(out, sizeof(*out));
    out->DataFormat.FormatSize   = need;
    out->DataFormat.SampleSize   = O1A_BLOCK_ALIGN;
    out->DataFormat.MajorFormat  = O1_KSDATAFORMAT_TYPE_AUDIO;
    out->DataFormat.SubFormat    = O1_KSDATAFORMAT_SUBTYPE_PCM;
    out->DataFormat.Specifier    = O1_KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
    out->WaveFormatEx.wFormatTag      = WAVE_FORMAT_PCM;
    out->WaveFormatEx.nChannels       = O1A_CHANNELS;
    out->WaveFormatEx.nSamplesPerSec  = O1A_SAMPLE_RATE;
    out->WaveFormatEx.nAvgBytesPerSec = O1A_BYTES_PER_SEC;
    out->WaveFormatEx.nBlockAlign     = O1A_BLOCK_ALIGN;
    out->WaveFormatEx.wBitsPerSample  = O1A_BITS_PER_SAMPLE;
    out->WaveFormatEx.cbSize          = 0u;
    return STATUS_SUCCESS;
}

static NTSTATUS Wave_Init(PVOID This, PUNKNOWN UnknownAdapter, PRESOURCELIST ResourceList, PPORTWAVERT Port) {
    (void)UnknownAdapter; (void)ResourceList;
    O1MINIPORT_WAVE *w = (O1MINIPORT_WAVE *)This;
    if (!Port) return STATUS_INVALID_PARAMETER;
    w->port = Port;
    Port->lpVtbl->AddRef(Port);
    return STATUS_SUCCESS;
}

static NTSTATUS Wave_NewStream(PVOID This, PMINIPORTWAVERTSTREAM *Stream, PPORTWAVERTSTREAM PortStream,
                               ULONG Pin, BOOLEAN Capture, PKSDATAFORMAT DataFormat)
{
    O1MINIPORT_WAVE *w = (O1MINIPORT_WAVE *)This;
    if (!Stream || !PortStream || Pin != 0u || Capture) return STATUS_INVALID_PARAMETER;
    if (!o1_validate_format(DataFormat)) return STATUS_NO_MATCH;

    O1WAVE_STREAM *s = (O1WAVE_STREAM *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(O1WAVE_STREAM), O1A_POOL_TAG);
    if (!s) return STATUS_INSUFFICIENT_RESOURCES;
    v_memzero(s, sizeof(*s));

    s->lpVtbl     = &g_StreamVtbl;
    s->refCount   = 1;
    s->adapter    = w->adapter;
    s->portStream = PortStream;
    s->state      = KSSTATE_STOP;
    PortStream->lpVtbl->AddRef(PortStream);
    KeInitializeSpinLock(&s->lock);
    KeInitializeEvent(&s->wakeEvent, 1 /* SynchronizationEvent */, 0);
    KeInitializeEvent(&s->idleEvent, 0 /* NotificationEvent */, 1);

    OBJECT_ATTRIBUTES oa;
    v_memzero(&oa, sizeof(oa));
    oa.Length = sizeof(oa);
    oa.Attributes = OBJ_KERNEL_HANDLE;

    NTSTATUS st = PsCreateSystemThread(&s->threadHandle, THREAD_ALL_ACCESS, &oa, NULL, NULL, o1_pump_thread_proc, s);
    if (!NT_SUCCESS(st)) {
        PortStream->lpVtbl->Release(PortStream);
        ExFreePoolWithTag(s, O1A_POOL_TAG);
        return st;
    }
    (void)ObReferenceObjectByHandle(s->threadHandle, THREAD_ALL_ACCESS, NULL, 0, &s->threadObj, NULL);

    w->adapter->activeStream = s;
    *Stream = (PMINIPORTWAVERTSTREAM)s;
    return STATUS_SUCCESS;
}

static NTSTATUS Wave_GetDeviceDescription(PVOID This, PDEVICE_DESCRIPTION DeviceDescription) {
    (void)This;
    if (!DeviceDescription) return STATUS_INVALID_PARAMETER;
    v_memzero(DeviceDescription, sizeof(DEVICE_DESCRIPTION));
    DeviceDescription->Master            = 1u;
    DeviceDescription->ScatterGather     = 1u;
    DeviceDescription->Dma32BitAddresses = 1u;
    DeviceDescription->InterfaceType     = PCIBus;
    DeviceDescription->MaximumLength     = 0xFFFFFFFFu;
    return STATUS_SUCCESS;
}

static const IMiniportWaveRTVtbl g_WaveVtbl = {
    Wave_QueryInterface,
    Wave_AddRef,
    Wave_Release,
    Wave_GetDescription,
    Wave_DataRangeIntersection,
    Wave_Init,
    Wave_NewStream,
    Wave_GetDeviceDescription
};

/* =========================================================================
 * Topology Property Handlers (Volume, Mute, CPU Resources, Jack Description)
 * ========================================================================= */

static NTSTATUS Topo_HandleVolume(PPCPROPERTY_REQUEST req) {
    O1AUDIO_ADAPTER *e = &g_adapter;
    if (req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        const ULONG total = (ULONG)(sizeof(KSPROPERTY_DESCRIPTION) +
                                    sizeof(KSPROPERTY_MEMBERSHEADER) +
                                    2u * sizeof(KSPROPERTY_STEPPING_LONG));
        if (req->ValueSize == sizeof(ULONG) && req->Value) {
            *(ULONG *)req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            return STATUS_SUCCESS;
        }
        if (req->ValueSize == sizeof(KSPROPERTY_DESCRIPTION) && req->Value) {
            PKSPROPERTY_DESCRIPTION d = (PKSPROPERTY_DESCRIPTION)req->Value;
            v_memzero(d, sizeof(*d));
            d->AccessFlags      = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            d->DescriptionSize  = total;
            d->PropTypeSet.Set  = O1_KSPROPTYPESETID_General;
            d->PropTypeSet.Id   = VT_I4;
            d->MembersListCount = 1u;
            return STATUS_SUCCESS;
        }
        if (req->ValueSize >= total && req->Value) {
            PKSPROPERTY_DESCRIPTION d = (PKSPROPERTY_DESCRIPTION)req->Value;
            v_memzero(d, total);
            d->AccessFlags      = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            d->DescriptionSize  = total;
            d->PropTypeSet.Set  = O1_KSPROPTYPESETID_General;
            d->PropTypeSet.Id   = VT_I4;
            d->MembersListCount = 1u;

            PKSPROPERTY_MEMBERSHEADER m = (PKSPROPERTY_MEMBERSHEADER)(d + 1);
            m->MembersFlags = KSPROPERTY_MEMBER_STEPPEDRANGES;
            m->MembersSize  = sizeof(KSPROPERTY_STEPPING_LONG);
            m->MembersCount = 2u;
            m->Flags        = KSPROPERTY_MEMBER_FLAG_BASICSUPPORT_MULTICHANNEL |
                              KSPROPERTY_MEMBER_FLAG_BASICSUPPORT_UNIFORM;

            PKSPROPERTY_STEPPING_LONG r = (PKSPROPERTY_STEPPING_LONG)(m + 1);
            for (ULONG i = 0; i < 2u; ++i) {
                r[i].SteppingDelta        = O1A_VOL_STEP_DB_FIXED;
                r[i].Reserved             = 0u;
                r[i].Bounds.SignedMinimum = O1A_VOL_MIN_DB_FIXED;
                r[i].Bounds.SignedMaximum = O1A_VOL_MAX_DB_FIXED;
            }
            req->ValueSize = total;
            return STATUS_SUCCESS;
        }
        req->ValueSize = total;
        return (req->ValueSize == 0u) ? STATUS_BUFFER_OVERFLOW : STATUS_BUFFER_TOO_SMALL;
    }

    if (!req->Value || req->ValueSize < sizeof(LONG)) {
        req->ValueSize = sizeof(LONG);
        return STATUS_BUFFER_TOO_SMALL;
    }

    LONG ch = -1;
    if (req->Instance && req->InstanceSize >= sizeof(LONG)) ch = *(const LONG *)req->Instance;

    if (req->Verb & KSPROPERTY_TYPE_GET) {
        ULONG idx = (ch == 1) ? 1u : 0u;
        *(LONG *)req->Value = a_load32(&e->winVolFixed[idx]);
        req->ValueSize = sizeof(LONG);
        return STATUS_SUCCESS;
    }
    if (req->Verb & KSPROPERTY_TYPE_SET) {
        LONG val = *(const LONG *)req->Value;
        if (val > O1A_VOL_MAX_DB_FIXED) val = O1A_VOL_MAX_DB_FIXED;
        if (val < O1A_VOL_MIN_DB_FIXED) val = O1A_VOL_MIN_DB_FIXED;
        if (ch == 0) {
            a_store32(&e->winVolFixed[0], val);
        } else if (ch == 1) {
            a_store32(&e->winVolFixed[1], val);
        } else {
            a_store32(&e->winVolFixed[0], val);
            a_store32(&e->winVolFixed[1], val);
        }
        a_store32(&e->volDirty, 1);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS Topo_HandleMute(PPCPROPERTY_REQUEST req) {
    O1AUDIO_ADAPTER *e = &g_adapter;
    if (req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        if (req->ValueSize == sizeof(ULONG) && req->Value) {
            *(ULONG *)req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            return STATUS_SUCCESS;
        }
        if (req->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION) && req->Value) {
            PKSPROPERTY_DESCRIPTION d = (PKSPROPERTY_DESCRIPTION)req->Value;
            v_memzero(d, sizeof(*d));
            d->AccessFlags      = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            d->DescriptionSize  = sizeof(KSPROPERTY_DESCRIPTION);
            d->PropTypeSet.Set  = O1_KSPROPTYPESETID_General;
            d->PropTypeSet.Id   = VT_BOOL;
            d->MembersListCount = 0u;
            req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
            return STATUS_SUCCESS;
        }
        req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
        return STATUS_BUFFER_TOO_SMALL;
    }

    if (!req->Value || req->ValueSize < sizeof(BOOL)) {
        req->ValueSize = sizeof(BOOL);
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (req->Verb & KSPROPERTY_TYPE_GET) {
        *(BOOL *)req->Value = a_load32(&e->muted) ? 1 : 0;
        req->ValueSize = sizeof(BOOL);
        return STATUS_SUCCESS;
    }
    if (req->Verb & KSPROPERTY_TYPE_SET) {
        LONG m = (*(const BOOL *)req->Value) ? 1 : 0;
        a_store32(&e->muted, m);
        a_store32(&e->volDirty, 1);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS Topo_HandleCpuResources(PPCPROPERTY_REQUEST req) {
    if (req->Verb & KSPROPERTY_TYPE_GET) {
        if (!req->Value || req->ValueSize < sizeof(ULONG)) {
            req->ValueSize = sizeof(ULONG);
            return STATUS_BUFFER_TOO_SMALL;
        }
        *(ULONG *)req->Value = KSAUDIO_CPU_RESOURCES_NOT_HOST_CPU;
        req->ValueSize = sizeof(ULONG);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS Topo_HandleJackDescription(PPCPROPERTY_REQUEST req) {
    if (req->Verb & KSPROPERTY_TYPE_GET) {
        const ULONG need = (ULONG)sizeof(KSJACK_DESCRIPTION);
        if (req->ValueSize == 0u) {
            req->ValueSize = need;
            return STATUS_BUFFER_OVERFLOW;
        }
        if (!req->Value || req->ValueSize < need) {
            req->ValueSize = need;
            return STATUS_BUFFER_TOO_SMALL;
        }
        PKSJACK_DESCRIPTION j = (PKSJACK_DESCRIPTION)req->Value;
        j->ChannelMapping = KSAUDIO_SPEAKER_STEREO;
        j->Color          = 0x00000000u;
        j->ConnectionType = 3u; /* eConnTypeAtapiInternal */
        j->GeoLocation    = 9u; /* eGeoLocInsideMobileLid */
        j->GenLocation    = 0u; /* eGenLocPrimaryBox */
        j->PortConnection = 1u; /* ePortConnIntegratedDevice */
        j->IsConnected    = 1;
        req->ValueSize = need;
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

/* =========================================================================
 * Topology Filter Descriptor & IMiniportTopology Implementation
 * ========================================================================= */

static const PCPROPERTY_ITEM g_TopoVolProps[] = {
    {
        &O1_KSPROPSETID_Audio,
        KSPROPERTY_AUDIO_VOLUMELEVEL,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_SET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        Topo_HandleVolume
    },
    {
        &O1_KSPROPSETID_Audio,
        KSPROPERTY_AUDIO_CPU_RESOURCES,
        PCPROPERTY_ITEM_FLAG_GET,
        Topo_HandleCpuResources
    }
};

static const PCAUTOMATION_TABLE g_TopoVolAutomation = {
    sizeof(PCPROPERTY_ITEM), 2u, g_TopoVolProps,
    0u, 0u, NULL,
    0u, 0u, NULL,
    0u
};

static const PCPROPERTY_ITEM g_TopoMuteProps[] = {
    {
        &O1_KSPROPSETID_Audio,
        KSPROPERTY_AUDIO_MUTE,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_SET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        Topo_HandleMute
    },
    {
        &O1_KSPROPSETID_Audio,
        KSPROPERTY_AUDIO_CPU_RESOURCES,
        PCPROPERTY_ITEM_FLAG_GET,
        Topo_HandleCpuResources
    }
};

static const PCAUTOMATION_TABLE g_TopoMuteAutomation = {
    sizeof(PCPROPERTY_ITEM), 2u, g_TopoMuteProps,
    0u, 0u, NULL,
    0u, 0u, NULL,
    0u
};

static const PCPROPERTY_ITEM g_TopoFilterProps[] = {
    {
        &O1_KSPROPSETID_Jack,
        KSPROPERTY_JACK_DESCRIPTION,
        PCPROPERTY_ITEM_FLAG_GET,
        Topo_HandleJackDescription
    }
};

static const PCAUTOMATION_TABLE g_TopoFilterAutomation = {
    sizeof(PCPROPERTY_ITEM), 1u, g_TopoFilterProps,
    0u, 0u, NULL,
    0u, 0u, NULL,
    0u
};

static const PCPIN_DESCRIPTOR g_TopoPins[] = {
    /* Pin 0: Bridge Input <- WaveRT Pin 1 */
    {
        0u, 0u, 0u,
        NULL,
        {
            0u, NULL,
            0u, NULL,
            1u, g_PinDataRangePtrsAnalog,
            KSPIN_DATAFLOW_IN,
            KSPIN_COMMUNICATION_NONE,
            &O1_KSCATEGORY_AUDIO,
            NULL,
            { 0LL }
        }
    },
    /* Pin 1: Internal Speaker Bridge Output */
    {
        0u, 0u, 0u,
        NULL,
        {
            0u, NULL,
            0u, NULL,
            1u, g_PinDataRangePtrsAnalog,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_NONE,
            &O1_KSNODETYPE_SPEAKER,
            NULL,
            { 0LL }
        }
    }
};

static const PCNODE_DESCRIPTOR g_TopoNodes[] = {
    { 0u, &g_TopoVolAutomation,  &O1_KSNODETYPE_VOLUME, &O1_KSAUDFNAME_MASTER_VOLUME },
    { 0u, &g_TopoMuteAutomation, &O1_KSNODETYPE_MUTE,   &O1_KSAUDFNAME_MASTER_MUTE   }
};

static const PCCONNECTION_DESCRIPTOR g_TopoConnections[] = {
    { KSFILTER_NODE, 0u, 0u, 1u }, /* Pin 0 -> Volume In  */
    { 0u, 0u, 1u, 1u },            /* Volume Out -> Mute In */
    { 1u, 0u, KSFILTER_NODE, 1u }  /* Mute Out -> Speaker Pin 1 */
};

static const GUID g_TopoCategories[] = {
    { 0x6994AD04u, 0x93EFu, 0x11D0u, { 0xA3u, 0xCCu, 0x00u, 0xA0u, 0xC9u, 0x22u, 0x31u, 0x96u } }, /* AUDIO */
    { 0xDDA54A40u, 0x1E4Cu, 0x11D1u, { 0xA0u, 0x50u, 0x40u, 0x57u, 0x05u, 0xC1u, 0x00u, 0x00u } }  /* TOPOLOGY */
};

static PCFILTER_DESCRIPTOR g_TopoFilterDesc = {
    0u,
    &g_TopoFilterAutomation,
    sizeof(PCPIN_DESCRIPTOR),
    2u,
    g_TopoPins,
    sizeof(PCNODE_DESCRIPTOR),
    2u,
    g_TopoNodes,
    3u,
    g_TopoConnections,
    2u,
    g_TopoCategories
};

static NTSTATUS Topo_QueryInterface(PVOID This, REFIID riid, PVOID *ppv) {
    if (!ppv) return E_POINTER;
    *ppv = NULL;
    O1MINIPORT_TOPO *t = (O1MINIPORT_TOPO *)This;
    if (o1_is_iunknown(riid) || o1_guid_eq(riid, &O1_IID_IMiniport) || o1_guid_eq(riid, &O1_IID_IMiniportTopology)) {
        *ppv = t;
        a_inc32(&t->refCount);
        return STATUS_SUCCESS;
    }
    return E_NOINTERFACE;
}

static ULONG Topo_AddRef(PVOID This) {
    O1MINIPORT_TOPO *t = (O1MINIPORT_TOPO *)This;
    return (ULONG)a_inc32(&t->refCount);
}

static ULONG Topo_Release(PVOID This) {
    O1MINIPORT_TOPO *t = (O1MINIPORT_TOPO *)This;
    LONG r = a_dec32(&t->refCount);
    if (r == 0 && t->port) {
        t->port->lpVtbl->Release(t->port);
        t->port = NULL;
    }
    return (ULONG)r;
}

static NTSTATUS Topo_GetDescription(PVOID This, PPCFILTER_DESCRIPTOR *Description) {
    (void)This;
    if (!Description) return STATUS_INVALID_PARAMETER;
    *Description = &g_TopoFilterDesc;
    return STATUS_SUCCESS;
}

static NTSTATUS Topo_DataRangeIntersection(PVOID This, ULONG PinId, PKSDATARANGE DataRange,
                                           PKSDATARANGE MatchingDataRange, ULONG OutputBufferLength,
                                           PVOID ResultantFormat, ULONG *ResultantFormatLength)
{
    (void)This; (void)PinId; (void)DataRange; (void)MatchingDataRange;
    (void)OutputBufferLength; (void)ResultantFormat; (void)ResultantFormatLength;
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS Topo_Init(PVOID This, PUNKNOWN UnknownAdapter, PRESOURCELIST ResourceList, PPORTTOPOLOGY Port) {
    (void)UnknownAdapter; (void)ResourceList;
    O1MINIPORT_TOPO *t = (O1MINIPORT_TOPO *)This;
    if (!Port) return STATUS_INVALID_PARAMETER;
    t->port = Port;
    Port->lpVtbl->AddRef(Port);
    return STATUS_SUCCESS;
}

static const IMiniportTopologyVtbl g_TopoVtbl = {
    Topo_QueryInterface,
    Topo_AddRef,
    Topo_Release,
    Topo_GetDescription,
    Topo_DataRangeIntersection,
    Topo_Init
};

/* =========================================================================
 * IAdapterPowerManagement (Unconditional Mute on Sleep/D3, Re-verify on D0)
 * ========================================================================= */

static NTSTATUS Pwr_QueryInterface(PVOID This, REFIID riid, PVOID *ppv) {
    if (!ppv) return E_POINTER;
    *ppv = NULL;
    O1POWER_MGMT *p = (O1POWER_MGMT *)This;
    if (o1_is_iunknown(riid) || o1_guid_eq(riid, &O1_IID_IAdapterPowerManagement)) {
        *ppv = p;
        a_inc32(&p->refCount);
        return STATUS_SUCCESS;
    }
    return E_NOINTERFACE;
}

static ULONG Pwr_AddRef(PVOID This) {
    O1POWER_MGMT *p = (O1POWER_MGMT *)This;
    return (ULONG)a_inc32(&p->refCount);
}

static ULONG Pwr_Release(PVOID This) {
    O1POWER_MGMT *p = (O1POWER_MGMT *)This;
    return (ULONG)a_dec32(&p->refCount);
}

static void Pwr_PowerChangeState(PVOID This, POWER_STATE NewState) {
    O1POWER_MGMT *p = (O1POWER_MGMT *)This;
    O1AUDIO_ADAPTER *e = p->adapter;
    if (!e || !e->hwMapped) return;

    if (NewState.DeviceState == PowerDeviceD0) {
        (void)KeWaitForSingleObject(&e->hwLock, 0, 0, 0, NULL);
        v_hw_bringup_locked(e);
        (void)KeReleaseMutex(&e->hwLock, 0);
    } else {
        if (e->activeStream) o1_stream_stop_pump(e->activeStream, 0);
        (void)KeWaitForSingleObject(&e->hwLock, 0, 0, 0, NULL);
        v_hw_stream_stop_locked(e);
        (void)KeReleaseMutex(&e->hwLock, 0);
    }
}

static NTSTATUS Pwr_QueryPowerChangeState(PVOID This, POWER_STATE NewStateQuery) {
    (void)This; (void)NewStateQuery;
    return STATUS_SUCCESS;
}

static NTSTATUS Pwr_QueryDeviceCapabilities(PVOID This, PVOID PowerDeviceCaps) {
    (void)This; (void)PowerDeviceCaps;
    return STATUS_SUCCESS;
}

static const IAdapterPowerManagementVtbl g_PwrVtbl = {
    Pwr_QueryInterface,
    Pwr_AddRef,
    Pwr_Release,
    Pwr_PowerChangeState,
    Pwr_QueryPowerChangeState,
    Pwr_QueryDeviceCapabilities
};

/* =========================================================================
 * PortCls Adapter Lifecycle (StartDevice, AddDevice, PnP/Shutdown Wrapper)
 * ========================================================================= */

static NTSTATUS O1StartDevice(PDEVICE_OBJECT DeviceObject, PIRP Irp, PRESOURCELIST ResourceList) {
    O1AUDIO_ADAPTER *e = &g_adapter;
    e->fdo = DeviceObject;

    (void)KeWaitForSingleObject(&e->hwLock, 0, 0, 0, NULL);
    NTSTATUS st = v_hw_init(e);
    (void)KeReleaseMutex(&e->hwLock, 0);
    if (!NT_SUCCESS(st)) return st;

    /* 1. Register IAdapterPowerManagement for sleep/shutdown amp safety */
    e->powerMgmt.lpVtbl   = &g_PwrVtbl;
    e->powerMgmt.refCount = 1;
    e->powerMgmt.adapter  = e;
    (void)PcRegisterAdapterPowerManagement((PUNKNOWN)&e->powerMgmt, DeviceObject);

    /* 2. Create & register WaveRT subdevice ("Wave") */
    PPORT portWave = NULL;
    st = PcNewPort(&portWave, &O1_CLSID_PortWaveRT);
    if (!NT_SUCCESS(st) || !portWave) return NT_SUCCESS(st) ? STATUS_INSUFFICIENT_RESOURCES : st;

    e->miniWave.lpVtbl   = &g_WaveVtbl;
    e->miniWave.refCount = 1;
    e->miniWave.adapter  = e;
    e->miniWave.port     = NULL;

    st = portWave->lpVtbl->Init(portWave, DeviceObject, Irp, (PUNKNOWN)&e->miniWave, NULL, ResourceList);
    if (!NT_SUCCESS(st)) {
        portWave->lpVtbl->Release(portWave);
        return st;
    }
    st = PcRegisterSubdevice(DeviceObject, L"Wave", (PUNKNOWN)portWave);
    if (!NT_SUCCESS(st)) {
        portWave->lpVtbl->Release(portWave);
        return st;
    }

    /* 3. Create & register Topology subdevice ("Topology") */
    PPORT portTopo = NULL;
    st = PcNewPort(&portTopo, &O1_CLSID_PortTopology);
    if (!NT_SUCCESS(st) || !portTopo) {
        portWave->lpVtbl->Release(portWave);
        return NT_SUCCESS(st) ? STATUS_INSUFFICIENT_RESOURCES : st;
    }

    e->miniTopo.lpVtbl   = &g_TopoVtbl;
    e->miniTopo.refCount = 1;
    e->miniTopo.adapter  = e;
    e->miniTopo.port     = NULL;

    st = portTopo->lpVtbl->Init(portTopo, DeviceObject, Irp, (PUNKNOWN)&e->miniTopo, NULL, ResourceList);
    if (!NT_SUCCESS(st)) {
        portTopo->lpVtbl->Release(portTopo);
        portWave->lpVtbl->Release(portWave);
        return st;
    }
    st = PcRegisterSubdevice(DeviceObject, L"Topology", (PUNKNOWN)portTopo);
    if (!NT_SUCCESS(st)) {
        portTopo->lpVtbl->Release(portTopo);
        portWave->lpVtbl->Release(portWave);
        return st;
    }

    /* 4. Connect WaveRT bridge output pin (1) -> Topology bridge input pin (0) */
    st = PcRegisterPhysicalConnection(DeviceObject, (PUNKNOWN)portWave, 1u, (PUNKNOWN)portTopo, 0u);

    portTopo->lpVtbl->Release(portTopo);
    portWave->lpVtbl->Release(portWave);
    return st;
}

static NTSTATUS O1AddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject) {
    return PcAddAdapterDevice(DriverObject, PhysicalDeviceObject, O1StartDevice, 4u, 0u);
}

static NTSTATUS O1PnpDispatch(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    /* Read IO_STACK_LOCATION->MinorFunction (IRP + 0xB8 -> CurrentStackLocation, byte +1) */
    const uint8_t *irpBytes = (const uint8_t *)Irp;
    const uint8_t *sl = *(const uint8_t * const *)(irpBytes + 0xB8u);
    uint8_t mn = sl ? sl[1] : 0xFFu;

    if (mn == IRP_MN_REMOVE_DEVICE || mn == IRP_MN_SURPRISE_REMOVAL || mn == IRP_MN_STOP_DEVICE) {
        if (g_adapter.activeStream) {
            o1_stream_stop_pump(g_adapter.activeStream, 1);
        }
        v_hw_cleanup(&g_adapter);
    }
    return g_origPnpDispatch ? g_origPnpDispatch(DeviceObject, Irp) : PcDispatchIrp(DeviceObject, Irp);
}

static NTSTATUS O1ShutdownDispatch(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    if (g_adapter.hwMapped) {
        o1v_cs35l43_mute_all(&g_adapter.ops);
    }
    return g_origShutdownDispatch ? g_origShutdownDispatch(DeviceObject, Irp) : PcDispatchIrp(DeviceObject, Irp);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    v_memzero(&g_adapter, sizeof(g_adapter));
    KeInitializeMutex(&g_adapter.hwLock, 0u);
    g_adapter.winVolFixed[0] = O1A_VOL_DEFAULT_FIXED;
    g_adapter.winVolFixed[1] = O1A_VOL_DEFAULT_FIXED;
    g_adapter.muted          = 0;
    g_adapter.volDirty       = 0;

    NTSTATUS st = PcInitializeAdapterDriver(DriverObject, RegistryPath, O1AddDevice);
    if (NT_SUCCESS(st)) {
        g_origPnpDispatch                       = DriverObject->MajorFunction[IRP_MJ_PNP];
        g_origShutdownDispatch                  = DriverObject->MajorFunction[IRP_MJ_SHUTDOWN];
        DriverObject->MajorFunction[IRP_MJ_PNP] = O1PnpDispatch;
        if (g_origShutdownDispatch) {
            DriverObject->MajorFunction[IRP_MJ_SHUTDOWN] = O1ShutdownDispatch;
        }
    }
    return st;
}
