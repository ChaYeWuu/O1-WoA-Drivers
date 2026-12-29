/*
 * o1dp.c - Xiaomi Pad 7 Ultra (jinghu / XRING O1) USB-C DisplayPort Alt-Mode Kernel Driver
 *
 * Complete end-to-end P1-A DisplayPort Alt-Mode pipeline verified against jinghu stock binaries:
 *   1. DW APB I2C6 (0xEC106000)  -> SC6601A TCPC/PD @ 0x62 (full Source/Sink PD + DP SVDM 0xFF01)
 *   2. DW APB I2C13 (0xEC10D000) -> HL5281/FSA4480 @ 0x42 + PAD_GPIO_111 HIGH (BBM SBU->AUX)
 *   3. DW APB I2C11 (0xEC10B000) -> Parade PS5169 @ 0x28 + GPIO_225 HIGH (ChipID 0x6987 + Mux/EQ)
 *   4. ComboPHY (0xE1800000) + USB_SCTRL (0xE1890000) + TCA (0xE1840000):
 *        Loads g_combophy_firmware[] if UEFI left ComboPHY bypassed (keeps USB2 decoupled!)
 *   5. EL3 SMC 0xC3001704(1) + HSS1_CRG (< 0x800 PRJ-060 safe) + xsp1 FF-A 0xC3002802 DP_PLL rate
 *        + NS DP_PLL_VOTE_EN (0x400) + Quad-Pixel IPI clock (37.125 MHz 1080p60 / 148.5 MHz 4K60)
 *   6. Synopsys DWC DPTX (0xE1900000) + DP_SCTRL (0xE1940000) + DP_MSGBUS (0xE1948000):
 *        AUX DPCD + 256-byte Monitor EDID + Link Training (with rate/lane fallback) +
 *        DP_SCTRL Built-In Video Generator (1080p60/4K60 8-bar Colorbar / Solid R/G/B)
 *
 * Safety Invariants:
 *   - Freestanding ARM64 (-mgeneral-regs-only, 0 SIMD/FP instructions)
 *   - PRJ-060 TrustZone Firewall: NEVER accesses >= +0x800 in PERI_CRG, HSS1_CRG, DP_SCTRL,
 *     PERIL_IOC, PERIR_IOC, or PERI_IOM!
 *   - CPU 0 affinity pinned for all EL3 SMC & xsp1 FF-A direct calls
 *   - Non-DP USB-C devices (keyboards/mice/hubs) are ignored without disturbing USB2 xHCI
 */

#include <stddef.h>
#include <stdint.h>

#include "o1dp_core.h"
#include "o1dp_pd.h"
#include "o1dp_ioctl.h"

#if !defined(O1DP_TARGET_JINGHU) && !defined(O1DP_TARGET_DIJUN)
#define O1DP_TARGET_JINGHU 1
#endif

#if defined(O1DP_TARGET_DIJUN) && O1DP_TARGET_DIJUN
#define O1DP_HAS_PS5169 0
#define O1DP_TAG_STR    "dijun"
#else
#define O1DP_HAS_PS5169 1
#define O1DP_TAG_STR    "jinghu"
#endif

#ifndef O1DP_HOST_TEST

#include "XringUsbComboFirmware.h"

/* =========================================================================
 * Minimal Windows ARM64 NT Kernel ABI (Verified Build 26200.8037)
 * ========================================================================= */

typedef int32_t  NTSTATUS;
typedef uint8_t  BOOLEAN;
typedef uint8_t  UCHAR;
typedef uint16_t USHORT;
typedef uint16_t WCHAR;
typedef uint32_t ULONG;
typedef int32_t  LONG;
typedef int64_t  LONGLONG;
typedef uint64_t ULONGLONG;
typedef uint64_t ULONG_PTR;
typedef uint64_t SIZE_T;
typedef void    *PVOID;
typedef void    *HANDLE;

#define STATUS_SUCCESS                  ((NTSTATUS)0x00000000L)
#define STATUS_PENDING                  ((NTSTATUS)0x00000103L)
#define STATUS_MORE_PROCESSING_REQUIRED ((NTSTATUS)0xC0000016L)
#define STATUS_UNSUCCESSFUL             ((NTSTATUS)0xC0000001L)
#define STATUS_INVALID_PARAMETER        ((NTSTATUS)0xC000000DL)
#define STATUS_INVALID_DEVICE_REQUEST   ((NTSTATUS)0xC0000010L)
#define STATUS_BUFFER_TOO_SMALL         ((NTSTATUS)0xC0000023L)
#define STATUS_INSUFFICIENT_RESOURCES   ((NTSTATUS)0xC000009AL)
#define NT_SUCCESS(s)                   ((NTSTATUS)(s) >= 0)

#define IRP_MJ_CREATE                   0x00
#define IRP_MJ_CLOSE                    0x02
#define IRP_MJ_DEVICE_CONTROL           0x0E
#define IRP_MJ_CLEANUP                  0x12
#define IRP_MJ_POWER                    0x16
#define IRP_MJ_PNP                      0x1B
#define IRP_MJ_MAXIMUM_FUNCTION         0x1B

#define IRP_MN_START_DEVICE             0x00
#define IRP_MN_QUERY_REMOVE_DEVICE      0x01
#define IRP_MN_REMOVE_DEVICE            0x02
#define IRP_MN_CANCEL_REMOVE_DEVICE     0x03
#define IRP_MN_STOP_DEVICE              0x04
#define IRP_MN_QUERY_STOP_DEVICE        0x05
#define IRP_MN_CANCEL_STOP_DEVICE       0x06
#define IRP_MN_SURPRISE_REMOVAL         0x17
#define SL_INVOKE_ON_SUCCESS            0x40
#define SL_INVOKE_ON_ERROR              0x80
#define SL_INVOKE_ON_CANCEL             0x20

#define DO_BUFFERED_IO                  0x00000004U
#define DO_DEVICE_INITIALIZING          0x00000080U
#define DO_POWER_PAGABLE                0x00002000U
#define FILE_DEVICE_UNKNOWN             0x00000022U
#define IO_NO_INCREMENT                 0
#define POOL_FLAG_NON_PAGED             0x0000000000000040ULL
#define O1DP_POOL_TAG                   0x5044314FU /* 'O1DP' */

typedef struct _LIST_ENTRY {
    struct _LIST_ENTRY *Flink;
    struct _LIST_ENTRY *Blink;
} LIST_ENTRY;

typedef struct _UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    WCHAR *Buffer;
} UNICODE_STRING, *PUNICODE_STRING;

typedef struct _OBJECT_ATTRIBUTES {
    ULONG Length;
    ULONG Pad0;
    HANDLE RootDirectory;
    PUNICODE_STRING ObjectName;
    ULONG Attributes;
    ULONG Pad1;
    PVOID SecurityDescriptor;
    PVOID SecurityQualityOfService;
} OBJECT_ATTRIBUTES;

typedef struct _IO_STATUS_BLOCK {
    union { NTSTATUS Status; PVOID Pointer; };
    ULONG_PTR Information;
} IO_STATUS_BLOCK;

typedef union _LARGE_INTEGER {
    struct { ULONG LowPart; LONG HighPart; };
    LONGLONG QuadPart;
} LARGE_INTEGER;

typedef struct _KMUTEX {
    __attribute__((aligned(16))) uint8_t opaque[96];
} KMUTEX;

typedef struct _KEVENT {
    __attribute__((aligned(16))) uint8_t opaque[64];
} KEVENT;

typedef struct _GROUP_AFFINITY {
    ULONG_PTR Mask;
    USHORT    Group;
    USHORT    Reserved[3];
} GROUP_AFFINITY;

struct _DEVICE_OBJECT;
struct _DRIVER_OBJECT;
struct _IRP;

typedef NTSTATUS (*PDRIVER_DISPATCH)(struct _DEVICE_OBJECT *, struct _IRP *);
typedef NTSTATUS (*PDRIVER_ADD_DEVICE)(struct _DRIVER_OBJECT *, struct _DEVICE_OBJECT *);
typedef void (*PDRIVER_UNLOAD)(struct _DRIVER_OBJECT *);
typedef NTSTATUS (*PIO_COMPLETION_ROUTINE)(struct _DEVICE_OBJECT *, struct _IRP *, PVOID);

typedef struct _DRIVER_EXTENSION {
    struct _DRIVER_OBJECT *DriverObject;
    PDRIVER_ADD_DEVICE     AddDevice;
    ULONG                  Count;
    UNICODE_STRING         ServiceKeyName;
} DRIVER_EXTENSION;

typedef struct _DRIVER_OBJECT {
    int16_t                Type;
    int16_t                Size;
    struct _DEVICE_OBJECT *DeviceObject;
    ULONG                  Flags;
    PVOID                  DriverStart;
    ULONG                  DriverSize;
    PVOID                  DriverSection;
    DRIVER_EXTENSION      *DriverExtension;
    UNICODE_STRING         DriverName;
    PUNICODE_STRING        HardwareDatabase;
    PVOID                  FastIoDispatch;
    PVOID                  DriverInit;
    PVOID                  DriverStartIo;
    PDRIVER_UNLOAD         DriverUnload;
    PDRIVER_DISPATCH       MajorFunction[IRP_MJ_MAXIMUM_FUNCTION + 1];
} DRIVER_OBJECT;

typedef struct _DEVICE_OBJECT {
    int16_t                Type;
    uint16_t               Size;
    LONG                   ReferenceCount;
    DRIVER_OBJECT         *DriverObject;
    struct _DEVICE_OBJECT *NextDevice;
    struct _DEVICE_OBJECT *AttachedDevice;
    struct _IRP           *CurrentIrp;
    PVOID                  Timer;
    ULONG                  Flags;
    ULONG                  Characteristics;
    PVOID                  Vpb;
    PVOID                  DeviceExtension;
    ULONG                  DeviceType;
    char                   StackSize;
    UCHAR                  _pad[256];
} DEVICE_OBJECT;

#pragma pack(push, 8)
typedef struct _IO_STACK_LOCATION {
    UCHAR MajorFunction;
    UCHAR MinorFunction;
    UCHAR Flags;
    UCHAR Control;
    union {
        struct {
            ULONG OutputBufferLength;
            ULONG _pad0;
            ULONG InputBufferLength;
            ULONG _pad1;
            ULONG IoControlCode;
            ULONG _pad2;
            PVOID Type3InputBuffer;
        } DeviceIoControl;
        struct {
            PVOID Arg1;
            PVOID Arg2;
            PVOID Arg3;
            PVOID Arg4;
        } Others;
    } Parameters;
    DEVICE_OBJECT         *DeviceObject;
    PVOID                  FileObject;
    PIO_COMPLETION_ROUTINE CompletionRoutine;
    PVOID                  Context;
} IO_STACK_LOCATION;
#pragma pack(pop)

typedef struct _IRP {
    int16_t  Type;
    uint16_t Size;
    PVOID    MdlAddress;
    ULONG    Flags;
    union {
        struct _IRP *MasterIrp;
        LONG         IrpCount;
        PVOID        SystemBuffer;
    } AssociatedIrp;
    LIST_ENTRY      ThreadListEntry;
    IO_STATUS_BLOCK IoStatus;
    char            RequestorMode;
    BOOLEAN         PendingReturned;
    char            StackCount;
    char            CurrentLocation;
    BOOLEAN         Cancel;
    UCHAR           CancelIrql;
    char            ApcEnvironment;
    UCHAR           AllocationFlags;
    IO_STATUS_BLOCK *UserIosb;
    PVOID            UserEvent;
    union {
        struct {
            PVOID UserApcRoutine;
            PVOID UserApcContext;
        } AsynchronousParameters;
        LONGLONG AllocationSize;
    } Overlay;
    PVOID CancelRoutine;
    PVOID UserBuffer;
    union {
        struct {
            PVOID              DriverContext[4];
            PVOID              Thread;
            char              *AuxiliaryBuffer;
            LIST_ENTRY         ListEntry;
            IO_STACK_LOCATION *CurrentStackLocation;
            PVOID              OriginalFileObject;
        } Overlay;
    } Tail;
} IRP;

_Static_assert(offsetof(DRIVER_OBJECT, MajorFunction) == 0x70, "DRIVER_OBJECT.MajorFunction == 0x70");
_Static_assert(offsetof(DEVICE_OBJECT, DeviceExtension) == 0x40, "DEVICE_OBJECT.DeviceExtension == 0x40");
_Static_assert(offsetof(IO_STACK_LOCATION, Parameters.DeviceIoControl.IoControlCode) == 0x18, "IOCTL offset == 0x18");
_Static_assert(offsetof(IRP, Tail.Overlay.CurrentStackLocation) == 0xB8, "IRP.CurrentStackLocation == 0xB8");

__declspec(dllimport) PVOID    ExAllocatePool2(ULONGLONG Flags, SIZE_T NumberOfBytes, ULONG Tag);
__declspec(dllimport) void     ExFreePoolWithTag(PVOID P, ULONG Tag);
__declspec(dllimport) DEVICE_OBJECT *IoAttachDeviceToDeviceStack(DEVICE_OBJECT *, DEVICE_OBJECT *);
__declspec(dllimport) NTSTATUS IoCreateDevice(DRIVER_OBJECT *, ULONG, PUNICODE_STRING, ULONG, ULONG, BOOLEAN, DEVICE_OBJECT **);
__declspec(dllimport) NTSTATUS IoCreateSymbolicLink(PUNICODE_STRING, PUNICODE_STRING);
__declspec(dllimport) PVOID    IoCreateSynchronizationEvent(PUNICODE_STRING, HANDLE *);
__declspec(dllimport) void     IoDeleteDevice(DEVICE_OBJECT *);
__declspec(dllimport) NTSTATUS IoDeleteSymbolicLink(PUNICODE_STRING);
__declspec(dllimport) void     IoDetachDevice(DEVICE_OBJECT *);
__declspec(dllimport) NTSTATUS IofCallDriver(DEVICE_OBJECT *, IRP *);
__declspec(dllimport) void     IofCompleteRequest(IRP *, char);
__declspec(dllimport) NTSTATUS KeDelayExecutionThread(char, BOOLEAN, LARGE_INTEGER *);
__declspec(dllimport) void     KeInitializeEvent(KEVENT *, ULONG, BOOLEAN);
__declspec(dllimport) void     KeInitializeMutex(KMUTEX *, ULONG);
__declspec(dllimport) LONG     KeReleaseMutex(KMUTEX *, BOOLEAN);
__declspec(dllimport) void     KeRevertToUserGroupAffinityThread(GROUP_AFFINITY *);
__declspec(dllimport) LONG     KeSetEvent(PVOID, LONG, BOOLEAN);
__declspec(dllimport) void     KeSetSystemGroupAffinityThread(GROUP_AFFINITY *, GROUP_AFFINITY *);
__declspec(dllimport) void     KeStallExecutionProcessor(ULONG Microseconds);
__declspec(dllimport) NTSTATUS KeWaitForSingleObject(PVOID, ULONG, char, BOOLEAN, LARGE_INTEGER *);
__declspec(dllimport) PVOID    MmMapIoSpace(ULONGLONG PhysicalAddress, SIZE_T NumberOfBytes, int CacheType);
__declspec(dllimport) void     MmUnmapIoSpace(PVOID BaseAddress, SIZE_T NumberOfBytes);
__declspec(dllimport) void     ObDereferenceObject(PVOID);
__declspec(dllimport) NTSTATUS ObReferenceObjectByHandle(HANDLE, ULONG, PVOID, char, PVOID *, PVOID);
__declspec(dllimport) NTSTATUS PoCallDriver(DEVICE_OBJECT *, IRP *);
__declspec(dllimport) void     PoStartNextPowerIrp(IRP *);
__declspec(dllimport) NTSTATUS PsCreateSystemThread(HANDLE *, ULONG, OBJECT_ATTRIBUTES *, HANDLE, PVOID, void (*)(PVOID), PVOID);
__declspec(dllimport) NTSTATUS PsTerminateSystemThread(NTSTATUS);
__declspec(dllimport) void     RtlInitUnicodeString(PUNICODE_STRING, const WCHAR *);
__declspec(dllimport) NTSTATUS ZwClose(HANDLE);
__declspec(dllimport) NTSTATUS ZwCreateFile(HANDLE *, ULONG, OBJECT_ATTRIBUTES *, IO_STATUS_BLOCK *, LARGE_INTEGER *, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
__declspec(dllimport) NTSTATUS ZwFlushBuffersFile(HANDLE, IO_STATUS_BLOCK *);
__declspec(dllimport) NTSTATUS ZwWriteFile(HANDLE, HANDLE, PVOID, PVOID, IO_STATUS_BLOCK *, PVOID, ULONG, LARGE_INTEGER *, ULONG *);

/* =========================================================================
 * Freestanding Memory, MMIO, SMC/FF-A & Logging Helpers
 * ========================================================================= */

static void dp_memzero(void *p, size_t n) {
    volatile uint8_t *b = (volatile uint8_t *)p;
    for (size_t i = 0; i < n; ++i) b[i] = 0u;
}

static void dp_memcpy(void *dst, const void *src, size_t n) {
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
    dp_memcpy(dst, src, n);
    return dst;
}

typedef struct {
    volatile uint8_t *va;
    SIZE_T mapped_len;
    uint32_t safe_limit;
} O1DP_MMIO;

static int dp_mmio_map(O1DP_MMIO *m, uint64_t pa, SIZE_T len, uint32_t safe_limit) {
    m->va = (volatile uint8_t *)MmMapIoSpace(pa, len, 0 /* MmNonCached */);
    m->mapped_len = m->va ? len : 0;
    m->safe_limit = safe_limit;
    return m->va != NULL;
}

static void dp_mmio_unmap(O1DP_MMIO *m) {
    if (m->va) {
        MmUnmapIoSpace((PVOID)m->va, m->mapped_len);
        m->va = NULL;
        m->mapped_len = 0;
        m->safe_limit = 0;
    }
}

static inline uint32_t dp_mmio_rd32(const O1DP_MMIO *m, uint32_t off) {
    if (!m->va || off + 4u > m->safe_limit) return 0xDEAD0600u;
    uint32_t v = *(const volatile uint32_t *)(m->va + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void dp_mmio_wr32(const O1DP_MMIO *m, uint32_t off, uint32_t val) {
    if (!m->va || off + 4u > m->safe_limit) return;
    __asm__ volatile("dsb st" ::: "memory");
    *(volatile uint32_t *)(m->va + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void dp_smc_call8_cpu0(
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
    uint64_t out[8], void *ctx)
{
    (void)ctx;
    GROUP_AFFINITY aff, prev;
    dp_memzero(&aff, sizeof(aff));
    dp_memzero(&prev, sizeof(prev));
    aff.Mask = 1ULL; /* CPU 0 */
    KeSetSystemGroupAffinityThread(&aff, &prev);

    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uint64_t x5 __asm__("x5") = a5;
    register uint64_t x6 __asm__("x6") = a6;
    register uint64_t x7 __asm__("x7") = a7;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
                       "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                     :
                     : "memory");
    KeRevertToUserGroupAffinityThread(&prev);
    if (out) {
        out[0] = x0; out[1] = x1; out[2] = x2; out[3] = x3;
        out[4] = x4; out[5] = x5; out[6] = x6; out[7] = x7;
    }
}

/* =========================================================================
 * Driver Extension & Log Buffer
 * ========================================================================= */

typedef struct _O1DP_EXT {
    DEVICE_OBJECT *DevObj;
    DEVICE_OBJECT *LowerDev;
    KMUTEX         Lock;
    volatile LONG  StopFlag;
    PVOID          WorkerObj;
    HANDLE         I2c6SyncHandle;
    PVOID          I2c6SyncEvent; /* \BaseNamedObjects\O1I2c6Sync shared with o1batt.sys */
    HANDLE         SpmiFfaSyncHandle;
    PVOID          SpmiFfaSyncEvent; /* \BaseNamedObjects\O1SpmiFfaSync shared with o1wifi/o1bt/o1batt/o1btn/o1audio */
    int            SymLinkCreated;
    int            Started;

    /* PRJ-060 Guarded MMIO Windows */
    O1DP_MMIO periCrg;     /* 0xEC001000, limit 0x800 */
    O1DP_MMIO perilIoc;    /* 0xEC138000, limit 0x800 */
    O1DP_MMIO perirIoc;    /* 0xEC139000, limit 0x800 */
    O1DP_MMIO periIom;     /* 0xEC130000, limit 0x800 */
    O1DP_MMIO gpioPeri;    /* 0xEC128000, size 0x1000 (banks 3..7) */
    O1DP_MMIO i2c6;        /* 0xEC106000 (SC6601A @ 0x62) */
    O1DP_MMIO i2c11;       /* 0xEC10B000 (PS5169 @ 0x28) */
    O1DP_MMIO i2c13;       /* 0xEC10D000 (HL5281 @ 0x42) */

    O1DP_MMIO comboApb;    /* 0xE1800000, size 0x40000 */
    O1DP_MMIO comboTca;    /* 0xE1840000, size 0x10000 */
    O1DP_MMIO usbSctrl;    /* 0xE1890000, size 0x1000 */
    O1DP_MMIO dwc3Glob;    /* 0xE1ACC000, size 0x1000 (DWC3 global regs 0xC000..0xCFFF ONLY) */
    O1DP_MMIO dptx;        /* 0xE1900000, size 0x40000 */
    O1DP_MMIO dpSctrl;     /* 0xE1940000, limit 0x800 */
    O1DP_MMIO dpMsgbus;    /* 0xE1948000, size 0x8000 */
    O1DP_MMIO hss1Crg;     /* 0xE1A83000, limit 0x800 */
    O1DP_MMIO dpTmg;       /* 0xE7057000, size 0x1000 */

    uint16_t   ffaSenderId;
    int        ffaReady;
    int        hwMapped;
    int        dpActive;
    int        nonDpSeen;
    int        i2c6Held;
    uint32_t   bridgeSeq;
    uint32_t   inputSource; /* 0=DPU_TMG, 1=SCTRL_VG */
    O1DpVideoTiming activeTiming;

    O1PdState        pdSt;
    O1DpState        dpSt;
    O1DP_STATUS_INFO status;

    char   logBuf[32768];
    ULONG  logPos;
} O1DP_EXT;

static void dp_log_str(O1DP_EXT *e, const char *s) {
    while (*s && e->logPos + 1u < sizeof(e->logBuf)) {
        e->logBuf[e->logPos++] = *s++;
    }
    e->logBuf[e->logPos] = '\0';
}

static void dp_log_hex(O1DP_EXT *e, uint64_t v, unsigned digits) {
    static const char hx[] = "0123456789abcdef";
    char tmp[20];
    if (digits > 16u) digits = 16u;
    for (unsigned i = 0; i < digits; ++i) tmp[i] = hx[(v >> ((digits - 1u - i) * 4u)) & 0xFu];
    tmp[digits] = '\0';
    dp_log_str(e, tmp);
}

static void dp_log_dec(O1DP_EXT *e, int64_t v) {
    char tmp[24], out[24];
    int n = 0;
    if (v < 0) { dp_log_str(e, "-"); v = -v; }
    uint64_t u = (uint64_t)v;
    if (u == 0ULL) { dp_log_str(e, "0"); return; }
    while (u && n < 22) { tmp[n++] = (char)('0' + (u % 10ULL)); u /= 10ULL; }
    for (int i = 0; i < n; ++i) out[i] = tmp[n - 1 - i];
    out[n] = '\0';
    dp_log_str(e, out);
}

static void dp_log_flush(O1DP_EXT *e) {
    if (!e || e->logPos == 0u) return;
    UNICODE_STRING path;
    RtlInitUnicodeString(&path, L"\\SystemRoot\\O1Drivers\\o1dp.log");
    OBJECT_ATTRIBUTES oa;
    dp_memzero(&oa, sizeof(oa));
    oa.Length = sizeof(oa);
    oa.ObjectName = &path;
    oa.Attributes = 0x240u; /* OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE */
    HANDLE h = NULL;
    IO_STATUS_BLOCK iosb;
    dp_memzero(&iosb, sizeof(iosb));
    NTSTATUS st = ZwCreateFile(&h, 0x40100080u /* GENERIC_WRITE|SYNCHRONIZE */, &oa, &iosb,
                               NULL, 0x80u, 3u, 5u /* FILE_OVERWRITE_IF */, 0x22u /* SYNC_NONALERT|WRITE_THROUGH */, NULL, 0u);
    if (NT_SUCCESS(st) && h) {
        (void)ZwWriteFile(h, NULL, NULL, NULL, &iosb, e->logBuf, e->logPos, NULL, NULL);
        (void)ZwFlushBuffersFile(h, &iosb);
        (void)ZwClose(h);
    }
}

static void dp_delay_us_impl(void *ctx, uint32_t us) {
    (void)ctx;
    if (us >= 2000u) {
        LARGE_INTEGER li;
        li.QuadPart = -((LONGLONG)us * 10LL);
        (void)KeDelayExecutionThread(0, 0, &li);
    } else if (us > 0u) {
        KeStallExecutionProcessor(us);
    }
}

/* =========================================================================
 * PERI_CRG, Pinctrl (<0x800), DW APB GPIO & DW APB I2C6/11/13 Primitives
 * ========================================================================= */

static void dp_ioc_set_mux(const O1DP_MMIO *iom, uint32_t off, uint32_t func) {
    uint32_t v = dp_mmio_rd32(iom, off);
    v = (v & ~7u) | (func & 7u);
    dp_mmio_wr32(iom, off, v);
}

static void dp_ioc_set_cfg(const O1DP_MMIO *ioc, uint32_t off, uint32_t val) {
    uint32_t v = dp_mmio_rd32(ioc, off);
    v = (v & ~0xFFu) | (val & 0xFFu);
    dp_mmio_wr32(ioc, off, v);
}

static int dp_peri_i2c_ensure_clk(O1DP_EXT *e, uint32_t bit) {
    uint32_t mask = 1u << bit;
    if ((dp_mmio_rd32(&e->periCrg, 0x018u) & mask) == 0u) dp_mmio_wr32(&e->periCrg, 0x010u, mask);
    if ((dp_mmio_rd32(&e->periCrg, 0x028u) & mask) == 0u) dp_mmio_wr32(&e->periCrg, 0x020u, mask);
    if ((dp_mmio_rd32(&e->periCrg, 0x118u) & mask) == 0u) dp_mmio_wr32(&e->periCrg, 0x110u, mask);
    if ((dp_mmio_rd32(&e->periCrg, 0x128u) & mask) == 0u) dp_mmio_wr32(&e->periCrg, 0x120u, mask);
    KeStallExecutionProcessor(200u);
    uint32_t all = dp_mmio_rd32(&e->periCrg, 0x018u) & dp_mmio_rd32(&e->periCrg, 0x028u) &
                   dp_mmio_rd32(&e->periCrg, 0x118u) & dp_mmio_rd32(&e->periCrg, 0x128u);
    return (all & mask) != 0u;
}

static void dp_init_i2c_and_gpio_pins(O1DP_EXT *e) {
    /* I2C6 (PAD_GPIO_092/093 -> PERIR_IOC 40/44, PERI_IOM 148/152, func=1) */
    dp_ioc_set_cfg(&e->perirIoc, 40u, 0x10u); dp_ioc_set_mux(&e->periIom, 148u, 1u);
    dp_ioc_set_cfg(&e->perirIoc, 44u, 0x10u); dp_ioc_set_mux(&e->periIom, 152u, 1u);
    /* I2C13 (PAD_GPIO_102/103 -> PERIR_IOC 60/64, PERI_IOM 168/172, func=1) */
    dp_ioc_set_cfg(&e->perirIoc, 60u, 0x10u); dp_ioc_set_mux(&e->periIom, 168u, 1u);
    dp_ioc_set_cfg(&e->perirIoc, 64u, 0x10u); dp_ioc_set_mux(&e->periIom, 172u, 1u);
    /* PAD_GPIO_111 (HL5281 UART/AUX mux -> PERIL_IOC 24, PERI_IOM 24, func=0 GPIO) */
    dp_ioc_set_cfg(&e->perilIoc, 24u, 0x18u); dp_ioc_set_mux(&e->periIom, 24u, 0u);

#if O1DP_HAS_PS5169
    /* jinghu only: I2C11 (PAD_GPIO_099/100) & PS5169 LEN1 (PAD_GPIO_124).
     * CRITICAL on dijun: PAD_GPIO_099 is CS35L43 RCV switch & PAD_GPIO_124 is CS35L43 IRQ — NEVER touch! */
    dp_ioc_set_cfg(&e->perirIoc, 48u, 0x10u); dp_ioc_set_mux(&e->periIom, 156u, 1u);
    dp_ioc_set_cfg(&e->perirIoc, 52u, 0x10u); dp_ioc_set_mux(&e->periIom, 160u, 1u);
    dp_ioc_set_cfg(&e->perirIoc, 140u, 0x20u); dp_ioc_set_mux(&e->periIom, 248u, 0u);
    /* NOTE: PAD_GPIO_225 (PS5169 EN) lives in HSS2_IOC +0x808 (>=0x800 secure!) and defaults to GPIO func 0. */
#endif

    int c6  = dp_peri_i2c_ensure_clk(e, 6u);
    int c13 = dp_peri_i2c_ensure_clk(e, 13u);
#if O1DP_HAS_PS5169
    int c11 = dp_peri_i2c_ensure_clk(e, 11u);
    if (c6 && c11 && c13) e->status.stage_mask |= (1u << 0);
#else
    int c11 = 0;
    if (c6 && c13) e->status.stage_mask |= (1u << 0);
#endif
    dp_log_str(e, "I2C_CLK (" O1DP_TAG_STR ") c6="); dp_log_dec(e, c6);
    dp_log_str(e, " c11="); dp_log_dec(e, c11);
    dp_log_str(e, " c13="); dp_log_dec(e, c13);
    dp_log_str(e, "\r\n");
}

static int dp_gpio_set_impl(void *ctx, uint32_t gpio, int high) {
    O1DP_EXT *e = (O1DP_EXT *)ctx;
    uint32_t bank_off = 0u, bit = 0u;
    if (gpio >= 81u && gpio <= 112u)      { bank_off = 0x000u; bit = gpio - 81u; }
    else if (gpio >= 113u && gpio <= 144u){ bank_off = 0x080u; bit = gpio - 113u; }
    else if (gpio >= 215u && gpio <= 234u){ bank_off = 0x200u; bit = gpio - 215u; }
    else return -1;

    uint32_t sub = bit & 15u;
    uint32_t dr_off = bank_off + ((bit < 16u) ? 0x08u : 0x0Cu);
    uint32_t dr_val = (1u << (sub + 16u)) | (high ? (1u << sub) : 0u);
    dp_mmio_wr32(&e->gpioPeri, dr_off, dr_val);
    uint32_t ddr = dp_mmio_rd32(&e->gpioPeri, bank_off + 0x04u);
    dp_mmio_wr32(&e->gpioPeri, bank_off + 0x04u, ddr | (1u << bit));
    return 0;
}

/* Synopsys DW APB I2C Polling Master (verified verbatim vs XringI2c.cpp + O1AcpiDxe.c) */
static const O1DP_MMIO *dp_i2c_bus(O1DP_EXT *e, uint8_t bus_id) {
    if (bus_id == 6u)  return &e->i2c6;
    if (bus_id == 11u) return &e->i2c11;
    if (bus_id == 13u) return &e->i2c13;
    return NULL;
}

static int dw_i2c_set_en(const O1DP_MMIO *b, int en) {
    dp_mmio_wr32(b, 0x6Cu, en ? 1u : 0u);
    for (uint32_t i = 0; i < 400u; ++i) {
        if ((dp_mmio_rd32(b, 0x9Cu) & 1u) == (uint32_t)(en ? 1u : 0u)) return 1;
        KeStallExecutionProcessor(10u);
    }
    return 0;
}

static int dw_i2c_prepare(const O1DP_MMIO *b, uint8_t addr7) {
    if (!b || !b->va) return 0;
    for (uint32_t i = 0; i < 2000u; ++i) {
        if ((dp_mmio_rd32(b, 0x70u) & 0x21u) == 0u) break;
        KeStallExecutionProcessor(10u);
    }
    if (!dw_i2c_set_en(b, 0)) return 0;
    dp_mmio_wr32(b, 0x30u, 0u);      /* IC_INTR_MASK */
    dp_mmio_wr32(b, 0x00u, 0x65u);   /* Fast Master + Restart + SlaveDis */
    dp_mmio_wr32(b, 0x1Cu, 0x58u);   /* FS_SCL_HCNT 400kHz */
    dp_mmio_wr32(b, 0x20u, 0xA4u);   /* FS_SCL_LCNT 400kHz */
    dp_mmio_wr32(b, 0x04u, (uint32_t)(addr7 & 0x7Fu));
    (void)dp_mmio_rd32(b, 0x9Cu);
    (void)dp_mmio_rd32(b, 0x40u);    /* CLR_INTR */
    if (!dw_i2c_set_en(b, 1)) return 0;
    for (uint32_t i = 0; i < 64u && dp_mmio_rd32(b, 0x78u) != 0u; ++i) {
        (void)dp_mmio_rd32(b, 0x10u);
    }
    return 1;
}

static int dp_lock_i2c6(O1DP_EXT *e) {
    if (!e || !e->I2c6SyncEvent) return 1;
    LARGE_INTEGER to;
    to.QuadPart = -15000000LL; /* 1.5 s timeout */
    return (KeWaitForSingleObject(e->I2c6SyncEvent, 0u, 0, 0, &to) == STATUS_SUCCESS) ? 1 : 0;
}

static void dp_unlock_i2c6(O1DP_EXT *e) {
    if (e && e->I2c6SyncEvent) (void)KeSetEvent(e->I2c6SyncEvent, 0, 0);
}

static int dp_i2c_rd_blk_impl(void *ctx, uint8_t bus, uint8_t addr7, uint8_t reg, uint8_t *buf, uint32_t len) {
    O1DP_EXT *e = (O1DP_EXT *)ctx;
    const O1DP_MMIO *b = dp_i2c_bus(e, bus);
    if (!b || !buf || len == 0u || len > 64u) return -1;
    int locked6 = 0;
    if (bus == 6u && !e->i2c6Held) {
        if (!dp_lock_i2c6(e)) return -1;
        locked6 = 1;
    }
    if (!dw_i2c_prepare(b, addr7)) {
        if (locked6) dp_unlock_i2c6(e);
        return -1;
    }

    dp_mmio_wr32(b, 0x10u, (uint32_t)reg);
    uint32_t tx = 0u, rx = 0u, elapsed = 0u;
    int aborted = 0;
    uint32_t budget = 25000u + len * 2000u;

    while (rx < len && elapsed < budget) {
        if (dp_mmio_rd32(b, 0x34u) & (1u << 6)) {
            (void)dp_mmio_rd32(b, 0x54u);
            aborted = 1;
            break;
        }
        while (tx < len && (tx - rx) < 8u) {
            uint32_t cmd = 0x100u; /* READ */
            if (tx == 0u) cmd |= 0x400u; /* RESTART */
            if (tx + 1u == len) cmd |= 0x200u; /* STOP */
            dp_mmio_wr32(b, 0x10u, cmd);
            tx++;
        }
        int got = 0;
        while (rx < len && (dp_mmio_rd32(b, 0x70u) & (1u << 3))) {
            buf[rx++] = (uint8_t)(dp_mmio_rd32(b, 0x10u) & 0xFFu);
            got = 1;
        }
        if (!got && rx < len) { KeStallExecutionProcessor(10u); elapsed += 10u; }
    }

    int ok = 0;
    if (!aborted && rx == len) {
        for (uint32_t s = 0; s < 2500u; ++s) {
            uint32_t raw = dp_mmio_rd32(b, 0x34u);
            if (raw & (1u << 6)) { (void)dp_mmio_rd32(b, 0x54u); break; }
            if ((raw & (1u << 9)) && (dp_mmio_rd32(b, 0x70u) & (1u << 5)) == 0u) { ok = 1; break; }
            KeStallExecutionProcessor(10u);
        }
    }
    (void)dp_mmio_rd32(b, 0x40u);
    (void)dw_i2c_set_en(b, 0);
    if (locked6) dp_unlock_i2c6(e);
    return ok ? 0 : -1;
}

static int dp_i2c_wr_blk_impl(void *ctx, uint8_t bus, uint8_t addr7, uint8_t reg, const uint8_t *buf, uint32_t len) {
    O1DP_EXT *e = (O1DP_EXT *)ctx;
    const O1DP_MMIO *b = dp_i2c_bus(e, bus);
    if (!b || !buf || len == 0u || len > 64u) return -1;
    int locked6 = 0;
    if (bus == 6u && !e->i2c6Held) {
        if (!dp_lock_i2c6(e)) return -1;
        locked6 = 1;
    }
    if (!dw_i2c_prepare(b, addr7)) {
        if (locked6) dp_unlock_i2c6(e);
        return -1;
    }

    dp_mmio_wr32(b, 0x10u, (uint32_t)reg);
    int aborted = 0;
    for (uint32_t i = 0; i < len; ++i) {
        uint32_t wait = 0u;
        while ((dp_mmio_rd32(b, 0x70u) & (1u << 1)) == 0u && wait < 2000u) { /* TFNF */
            if (dp_mmio_rd32(b, 0x34u) & (1u << 6)) { (void)dp_mmio_rd32(b, 0x54u); aborted = 1; break; }
            KeStallExecutionProcessor(10u);
            wait++;
        }
        if (aborted || wait >= 2000u) { aborted = 1; break; }
        uint32_t cmd = (uint32_t)buf[i] | ((i + 1u == len) ? 0x200u : 0u);
        dp_mmio_wr32(b, 0x10u, cmd);
    }

    int ok = 0;
    if (!aborted) {
        for (uint32_t s = 0; s < 2500u; ++s) {
            uint32_t raw = dp_mmio_rd32(b, 0x34u);
            if (raw & (1u << 6)) { (void)dp_mmio_rd32(b, 0x54u); break; }
            uint32_t st = dp_mmio_rd32(b, 0x70u);
            if ((raw & (1u << 9)) && (st & (1u << 2)) && (st & (1u << 5)) == 0u) { ok = 1; break; }
            KeStallExecutionProcessor(10u);
        }
    }
    (void)dp_mmio_rd32(b, 0x40u);
    (void)dw_i2c_set_en(b, 0);
    if (locked6) dp_unlock_i2c6(e);
    return ok ? 0 : -1;
}

static int dp_i2c_rd8_impl(void *ctx, uint8_t bus, uint8_t addr7, uint8_t reg, uint8_t *out) {
    return dp_i2c_rd_blk_impl(ctx, bus, addr7, reg, out, 1u);
}

static int dp_i2c_wr8_impl(void *ctx, uint8_t bus, uint8_t addr7, uint8_t reg, uint8_t val) {
    return dp_i2c_wr_blk_impl(ctx, bus, addr7, reg, &val, 1u);
}

/* =========================================================================
 * O1DpOps Callbacks + ComboPHY Firmware Loader + SMC/FF-A
 * ========================================================================= */

static const O1DP_MMIO *dp_blk_ptr(O1DP_EXT *e, O1DpMmioBlock blk) {
    switch (blk) {
    case O1DP_BLK_HSS1_CRG:  return &e->hss1Crg;
    case O1DP_BLK_TCA:       return &e->comboTca;
    case O1DP_BLK_DPTX:      return &e->dptx;
    case O1DP_BLK_DP_SCTRL:  return &e->dpSctrl;
    case O1DP_BLK_MSGBUS:    return &e->dpMsgbus;
    case O1DP_BLK_DP_TMG:    return &e->dpTmg;
    case O1DP_BLK_COMBO_APB: return &e->comboApb;
    default:                 return NULL;
    }
}

static uint32_t dp_ops_rd32(void *ctx, O1DpMmioBlock blk, uint32_t off) {
    return dp_mmio_rd32(dp_blk_ptr((O1DP_EXT *)ctx, blk), off);
}

static void dp_ops_wr32(void *ctx, O1DpMmioBlock blk, uint32_t off, uint32_t val) {
    dp_mmio_wr32(dp_blk_ptr((O1DP_EXT *)ctx, blk), off, val);
}

static int dp_lock_spmi_ffa(O1DP_EXT *e) {
    if (!e || !e->SpmiFfaSyncEvent) return 1;
    LARGE_INTEGER to;
    to.QuadPart = -30000000LL; /* 3.0 s timeout */
    return (KeWaitForSingleObject(e->SpmiFfaSyncEvent, 0u, 0, 0, &to) == STATUS_SUCCESS) ? 1 : 0;
}

static void dp_unlock_spmi_ffa(O1DP_EXT *e) {
    if (e && e->SpmiFfaSyncEvent) (void)KeSetEvent(e->SpmiFfaSyncEvent, 0, 0);
}

static int dp_smc_power_impl(void *ctx, int power_on) {
    O1DP_EXT *e = (O1DP_EXT *)ctx;
    uint64_t out[8] = { 0 };
    int locked = dp_lock_spmi_ffa(e);
    dp_smc_call8_cpu0(O1DP_SMC_DP_POWER_ENABLE, power_on ? O1DP_SMC_DP_POWER_ON : O1DP_SMC_DP_POWER_OFF,
                      0, 0, 0, 0, 0, 0, out, NULL);
    if (locked) dp_unlock_spmi_ffa(e);
    return (out[0] == 0ULL) ? 0 : -1;
}

static int dp_ffa_set_dp_pll_impl(void *ctx, uint64_t rate_hz) {
    O1DP_EXT *e = (O1DP_EXT *)ctx;
    uint64_t out[8] = { 0 };
    int locked = dp_lock_spmi_ffa(e);
    if (!locked) {
        dp_log_str(e, "FFA_PLL fail: O1SpmiFfaSync timeout\r\n");
        return -1;
    }
    if (!e->ffaReady) {
        dp_smc_call8_cpu0(0x84000063ULL /* FFA_VERSION_32 */, 0x00010000ULL, 0, 0, 0, 0, 0, 0, out, NULL);
        if ((uint32_t)out[0] == 0xFFFFFFFFu || (uint32_t)out[0] < 0x00010000u) { dp_unlock_spmi_ffa(e); return -1; }
        dp_memzero(out, sizeof(out));
        dp_smc_call8_cpu0(0x84000069ULL /* FFA_ID_GET_32 */, 0, 0, 0, 0, 0, 0, 0, out, NULL);
        if ((uint32_t)out[0] != 0x84000061u) { dp_unlock_spmi_ffa(e); return -1; }
        e->ffaSenderId = (uint16_t)(out[2] & 0xFFFFu);
        e->ffaReady = 1;
    }
    uint64_t endpoints = ((uint64_t)e->ffaSenderId << 16) | 0x8001ULL; /* xsp1 */
    dp_memzero(out, sizeof(out));
    dp_smc_call8_cpu0(0xC400006FULL /* FFA_DIRECT_REQ_64 */, endpoints, 0ULL,
                      O1DP_FFA_FID_CLK_PLL /* 0xC3002802 */,
                      O1DP_FFA_PLL_ID_DP   /* 1 = DP_PLL */,
                      1ULL                 /* WRITE */,
                      2ULL                 /* SET_RATE */,
                      rate_hz,
                      out, NULL);
    for (uint32_t r = 0; r < 64u && (uint32_t)out[0] == 0x84000062u /* FFA_INTERRUPT */; ++r) {
        uint64_t tgt = out[1];
        dp_memzero(out, sizeof(out));
        dp_smc_call8_cpu0(0x8400006DULL /* FFA_RUN_32 */, tgt, 0, 0, 0, 0, 0, 0, out, NULL);
    }
    if (out[0] != 0xC4000070ULL /* FFA_DIRECT_RESP_64 */) {
        dp_unlock_spmi_ffa(e);
        dp_log_str(e, "FFA_PLL fail out0=0x"); dp_log_hex(e, out[0], 16); dp_log_str(e, "\r\n");
        return -1;
    }
    if (out[3] != 0ULL) {
        dp_unlock_spmi_ffa(e);
        dp_log_str(e, "FFA_PLL ret=0x"); dp_log_hex(e, out[3], 16); dp_log_str(e, "\r\n");
        return -1;
    }
    /* Read back actual programmed DP_PLL rate via READ (d1=0) */
    dp_memzero(out, sizeof(out));
    dp_smc_call8_cpu0(0xC400006FULL, endpoints, 0ULL,
                      O1DP_FFA_FID_CLK_PLL, O1DP_FFA_PLL_ID_DP, 0ULL, 0ULL, 0ULL, out, NULL);
    dp_unlock_spmi_ffa(e);
    if (out[0] == 0xC4000070ULL) {
        dp_log_str(e, "FFA_PLL set="); dp_log_dec(e, (int64_t)rate_hz);
        dp_log_str(e, " readback="); dp_log_dec(e, (int64_t)out[3]); dp_log_str(e, "Hz\r\n");
    }
    return 0;
}

static const O1DpOps g_o1dp_ops_proto = {
    NULL,
    dp_ops_rd32,
    dp_ops_wr32,
    dp_delay_us_impl,
    dp_gpio_set_impl,
    dp_i2c_rd8_impl,
    dp_i2c_wr8_impl,
    dp_smc_power_impl,
    dp_ffa_set_dp_pll_impl,
};

static const O1PdOps g_o1pd_ops_proto = {
    NULL,
    dp_i2c_rd_blk_impl,
    dp_i2c_wr_blk_impl,
    dp_delay_us_impl,
};

static void dp_make_ops(O1DP_EXT *e, O1DpOps *dpOps, O1PdOps *pdOps) {
    *dpOps = g_o1dp_ops_proto;
    dpOps->ctx = e;
    *pdOps = g_o1pd_ops_proto;
    pdOps->ctx = e;
}

/* Bring up ComboPHY & load g_combophy_firmware[] if UEFI v77 left it bypassed.
 * Returns: 1 = already initialized, 2 = freshly booted right now, 0 = failed. */
static int dp_ensure_combophy_ready(O1DP_EXT *e) {
    uint32_t bypass = dp_mmio_rd32(&e->usbSctrl, 0x2BCu);
    uint32_t sram   = dp_mmio_rd32(&e->usbSctrl, 0x2A8u);
    e->status.usb_sctrl_bypass = bypass;
    if ((bypass & 3u) == 0u && (sram & 1u) != 0u) {
        return 1; /* Already powered & firmware loaded */
    }

    dp_log_str(e, "COMBO_INIT bypass=0x"); dp_log_hex(e, bypass, 8);
    dp_log_str(e, " sram=0x"); dp_log_hex(e, sram, 8); dp_log_str(e, " loading 20480w FW...\r\n");

    /* Clear standby, bypass AND STAR_FIX_DISABLE bit3 BEFORE ComboPHY boot (verified O1AcpiDxe.c:1135
     * & xr-usb-combophy.c:808): leaving STAR_FIX set during ComboPHY boot stalls TCA NC handshake! */
    uint32_t r = dp_mmio_rd32(&e->usbSctrl, 0x228u);
    dp_mmio_wr32(&e->usbSctrl, 0x228u, r & ~1u);
    dp_mmio_wr32(&e->usbSctrl, 0x2BCu, bypass & ~3u);
    r = dp_mmio_rd32(&e->usbSctrl, 0x04Cu);
    if (r & 0x08u) {
        dp_mmio_wr32(&e->usbSctrl, 0x04Cu, r & ~0x08u);
    }

    dp_mmio_wr32(&e->usbSctrl, 0x290u, 1u); /* COMBO_RST_W1S */
    KeStallExecutionProcessor(100u);

    int pwr_ok = 0;
    for (uint32_t i = 0; i < 400u; ++i) {
        if ((dp_mmio_rd32(&e->usbSctrl, 0x2A0u) & 7u) == 7u) { pwr_ok = 1; break; }
        KeStallExecutionProcessor(50u);
    }
    if (!pwr_ok) { dp_log_str(e, "COMBO_FAIL pwr_en timeout\r\n"); return 0; }

    dp_mmio_wr32(&e->usbSctrl, 0x2A4u, dp_mmio_rd32(&e->usbSctrl, 0x2A4u) | 3u); /* STABLE */
    KeStallExecutionProcessor(100u);
    dp_mmio_wr32(&e->usbSctrl, 0x23Cu, dp_mmio_rd32(&e->usbSctrl, 0x23Cu) | 1u); /* PRESENT */
    r = dp_mmio_rd32(&e->usbSctrl, 0x250u);
    dp_mmio_wr32(&e->usbSctrl, 0x250u, (r & ~3u) | 1u); /* APB0 */
    r = dp_mmio_rd32(&e->usbSctrl, 0x2A8u);
    dp_mmio_wr32(&e->usbSctrl, 0x2A8u, r & ~0x1Eu); /* SRAM mode */
    dp_mmio_wr32(&e->usbSctrl, 0x294u, 1u); /* COMBO_RST_W1C release */

    dp_mmio_wr32(&e->comboTca, O1DP_TCA_CTRLSSYNC_CFG1,
                 dp_mmio_rd32(&e->comboTca, O1DP_TCA_CTRLSSYNC_CFG1) | 0x000FFFFFu);

    int sram_ok = 0;
    for (uint32_t i = 0; i < 10000u; ++i) {
        if (dp_mmio_rd32(&e->usbSctrl, 0x2ACu) & 1u) { sram_ok = 1; break; }
        KeStallExecutionProcessor(20u);
    }
    if (!sram_ok) { dp_log_str(e, "COMBO_FAIL sram_init timeout\r\n"); return 0; }

    size_t nwords = sizeof(g_combophy_firmware) / sizeof(g_combophy_firmware[0]);
    for (size_t i = 0; i < nwords; ++i) {
        *(volatile uint32_t *)(e->comboApb.va + 0x20000u + (uint32_t)(i * 4u)) = (uint32_t)g_combophy_firmware[i];
    }
    __asm__ volatile("dsb sy" ::: "memory");
    KeStallExecutionProcessor(10u);
    dp_mmio_wr32(&e->usbSctrl, 0x2A8u, dp_mmio_rd32(&e->usbSctrl, 0x2A8u) | 1u); /* EXT_LD_DONE */
    /* Match xr-usb-combophy.c:811: assert VBUS_VALID_CC_SEL bit1 */
    dp_mmio_wr32(&e->usbSctrl, 0x040u, dp_mmio_rd32(&e->usbSctrl, 0x040u) | 0x02u);
    dp_delay_us_impl(NULL, 1000u);
    e->status.usb_sctrl_bypass = dp_mmio_rd32(&e->usbSctrl, 0x2BCu);
    dp_log_str(e, "COMBO_OK fw_loaded words="); dp_log_dec(e, (int64_t)nwords); dp_log_str(e, "\r\n");
    return 2; /* Freshly booted -> initial NC ACK expected */
}

/* =========================================================================
 * Core Probe / Start / Stop Pipelines (Lock Held!)
 * ========================================================================= */

static void dp_probe_hw_locked(O1DP_EXT *e) {
    O1DpOps dpOps;
    O1PdOps pdOps;
    dp_make_ops(e, &dpOps, &pdOps);

    e->status.abi_version = 1u;
    e->status.usb_sctrl_bypass = dp_mmio_rd32(&e->usbSctrl, 0x2BCu);

    O1PdState tmpPd;
    dp_memzero(&tmpPd, sizeof(tmpPd));
    if (o1pd_probe(&pdOps, &tmpPd) == O1PD_OK) {
        e->status.sc6601a_vid = tmpPd.vendor_id;
        e->status.sc6601a_pid = tmpPd.product_id;
        e->status.cc_status   = tmpPd.cc_status;
        e->status.pwr_status  = tmpPd.pwr_status;
        e->status.stage_mask |= (1u << 1);
    }

    uint8_t hl_id = 0, hl_sw = 0;
    if (dp_i2c_rd8_impl(e, 13u, O1DP_I2C_ADDR_HL5281, 0x00u, &hl_id) == 0) {
        e->status.hl5281_dev_id = hl_id;
        (void)dp_i2c_rd8_impl(e, 13u, O1DP_I2C_ADDR_HL5281, 0x07u, &hl_sw);
        e->status.hl5281_sw_status = hl_sw;
    }

#if O1DP_HAS_PS5169
    /* Probe PS5169 only on targets equipped with Parade PS5169 (jinghu) */
    uint8_t lo = 0, hi = 0, rev = 0;
    if (dp_i2c_rd8_impl(e, 11u, O1DP_I2C_ADDR_PS5169, 0xACu, &lo) == 0 &&
        dp_i2c_rd8_impl(e, 11u, O1DP_I2C_ADDR_PS5169, 0xADu, &hi) == 0) {
        (void)dp_i2c_rd8_impl(e, 11u, O1DP_I2C_ADDR_PS5169, 0xAEu, &rev);
        e->status.ps5169_chip_id = (uint16_t)(((uint16_t)hi << 8) | lo);
        e->status.ps5169_rev = rev;
    }
#else
    e->status.ps5169_chip_id = 0u;
    e->status.ps5169_rev = 0u;
#endif

    dp_log_str(e, "PROBE sc6601a=0x"); dp_log_hex(e, e->status.sc6601a_vid, 4);
    dp_log_str(e, "/0x"); dp_log_hex(e, e->status.sc6601a_pid, 4);
    dp_log_str(e, " cc=0x"); dp_log_hex(e, e->status.cc_status, 2);
    dp_log_str(e, " pwr=0x"); dp_log_hex(e, e->status.pwr_status, 2);
    dp_log_str(e, " hl5281=0x"); dp_log_hex(e, e->status.hl5281_dev_id, 2);
    dp_log_str(e, " ps5169=0x"); dp_log_hex(e, e->status.ps5169_chip_id, 4);
    dp_log_str(e, " bypass=0x"); dp_log_hex(e, e->status.usb_sctrl_bypass, 2);
    dp_log_str(e, "\r\n");
    dp_log_flush(e);
}

static void dp_restore_tcpc_drp_locked(O1DP_EXT *e, const O1PdOps *pdOps) {
    if (!e || !pdOps) return;
    int held = dp_lock_i2c6(e);
    if (held) e->i2c6Held = 1;
    uint8_t role = 0u;
    if (o1pd_rd8(pdOps, O1PD_REG_ROLE_CTRL, &role) == 0 && role != 0x55u) {
        (void)o1pd_wr8(pdOps, O1PD_REG_ROLE_CTRL, 0x55u); /* Restore DRP Rp=1.5A/Rd */
        (void)o1pd_wr16(pdOps, O1PD_REG_ALERT, 0xFFFFu);
        (void)o1pd_wr8(pdOps, O1PD_REG_COMMAND, O1PD_CMD_LOOK4CONNECTION);
        dp_log_str(e, "TCPC_DRP_RESTORE role=0x"); dp_log_hex(e, role, 2);
        dp_log_str(e, "->0x55\r\n");
        dp_log_flush(e);
    }
    if (held) { e->i2c6Held = 0; dp_unlock_i2c6(e); }
}

static void dp_stop_locked(O1DP_EXT *e) {
    O1DpOps dpOps;
    O1PdOps pdOps;
    dp_make_ops(e, &dpOps, &pdOps);
    if (e->dpActive) {
        o1dp_sctrl_vg_disable(&dpOps);
        (void)o1dp_wr32(&dpOps, O1DP_BLK_DP_SCTRL, O1DP_SCTRL_HPD_TRIG, 0u);
        uint32_t phy = o1dp_rd32(&dpOps, O1DP_BLK_DPTX, O1DP_DPTX_PHYIF_CTRL);
        (void)o1dp_wr32(&dpOps, O1DP_BLK_DPTX, O1DP_DPTX_PHYIF_CTRL, (phy & ~(0xFu << 17)) | (3u << 17));
        uint32_t aux = o1dp_rd32(&dpOps, O1DP_BLK_DP_SCTRL, O1DP_SCTRL_AUX_CTRL);
        (void)o1dp_wr32(&dpOps, O1DP_BLK_DP_SCTRL, O1DP_SCTRL_AUX_CTRL, aux & ~(1u << 9));
        uint32_t cm = o1dp_rd32(&dpOps, O1DP_BLK_DP_SCTRL, O1DP_SCTRL_COMBO_CTRL);
        (void)o1dp_wr32(&dpOps, O1DP_BLK_DP_SCTRL, O1DP_SCTRL_COMBO_CTRL, (cm & ~(0xFu << 3)) | 1u); /* DPALT_DISABLE_ACK=1 */
        (void)o1dp_hl5281_restore(&dpOps);
        e->dpActive = 0;
        e->status.active = 0u;
        e->bridgeSeq++;
        e->inputSource = 1u;
        dp_log_str(e, "DP_STOP clean\r\n");
        dp_log_flush(e);
    }
    dp_restore_tcpc_drp_locked(e, &pdOps);
}

/* Escalation ladder to release DWC3 USB3 PIPE Lane 0 from P2 (2) -> P3 (3) so Synopsys
 * ComboPHY TCA can switch the crossbar to DisplayPort (never touches USB2 HS PHY / xHCI!). */
static void dp_release_usb3_lane0_to_p3(O1DP_EXT *e) {
    uint32_t ps1 = dp_mmio_rd32(&e->comboTca, O1DP_TCA_PSTATE_1);
    if ((ps1 & 0xFu) == 3u) return; /* Already in P3 */

    uint32_t gctl   = dp_mmio_rd32(&e->dwc3Glob, 0x110u);
    uint32_t gsts   = dp_mmio_rd32(&e->dwc3Glob, 0x118u);
    uint32_t u3pipe = dp_mmio_rd32(&e->dwc3Glob, 0x2C0u);
    uint32_t pclk   = dp_mmio_rd32(&e->usbSctrl, 0x00Cu);
    uint32_t l0dis  = dp_mmio_rd32(&e->usbSctrl, 0x254u);
    uint32_t u2u3   = dp_mmio_rd32(&e->usbSctrl, 0x054u);
    dp_log_str(e, "U3_P3_PRE gctl=0x"); dp_log_hex(e, gctl, 8);
    dp_log_str(e, " gsts=0x"); dp_log_hex(e, gsts, 8);
    dp_log_str(e, " u3pipe=0x"); dp_log_hex(e, u3pipe, 8);
    dp_log_str(e, " pclk=0x"); dp_log_hex(e, pclk, 2);
    dp_log_str(e, " l0dis=0x"); dp_log_hex(e, l0dis, 2);
    dp_log_str(e, " u2u3=0x"); dp_log_hex(e, u2u3, 2);
    dp_log_str(e, " ps1=0x"); dp_log_hex(e, ps1, 8);
    dp_log_str(e, "\r\n"); dp_log_flush(e);

    /* Step A: USB_SCTRL USB32_PIPE_LANE0_DISABLE (0x254) */
    dp_mmio_wr32(&e->usbSctrl, 0x254u, l0dis | 1u);
    dp_delay_us_impl(NULL, 5000u);
    ps1 = dp_mmio_rd32(&e->comboTca, O1DP_TCA_PSTATE_1);
    dp_log_str(e, "U3_P3_A ps1=0x"); dp_log_hex(e, ps1, 8);
    dp_log_str(e, " dbg0=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_CTRLSSYNC_DBG0), 8);
    dp_log_str(e, "\r\n"); dp_log_flush(e);
    if ((ps1 & 0xFu) == 3u) return;

    /* Restore LANE0_DISABLE=0 before letting DWC3 drive P3 */
    dp_mmio_wr32(&e->usbSctrl, 0x254u, l0dis & ~1u);

    /* Step B: Re-enable DWC3 GUSB3PIPECTL0.SUSPHY(bit17) + DISRXDETINP3(bit28) & HOST_U3_PORT_DISABLE */
    uint32_t new_u3 = u3pipe | (1u << 17) | (1u << 28);
    dp_mmio_wr32(&e->dwc3Glob, 0x2C0u, new_u3);
    dp_mmio_wr32(&e->usbSctrl, 0x054u, u2u3 | (1u << 1));
    dp_delay_us_impl(NULL, 5000u);
    ps1 = dp_mmio_rd32(&e->comboTca, O1DP_TCA_PSTATE_1);
    dp_log_str(e, "U3_P3_B u3pipe=0x"); dp_log_hex(e, dp_mmio_rd32(&e->dwc3Glob, 0x2C0u), 8);
    dp_log_str(e, " ps1=0x"); dp_log_hex(e, ps1, 8);
    dp_log_str(e, " dbg0=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_CTRLSSYNC_DBG0), 8);
    dp_log_str(e, "\r\n"); dp_log_flush(e);
    if ((ps1 & 0xFu) == 3u) return;

    /* Step C: Clear USB_PIPE_PCLK_SEL (0x00C bit 0: 1->0) now that ComboPHY FW is running & clocking pipe3_pclk! */
    if (pclk & 1u) {
        dp_mmio_wr32(&e->usbSctrl, 0x00Cu, pclk & ~1u);
        dp_delay_us_impl(NULL, 10000u);
        ps1 = dp_mmio_rd32(&e->comboTca, O1DP_TCA_PSTATE_1);
        dp_log_str(e, "U3_P3_C pclk=0x"); dp_log_hex(e, dp_mmio_rd32(&e->usbSctrl, 0x00Cu), 2);
        dp_log_str(e, " ps0=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_PSTATE_0), 8);
        dp_log_str(e, " ps1=0x"); dp_log_hex(e, ps1, 8);
        dp_log_str(e, " dbg0=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_CTRLSSYNC_DBG0), 8);
        dp_log_str(e, "\r\n"); dp_log_flush(e);
        if ((ps1 & 0xFu) == 3u) return;
    }

    /* Step D: USB3 PHY-only soft reset pulse (GUSB3PIPECTL0 bit 31) while keeping SUSPHY=1 */
    dp_mmio_wr32(&e->dwc3Glob, 0x2C0u, new_u3 | (1u << 31));
    dp_delay_us_impl(NULL, 1000u);
    dp_mmio_wr32(&e->dwc3Glob, 0x2C0u, new_u3 & ~(1u << 31));
    dp_delay_us_impl(NULL, 10000u);
    ps1 = dp_mmio_rd32(&e->comboTca, O1DP_TCA_PSTATE_1);
    dp_log_str(e, "U3_P3_D u3pipe=0x"); dp_log_hex(e, dp_mmio_rd32(&e->dwc3Glob, 0x2C0u), 8);
    dp_log_str(e, " ps0=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_PSTATE_0), 8);
    dp_log_str(e, " ps1=0x"); dp_log_hex(e, ps1, 8);
    dp_log_str(e, " dbg0=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_CTRLSSYNC_DBG0), 8);
    dp_log_str(e, "\r\n"); dp_log_flush(e);
}

static int dp_bringup_locked(O1DP_EXT *e, const O1DP_START_REQ *req, int force_mode) {
    O1DpOps dpOps;
    O1PdOps pdOps;
    dp_make_ops(e, &dpOps, &pdOps);

    e->status.last_rc = 0;
    e->status.active  = 0u;
    uint32_t maxStage = req->max_stage;
    uint8_t orientation = (uint8_t)(req->force_orient ? 1u : 0u);
    O1DpComboMode comboMode = (req->force_lanes == 2u) ? O1DP_COMBO_USB_DP : O1DP_COMBO_DP_4L;

    if (!force_mode) {
        dp_memzero(&e->pdSt, sizeof(e->pdSt));
        dp_log_str(e, "[S1:PD_INIT max="); dp_log_dec(e, (int64_t)maxStage); dp_log_str(e, "]\r\n"); dp_log_flush(e);
        /* Hold O1I2c6Sync across the entire PD exchange so o1batt cannot steal RX_SOP/TX_SUCCESS alerts! */
        dp_log_str(e, "[S1a:LOCK6]\r\n"); dp_log_flush(e);
        int held_pd_lock = dp_lock_i2c6(e);
        if (held_pd_lock) e->i2c6Held = 1;
        dp_log_str(e, "[S1b:TCPC0 held="); dp_log_dec(e, held_pd_lock); dp_log_str(e, "]\r\n"); dp_log_flush(e);

        O1PdStatus prc = o1pd_init_tcpc(&pdOps, &e->pdSt, 0);
        if (prc != O1PD_OK) {
            dp_log_str(e, "[S1b_RETRY_SWRST rc="); dp_log_dec(e, prc); dp_log_str(e, "]\r\n"); dp_log_flush(e);
            prc = o1pd_init_tcpc(&pdOps, &e->pdSt, 1);
        }
        e->status.sc6601a_vid = e->pdSt.vendor_id;
        e->status.sc6601a_pid = e->pdSt.product_id;
        if (prc != O1PD_OK) {
            if (held_pd_lock) { e->i2c6Held = 0; dp_unlock_i2c6(e); }
            e->status.last_rc = (int32_t)prc;
            dp_log_str(e, "FAIL sc6601a init rc="); dp_log_dec(e, prc); dp_log_str(e, "\r\n");
            dp_log_flush(e);
            return (int)prc;
        }
        e->status.stage_mask |= (1u << 1);

        /* Log key SC6601A registers before PD exchange */
        {
            uint8_t r10 = 0, r11 = 0, r19 = 0, r1a = 0, r1c = 0, r1d = 0, r1e = 0, r2e = 0, r2f = 0, r90 = 0, r93 = 0;
            (void)o1pd_rd8(&pdOps, 0x10u, &r10); (void)o1pd_rd8(&pdOps, 0x11u, &r11);
            (void)o1pd_rd8(&pdOps, 0x19u, &r19); (void)o1pd_rd8(&pdOps, 0x1Au, &r1a);
            (void)o1pd_rd8(&pdOps, 0x1Cu, &r1c); (void)o1pd_rd8(&pdOps, 0x1Du, &r1d);
            (void)o1pd_rd8(&pdOps, 0x1Eu, &r1e); (void)o1pd_rd8(&pdOps, 0x2Eu, &r2e);
            (void)o1pd_rd8(&pdOps, 0x2Fu, &r2f); (void)o1pd_rd8(&pdOps, 0x90u, &r90);
            (void)o1pd_rd8(&pdOps, 0x93u, &r93);
            dp_log_str(e, "[S1c:REGS] al="); dp_log_hex(e, ((uint64_t)r11 << 8) | r10, 4);
            dp_log_str(e, " r19="); dp_log_hex(e, r19, 2);
            dp_log_str(e, " r1a="); dp_log_hex(e, r1a, 2);
            dp_log_str(e, " r1c="); dp_log_hex(e, r1c, 2);
            dp_log_str(e, " cc="); dp_log_hex(e, r1d, 2);
            dp_log_str(e, " pwr="); dp_log_hex(e, r1e, 2);
            dp_log_str(e, " r2e="); dp_log_hex(e, r2e, 2);
            dp_log_str(e, " r2f="); dp_log_hex(e, r2f, 2);
            dp_log_str(e, " r90="); dp_log_hex(e, r90, 2);
            dp_log_str(e, " r93="); dp_log_hex(e, r93, 2);
            dp_log_str(e, "\r\n");
            dp_log_flush(e);
        }
        if (maxStage == 1u) {
            if (held_pd_lock) { e->i2c6Held = 0; dp_unlock_i2c6(e); }
            dp_log_str(e, "[STOP_AT_STAGE 1]\r\n"); dp_log_flush(e);
            return 0;
        }

        dp_log_str(e, "[S2:PD_NEG]\r\n"); dp_log_flush(e);
        prc = o1pd_negotiate_dp_altmode(&pdOps, &e->pdSt, req->prefer_4lane ? 1 : 0);
        if (held_pd_lock) { e->i2c6Held = 0; dp_unlock_i2c6(e); }

        e->status.cc_status        = e->pdSt.cc_status;
        e->status.pwr_status       = e->pdSt.pwr_status;
        e->status.orientation      = e->pdSt.orientation;
        e->status.pd_power_role    = e->pdSt.power_role;
        e->status.pd_data_role     = e->pdSt.data_role;
        e->status.pd_dp_pin        = e->pdSt.dp_pin;
        e->status.pd_hpd_high      = e->pdSt.dp_hpd_high;
        e->status.pd_dp_mode_vdo   = e->pdSt.peer_dp_mode_vdo;
        e->status.pd_dp_status_vdo = e->pdSt.peer_dp_status_vdo;

        dp_log_str(e, "PD_NEG rc="); dp_log_dec(e, prc);
        dp_log_str(e, " role=0x"); dp_log_hex(e, e->pdSt.init_role, 2);
        dp_log_str(e, " cc=0x"); dp_log_hex(e, e->pdSt.cc_status, 2);
        dp_log_str(e, " pwr=0x"); dp_log_hex(e, e->pdSt.pwr_status, 2);
        dp_log_str(e, " r90=0x"); dp_log_hex(e, e->pdSt.reg90_pre, 2);
        dp_log_str(e, "->0x"); dp_log_hex(e, e->pdSt.reg90_post, 2);
        dp_log_str(e, " r19=0x"); dp_log_hex(e, e->pdSt.reg19_val, 2);
        dp_log_str(e, " r1c=0x"); dp_log_hex(e, e->pdSt.reg1c_val, 2);
        dp_log_str(e, " ori="); dp_log_dec(e, e->pdSt.orientation);
        dp_log_str(e, " flip="); dp_log_dec(e, e->pdSt.polarity_flipped);
        dp_log_str(e, " pr="); dp_log_dec(e, e->pdSt.power_role);
        dp_log_str(e, " dr="); dp_log_dec(e, e->pdSt.data_role);
        dp_log_str(e, " pin=0x"); dp_log_hex(e, e->pdSt.dp_pin, 2);
        dp_log_str(e, " hpd="); dp_log_dec(e, e->pdSt.dp_hpd_high);
        dp_log_str(e, " tx="); dp_log_dec(e, e->pdSt.tx_count);
        dp_log_str(e, " ok="); dp_log_dec(e, e->pdSt.tx_ok_count);
        dp_log_str(e, " fl="); dp_log_dec(e, e->pdSt.tx_fail_count);
        dp_log_str(e, " rx="); dp_log_dec(e, e->pdSt.rx_count);
        dp_log_str(e, " al=0x"); dp_log_hex(e, e->pdSt.last_alert, 4);
        dp_log_str(e, "\r\n");
        dp_log_flush(e);

        if (prc != O1PD_OK) {
            e->status.last_rc = (int32_t)prc;
            return (int)prc;
        }
        e->status.stage_mask |= (1u << 2);
        if (maxStage == 2u) {
            dp_log_str(e, "[STOP_AT_STAGE 2]\r\n"); dp_log_flush(e);
            return 0;
        }
        orientation = e->pdSt.orientation;
        comboMode   = e->pdSt.dp_is_4lane ? O1DP_COMBO_DP_4L : O1DP_COMBO_USB_DP;
    } else {
        e->status.orientation = orientation;
        dp_log_str(e, "FORCE_DP ori="); dp_log_dec(e, orientation);
        dp_log_str(e, " lanes="); dp_log_dec(e, (comboMode == O1DP_COMBO_DP_4L) ? 4 : 2);
        dp_log_str(e, " max="); dp_log_dec(e, (int64_t)maxStage);
        dp_log_str(e, "\r\n");
        dp_log_flush(e);
    }

    dp_memzero(&e->dpSt, sizeof(e->dpSt));
    e->dpSt.combo_mode  = comboMode;
    e->dpSt.orientation = orientation;

    /* Step 1: HL5281 SBU/AUX switch + PAD_GPIO_111 HIGH */
    dp_log_str(e, "[S3:HL5281]\r\n"); dp_log_flush(e);
    O1DpStatus rc = o1dp_hl5281_enable_dp(&dpOps, &e->dpSt, orientation);
    e->status.hl5281_dev_id    = e->dpSt.hl5281_dev_id;
    e->status.hl5281_sw_status = e->dpSt.hl5281_sw_status;
    dp_log_str(e, "HL5281 rc="); dp_log_dec(e, rc);
    dp_log_str(e, " id=0x"); dp_log_hex(e, e->dpSt.hl5281_dev_id, 2);
    dp_log_str(e, " sw07=0x"); dp_log_hex(e, e->dpSt.hl5281_sw_status, 2); dp_log_str(e, "\r\n");
    dp_log_flush(e);
    if (rc != O1DP_OK) { e->status.last_rc = (int32_t)rc; dp_log_flush(e); return (int)rc; }
    e->status.stage_mask |= (1u << 3);

#if O1DP_HAS_PS5169
    /* Step 2: Parade PS5169 Redriver/Mux (jinghu: GPIO_225 HIGH + 0x6987 + 26-reg init + mode) */
    rc = o1dp_ps5169_init_and_configure(&dpOps, &e->dpSt, comboMode, orientation);
    e->status.ps5169_chip_id = e->dpSt.ps5169_chip_id;
    e->status.ps5169_rev     = e->dpSt.ps5169_rev;
    dp_log_str(e, "PS5169 rc="); dp_log_dec(e, rc);
    dp_log_str(e, " id=0x"); dp_log_hex(e, e->dpSt.ps5169_chip_id, 4);
    dp_log_str(e, " rev=0x"); dp_log_hex(e, e->dpSt.ps5169_rev, 2); dp_log_str(e, "\r\n");
    if (rc != O1DP_OK) { e->status.last_rc = (int32_t)rc; dp_log_flush(e); return (int)rc; }
#else
    /* Step 2: dijun has no external PS5169 redriver — ComboPHY drives Type-C SS lanes directly */
    e->status.ps5169_chip_id = 0u;
    e->status.ps5169_rev     = 0u;
    dp_log_str(e, "PS5169 skipped (dijun direct ComboPHY)\r\n");
#endif
    e->status.stage_mask |= (1u << 4);

    /* Step 3: ComboPHY firmware bringup (if bypassed by UEFI USB2-only setup) */
    dp_log_str(e, "[S4:COMBO_FW]\r\n"); dp_log_flush(e);
    int combo_rc = dp_ensure_combophy_ready(e);
    dp_log_flush(e);
    if (combo_rc == 0) {
        e->status.last_rc = (int32_t)O1DP_ERR_TCA_TIMEOUT;
        dp_log_flush(e);
        return (int)O1DP_ERR_TCA_TIMEOUT;
    }
    if (maxStage == 4u) { dp_log_str(e, "[STOP_AT_STAGE 4]\r\n"); dp_log_flush(e); return 0; }

    /* Step 4 (EXACT X-Ring xr-usb-core.c:627-643 order!):
     * Power on HSS1 DP + clocks/resets + DP_PLL + DP_SCTRL combo_mode_ack BEFORE TCA toggle!
     * If DPTX is powered off, TCA crossbar keeps DPALT_DIS=1 and times out (-5). */
    O1DpVideoTiming timing = (req->mode_id == 1u) ? o1dp_timing_4k60() : o1dp_timing_1080p60();
    int is_4lane = (comboMode == O1DP_COMBO_DP_4L);
    dp_log_str(e, "[S5:HSS1_PWR]\r\n"); dp_log_flush(e);
    rc = o1dp_hss1_power_on(&dpOps, &e->dpSt);
    dp_log_str(e, "HSS1_PWR rc="); dp_log_dec(e, rc); dp_log_str(e, "\r\n");
    dp_log_flush(e);
    if (rc != O1DP_OK) { e->status.last_rc = (int32_t)rc; dp_log_flush(e); return (int)rc; }
    if (maxStage == 5u) { dp_log_str(e, "[STOP_AT_STAGE 5]\r\n"); dp_log_flush(e); return 0; }

    dp_log_str(e, "[S6:DP_PLL]\r\n"); dp_log_flush(e);
    rc = o1dp_hss1_set_pixel_clock(&dpOps, &e->dpSt, timing.pclk_khz);
    e->status.dp_pll_rate_hz = e->dpSt.dp_pll_rate_hz;
    e->status.dp_pll_locked  = e->dpSt.dp_pll_locked;
    dp_log_str(e, "DP_PLL rc="); dp_log_dec(e, rc);
    dp_log_str(e, " hz="); dp_log_dec(e, (int64_t)e->dpSt.dp_pll_rate_hz);
    dp_log_str(e, " lock="); dp_log_dec(e, e->dpSt.dp_pll_locked); dp_log_str(e, "\r\n");
    dp_log_flush(e);
    if (rc != O1DP_OK) { e->status.last_rc = (int32_t)rc; dp_log_flush(e); return (int)rc; }
    e->status.stage_mask |= (1u << 6);
    if (maxStage == 6u) { dp_log_str(e, "[STOP_AT_STAGE 6]\r\n"); dp_log_flush(e); return 0; }

    /* Pre-release DP_SCTRL controller+PHY resets (0xFC) & clear DPALT_DISABLE_ACK (bit 0 = 0!)
     * so DPTX signals DPAlt ENABLED to ComboPHY TCA (verified dp_power.c + dp_hw_sctrl_ops.h)! */
    dp_log_str(e, "[S7:SCTRL_PRE]\r\n"); dp_log_flush(e);
    o1dp_sctrl_prepare_combo_mode(&dpOps, is_4lane);
    dp_log_str(e, "SCTRL_PRE obs=0x"); dp_log_hex(e, dp_mmio_rd32(&e->dpSctrl, O1DP_SCTRL_PHY_STATUS), 8);
    dp_log_str(e, " cfg=0x"); dp_log_hex(e, dp_mmio_rd32(&e->dpSctrl, O1DP_SCTRL_COMBO_CTRL), 8);
    dp_log_str(e, "\r\n"); dp_log_flush(e);
    if (maxStage == 7u) { dp_log_str(e, "[STOP_AT_STAGE 7]\r\n"); dp_log_flush(e); return 0; }

    /* Step 5: ComboPHY TCA mode toggle (release DWC3 USB3 Lane 0 P2->P3 first, then CTRL_SYNC_MODE) */
    dp_log_str(e, "[S8:TCA]\r\n"); dp_log_flush(e);
    dp_release_usb3_lane0_to_p3(e);
    dp_log_str(e, "USBS pclk=0x"); dp_log_hex(e, dp_mmio_rd32(&e->usbSctrl, 0x00Cu), 2);
    dp_log_str(e, " star=0x"); dp_log_hex(e, dp_mmio_rd32(&e->usbSctrl, 0x04Cu), 2);
    dp_log_str(e, " rxack1=0x"); dp_log_hex(e, dp_mmio_rd32(&e->usbSctrl, 0x284u), 2);
    dp_log_str(e, " rxtca1=0x"); dp_log_hex(e, dp_mmio_rd32(&e->usbSctrl, 0x288u), 4);
    dp_log_str(e, " ssact=0x"); dp_log_hex(e, dp_mmio_rd32(&e->usbSctrl, 0x2B0u), 2);
    dp_log_str(e, " byp=0x"); dp_log_hex(e, dp_mmio_rd32(&e->usbSctrl, 0x2BCu), 2);
    dp_log_str(e, " dp4por=0x"); dp_log_hex(e, dp_mmio_rd32(&e->usbSctrl, 0x3ACu), 2);
    dp_log_str(e, "\r\nTCA_PRE clkrst=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_CLK_RST), 4);
    dp_log_str(e, " gcfg=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_GCFG), 8);
    dp_log_str(e, " cfg0=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_CTRLSSYNC_CFG0), 8);
    dp_log_str(e, " cfg1=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_CTRLSSYNC_CFG1), 8);
    dp_log_str(e, " dbg0=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_CTRLSSYNC_DBG0), 8);
    dp_log_str(e, " dbg2=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_CTRLSSYNC_DBG2), 8);
    dp_log_str(e, " vbus=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_VBUS_CTRL), 8);
    dp_log_str(e, "/0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_VBUS_STS), 8);
    dp_log_str(e, " info=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_INFO), 8);
    dp_log_str(e, "\r\n"); dp_log_flush(e);

    O1DpTcaDbg2Probe tcaProbe;
    dp_memzero(&tcaProbe, sizeof(tcaProbe));
    rc = o1dp_tca_toggle_mode_diag(&dpOps, comboMode, orientation, (combo_rc == 2) ? 1 : 0, &tcaProbe);
    dp_log_str(e, "TCA_DBG2_PROBE wr=0x"); dp_log_hex(e, tcaProbe.dbg2_wr_mask, 4);
    dp_log_str(e, " chg=0x"); dp_log_hex(e, tcaProbe.dbg2_chg_mask, 4);
    dp_log_str(e, " k="); dp_log_dec(e, tcaProbe.rxdet_ack_bit);
    dp_log_str(e, " ovrd=0x"); dp_log_hex(e, tcaProbe.rxdet_override, 8);
    dp_log_str(e, " xa=0x"); dp_log_hex(e, tcaProbe.xa_ack_ovrd, 8);
    dp_log_str(e, " d0=0x"); dp_log_hex(e, tcaProbe.dbg0_before, 8);
    dp_log_str(e, "->0x"); dp_log_hex(e, tcaProbe.dbg0_after, 8);
    dp_log_str(e, "\r\nDBG2_MAP");
    for (uint32_t k = 0u; k < 9u; ++k) {
        dp_log_str(e, " "); dp_log_dec(e, (int64_t)k); dp_log_str(e, ":");
        dp_log_hex(e, tcaProbe.d0_val1[k] & 0xFFFFu, 4);
    }
    dp_log_str(e, "\r\n"); dp_log_flush(e);

    if (rc == O1DP_ERR_TCA_TIMEOUT) {
        /* Probe which bits of TCA_SYSMODE_CFG[7:0] are writable (restore immediately) for diagnostics */
        uint32_t orig_sys = dp_mmio_rd32(&e->comboTca, O1DP_TCA_SYSMODE_CFG);
        uint32_t sys_wrmask = 0u;
        for (uint32_t b = 0u; b < 8u; ++b) {
            dp_mmio_wr32(&e->comboTca, O1DP_TCA_SYSMODE_CFG, (1u << b));
            KeStallExecutionProcessor(5u);
            if (dp_mmio_rd32(&e->comboTca, O1DP_TCA_SYSMODE_CFG) & (1u << b)) sys_wrmask |= (1u << b);
        }
        dp_mmio_wr32(&e->comboTca, O1DP_TCA_SYSMODE_CFG, orig_sys);

        dp_log_str(e, "TCA_CTRLSYNC_TMO dbg0=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_CTRLSSYNC_DBG0), 8);
        dp_log_str(e, " dbg1=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_CTRLSSYNC_DBG1), 8);
        dp_log_str(e, " sys_wr=0x"); dp_log_hex(e, sys_wrmask, 2);
        dp_log_str(e, " -> trying Synopsys TCA SYSMODE (OP_MODE=0)...\r\n");
        dp_log_flush(e);

        uint32_t sys_obs = 0u, sys_used = 0u;
        rc = o1dp_tca_sysmode_set(&dpOps, comboMode, orientation, &sys_obs, &sys_used);
        dp_log_str(e, "TCA_SYSMODE rc="); dp_log_dec(e, rc);
        dp_log_str(e, " sys=0x"); dp_log_hex(e, sys_used, 2);
        dp_log_str(e, " obs=0x"); dp_log_hex(e, sys_obs, 8);
        dp_log_str(e, " gcfg=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_GCFG), 8);
        dp_log_str(e, " dbg0=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_CTRLSSYNC_DBG0), 8);
        dp_log_str(e, " pstate0=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_PSTATE_0), 8);
        dp_log_str(e, " pstate1=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_PSTATE_1), 8);
        dp_log_str(e, "\r\n"); dp_log_flush(e);
        if (rc == O1DP_OK && is_4lane && (sys_obs & O1DP_SCTRL_OBS_DPALT_DP4) == 0u) {
            /* Hardware entered 2-lane USB+DP mode instead of 4-lane: adapt downstream lane count */
            comboMode = O1DP_COMBO_USB_DP;
            e->dpSt.combo_mode = comboMode;
            is_4lane = 0;
            dp_log_str(e, "TCA_SYSMODE adapted to 2-lane DP (DPALT_DP4=0)\r\n");
            dp_log_flush(e);
        } else if (rc != O1DP_OK) {
            /* Restore CTRL_SYNC_MODE so subsequent attempts start cleanly */
            dp_mmio_wr32(&e->comboTca, O1DP_TCA_GCFG, O1DP_TCA_GCFG_OP_CTRL_SYNC | O1DP_TCA_GCFG_AUTO_MODE_EN);
        }
    }
    dp_log_str(e, "TCA rc="); dp_log_dec(e, rc);
    dp_log_str(e, " fresh="); dp_log_dec(e, (combo_rc == 2) ? 1 : 0);
    dp_log_str(e, " gcfg=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_GCFG), 8);
    dp_log_str(e, " tcpc=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_TCPC), 8);
    dp_log_str(e, " sts=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_INTR_STS), 8);
    dp_log_str(e, " pstate0=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_PSTATE_0), 8);
    dp_log_str(e, " dbg0=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_CTRLSSYNC_DBG0), 8);
    dp_log_str(e, " dbg2=0x"); dp_log_hex(e, dp_mmio_rd32(&e->comboTca, O1DP_TCA_CTRLSSYNC_DBG2), 8);
    dp_log_str(e, " obs=0x"); dp_log_hex(e, dp_mmio_rd32(&e->dpSctrl, O1DP_SCTRL_PHY_STATUS), 8);
    dp_log_str(e, "\r\n");
    dp_log_flush(e);
    if (rc != O1DP_OK) { e->status.last_rc = (int32_t)rc; dp_log_flush(e); return (int)rc; }
    e->status.stage_mask |= (1u << 5);
    if (maxStage == 8u) { dp_log_str(e, "[STOP_AT_STAGE 8]\r\n"); dp_log_flush(e); return 0; }

    /* Step 6: DP_SCTRL + DPTX init -> Read real monitor EDID over AUX */
    dp_log_str(e, "[S9:SCTRL_INIT]\r\n"); dp_log_flush(e);
    rc = o1dp_sctrl_init(&dpOps, is_4lane, orientation);
    dp_log_str(e, "SCTRL_INIT rc="); dp_log_dec(e, rc);
    dp_log_str(e, " hpd_st=0x"); dp_log_hex(e, dp_mmio_rd32(&e->dptx, O1DP_DPTX_HPD_STATUS), 8);
    dp_log_str(e, " phy_st=0x"); dp_log_hex(e, dp_mmio_rd32(&e->dpSctrl, O1DP_SCTRL_PHY_STATUS), 8);
    dp_log_str(e, "\r\n");
    dp_log_flush(e);
    if (rc != O1DP_OK) { e->status.last_rc = (int32_t)rc; dp_log_flush(e); return (int)rc; }
    if (maxStage == 9u) { dp_log_str(e, "[STOP_AT_STAGE 9]\r\n"); dp_log_flush(e); return 0; }

    dp_log_str(e, "[S10:EDID]\r\n"); dp_log_flush(e);

    e->status.edid_valid = 0u;
    dp_memzero(e->dpSt.edid, sizeof(e->dpSt.edid));
    if (o1dp_read_edid_all(&dpOps, e->dpSt.edid, 4u, &e->dpSt.edid_blocks) == O1DP_OK) {
        dp_memcpy(e->status.edid_raw, e->dpSt.edid, 256u);
        e->status.edid_valid = (uint32_t)o1dp_parse_edid_summary(
            e->dpSt.edid, e->status.edid_mfr, e->status.edid_name,
            &e->status.edid_pref_w, &e->status.edid_pref_h, &e->status.edid_pref_pclk_khz);
        e->status.stage_mask |= (1u << 7);
        dp_log_str(e, "EDID OK blk="); dp_log_dec(e, e->dpSt.edid_blocks);
        dp_log_str(e, " mfr="); dp_log_str(e, e->status.edid_mfr);
        dp_log_str(e, " name="); dp_log_str(e, e->status.edid_name);
        dp_log_str(e, " pref="); dp_log_dec(e, e->status.edid_pref_w);
        dp_log_str(e, "x"); dp_log_dec(e, e->status.edid_pref_h);
        dp_log_str(e, " pclk="); dp_log_dec(e, e->status.edid_pref_pclk_khz);
        dp_log_str(e, "kHz\r\n");
    } else {
        dp_log_str(e, "EDID WARN: AUX EDID read failed (continuing to DPCD Link Training)\r\n");
    }

    /* Step 6: DisplayPort Link Training (CR + EQ) — auto-flip HL5281 SBU once if AUX times out */
    dp_log_str(e, "[S11:LINK_TRAIN]\r\n"); dp_log_flush(e);
    rc = o1dp_link_train(&dpOps, &e->dpSt);
    if (rc == O1DP_ERR_AUX_TIMEOUT && e->status.edid_valid == 0u) {
        uint8_t alt_ori = (uint8_t)(orientation ^ 1u);
        dp_log_str(e, "AUX_TMO_TRY_SBU_FLIP hl5281_ori="); dp_log_dec(e, alt_ori); dp_log_str(e, "\r\n");
        dp_log_flush(e);
        if (o1dp_hl5281_enable_dp(&dpOps, &e->dpSt, alt_ori) == O1DP_OK) {
            dp_delay_us_impl(NULL, 20000u);
            dp_memzero(e->dpSt.edid, sizeof(e->dpSt.edid));
            if (o1dp_read_edid_all(&dpOps, e->dpSt.edid, 4u, &e->dpSt.edid_blocks) == O1DP_OK) {
                dp_memcpy(e->status.edid_raw, e->dpSt.edid, 256u);
                e->status.edid_valid = (uint32_t)o1dp_parse_edid_summary(
                    e->dpSt.edid, e->status.edid_mfr, e->status.edid_name,
                    &e->status.edid_pref_w, &e->status.edid_pref_h, &e->status.edid_pref_pclk_khz);
                e->status.stage_mask |= (1u << 7);
                dp_log_str(e, "EDID_FLIP_OK blk="); dp_log_dec(e, e->dpSt.edid_blocks);
                dp_log_str(e, " mfr="); dp_log_str(e, e->status.edid_mfr);
                dp_log_str(e, " name="); dp_log_str(e, e->status.edid_name); dp_log_str(e, "\r\n");
            }
            rc = o1dp_link_train(&dpOps, &e->dpSt);
        }
    }
    e->status.dpcd_rev       = e->dpSt.dpcd_rev;
    e->status.dpcd_max_bw    = e->dpSt.max_bw_code;
    e->status.dpcd_max_lanes = e->dpSt.max_lanes;
    e->status.trained_rate   = (uint32_t)e->dpSt.trained_rate;
    e->status.trained_lanes  = e->dpSt.trained_lanes;
    dp_log_str(e, "LINK_TRAIN rc="); dp_log_dec(e, rc);
    dp_log_str(e, " dpcd=0x"); dp_log_hex(e, e->dpSt.dpcd_rev, 2);
    dp_log_str(e, " max=0x"); dp_log_hex(e, e->dpSt.max_bw_code, 2);
    dp_log_str(e, "/"); dp_log_dec(e, e->dpSt.max_lanes);
    dp_log_str(e, "L trained_rate="); dp_log_dec(e, (int64_t)e->dpSt.trained_rate);
    dp_log_str(e, " lanes="); dp_log_dec(e, e->dpSt.trained_lanes); dp_log_str(e, "\r\n");
    dp_log_flush(e);
    if (rc != O1DP_OK) { e->status.last_rc = (int32_t)rc; dp_log_flush(e); return (int)rc; }
    e->status.stage_mask |= (1u << 8);

    /* Step 7: Output live Colorbar / Pattern via DP_SCTRL Video Generator */
    dp_log_str(e, "[S12:SCTRL_VG]\r\n"); dp_log_flush(e);
    uint32_t pat = req->pattern & 3u;
    rc = o1dp_sctrl_vg_enable(&dpOps, &e->dpSt, &timing, pat, 8u);
    dp_log_str(e, "SCTRL_VG rc="); dp_log_dec(e, rc);
    dp_log_str(e, " mode="); dp_log_dec(e, timing.hactive); dp_log_str(e, "x"); dp_log_dec(e, timing.vactive);
    dp_log_str(e, "@60 pat="); dp_log_dec(e, pat); dp_log_str(e, "\r\n");
    if (rc != O1DP_OK) { e->status.last_rc = (int32_t)rc; dp_log_flush(e); return (int)rc; }

    e->dpActive         = 1;
    e->activeTiming     = timing;
    e->inputSource      = 1u; /* starts in SCTRL_VG until o1disp activates DPU_TMG */
    e->bridgeSeq++;
    e->status.active    = 1u;
    e->status.pattern   = pat;
    e->status.stage_mask |= (1u << 9);
    dp_log_str(e, "=== DISPLAYPORT ALT-MODE LIVE OUTPUT ACTIVE ===\r\n");
    dp_log_flush(e);
    return 0;
}

/* =========================================================================
 * Background Auto-Hotplug Monitor Thread
 * ========================================================================= */

static void dp_hotplug_worker(PVOID ctx) {
    O1DP_EXT *e = (O1DP_EXT *)ctx;
    LARGE_INTEGER d;
    d.QuadPart = -50000000LL; /* 5.0s settle after service start */
    (void)KeDelayExecutionThread(0, 0, &d);

    /* Record initial CC attach state so a PC/charger already plugged at boot is never disrupted,
     * while any NEW Source/Rd DP cable plugged in after boot automatically probes DP Alt-Mode! */
    int prev_attached = ((e->status.cc_status & 0x0Fu) != 0u) ? 1 : 0;
    if (prev_attached) e->nonDpSeen = 1;

    while (!__atomic_load_n(&e->StopFlag, __ATOMIC_ACQUIRE)) {
        (void)KeWaitForSingleObject(&e->Lock, 0, 0, 0, NULL);
        if (e->hwMapped) {
            O1DpOps dpOps;
            O1PdOps pdOps;
            dp_make_ops(e, &dpOps, &pdOps);
            uint8_t cc = 0u, role = 0u, pwr = 0u;
            if (o1pd_rd8(&pdOps, O1PD_REG_CC_STATUS, &cc) == 0 &&
                o1pd_rd8(&pdOps, O1PD_REG_ROLE_CTRL, &role) == 0) {
                (void)o1pd_rd8(&pdOps, O1PD_REG_PWR_STATUS, &pwr);
                int attached = ((cc & 0x20u) == 0u && (cc & 0x0Fu) != 0u) ? 1 : 0;
                e->status.cc_status  = cc;
                e->status.pwr_status = pwr;
                if (!attached) {
                    if (e->dpActive) {
                        dp_log_str(e, "HOTPLUG_UNPLUG detected (cc=0x00)\r\n");
                        dp_stop_locked(e);
                    } else if (prev_attached) {
                        dp_log_str(e, "HOTPLUG_UNPLUG (idle, cc=0x00)\r\n");
                        dp_log_flush(e);
                        dp_restore_tcpc_drp_locked(e, &pdOps);
                    } else if (role != 0x55u) {
                        dp_restore_tcpc_drp_locked(e, &pdOps);
                    }
                    e->nonDpSeen = 0;
                } else if (!e->dpActive && !e->nonDpSeen && !prev_attached) {
                    /* CRITICAL SAFETY FILTER (prevents WHEA 0x124 / PC USB-C disruption!):
                     * Never auto-trigger PD negotiation when attached as Sink (PC USB-C cable / charger,
                     * e.g. cc=0x14 ConnectResult=1 or static Rd/Rd). Only auto-negotiate when Source+Rd
                     * (bus-powered C-to-DP cable / dongle). Self-powered Rp DP monitors can use o1dpctl --auto. */
                    if (!o1pd_cc_is_source_rd(role, cc)) {
                        dp_log_str(e, "HOTPLUG_SKIP_SINK role=0x"); dp_log_hex(e, role, 2);
                        dp_log_str(e, " cc=0x"); dp_log_hex(e, cc, 2);
                        dp_log_str(e, " pwr=0x"); dp_log_hex(e, pwr, 2);
                        dp_log_str(e, " (PC/charger safe-ignored; use o1dpctl --auto for Rp DP monitor)\r\n");
                        dp_log_flush(e);
                        e->nonDpSeen = 1;
                    } else {
                        dp_log_str(e, "HOTPLUG_PLUG Source+Rd role=0x"); dp_log_hex(e, role, 2);
                        dp_log_str(e, " cc=0x"); dp_log_hex(e, cc, 2);
                        dp_log_str(e, " pwr=0x"); dp_log_hex(e, pwr, 2);
                        dp_log_str(e, " -> auto DP Alt-Mode negotiate...\r\n");
                        dp_log_flush(e);
                        /* Fast VBUS wait: never sleep 800ms when VBUS is already on (avoids 1.0s USB-PD tAMETimeout Billboard!) */
                        if ((pwr & 0x04u) == 0u) {
                            dp_delay_us_impl(NULL, 150000u);
                            for (uint32_t vw = 0; vw < 28u; ++vw) {
                                uint8_t pwr_now = 0u, cc_now = 0u;
                                if (o1pd_rd8(&pdOps, O1PD_REG_PWR_STATUS, &pwr_now) == 0 &&
                                    o1pd_rd8(&pdOps, O1PD_REG_CC_STATUS, &cc_now) == 0) {
                                    if ((pwr_now & 0x04u) != 0u || (cc_now & 0x0Fu) == 0u) break;
                                }
                                dp_delay_us_impl(NULL, 100000u);
                            }
                        }
                        O1DP_START_REQ req;
                        dp_memzero(&req, sizeof(req));
                        req.mode_id      = 0u; /* 1080p60 */
                        req.pattern      = 0u; /* Colorbar */
                        req.prefer_4lane = 1u;
                        int rc = dp_bringup_locked(e, &req, 0);
                        if (rc != 0) {
                            dp_log_str(e, "HOTPLUG_AUTO non-DP or failed rc="); dp_log_dec(e, rc);
                            dp_log_str(e, " (paused until replug or o1dpctl --auto)\r\n");
                            dp_log_flush(e);
                            e->nonDpSeen = 1;
                        }
                    }
                }
                prev_attached = attached;
            }
        }
        (void)KeReleaseMutex(&e->Lock, 0);

        d.QuadPart = -3000000LL; /* 300ms hotplug poll (always catches Source+Rd well within 1.0s USB-PD tAMETimeout!) */
        (void)KeDelayExecutionThread(0, 0, &d);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* =========================================================================
 * WDM Dispatch & DriverEntry
 * ========================================================================= */

static NTSTATUS dp_dispatch_create_close(DEVICE_OBJECT *dev, IRP *irp) {
    (void)dev;
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IofCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS dp_dispatch_ioctl(DEVICE_OBJECT *dev, IRP *irp) {
    O1DP_EXT *e = (O1DP_EXT *)dev->DeviceExtension;
    IO_STACK_LOCATION *sp = irp->Tail.Overlay.CurrentStackLocation;
    ULONG code   = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen  = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf    = irp->AssociatedIrp.SystemBuffer;
    NTSTATUS st  = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    (void)KeWaitForSingleObject(&e->Lock, 0, 0, 0, NULL);

    switch (code) {
    case IOCTL_O1DP_GET_STATUS:
        if (!buf || outLen < sizeof(O1DP_STATUS_INFO)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        dp_memcpy(buf, &e->status, sizeof(O1DP_STATUS_INFO));
        info = sizeof(O1DP_STATUS_INFO);
        st = STATUS_SUCCESS;
        break;
    case IOCTL_O1DP_PROBE_HW:
        if (!buf || outLen < sizeof(O1DP_STATUS_INFO)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        dp_probe_hw_locked(e);
        dp_memcpy(buf, &e->status, sizeof(O1DP_STATUS_INFO));
        info = sizeof(O1DP_STATUS_INFO);
        st = STATUS_SUCCESS;
        break;
    case IOCTL_O1DP_AUTO_START:
    case IOCTL_O1DP_FORCE_START: {
        if (!buf || inLen < sizeof(O1DP_START_REQ) || outLen < sizeof(O1DP_STATUS_INFO)) {
            st = STATUS_BUFFER_TOO_SMALL; break;
        }
        O1DP_START_REQ req;
        dp_memcpy(&req, buf, sizeof(req));
        dp_stop_locked(e);
        e->nonDpSeen = 0;
        (void)dp_bringup_locked(e, &req, (code == IOCTL_O1DP_FORCE_START) ? 1 : 0);
        dp_memcpy(buf, &e->status, sizeof(O1DP_STATUS_INFO));
        info = sizeof(O1DP_STATUS_INFO);
        st = STATUS_SUCCESS;
        break;
    }
    case IOCTL_O1DP_SET_PATTERN: {
        if (!buf || inLen < sizeof(O1DP_PATTERN_REQ)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        O1DP_PATTERN_REQ req;
        dp_memcpy(&req, buf, sizeof(req));
        if (e->dpActive) {
            O1DpOps dpOps; O1PdOps pdOps;
            dp_make_ops(e, &dpOps, &pdOps);
            uint32_t bpc_enc = (req.bpc >= 10u) ? 2u : 1u;
            uint32_t vg = (bpc_enc << 3) | ((req.pattern & 3u) << 1) | 1u;
            uint32_t old = o1dp_rd32(&dpOps, O1DP_BLK_DP_SCTRL, O1DP_SCTRL_VG_CTRL);
            (void)o1dp_wr32(&dpOps, O1DP_BLK_DP_SCTRL, O1DP_SCTRL_VG_CTRL, (old & ~0x1Fu) | vg);
            e->status.pattern = req.pattern & 3u;
            st = STATUS_SUCCESS;
        } else {
            st = STATUS_UNSUCCESSFUL;
        }
        break;
    }
    case IOCTL_O1DP_STOP:
        dp_stop_locked(e);
        e->nonDpSeen = 1; /* Pause auto-restart until user replugs or calls --auto */
        st = STATUS_SUCCESS;
        break;
    case IOCTL_O1DP_GET_BRIDGE_STATE: {
        if (!buf || outLen < sizeof(O1DP_BRIDGE_STATE)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        O1DP_BRIDGE_STATE bs;
        dp_memzero(&bs, sizeof(bs));
        bs.magic        = O1DP_BRIDGE_MAGIC;
        bs.version      = O1DP_BRIDGE_VERSION;
        bs.seq          = e->bridgeSeq;
        bs.connected    = e->dpActive ? 1u : 0u;
        bs.input_source = e->inputSource;
        if (e->dpActive) {
            const O1DpVideoTiming *t = &e->activeTiming;
            bs.h_active = t->hactive ? t->hactive : 1920u;
            bs.v_active = t->vactive ? t->vactive : 1080u;
            bs.h_fp     = t->hfp;
            bs.h_sync   = t->hsync;
            bs.h_bp     = (t->hblank >= (t->hfp + t->hsync)) ? (t->hblank - t->hfp - t->hsync) : 148u;
            bs.v_fp     = t->vfp;
            bs.v_sync   = t->vsync;
            bs.v_bp     = (t->vblank >= (t->vfp + t->vsync)) ? (t->vblank - t->vfp - t->vsync) : 36u;
            bs.pclk_khz = t->pclk_khz ? t->pclk_khz : 148500u;
            uint64_t htot = (uint64_t)bs.h_active + bs.h_fp + bs.h_sync + bs.h_bp;
            uint64_t vtot = (uint64_t)bs.v_active + bs.v_fp + bs.v_sync + bs.v_bp;
            bs.fps = (htot > 0ULL && vtot > 0ULL)
                     ? (uint32_t)((((uint64_t)bs.pclk_khz * 1000ULL) + (htot * vtot / 2ULL)) / (htot * vtot))
                     : 60u;
            if (bs.fps == 0u) bs.fps = 60u;
            bs.bpc           = t->bpc ? t->bpc : 8u;
            bs.edid_valid    = e->status.edid_valid;
            uint32_t blks    = e->dpSt.edid_blocks;
            if (blks < 1u) blks = 1u;
            if (blks > 4u) blks = 4u;
            bs.edid_len      = blks * 128u;
            dp_memcpy(bs.edid, e->dpSt.edid, 256u);
            dp_memcpy(bs.edid_ext, e->dpSt.edid + 256u, 256u);
            bs.trained_rate  = (uint32_t)e->dpSt.trained_rate;
            bs.trained_lanes = e->dpSt.trained_lanes;
            bs.max_pclk_khz  = o1dp_calc_max_pclk_khz(e->dpSt.trained_rate, e->dpSt.trained_lanes, 8u);
        }
        dp_memcpy(buf, &bs, sizeof(bs));
        info = sizeof(bs);
        st = STATUS_SUCCESS;
        break;
    }
    case IOCTL_O1DP_SET_MODE: {
        if (!buf || inLen < sizeof(O1DP_MODE_REQ)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        O1DP_MODE_REQ req;
        dp_memcpy(&req, buf, sizeof(req));
        if (!e->dpActive) {
            st = STATUS_UNSUCCESSFUL;
            break;
        }
        O1DpOps dpOps; O1PdOps pdOps;
        dp_make_ops(e, &dpOps, &pdOps);
        if (req.enable_video && req.use_dpu) {
            /* Phase 2 (called right AFTER DPU DP_TMG is enabled, verbatim dp_display_video_stream_on order) */
            o1dp_ctrl_enable_video(&dpOps, 1);
            e->inputSource = 0u;
            dp_log_str(e, "DP_VIDEO_EN=1 isrc=0x");
            dp_log_hex(e, o1dp_rd32(&dpOps, O1DP_BLK_DP_SCTRL, O1DP_SCTRL_IPI_SRC), 4);
            dp_log_str(e, " vs=0x");
            dp_log_hex(e, o1dp_rd32(&dpOps, O1DP_BLK_DPTX, O1DP_DPTX_VSAMPLE_CTRL), 8);
            dp_log_str(e, " vc5=0x");
            dp_log_hex(e, o1dp_rd32(&dpOps, O1DP_BLK_DPTX, O1DP_DPTX_VIDEO_CONFIG5), 8);
            dp_log_str(e, " hbi=0x");
            dp_log_hex(e, o1dp_rd32(&dpOps, O1DP_BLK_DPTX, O1DP_DPTX_HBLANK_INTERVAL), 4);
            dp_log_str(e, "\r\n");
            dp_log_flush(e);
            st = STATUS_SUCCESS;
            break;
        }
        /* Phase 1: Stop DPTX video stream, disable SCTRL VG, reprogram DP_PLL + DPTX video registers */
        O1DpVideoTiming t;
        dp_memzero(&t, sizeof(t));
        t.hactive   = req.h_active ? req.h_active : 1920u;
        t.hfp       = req.h_fp;
        t.hsync     = req.h_sync;
        t.hblank    = req.h_fp + req.h_sync + req.h_bp;
        t.vactive   = req.v_active ? req.v_active : 1080u;
        t.vfp       = req.v_fp;
        t.vsync     = req.v_sync;
        t.vblank    = req.v_fp + req.v_sync + req.v_bp;
        t.pclk_khz  = req.pclk_khz ? req.pclk_khz : 148500u;
        t.hsync_pos = 1u;
        t.vsync_pos = 1u;
        t.bpc       = (req.bpc >= 10u) ? 10u : 8u;

        uint32_t max_pclk = o1dp_calc_max_pclk_khz(e->dpSt.trained_rate, e->dpSt.trained_lanes, t.bpc);
        if (t.hblank < 17u || t.vblank < 4u || (max_pclk > 0u && t.pclk_khz > max_pclk)) {
            dp_log_str(e, "DP_SET_MODE_REJECT pclk="); dp_log_dec(e, t.pclk_khz);
            dp_log_str(e, " max="); dp_log_dec(e, max_pclk); dp_log_str(e, "\r\n");
            dp_log_flush(e);
            st = STATUS_INVALID_PARAMETER;
            break;
        }

        o1dp_ctrl_enable_video(&dpOps, 0);
        if (req.use_dpu) {
            o1dp_sctrl_vg_disable(&dpOps);
        }
        /* Reprogram Quad-Pixel DP_PLL whenever pixel clock changes */
        uint32_t want_pll = 0u, want_div = 1u;
        o1dp_calc_ipi_clock(t.pclk_khz, &want_pll, &want_div);
        if (want_pll != e->dpSt.dp_pll_rate_hz || t.pclk_khz != e->activeTiming.pclk_khz) {
            O1DpStatus prc = o1dp_hss1_set_pixel_clock(&dpOps, &e->dpSt, t.pclk_khz);
            e->status.dp_pll_rate_hz = e->dpSt.dp_pll_rate_hz;
            e->status.dp_pll_locked  = e->dpSt.dp_pll_locked;
            if (prc != O1DP_OK) {
                dp_log_str(e, "DP_SET_MODE PLL_FAIL rc="); dp_log_dec(e, prc); dp_log_str(e, "\r\n");
                dp_log_flush(e);
                st = STATUS_UNSUCCESSFUL;
                break;
            }
        }
        if (req.use_dpu) {
            (void)o1dp_configure_video_stream(&dpOps, &e->dpSt, &t, 0);
            e->inputSource = 0u;
        } else {
            (void)o1dp_sctrl_vg_enable(&dpOps, &e->dpSt, &t, e->status.pattern, t.bpc);
            e->inputSource = 1u;
        }
        e->activeTiming = t;
        uint32_t tu = 0u, tu_frac = 0u, init_th = 0u, hbi = 0u;
        o1dp_calc_video_params(t.pclk_khz, t.hblank, e->dpSt.trained_rate, e->dpSt.trained_lanes, t.bpc,
                               &tu, &tu_frac, &init_th, &hbi);
        dp_log_str(e, "DP_SET_MODE "); dp_log_dec(e, t.hactive); dp_log_str(e, "x"); dp_log_dec(e, t.vactive);
        dp_log_str(e, " pclk="); dp_log_dec(e, t.pclk_khz);
        dp_log_str(e, " pll="); dp_log_dec(e, (int64_t)e->dpSt.dp_pll_rate_hz);
        dp_log_str(e, " tu="); dp_log_dec(e, tu); dp_log_str(e, "."); dp_log_dec(e, tu_frac);
        dp_log_str(e, " init="); dp_log_dec(e, init_th);
        dp_log_str(e, " hbi="); dp_log_dec(e, hbi);
        dp_log_str(e, "\r\n");
        dp_log_flush(e);
        st = STATUS_SUCCESS;
        break;
    }
    case IOCTL_O1DP_SET_INPUT_SOURCE: {
        if (!buf || inLen < sizeof(O1DP_INPUT_SRC_REQ)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        O1DP_INPUT_SRC_REQ req;
        dp_memcpy(&req, buf, sizeof(req));
        if (!e->dpActive) {
            st = STATUS_UNSUCCESSFUL;
            break;
        }
        O1DpOps dpOps; O1PdOps pdOps;
        dp_make_ops(e, &dpOps, &pdOps);
        if (req.use_dpu) {
            /* Cleanly switch DP_SCTRL IPI mux from built-in VG (1) -> DPU DP_TMG (0) */
            o1dp_ctrl_enable_video(&dpOps, 0);
            o1dp_sctrl_vg_disable(&dpOps);
            (void)o1dp_configure_video_stream(&dpOps, &e->dpSt, &e->activeTiming, 0);
            o1dp_ctrl_enable_video(&dpOps, 1);
            e->inputSource = 0u;
            dp_log_str(e, "DP_INPUT_SRC -> DPU_TMG (isrc=0x");
            dp_log_hex(e, o1dp_rd32(&dpOps, O1DP_BLK_DP_SCTRL, O1DP_SCTRL_IPI_SRC), 4);
            dp_log_str(e, " vs=0x");
            dp_log_hex(e, o1dp_rd32(&dpOps, O1DP_BLK_DPTX, O1DP_DPTX_VSAMPLE_CTRL), 8);
            dp_log_str(e, " vc5=0x");
            dp_log_hex(e, o1dp_rd32(&dpOps, O1DP_BLK_DPTX, O1DP_DPTX_VIDEO_CONFIG5), 8);
            dp_log_str(e, ")\r\n");
            dp_log_flush(e);
            st = STATUS_SUCCESS;
        } else {
            (void)o1dp_sctrl_vg_enable(&dpOps, &e->dpSt, &e->activeTiming, e->status.pattern, 8u);
            e->inputSource = 1u;
            dp_log_str(e, "DP_INPUT_SRC -> SCTRL_VG\r\n");
            dp_log_flush(e);
            st = STATUS_SUCCESS;
        }
        break;
    }
    default:
        break;
    }

    (void)KeReleaseMutex(&e->Lock, 0);
    irp->IoStatus.Status = st;
    irp->IoStatus.Information = info;
    IofCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static void dp_unmap_all(O1DP_EXT *e) {
    dp_mmio_unmap(&e->dpTmg);
    dp_mmio_unmap(&e->hss1Crg);
    dp_mmio_unmap(&e->dpMsgbus);
    dp_mmio_unmap(&e->dpSctrl);
    dp_mmio_unmap(&e->dptx);
    dp_mmio_unmap(&e->dwc3Glob);
    dp_mmio_unmap(&e->usbSctrl);
    dp_mmio_unmap(&e->comboTca);
    dp_mmio_unmap(&e->comboApb);
    dp_mmio_unmap(&e->i2c13);
    dp_mmio_unmap(&e->i2c11);
    dp_mmio_unmap(&e->i2c6);
    dp_mmio_unmap(&e->gpioPeri);
    dp_mmio_unmap(&e->periIom);
    dp_mmio_unmap(&e->perirIoc);
    dp_mmio_unmap(&e->perilIoc);
    dp_mmio_unmap(&e->periCrg);
    e->hwMapped = 0;
}

static void dp_stop_hw_and_worker(O1DP_EXT *e) {
    if (!e) return;
    __atomic_store_n(&e->StopFlag, 1, __ATOMIC_RELEASE);
    if (e->WorkerObj) {
        (void)KeWaitForSingleObject(e->WorkerObj, 0, 0, 0, NULL);
        ObDereferenceObject(e->WorkerObj);
        e->WorkerObj = NULL;
    }
    (void)KeWaitForSingleObject(&e->Lock, 0, 0, 0, NULL);
    dp_stop_locked(e);
    dp_unmap_all(e);
    e->Started = 0;
    (void)KeReleaseMutex(&e->Lock, 0);
}

static NTSTATUS dp_start_hw_and_worker(O1DP_EXT *e) {
    if (e->Started) return STATUS_SUCCESS;
    dp_log_str(e, "=== o1dp v1.0.0.19 (" O1DP_TAG_STR " / XRING O1 USB-C DP Alt-Mode + o1disp DPU Bridge) ===\r\n");

    int ok =
        dp_mmio_map(&e->periCrg,  O1DP_PA_PERI_CRG,       0x1000u, 0x800u) &&
        dp_mmio_map(&e->perilIoc, 0xEC138000ULL,          0x1000u, 0x800u) &&
        dp_mmio_map(&e->perirIoc, 0xEC139000ULL,          0x1000u, 0x800u) &&
        dp_mmio_map(&e->periIom,  0xEC130000ULL,          0x1000u, 0x800u) &&
        dp_mmio_map(&e->gpioPeri, O1DP_PA_GPIO_PERI_BASE, 0x1000u, 0x1000u) &&
        dp_mmio_map(&e->i2c6,     O1DP_PA_I2C6_SC6601A,   0x1000u, 0x1000u) &&
#if O1DP_HAS_PS5169
        dp_mmio_map(&e->i2c11,    O1DP_PA_I2C11_PS5169,   0x1000u, 0x1000u) &&
#endif
        dp_mmio_map(&e->i2c13,    O1DP_PA_I2C13_HL5281,   0x1000u, 0x1000u) &&
        dp_mmio_map(&e->comboApb, O1DP_PA_COMBOPHY_APB,   0x40000u, 0x40000u) &&
        dp_mmio_map(&e->comboTca, O1DP_PA_COMBOPHY_TCA,   0x10000u, 0x10000u) &&
        dp_mmio_map(&e->usbSctrl, O1DP_PA_USB_SCTRL,      0x1000u, 0x1000u) &&
        dp_mmio_map(&e->dwc3Glob, 0xE1ACC000ULL,          0x1000u, 0x1000u) &&
        dp_mmio_map(&e->dptx,     O1DP_PA_DPTX_CTRL,      0x40000u, 0x40000u) &&
        dp_mmio_map(&e->dpSctrl,  O1DP_PA_DP_SCTRL,       0x1000u, 0x800u) &&
        dp_mmio_map(&e->dpMsgbus, O1DP_PA_DP_MSGBUS,      0x8000u, 0x8000u) &&
        dp_mmio_map(&e->hss1Crg,  O1DP_PA_HSS1_CRG,       0x1000u, 0x800u) &&
        dp_mmio_map(&e->dpTmg,    O1DP_PA_DP_TMG,         0x1000u, 0x1000u);

    if (!ok) {
        dp_log_str(e, "FAIL: MMIO map failed\r\n");
        dp_log_flush(e);
        dp_unmap_all(e);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    e->hwMapped = 1;
    if (dp_lock_i2c6(e)) {
        dp_init_i2c_and_gpio_pins(e);
        dp_unlock_i2c6(e);
    }
    dp_probe_hw_locked(e);

    __atomic_store_n(&e->StopFlag, 0, __ATOMIC_RELEASE);
    HANDLE th = NULL;
    if (NT_SUCCESS(PsCreateSystemThread(&th, 0x001F03FFu, NULL, NULL, NULL, dp_hotplug_worker, e))) {
        (void)ObReferenceObjectByHandle(th, 0x001F03FFu, NULL, 0, &e->WorkerObj, NULL);
        (void)ZwClose(th);
    }
    e->Started = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS dp_pnp_sync_completion(DEVICE_OBJECT *dev, IRP *irp, PVOID ctx) {
    (void)dev; (void)irp;
    if (ctx) (void)KeSetEvent(ctx, 0, 0);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS dp_forward_pnp_sync(O1DP_EXT *e, IRP *irp) {
    KEVENT ev;
    dp_memzero(&ev, sizeof(ev));
    KeInitializeEvent(&ev, 0u, 0);

    IO_STACK_LOCATION *cur  = irp->Tail.Overlay.CurrentStackLocation;
    IO_STACK_LOCATION *next = cur - 1;
    dp_memcpy(next, cur, 40u); /* Copy Major..Parameters */
    next->Control = SL_INVOKE_ON_SUCCESS | SL_INVOKE_ON_ERROR | SL_INVOKE_ON_CANCEL;
    next->CompletionRoutine = dp_pnp_sync_completion;
    next->Context = &ev;

    NTSTATUS st = IofCallDriver(e->LowerDev, irp);
    if (st == STATUS_PENDING) {
        (void)KeWaitForSingleObject(&ev, 0u, 0, 0, NULL);
        st = irp->IoStatus.Status;
    }
    return st;
}

static NTSTATUS dp_dispatch_pnp(DEVICE_OBJECT *dev, IRP *irp) {
    O1DP_EXT *e = (O1DP_EXT *)dev->DeviceExtension;
    IO_STACK_LOCATION *sp = irp->Tail.Overlay.CurrentStackLocation;
    UCHAR minor = sp->MinorFunction;
    NTSTATUS st = STATUS_SUCCESS;

    if (!e->LowerDev) {
        irp->IoStatus.Status = STATUS_SUCCESS;
        IofCompleteRequest(irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    }

    switch (minor) {
    case IRP_MN_START_DEVICE:
        st = dp_forward_pnp_sync(e, irp);
        if (NT_SUCCESS(st)) {
            st = dp_start_hw_and_worker(e);
        }
        irp->IoStatus.Status = st;
        IofCompleteRequest(irp, IO_NO_INCREMENT);
        return st;

    case IRP_MN_QUERY_STOP_DEVICE:
    case IRP_MN_CANCEL_STOP_DEVICE:
    case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_CANCEL_REMOVE_DEVICE:
        irp->IoStatus.Status = STATUS_SUCCESS;
        irp->CurrentLocation++;
        irp->Tail.Overlay.CurrentStackLocation++;
        return IofCallDriver(e->LowerDev, irp);

    case IRP_MN_STOP_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
        dp_stop_hw_and_worker(e);
        irp->IoStatus.Status = STATUS_SUCCESS;
        irp->CurrentLocation++;
        irp->Tail.Overlay.CurrentStackLocation++;
        return IofCallDriver(e->LowerDev, irp);

    case IRP_MN_REMOVE_DEVICE: {
        dp_stop_hw_and_worker(e);
        if (e->I2c6SyncHandle) {
            (void)ZwClose(e->I2c6SyncHandle);
            e->I2c6SyncHandle = NULL;
            e->I2c6SyncEvent = NULL;
        }
        if (e->SpmiFfaSyncHandle) {
            (void)ZwClose(e->SpmiFfaSyncHandle);
            e->SpmiFfaSyncHandle = NULL;
            e->SpmiFfaSyncEvent = NULL;
        }
        if (e->SymLinkCreated) {
            UNICODE_STRING sym;
            RtlInitUnicodeString(&sym, L"\\DosDevices\\O1Dp");
            (void)IoDeleteSymbolicLink(&sym);
            e->SymLinkCreated = 0;
        }
        DEVICE_OBJECT *lower = e->LowerDev;
        e->LowerDev = NULL;
        irp->IoStatus.Status = STATUS_SUCCESS;
        irp->CurrentLocation++;
        irp->Tail.Overlay.CurrentStackLocation++;
        st = IofCallDriver(lower, irp);
        IoDetachDevice(lower);
        IoDeleteDevice(dev);
        return st;
    }

    default:
        irp->CurrentLocation++;
        irp->Tail.Overlay.CurrentStackLocation++;
        return IofCallDriver(e->LowerDev, irp);
    }
}

static NTSTATUS dp_dispatch_power(DEVICE_OBJECT *dev, IRP *irp) {
    O1DP_EXT *e = (O1DP_EXT *)dev->DeviceExtension;
    PoStartNextPowerIrp(irp);
    if (!e->LowerDev) {
        irp->IoStatus.Status = STATUS_SUCCESS;
        IofCompleteRequest(irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    }
    irp->CurrentLocation++;
    irp->Tail.Overlay.CurrentStackLocation++;
    return PoCallDriver(e->LowerDev, irp);
}

static NTSTATUS dp_add_device(DRIVER_OBJECT *DriverObject, DEVICE_OBJECT *Pdo) {
    UNICODE_STRING devName, symName;
    RtlInitUnicodeString(&devName, L"\\Device\\O1Dp");
    RtlInitUnicodeString(&symName, L"\\DosDevices\\O1Dp");

    DEVICE_OBJECT *fdo = NULL;
    NTSTATUS st = IoCreateDevice(DriverObject, (ULONG)sizeof(O1DP_EXT), &devName,
                                 FILE_DEVICE_UNKNOWN, 0u, 0, &fdo);
    if (!NT_SUCCESS(st) || !fdo) return st;

    O1DP_EXT *e = (O1DP_EXT *)fdo->DeviceExtension;
    dp_memzero(e, sizeof(*e));
    e->DevObj = fdo;
    KeInitializeMutex(&e->Lock, 0u);
    {
        UNICODE_STRING uI2c6, uSpmiFfa;
        RtlInitUnicodeString(&uI2c6, L"\\BaseNamedObjects\\O1I2c6Sync");
        e->I2c6SyncEvent = IoCreateSynchronizationEvent(&uI2c6, &e->I2c6SyncHandle);
        RtlInitUnicodeString(&uSpmiFfa, L"\\BaseNamedObjects\\O1SpmiFfaSync");
        e->SpmiFfaSyncEvent = IoCreateSynchronizationEvent(&uSpmiFfa, &e->SpmiFfaSyncHandle);
    }
    e->status.abi_version = 1u;

    e->LowerDev = IoAttachDeviceToDeviceStack(fdo, Pdo);
    if (!e->LowerDev) {
        if (e->I2c6SyncHandle) (void)ZwClose(e->I2c6SyncHandle);
        if (e->SpmiFfaSyncHandle) (void)ZwClose(e->SpmiFfaSyncHandle);
        IoDeleteDevice(fdo);
        return STATUS_UNSUCCESSFUL;
    }

    if (NT_SUCCESS(IoCreateSymbolicLink(&symName, &devName))) e->SymLinkCreated = 1;
    fdo->Flags |= DO_BUFFERED_IO | DO_POWER_PAGABLE;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static void dp_unload(DRIVER_OBJECT *drv) {
    DEVICE_OBJECT *dev = drv->DeviceObject;
    if (!dev) return;
    O1DP_EXT *e = (O1DP_EXT *)dev->DeviceExtension;
    dp_stop_hw_and_worker(e);
    if (e->I2c6SyncHandle) {
        (void)ZwClose(e->I2c6SyncHandle);
        e->I2c6SyncHandle = NULL;
        e->I2c6SyncEvent = NULL;
    }
    if (e->SpmiFfaSyncHandle) {
        (void)ZwClose(e->SpmiFfaSyncHandle);
        e->SpmiFfaSyncHandle = NULL;
        e->SpmiFfaSyncEvent = NULL;
    }
    if (e->SymLinkCreated) {
        UNICODE_STRING sym;
        RtlInitUnicodeString(&sym, L"\\DosDevices\\O1Dp");
        (void)IoDeleteSymbolicLink(&sym);
    }
    IoDeleteDevice(dev);
}

NTSTATUS DriverEntry(DRIVER_OBJECT *DriverObject, PUNICODE_STRING RegistryPath) {
    (void)RegistryPath;
    DriverObject->DriverExtension->AddDevice           = dp_add_device;
    DriverObject->MajorFunction[IRP_MJ_CREATE]         = dp_dispatch_create_close;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP]        = dp_dispatch_create_close;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]          = dp_dispatch_create_close;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = dp_dispatch_ioctl;
    DriverObject->MajorFunction[IRP_MJ_PNP]            = dp_dispatch_pnp;
    DriverObject->MajorFunction[IRP_MJ_POWER]          = dp_dispatch_power;
    DriverObject->DriverUnload                         = dp_unload;
    return STATUS_SUCCESS;
}

#endif /* !O1DP_HOST_TEST */
