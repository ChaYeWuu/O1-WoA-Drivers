/*
 * o1disp.c - Xiaomi 15S Pro (dijun / O2S / XRING O1) Native WDDM Display-Only Driver (KMDOD)
 *
 * Features:
 *  - Freestanding ARM64 Windows WDDM KMDOD (no WDK/displib.lib required; -mgeneral-regs-only, 0 SIMD)
 *  - Exact Windows 11 Build 26200 ARM64 \Device\DxgKrnl bootstrap (IOCTL 0x00230043) and
 *    336-byte KMDDOD_INITIALIZATION_DATA ABI verified byte-for-byte against BasicDisplay.sys
 *  - Exposes native 1440x3200 @ 120 Hz (Default/Preferred), 90 Hz, and 60 Hz VidPN & Monitor modes
 *  - Write-Combined framebuffer mapping + zero-latency DPU (0xE7000000) CMD-mode scene flush on every
 *    PresentDisplayOnly + adaptive 120/90/60 Hz DPU scanout timer (RCH0..RCH9 table matches O1GopDxe)
 *  - Native Windows brightness slider via GUID_DEVINTERFACE_BRIGHTNESS (v1/v2/v3 Nits),
 *    driving Single-DSI0 CRI (0xE8081000) 14-bit DCS Long Write 0x39 [0x51, hi, lo] (DBV 0x000F..0x1554)
 *    and 120/90/60 Hz HS-mode DCS Short Write 0x15 [0x6D/0x8C/0x6F/0x35] (verified against dijun live_fdt.dts)
 *  - Full diagnostic logging to \SystemRoot\O1Drivers\o1disp.log
 */

#include <stdint.h>
#include <stddef.h>

#ifdef O1DISP_HOST_TEST
#include <string.h>
#endif

/* =========================================================================
 * Basic Windows Kernel Types (Freestanding ARM64 LLP64)
 * ========================================================================= */

typedef int32_t  NTSTATUS;
typedef uint32_t ULONG;
typedef int32_t  LONG;
typedef uint16_t USHORT;
typedef uint8_t  UCHAR;
typedef uint8_t  BOOLEAN;
typedef uint64_t ULONGLONG;
typedef int64_t  LONGLONG;
typedef uint64_t SIZE_T;
typedef void    *PVOID;
typedef void    *HANDLE;
typedef uint16_t WCHAR;

#define STATUS_SUCCESS                    ((NTSTATUS)0x00000000L)
#define STATUS_PENDING                    ((NTSTATUS)0x00000103L)
#define STATUS_UNSUCCESSFUL               ((NTSTATUS)0xC0000001L)
#define STATUS_NOT_IMPLEMENTED            ((NTSTATUS)0xC0000002L)
#define STATUS_INVALID_PARAMETER          ((NTSTATUS)0xC000000DL)
#define STATUS_NO_MEMORY                  ((NTSTATUS)0xC0000017L)
#define STATUS_BUFFER_TOO_SMALL           ((NTSTATUS)0xC0000023L)
#define STATUS_INSUFFICIENT_RESOURCES     ((NTSTATUS)0xC000009AL)
#define STATUS_NOT_SUPPORTED              ((NTSTATUS)0xC00000BBL)
#define STATUS_IMAGE_ALREADY_LOADED       ((NTSTATUS)0xC000010EL)
#define STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET ((NTSTATUS)0x401E0305L)
#define STATUS_GRAPHICS_DATASET_IS_EMPTY  ((NTSTATUS)0x401E0306L)
#define STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET     ((NTSTATUS)0xC01E0314L)
#define STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN ((NTSTATUS)0xC01E0323L)
#define STATUS_GRAPHICS_MONITOR_NO_MORE_DESCRIPTOR_DATA ((NTSTATUS)0x401E0329L)
#define STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA          ((NTSTATUS)0xC01D0008L)
#define STATUS_GRAPHICS_NO_AVAILABLE_IMPORTANCE_ORDINALS ((NTSTATUS)0xC01E0354L)

#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)

#define O1DISP_POOL_TAG 0x50534431U /* '1DSP' */
#define POOL_FLAG_NON_PAGED 0x0000000000000040ULL

typedef struct _GUID {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} GUID;

typedef struct _UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    WCHAR *Buffer;
} UNICODE_STRING, *PUNICODE_STRING;

typedef struct _OBJECT_ATTRIBUTES {
    ULONG           Length;
    ULONG           Pad0;
    HANDLE          RootDirectory;
    PUNICODE_STRING ObjectName;
    ULONG           Attributes;
    ULONG           Pad1;
    PVOID           SecurityDescriptor;
    PVOID           SecurityQualityOfService;
} OBJECT_ATTRIBUTES;

typedef struct _IO_STATUS_BLOCK {
    union {
        NTSTATUS Status;
        PVOID    Pointer;
    };
    ULONGLONG Information;
} IO_STATUS_BLOCK;

typedef union _LARGE_INTEGER {
    struct {
        ULONG LowPart;
        LONG  HighPart;
    };
    LONGLONG QuadPart;
} LARGE_INTEGER;

typedef struct _POINT {
    LONG x;
    LONG y;
} POINT;

typedef struct _RECT {
    LONG left;
    LONG top;
    LONG right;
    LONG bottom;
} RECT;

typedef struct _INTERFACE {
    USHORT Size;
    USHORT Version;
    PVOID  Context;
    void (*InterfaceReference)(PVOID Context);
    void (*InterfaceDereference)(PVOID Context);
} INTERFACE;

/* =========================================================================
 * WDDM KMDOD ABI Structures (Verified Byte-for-Byte vs Build 26200 BasicDisplay.sys)
 * ========================================================================= */

#define IOCTL_VIDEO_DDI_INITIALIZE_DISPLAY_ONLY 0x00230043U
#define DXGKDDI_INTERFACE_VERSION_WDDM3_2       0x00011007U
#define DXGKDDI_WDDMv1_2                        0x00001200U
#define DXGKDDI_WDDMv1_3                        0x00001300U
#define DXGKDDI_WDDMv2_3                        0x00002300U
#define DXGKDDI_WDDMv2_5                        0x00002500U

#define DXGK_INTERRUPT_CRTC_VSYNC               2U
#define DXGK_INTERRUPT_DISPLAYONLY_VSYNC        5U
#define EX_TIMER_HIGH_RESOLUTION                0x00000004U

#define D3DDDIFMT_A8R8G8B8          21U
#define D3DDDIFMT_X8R8G8B8          22U
#define D3DDDIFMT_A2B10G10R10       31U
#define D3DDDIFMT_A2R10G10B10       35U
#define D3DDDI_ID_UNINITIALIZED     0xFFFFFFFFU
#define D3DDDI_ID_ALL               0xFFFFFFFDU
#define D3DKMDT_FREQUENCY_NOTSPECIFIED 0xFFFFFFFEU
#define D3DKMDT_WIRE_RGB_BPC8       (1U << 3)
#define D3DKMDT_WIRE_RGB_BPC10      (1U << 4)

#define D3DKMDT_VOT_DISPLAYPORT_EXTERNAL 10U
#define D3DKMDT_VOT_INTERNAL             0x80000000U
#define D3DKMDT_MOA_NONE                 1U
#define HpdAwarenessAlwaysConnected      4U
#define HpdAwarenessInterruptible        4U
#define TypeVideoOutput                  1U
#define TypeIntegratedDisplay            3U

#define StatusConnection            1U
#define StatusRotation              2U

#define DXGKQAITYPE_DRIVERCAPS                    1U
#define DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION 16U
#define DXGKQAITYPE_QUERYCOLORIMETRYOVERRIDES    19U
#define DXGKQAITYPE_INTEGRATED_DISPLAY_DESCRIPTOR2 23U

#define DXGK_MONITORLINKINFO_CAP_WIDECOLORSPACE      0x0002U
#define DXGK_MONITORLINKINFO_CAP_HIGHCOLORSPACE      0x0004U
#define DXGK_MONITORLINKINFO_CAP_DYNAMICCOLORSPACE   0x0008U
#define DXGK_MONITORLINKINFO_CAP_DYNAMICBPC          0x0010U
#define DXGK_MONITORLINKINFO_CAP_DYNAMICCOLORFMT     0x0020U

#define DXGK_COLORIMETRY_FLAG_BT2020YCC              0x0001U
#define DXGK_COLORIMETRY_FLAG_BT2020RGB              0x0002U
#define DXGK_COLORIMETRY_FLAG_ST2084                 0x0004U

#define DXGK_DISPLAY_TECH_OLED                       3U
#define DXGK_DISPLAY_DESCRIPTOR_TYPE_EDID            1U

#define D3DKMDT_RMT_GRAPHICS        1U
#define D3DKMDT_CB_SRGB             2U
#define D3DKMDT_CB_SCRGB            3U
#define D3DKMDT_PVAM_DIRECT         1U
#define D3DKMDT_VSS_OTHER           255U
#define D3DDDI_VSSLO_PROGRESSIVE    1U
#define D3DKMDT_MCO_DRIVER          5U
#define D3DKMDT_MP_PREFERRED        1U
#define D3DKMDT_MP_NOTPREFERRED     2U

#define D3DKMDT_VPPS_IDENTITY       1U
#define D3DKMDT_VPPS_UNPINNED       254U
#define D3DKMDT_VPPR_IDENTITY       1U
#define D3DKMDT_VPPR_ROTATE90       2U
#define D3DKMDT_VPPR_ROTATE180      3U
#define D3DKMDT_VPPR_ROTATE270      4U
#define D3DKMDT_VPPR_UNPINNED       254U

#define D3DKMDT_EPT_NOPIVOT         0U
#define D3DKMDT_EPT_VIDPNSOURCE     1U
#define D3DKMDT_EPT_VIDPNTARGET     2U
#define D3DKMDT_EPT_SCALING         3U
#define D3DKMDT_EPT_ROTATION        4U

typedef struct _DXGK_START_INFO {
    ULONG RequiredDmaQueueEntry;
    GUID  AdapterGuid;
    ULONGLONG AdapterLuid;
    ULONG Flags;
    ULONG Pad0;
} DXGK_START_INFO;

typedef struct _DXGK_DISPLAY_INFORMATION {
    ULONG         Width;
    ULONG         Height;
    ULONG         Pitch;
    ULONG         ColorFormat;
    LARGE_INTEGER PhysicAddress;
    ULONG         TargetId;
    ULONG         AcpiId;
} DXGK_DISPLAY_INFORMATION;

_Static_assert(sizeof(DXGK_DISPLAY_INFORMATION) == 32, "DXGK_DISPLAY_INFORMATION must be 32B");

typedef struct _DXGK_CHILD_DESCRIPTOR {
    ULONG   ChildDeviceType; /* +0x00: 1=TypeVideoOutput, 3=TypeIntegratedDisplay */
    union {
        struct {
            ULONG   InterfaceTechnology;         /* +0x04 */
            ULONG   MonitorOrientationAwareness; /* +0x08 */
            BOOLEAN SupportsSdtvModes;           /* +0x0C */
            UCHAR   Pad0[3];                     /* +0x0D */
        } VideoOutput;
        struct {
            ULONG   InterfaceTechnology;         /* +0x04 */
            USHORT  DescriptorLength;            /* +0x08 (verified in dxgkrnl 0x1401fa970) */
            USHORT  Pad0;                        /* +0x0A */
            ULONG   Pad1;                        /* +0x0C */
        } IntegratedDisplay;
    };
    ULONG   HpdAwareness;                /* +0x10 */
    ULONG   AcpiUid;                     /* +0x14 */
    ULONG   ChildUid;                    /* +0x18 */
} DXGK_CHILD_DESCRIPTOR;

_Static_assert(sizeof(DXGK_CHILD_DESCRIPTOR) == 28, "DXGK_CHILD_DESCRIPTOR must be 28B");
_Static_assert(offsetof(DXGK_CHILD_DESCRIPTOR, IntegratedDisplay.InterfaceTechnology) == 4, "IntegratedDisplay.InterfaceTechnology +4");
_Static_assert(offsetof(DXGK_CHILD_DESCRIPTOR, IntegratedDisplay.DescriptorLength) == 8, "IntegratedDisplay.DescriptorLength +8");
_Static_assert(offsetof(DXGK_CHILD_DESCRIPTOR, HpdAwareness) == 16, "HpdAwareness +16");
_Static_assert(offsetof(DXGK_CHILD_DESCRIPTOR, ChildUid) == 24, "ChildUid +24");

typedef struct _DXGK_CHILD_STATUS {
    ULONG Type;      /* +0x00 */
    ULONG ChildUid;  /* +0x04 */
    union {
        struct {
            BOOLEAN Connected;
        } HotPlug;
        struct {
            UCHAR Angle;
        } Rotation;
        ULONG Raw;
    };               /* +0x08 */
} DXGK_CHILD_STATUS;

typedef struct _DXGK_DEVICE_DESCRIPTOR {
    ULONG DescriptorOffset;
    ULONG DescriptorLength;
    PVOID DescriptorBuffer;
} DXGK_DEVICE_DESCRIPTOR;

typedef struct _DXGKARG_QUERYADAPTERINFO {
    ULONG Type;                /* +0x00 */
    ULONG Pad0;
    PVOID pInputData;          /* +0x08 */
    ULONG InputDataSize;       /* +0x10 */
    ULONG Pad1;
    PVOID pOutputData;         /* +0x18 */
    ULONG OutputDataSize;      /* +0x20 */
    ULONG Flags;               /* +0x24 */
    HANDLE hKmdProcessHandle;  /* +0x28 */
} DXGKARG_QUERYADAPTERINFO;

_Static_assert(offsetof(DXGKARG_QUERYADAPTERINFO, pOutputData) == 24, "pOutputData off 24");
_Static_assert(offsetof(DXGKARG_QUERYADAPTERINFO, OutputDataSize) == 32, "OutputDataSize off 32");

typedef struct _DXGK_QUERY_INTERFACE {
    const GUID *InterfaceType; /* +0x00 */
    USHORT      Size;          /* +0x08 */
    USHORT      Version;       /* +0x0A */
    ULONG       Pad0;
    INTERFACE  *Interface;     /* +0x10 */
    PVOID       InterfaceSpecificData; /* +0x18 */
} DXGK_QUERY_INTERFACE;

typedef struct _D3DKMT_MOVE_RECT {
    POINT SourcePoint; /* +0x00 */
    RECT  DestRect;    /* +0x08 */
} D3DKMT_MOVE_RECT;

_Static_assert(sizeof(D3DKMT_MOVE_RECT) == 24, "D3DKMT_MOVE_RECT must be 24B");

typedef struct _DXGKARG_PRESENT_DISPLAYONLY {
    ULONG            VidPnSourceId; /* +0x00 */
    ULONG            Pad0;
    PVOID            pSource;       /* +0x08 */
    ULONG            BytesPerPixel; /* +0x10 */
    LONG             Pitch;         /* +0x14 */
    ULONG            Flags;         /* +0x18 (bit0 = Rotate) */
    ULONG            NumMoves;      /* +0x1C */
    D3DKMT_MOVE_RECT *pMoves;       /* +0x20 */
    ULONG            NumDirtyRects; /* +0x28 */
    ULONG            Pad1;
    RECT            *pDirtyRect;    /* +0x30 */
} DXGKARG_PRESENT_DISPLAYONLY;

_Static_assert(offsetof(DXGKARG_PRESENT_DISPLAYONLY, pSource) == 8, "pSource off 8");
_Static_assert(offsetof(DXGKARG_PRESENT_DISPLAYONLY, BytesPerPixel) == 16, "BytesPerPixel off 16");
_Static_assert(offsetof(DXGKARG_PRESENT_DISPLAYONLY, NumMoves) == 28, "NumMoves off 28");
_Static_assert(offsetof(DXGKARG_PRESENT_DISPLAYONLY, pMoves) == 32, "pMoves off 32");
_Static_assert(offsetof(DXGKARG_PRESENT_DISPLAYONLY, NumDirtyRects) == 40, "NumDirtyRects off 40");
_Static_assert(offsetof(DXGKARG_PRESENT_DISPLAYONLY, pDirtyRect) == 48, "pDirtyRect off 48");

typedef struct _DXGKARG_ISSUPPORTEDVIDPN {
    HANDLE  hDesiredVidPn;
    BOOLEAN IsVidPnSupported;
    UCHAR   Pad[7];
} DXGKARG_ISSUPPORTEDVIDPN;

typedef struct _DXGKARG_RECOMMENDFUNCTIONALVIDPN {
    ULONG  NumberOfVidPnTargets;
    ULONG  Pad0;
    const ULONG *pVidPnTargetPrioritizationVector;
    HANDLE hRecommendedFunctionalVidPn;
    ULONG  RequestReason;
    ULONG  Pad1;
    PVOID  pPrivateDriverData;
    ULONG  PrivateDriverDataSize;
    ULONG  Pad2;
} DXGKARG_RECOMMENDFUNCTIONALVIDPN;

typedef struct _DXGKARG_ENUMVIDPNCOFUNCMODALITY {
    HANDLE hConstrainingVidPn; /* +0x00 */
    ULONG  EnumPivotType;      /* +0x08 */
    ULONG  PivotSourceId;      /* +0x0C */
    ULONG  PivotTargetId;      /* +0x10 */
    ULONG  Pad0;
} DXGKARG_ENUMVIDPNCOFUNCMODALITY;

typedef struct _DXGKARG_SETVIDPNSOURCEVISIBILITY {
    ULONG   VidPnSourceId;
    BOOLEAN Visible;
    UCHAR   Pad[3];
} DXGKARG_SETVIDPNSOURCEVISIBILITY;

typedef struct _DXGKARG_COMMITVIDPN {
    HANDLE hFunctionalVidPn;      /* +0x00 */
    ULONG  AffectedVidPnSourceId; /* +0x08 */
    ULONG  MonitorConnectivityChecks; /* +0x0C */
    HANDLE hPrimaryAllocation;    /* +0x10 */
    ULONG  Flags;                 /* +0x18 (bit1 = PathPoweredOff) */
    ULONG  Pad0;
} DXGKARG_COMMITVIDPN;

typedef struct _DXGKARG_QUERYVIDPNHWCAPABILITY {
    HANDLE hFunctionalVidPn; /* +0x00 */
    ULONG  SourceId;         /* +0x08 */
    ULONG  TargetId;         /* +0x0C */
    ULONG  Capabilities;     /* +0x10 */
    ULONG  Pad0;
} DXGKARG_QUERYVIDPNHWCAPABILITY;

typedef struct _DXGKARG_GETSCANLINE {
    ULONG   VidPnTargetId;   /* +0x00 (in) */
    BOOLEAN InVerticalBlank; /* +0x04 (out) */
    UCHAR   Pad[3];          /* +0x05 */
    ULONG   ScanLine;        /* +0x08 (out) */
} DXGKARG_GETSCANLINE;

_Static_assert(sizeof(DXGKARG_GETSCANLINE) == 12, "DXGKARG_GETSCANLINE must be 12B");

typedef struct _DXGKARGCB_NOTIFY_INTERRUPT_DATA {
    ULONG InterruptType; /* +0x00: 5 = DXGK_INTERRUPT_DISPLAYONLY_VSYNC */
    ULONG Pad0;          /* +0x04 */
    union {
        struct {
            ULONG VidPnTargetId; /* +0x08 (verified in Build 26200 dxgkrnl 0x14007a6b8) */
        } DisplayOnlyVsync;
        uint64_t Raw[8];
    };
} DXGKARGCB_NOTIFY_INTERRUPT_DATA;

_Static_assert(offsetof(DXGKARGCB_NOTIFY_INTERRUPT_DATA, DisplayOnlyVsync.VidPnTargetId) == 8, "DisplayOnlyVsync.VidPnTargetId +0x08");

/* VidPN Mode Info Structures (Verified vs BasicDisplay.sys AddSourceMode / AddTargetMode / RecommendMonitorModes) */
typedef struct _D3DKMDT_2DREGION {
    ULONG cx;
    ULONG cy;
} D3DKMDT_2DREGION;

typedef struct _D3DDDI_RATIONAL {
    ULONG Numerator;
    ULONG Denominator;
} D3DDDI_RATIONAL;

typedef struct _D3DKMDT_VIDEO_SIGNAL_INFO {
    ULONG           VideoStandard;    /* +0x00 (in parent: +0x08) */
    D3DKMDT_2DREGION TotalSize;       /* +0x04 (+0x0C) */
    D3DKMDT_2DREGION ActiveSize;      /* +0x0C (+0x14) */
    D3DDDI_RATIONAL VSyncFreq;        /* +0x14 (+0x1C) */
    D3DDDI_RATIONAL HSyncFreq;        /* +0x1C (+0x24) */
    SIZE_T          PixelRate;        /* +0x28 (+0x30) - naturally 8B aligned! */
    ULONG           AdditionalSignalInfo; /* +0x30 (+0x38): bits[2:0]=ScanLineOrdering */
    ULONG           Pad0;             /* +0x34 (+0x3C) */
} D3DKMDT_VIDEO_SIGNAL_INFO;

_Static_assert(sizeof(D3DKMDT_VIDEO_SIGNAL_INFO) == 56, "D3DKMDT_VIDEO_SIGNAL_INFO must be 56B");

/* DXGK_COLORIMETRY (52B, verified vs Build 26200 dxgkrnl 0x1402088b0 & 0x1402194f4) */
typedef struct _DXGK_COLORIMETRY {
    D3DKMDT_2DREGION RedPoint;                 /* +0x00: 10-bit CIE 1931 [1..1023] */
    D3DKMDT_2DREGION GreenPoint;               /* +0x08 */
    D3DKMDT_2DREGION BluePoint;                /* +0x10 */
    D3DKMDT_2DREGION WhitePoint;               /* +0x18 */
    ULONG            MinLuminance;             /* +0x20: 0.0001 nits */
    ULONG            MaxLuminance;             /* +0x24: 0.0001 nits */
    ULONG            MaxFullFrameLuminance;    /* +0x28: 0.0001 nits */
    ULONG            FormatBitDepths;          /* +0x2C: bits[1:0]=0, bits[7:2]=RGB bpc */
    ULONG            StandardColorimetryFlags; /* +0x30: bit0=BT2020YCC, bit1=BT2020RGB, bit2=ST2084 */
} DXGK_COLORIMETRY;

_Static_assert(sizeof(DXGK_COLORIMETRY) == 52, "DXGK_COLORIMETRY must be 52B");

/* DXGK_QUERYINTEGRATEDDISPLAYOUT2 (128B, QAI type 23; verified vs dxgkrnl 0x1402047bc, 0x140208bc8, 0x14026d6e0) */
typedef struct _DXGK_QUERYINTEGRATEDDISPLAYOUT2 {
    ULONG                     Flags;             /* +0x00: < 16 */
    ULONG                     Pad0;              /* +0x04 */
    D3DKMDT_VIDEO_SIGNAL_INFO NativeTiming;      /* +0x08..+0x3F (56B) */
    ULONG                     LinkCapabilities;  /* +0x40 (64): DXGK_MONITORLINKINFO_CAPABILITIES */
    DXGK_COLORIMETRY          Colorimetry;       /* +0x44..+0x77 (68..119, 52B) */
    UCHAR                     NativeOrientation; /* +0x78 (120): 1..4 (1 = Identity) */
    UCHAR                     DisplayTechnology; /* +0x79 (121): 1..5 (3 = OLED) */
    UCHAR                     BuiltInPanelIndex; /* +0x7A (122): <= 16 (0) */
    UCHAR                     DescriptorType;    /* +0x7B (123): 1 = EDID */
    ULONG                     DitheringSupport;  /* +0x7C (124): 0 */
} DXGK_QUERYINTEGRATEDDISPLAYOUT2;

_Static_assert(sizeof(DXGK_QUERYINTEGRATEDDISPLAYOUT2) == 128, "DXGK_QUERYINTEGRATEDDISPLAYOUT2 must be 128B");
_Static_assert(offsetof(DXGK_QUERYINTEGRATEDDISPLAYOUT2, NativeTiming) == 8, "NativeTiming +8");
_Static_assert(offsetof(DXGK_QUERYINTEGRATEDDISPLAYOUT2, LinkCapabilities) == 64, "LinkCapabilities +64");
_Static_assert(offsetof(DXGK_QUERYINTEGRATEDDISPLAYOUT2, Colorimetry) == 68, "Colorimetry +68");
_Static_assert(offsetof(DXGK_QUERYINTEGRATEDDISPLAYOUT2, NativeOrientation) == 120, "NativeOrientation +120");
_Static_assert(offsetof(DXGK_QUERYINTEGRATEDDISPLAYOUT2, DisplayTechnology) == 121, "DisplayTechnology +121");
_Static_assert(offsetof(DXGK_QUERYINTEGRATEDDISPLAYOUT2, BuiltInPanelIndex) == 122, "BuiltInPanelIndex +122");
_Static_assert(offsetof(DXGK_QUERYINTEGRATEDDISPLAYOUT2, DescriptorType) == 123, "DescriptorType +123");
_Static_assert(offsetof(DXGK_QUERYINTEGRATEDDISPLAYOUT2, DitheringSupport) == 124, "DitheringSupport +124");

typedef struct _D3DKMDT_VIDPN_SOURCE_MODE {
    ULONG            Id;                /* +0x00 */
    ULONG            Type;              /* +0x04 */
    D3DKMDT_2DREGION PrimSurfSize;      /* +0x08 */
    D3DKMDT_2DREGION VisibleRegionSize; /* +0x10 */
    ULONG            Stride;            /* +0x18 */
    ULONG            PixelFormat;       /* +0x1C */
    ULONG            ColorBasis;        /* +0x20 */
    ULONG            PixelValueAccessMode; /* +0x24 */
} D3DKMDT_VIDPN_SOURCE_MODE;

_Static_assert(offsetof(D3DKMDT_VIDPN_SOURCE_MODE, Stride) == 24, "SourceMode.Stride off 24");
_Static_assert(offsetof(D3DKMDT_VIDPN_SOURCE_MODE, PixelFormat) == 28, "SourceMode.PixelFormat off 28");
_Static_assert(offsetof(D3DKMDT_VIDPN_SOURCE_MODE, ColorBasis) == 32, "SourceMode.ColorBasis off 32");
_Static_assert(offsetof(D3DKMDT_VIDPN_SOURCE_MODE, PixelValueAccessMode) == 36, "SourceMode.PVAM off 36");

typedef struct _D3DKMDT_VIDPN_TARGET_MODE {
    ULONG                     Id;                      /* +0x00 */
    ULONG                     Pad0;                    /* +0x04 */
    D3DKMDT_VIDEO_SIGNAL_INFO VideoSignalInfo;         /* +0x08 .. +0x3F */
    ULONG                     WireFormatAndPreference; /* +0x40: [1:0]=Pref, [7:2]=Rgb(Bpc6..16) */
    ULONG                     MinimumVSyncFreq;        /* +0x44 */
} D3DKMDT_VIDPN_TARGET_MODE;

_Static_assert(offsetof(D3DKMDT_VIDPN_TARGET_MODE, VideoSignalInfo) == 8, "TargetMode.VSI off 8");
_Static_assert(offsetof(D3DKMDT_VIDPN_TARGET_MODE, WireFormatAndPreference) == 64, "TargetMode.WireFormat off 64");

typedef struct _D3DKMDT_MONITOR_SOURCE_MODE {
    ULONG                     Id;             /* +0x00 */
    ULONG                     Pad0;           /* +0x04 */
    D3DKMDT_VIDEO_SIGNAL_INFO VideoSignalInfo;/* +0x08 .. +0x3F */
    ULONG                     ColorBasis;     /* +0x40 */
    ULONG                     RedDynamicRange;/* +0x44 */
    ULONG                     GreenDynamicRange; /* +0x48 */
    ULONG                     BlueDynamicRange;  /* +0x4C */
    ULONG                     FourthDynamicRange;/* +0x50 */
    ULONG                     Origin;         /* +0x54 */
    ULONG                     Preference;     /* +0x58 */
} D3DKMDT_MONITOR_SOURCE_MODE;

_Static_assert(offsetof(D3DKMDT_MONITOR_SOURCE_MODE, ColorBasis) == 64, "MonitorMode.ColorBasis off 64");
_Static_assert(offsetof(D3DKMDT_MONITOR_SOURCE_MODE, Origin) == 84, "MonitorMode.Origin off 84");
_Static_assert(offsetof(D3DKMDT_MONITOR_SOURCE_MODE, Preference) == 88, "MonitorMode.Preference off 88");

typedef struct _D3DKMDT_VIDPN_PRESENT_PATH {
    ULONG VidPnSourceId;                /* +0x00 */
    ULONG VidPnTargetId;                /* +0x04 */
    ULONG ImportanceOrdinal;            /* +0x08 */
    ULONG ContentTransformationScaling; /* +0x0C */
    ULONG ScalingSupport;               /* +0x10 */
    ULONG ContentTransformationRotation;/* +0x14 */
    ULONG RotationSupport;              /* +0x18 */
    UCHAR Rest[360 - 28];               /* Total 360 bytes verified at 0x1c000fcb0 */
} D3DKMDT_VIDPN_PRESENT_PATH;

_Static_assert(sizeof(D3DKMDT_VIDPN_PRESENT_PATH) == 360, "PresentPath must be 360B");

/* VidPN Interface VTables (Every slot verified vs BasicDisplay.sys Build 26200) */
typedef struct _DXGK_MONITORSOURCEMODESET_INTERFACE {
    NTSTATUS (*pfnGetNumModes)(HANDLE hSet, SIZE_T *pNum);                      /* +0x00 */
    NTSTATUS (*pfnAcquirePreferredModeInfo)(HANDLE hSet, const D3DKMDT_MONITOR_SOURCE_MODE **pp); /* +0x08 */
    NTSTATUS (*pfnAcquireFirstModeInfo)(HANDLE hSet, const D3DKMDT_MONITOR_SOURCE_MODE **pp);     /* +0x10 */
    NTSTATUS (*pfnAcquireNextModeInfo)(HANDLE hSet, const D3DKMDT_MONITOR_SOURCE_MODE *pCur, const D3DKMDT_MONITOR_SOURCE_MODE **ppNext); /* +0x18 */
    NTSTATUS (*pfnCreateNewModeInfo)(HANDLE hSet, D3DKMDT_MONITOR_SOURCE_MODE **ppNew);           /* +0x20 */
    NTSTATUS (*pfnAddMode)(HANDLE hSet, D3DKMDT_MONITOR_SOURCE_MODE *pMode);                      /* +0x28 */
    NTSTATUS (*pfnReleaseModeInfo)(HANDLE hSet, const D3DKMDT_MONITOR_SOURCE_MODE *pMode);        /* +0x30 */
} DXGK_MONITORSOURCEMODESET_INTERFACE;

typedef struct _DXGKARG_RECOMMENDMONITORMODES {
    ULONG  VideoPresentTargetId; /* +0x00 */
    ULONG  Pad0;
    HANDLE hMonitorSourceModeSet;/* +0x08 */
    const DXGK_MONITORSOURCEMODESET_INTERFACE *pMonitorSourceModeSetInterface; /* +0x10 */
} DXGKARG_RECOMMENDMONITORMODES;

typedef struct _DXGK_VIDPNSOURCEMODESET_INTERFACE {
    NTSTATUS (*pfnGetNumModes)(HANDLE hSet, SIZE_T *pNum);                                     /* +0x00 */
    NTSTATUS (*pfnAcquireFirstModeInfo)(HANDLE hSet, const D3DKMDT_VIDPN_SOURCE_MODE **pp);    /* +0x08 */
    NTSTATUS (*pfnAcquireNextModeInfo)(HANDLE hSet, const D3DKMDT_VIDPN_SOURCE_MODE *pCur, const D3DKMDT_VIDPN_SOURCE_MODE **ppNext); /* +0x10 */
    NTSTATUS (*pfnAcquirePinnedModeInfo)(HANDLE hSet, const D3DKMDT_VIDPN_SOURCE_MODE **pp);   /* +0x18 */
    NTSTATUS (*pfnReleaseModeInfo)(HANDLE hSet, const D3DKMDT_VIDPN_SOURCE_MODE *pMode);       /* +0x20 */
    NTSTATUS (*pfnCreateNewModeInfo)(HANDLE hSet, D3DKMDT_VIDPN_SOURCE_MODE **ppNew);          /* +0x28 */
    NTSTATUS (*pfnAddMode)(HANDLE hSet, D3DKMDT_VIDPN_SOURCE_MODE *pMode);                     /* +0x30 */
    NTSTATUS (*pfnPinMode)(HANDLE hSet, ULONG ModeId);                                         /* +0x38 */
} DXGK_VIDPNSOURCEMODESET_INTERFACE;

typedef struct _DXGK_VIDPNTARGETMODESET_INTERFACE {
    NTSTATUS (*pfnGetNumModes)(HANDLE hSet, SIZE_T *pNum);                                     /* +0x00 */
    NTSTATUS (*pfnAcquireFirstModeInfo)(HANDLE hSet, const D3DKMDT_VIDPN_TARGET_MODE **pp);    /* +0x08 */
    NTSTATUS (*pfnAcquireNextModeInfo)(HANDLE hSet, const D3DKMDT_VIDPN_TARGET_MODE *pCur, const D3DKMDT_VIDPN_TARGET_MODE **ppNext); /* +0x10 */
    NTSTATUS (*pfnAcquirePinnedModeInfo)(HANDLE hSet, const D3DKMDT_VIDPN_TARGET_MODE **pp);   /* +0x18 */
    NTSTATUS (*pfnReleaseModeInfo)(HANDLE hSet, const D3DKMDT_VIDPN_TARGET_MODE *pMode);       /* +0x20 */
    NTSTATUS (*pfnCreateNewModeInfo)(HANDLE hSet, D3DKMDT_VIDPN_TARGET_MODE **ppNew);          /* +0x28 */
    NTSTATUS (*pfnAddMode)(HANDLE hSet, D3DKMDT_VIDPN_TARGET_MODE *pMode);                     /* +0x30 */
    NTSTATUS (*pfnPinMode)(HANDLE hSet, ULONG ModeId);                                         /* +0x38 */
} DXGK_VIDPNTARGETMODESET_INTERFACE;

typedef struct _DXGK_VIDPNTOPOLOGY_INTERFACE {
    NTSTATUS (*pfnGetNumPaths)(HANDLE hTop, SIZE_T *pNum);                                     /* +0x00 */
    NTSTATUS (*pfnGetNumPathsFromSource)(HANDLE hTop, ULONG SrcId, SIZE_T *pNum);              /* +0x08 */
    NTSTATUS (*pfnEnumPathTargetsFromSource)(HANDLE hTop, ULONG SrcId, SIZE_T Idx, ULONG *pTgt);/* +0x10 */
    NTSTATUS (*pfnGetPathSourceFromTarget)(HANDLE hTop, ULONG TgtId, ULONG *pSrc);             /* +0x18 */
    NTSTATUS (*pfnAcquirePathInfo)(HANDLE hTop, ULONG SrcId, ULONG TgtId, const D3DKMDT_VIDPN_PRESENT_PATH **pp); /* +0x20 */
    NTSTATUS (*pfnAcquireFirstPathInfo)(HANDLE hTop, const D3DKMDT_VIDPN_PRESENT_PATH **pp);   /* +0x28 */
    NTSTATUS (*pfnAcquireNextPathInfo)(HANDLE hTop, const D3DKMDT_VIDPN_PRESENT_PATH *pCur, const D3DKMDT_VIDPN_PRESENT_PATH **ppNext); /* +0x30 */
    NTSTATUS (*pfnUpdatePathSupportInfo)(HANDLE hTop, const D3DKMDT_VIDPN_PRESENT_PATH *pPath);/* +0x38 */
    NTSTATUS (*pfnReleasePathInfo)(HANDLE hTop, const D3DKMDT_VIDPN_PRESENT_PATH *pPath);      /* +0x40 */
    NTSTATUS (*pfnCreateNewPathInfo)(HANDLE hTop, D3DKMDT_VIDPN_PRESENT_PATH **ppNew);         /* +0x48 */
    NTSTATUS (*pfnAddPath)(HANDLE hTop, D3DKMDT_VIDPN_PRESENT_PATH *pPath);                    /* +0x50 */
    NTSTATUS (*pfnRemovePath)(HANDLE hTop, ULONG SrcId, ULONG TgtId);                          /* +0x58 */
} DXGK_VIDPNTOPOLOGY_INTERFACE;

typedef struct _DXGK_VIDPN_INTERFACE {
    ULONG Version;
    ULONG Pad0;
    NTSTATUS (*pfnGetTopology)(HANDLE hVidPn, HANDLE *phTop, const DXGK_VIDPNTOPOLOGY_INTERFACE **ppTopIf); /* +0x08 */
    NTSTATUS (*pfnAcquireSourceModeSet)(HANDLE hVidPn, ULONG SrcId, HANDLE *phSet, const DXGK_VIDPNSOURCEMODESET_INTERFACE **ppIf); /* +0x10 */
    NTSTATUS (*pfnReleaseSourceModeSet)(HANDLE hVidPn, HANDLE hSet);                           /* +0x18 */
    NTSTATUS (*pfnCreateNewSourceModeSet)(HANDLE hVidPn, ULONG SrcId, HANDLE *phSet, const DXGK_VIDPNSOURCEMODESET_INTERFACE **ppIf); /* +0x20 */
    NTSTATUS (*pfnAssignSourceModeSet)(HANDLE hVidPn, ULONG SrcId, HANDLE hSet);               /* +0x28 */
    NTSTATUS (*pfnAssignMultisamplingMethodSet)(HANDLE hVidPn, ULONG SrcId, SIZE_T Num, PVOID pMethods); /* +0x30 */
    NTSTATUS (*pfnAcquireTargetModeSet)(HANDLE hVidPn, ULONG TgtId, HANDLE *phSet, const DXGK_VIDPNTARGETMODESET_INTERFACE **ppIf); /* +0x38 */
    NTSTATUS (*pfnReleaseTargetModeSet)(HANDLE hVidPn, HANDLE hSet);                           /* +0x40 */
    NTSTATUS (*pfnCreateNewTargetModeSet)(HANDLE hVidPn, ULONG TgtId, HANDLE *phSet, const DXGK_VIDPNTARGETMODESET_INTERFACE **ppIf); /* +0x48 */
    NTSTATUS (*pfnAssignTargetModeSet)(HANDLE hVidPn, ULONG TgtId, HANDLE hSet);               /* +0x50 */
} DXGK_VIDPN_INTERFACE;

_Static_assert(offsetof(DXGK_VIDPN_INTERFACE, pfnGetTopology) == 0x08, "pfnGetTopology +0x08");
_Static_assert(offsetof(DXGK_VIDPN_INTERFACE, pfnAcquireSourceModeSet) == 0x10, "pfnAcquireSourceModeSet +0x10");
_Static_assert(offsetof(DXGK_VIDPN_INTERFACE, pfnAcquireTargetModeSet) == 0x38, "pfnAcquireTargetModeSet +0x38");
_Static_assert(offsetof(DXGK_VIDPN_INTERFACE, pfnAssignTargetModeSet) == 0x50, "pfnAssignTargetModeSet +0x50");

/* DXGKRNL_INTERFACE (576 bytes, verified anchors: +0x08, +0x18, +0x20, +0x38, +0x90) */
typedef struct _DXGKRNL_INTERFACE {
    ULONG  Size;         /* +0x00 */
    ULONG  Version;      /* +0x04 */
    HANDLE DeviceHandle; /* +0x08 */
    PVOID  DxgkCbEvalAcpiMethod;       /* +0x10 */
    NTSTATUS (*DxgkCbGetDeviceInformation)(HANDLE DeviceHandle, PVOID DeviceInfo); /* +0x18 */
    NTSTATUS (*DxgkCbIndicateChildStatus)(HANDLE DeviceHandle, DXGK_CHILD_STATUS *ChildStatus); /* +0x20 */
    PVOID  DxgkCbMapMemory;            /* +0x28 */
    PVOID  DxgkCbQueueDpc;             /* +0x30 */
    NTSTATUS (*DxgkCbQueryServices)(HANDLE DeviceHandle, ULONG ServicesType, INTERFACE *Interface); /* +0x38 */
    PVOID  DxgkCbReadDeviceSpace;      /* +0x40 */
    PVOID  DxgkCbSynchronizeExecution; /* +0x48 */
    PVOID  DxgkCbUnmapMemory;          /* +0x50 */
    PVOID  DxgkCbWriteDeviceSpace;     /* +0x58 */
    PVOID  DxgkCbIsDevicePresent;      /* +0x60 */
    PVOID  DxgkCbGetHandleData;        /* +0x68 */
    PVOID  DxgkCbGetHandleParent;      /* +0x70 */
    PVOID  DxgkCbEnumHandleChildren;   /* +0x78 */
    void (*DxgkCbNotifyInterrupt)(HANDLE DeviceHandle, const DXGKARGCB_NOTIFY_INTERRUPT_DATA *pData); /* +0x80 */
    void (*DxgkCbNotifyDpc)(HANDLE DeviceHandle);                                                     /* +0x88 */
    NTSTATUS (*DxgkCbQueryVidPnInterface)(HANDLE hVidPn, ULONG Version, const DXGK_VIDPN_INTERFACE **ppIf); /* +0x90 */
    PVOID  Reserved98[8];              /* +0x98 .. +0xD7 */
    NTSTATUS (*DxgkCbAcquirePostDisplayOwnership)(HANDLE DeviceHandle, DXGK_DISPLAY_INFORMATION *DisplayInfo); /* +0xD8 */
    UCHAR  Rest[576 - 0xE0];
} DXGKRNL_INTERFACE;

_Static_assert(sizeof(DXGKRNL_INTERFACE) == 576, "DXGKRNL_INTERFACE must be 576B");
_Static_assert(offsetof(DXGKRNL_INTERFACE, DeviceHandle) == 0x08, "DeviceHandle +0x08");
_Static_assert(offsetof(DXGKRNL_INTERFACE, DxgkCbGetDeviceInformation) == 0x18, "GetDeviceInformation +0x18");
_Static_assert(offsetof(DXGKRNL_INTERFACE, DxgkCbQueryServices) == 0x38, "QueryServices +0x38");
_Static_assert(offsetof(DXGKRNL_INTERFACE, DxgkCbQueryVidPnInterface) == 0x90, "QueryVidPnInterface +0x90");
_Static_assert(offsetof(DXGKRNL_INTERFACE, DxgkCbAcquirePostDisplayOwnership) == 0xD8, "AcquirePostDisplayOwnership +0xD8");

/* DxgkCbQueryServices(DeviceHandle, 4, &iface): 40B interface verified in BasicDisplay.sys 0x1c000d620 */
typedef struct _DXGK_POST_DISPLAY_SERVICE_INTERFACE {
    INTERFACE Header; /* +0x00..+0x1F (Size=40, Version=1) */
    NTSTATUS (*pfnGetPostDisplayInfo)(HANDLE DeviceHandle, PVOID Info160B); /* +0x20 */
} DXGK_POST_DISPLAY_SERVICE_INTERFACE;

_Static_assert(sizeof(DXGK_POST_DISPLAY_SERVICE_INTERFACE) == 40, "PostDisplayService must be 40B");

/* Exact 336-byte KMDDOD_INITIALIZATION_DATA verified byte-for-byte vs Build 26200 BasicDisplay.sys */
typedef struct _KMDDOD_INITIALIZATION_DATA {
    ULONG Version;                                                    /* +0x000 */
    ULONG Pad0;                                                       /* +0x004 */
    NTSTATUS (*DxgkDdiAddDevice)(PVOID PhysicalDeviceObject, PVOID *MiniportDeviceContext); /* +0x008 */
    NTSTATUS (*DxgkDdiStartDevice)(PVOID Context, DXGK_START_INFO *DxgkStartInfo, DXGKRNL_INTERFACE *DxgkInterface, ULONG *NumberOfVideoPresentSources, ULONG *NumberOfChildren); /* +0x010 */
    NTSTATUS (*DxgkDdiStopDevice)(PVOID Context);                     /* +0x018 */
    NTSTATUS (*DxgkDdiRemoveDevice)(PVOID Context);                   /* +0x020 */
    NTSTATUS (*DxgkDdiDispatchIoRequest)(PVOID Context, ULONG VidPnSourceId, PVOID VideoRequestPacket); /* +0x028 */
    PVOID DxgkDdiInterruptRoutine;                                    /* +0x030 */
    PVOID DxgkDdiDpcRoutine;                                          /* +0x038 */
    NTSTATUS (*DxgkDdiQueryChildRelations)(PVOID Context, DXGK_CHILD_DESCRIPTOR *ChildRelations, ULONG ChildRelationsSize); /* +0x040 */
    NTSTATUS (*DxgkDdiQueryChildStatus)(PVOID Context, DXGK_CHILD_STATUS *ChildStatus, BOOLEAN NonDestructiveOnly); /* +0x048 */
    NTSTATUS (*DxgkDdiQueryDeviceDescriptor)(PVOID Context, ULONG ChildUid, DXGK_DEVICE_DESCRIPTOR *DeviceDescriptor); /* +0x050 */
    NTSTATUS (*DxgkDdiSetPowerState)(PVOID Context, ULONG HardwareUid, ULONG DevicePowerState, ULONG ActionType); /* +0x058 */
    PVOID DxgkDdiNotifyAcpiEvent;                                     /* +0x060 */
    void (*DxgkDdiResetDevice)(PVOID Context);                        /* +0x068 */
    void (*DxgkDdiUnload)(void);                                      /* +0x070 */
    NTSTATUS (*DxgkDdiQueryInterface)(PVOID Context, DXGK_QUERY_INTERFACE *QueryInterface); /* +0x078 */
    PVOID DxgkDdiControlEtwLogging;                                   /* +0x080 */
    NTSTATUS (*DxgkDdiQueryAdapterInfo)(PVOID Context, const DXGKARG_QUERYADAPTERINFO *pQueryAdapterInfo); /* +0x088 */
    PVOID DxgkDdiSetPalette;                                          /* +0x090 */
    NTSTATUS (*DxgkDdiSetPointerPosition)(PVOID Context, const PVOID pSetPointerPosition); /* +0x098 */
    NTSTATUS (*DxgkDdiSetPointerShape)(PVOID Context, const PVOID pSetPointerShape); /* +0x0A0 */
    NTSTATUS (*DxgkDdiEscape)(PVOID Context, const PVOID pEscape);    /* +0x0A8 */
    PVOID DxgkDdiCollectDbgInfo;                                      /* +0x0B0 */
    NTSTATUS (*DxgkDdiIsSupportedVidPn)(PVOID Context, DXGKARG_ISSUPPORTEDVIDPN *pIsSupportedVidPn); /* +0x0B8 */
    NTSTATUS (*DxgkDdiRecommendFunctionalVidPn)(PVOID Context, const DXGKARG_RECOMMENDFUNCTIONALVIDPN *pRecommendFunctionalVidPn); /* +0x0C0 */
    NTSTATUS (*DxgkDdiEnumVidPnCofuncModality)(PVOID Context, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *pEnumCofuncModality); /* +0x0C8 */
    NTSTATUS (*DxgkDdiSetVidPnSourceVisibility)(PVOID Context, const DXGKARG_SETVIDPNSOURCEVISIBILITY *pSetVidPnSourceVisibility); /* +0x0D0 */
    NTSTATUS (*DxgkDdiCommitVidPn)(PVOID Context, const DXGKARG_COMMITVIDPN *pCommitVidPn); /* +0x0D8 */
    NTSTATUS (*DxgkDdiUpdateActiveVidPnPresentPath)(PVOID Context, const PVOID pUpdateActiveVidPnPresentPath); /* +0x0E0 */
    NTSTATUS (*DxgkDdiRecommendMonitorModes)(PVOID Context, const DXGKARG_RECOMMENDMONITORMODES *pRecommendMonitorModes); /* +0x0E8 */
    NTSTATUS (*DxgkDdiGetScanLine)(PVOID Context, DXGKARG_GETSCANLINE *pGetScanLine);                 /* +0x0F0 */
    NTSTATUS (*DxgkDdiQueryVidPnHWCapability)(PVOID Context, DXGKARG_QUERYVIDPNHWCAPABILITY *pVidPnHWCaps); /* +0x0F8 */
    NTSTATUS (*DxgkDdiPresentDisplayOnly)(PVOID Context, const DXGKARG_PRESENT_DISPLAYONLY *pPresentDisplayOnly); /* +0x100 */
    NTSTATUS (*DxgkDdiStopDeviceAndReleasePostDisplayOwnership)(PVOID Context, ULONG TargetId, DXGK_DISPLAY_INFORMATION *DisplayInfo); /* +0x108 */
    NTSTATUS (*DxgkDdiSystemDisplayEnable)(PVOID Context, ULONG TargetId, PVOID SourceId, ULONG *Width, ULONG *Height, ULONG *ColorFormat); /* +0x110 */
    void (*DxgkDdiSystemDisplayWrite)(PVOID Context, PVOID Source, ULONG SourceWidth, ULONG SourceHeight, ULONG SourceStride, ULONG PositionX, ULONG PositionY); /* +0x118 */
    PVOID DxgkDdiGetChildContainerId;                                 /* +0x120 */
    NTSTATUS (*DxgkDdiControlInterrupt)(PVOID Context, ULONG InterruptType, BOOLEAN Enable);          /* +0x128 */
    PVOID DxgkDdiSetPowerComponentFState;                             /* +0x130 */
    PVOID DxgkDdiPowerRuntimeControlRequest;                          /* +0x138 */
    PVOID DxgkDdiNotifySurpriseRemoval;                               /* +0x140 */
    PVOID DxgkDdiPowerRuntimeSetDeviceHandle;                         /* +0x148 */
} KMDDOD_INITIALIZATION_DATA;

_Static_assert(sizeof(KMDDOD_INITIALIZATION_DATA) == 336, "KMDDOD_INITIALIZATION_DATA must be 336B");
_Static_assert(offsetof(KMDDOD_INITIALIZATION_DATA, DxgkDdiGetScanLine) == 0x0F0, "GetScanLine +0x0F0");
_Static_assert(offsetof(KMDDOD_INITIALIZATION_DATA, DxgkDdiQueryVidPnHWCapability) == 0x0F8, "QueryVidPnHWCapability +0x0F8");
_Static_assert(offsetof(KMDDOD_INITIALIZATION_DATA, DxgkDdiPresentDisplayOnly) == 0x100, "PresentDisplayOnly +0x100");
_Static_assert(offsetof(KMDDOD_INITIALIZATION_DATA, DxgkDdiStopDeviceAndReleasePostDisplayOwnership) == 0x108, "StopAndRelease +0x108");
_Static_assert(offsetof(KMDDOD_INITIALIZATION_DATA, DxgkDdiSystemDisplayEnable) == 0x110, "SystemDisplayEnable +0x110");
_Static_assert(offsetof(KMDDOD_INITIALIZATION_DATA, DxgkDdiSystemDisplayWrite) == 0x118, "SystemDisplayWrite +0x118");
_Static_assert(offsetof(KMDDOD_INITIALIZATION_DATA, DxgkDdiControlInterrupt) == 0x128, "ControlInterrupt +0x128");

/* Brightness Interfaces (GUID_DEVINTERFACE_BRIGHTNESS v1 & v2) */
typedef struct _DXGK_BRIGHTNESS_INTERFACE {
    INTERFACE Header; /* +0x00..+0x1F (32B) */
    NTSTATUS (*GetPossibleBrightness)(PVOID Context, ULONG BufferSize, UCHAR *LevelCount, UCHAR *BrightnessLevels);
    NTSTATUS (*SetBrightness)(PVOID Context, UCHAR Brightness);
    NTSTATUS (*GetBrightness)(PVOID Context, UCHAR *Brightness);
} DXGK_BRIGHTNESS_INTERFACE;

_Static_assert(sizeof(DXGK_BRIGHTNESS_INTERFACE) == 56, "DXGK_BRIGHTNESS_INTERFACE v1 must be 56B");

typedef struct _DXGK_BRIGHTNESS_INTERFACE_2 {
    INTERFACE Header; /* +0x00..+0x1F (32B) */
    NTSTATUS (*GetPossibleBrightness)(PVOID Context, ULONG BufferSize, UCHAR *LevelCount, UCHAR *BrightnessLevels);
    NTSTATUS (*SetBrightness)(PVOID Context, UCHAR Brightness);
    NTSTATUS (*GetBrightness)(PVOID Context, UCHAR *Brightness);
    NTSTATUS (*GetBrightnessCaps)(PVOID Context, ULONG *BrightnessCaps);
    NTSTATUS (*SetBrightnessState)(PVOID Context, ULONG BrightnessState);
    NTSTATUS (*SetBacklightOptimization)(PVOID Context, ULONG OptimizationLevel);
    NTSTATUS (*GetBacklightReduction)(PVOID Context, PVOID BacklightReductionInfo);
} DXGK_BRIGHTNESS_INTERFACE_2;

_Static_assert(sizeof(DXGK_BRIGHTNESS_INTERFACE_2) == 88, "DXGK_BRIGHTNESS_INTERFACE_2 must be 88B");

/* Brightness Interface v3 (GUID_DEVINTERFACE_BRIGHTNESS_3, verified byte-for-byte vs Build 26200 dxgkrnl.sys) */
typedef struct _DXGK_BRIGHTNESS_SET_IN {
    ULONG BrightnessMillinits;
    ULONG TransitionTimeMs;
} DXGK_BRIGHTNESS_SET_IN;

typedef struct _DXGK_BRIGHTNESS_GET_OUT {
    ULONG CurrentBrightnessMillinits;
    ULONG TargetBrightnessMillinits;
} DXGK_BRIGHTNESS_GET_OUT;

typedef struct _DXGK_BRIGHTNESS_NIT_RANGE {
    ULONG MinimumLevelMillinit;
    ULONG MaximumLevelMillinit;
    ULONG StepSizeMillinit;
} DXGK_BRIGHTNESS_NIT_RANGE;

typedef struct _DXGK_BRIGHTNESS_GET_NIT_RANGES_OUT {
    ULONG NormalRangeCount;
    ULONG RangeCount;
    ULONG PreferredMaximumBrightness;
    DXGK_BRIGHTNESS_NIT_RANGE SupportedRanges[16];
} DXGK_BRIGHTNESS_GET_NIT_RANGES_OUT;

typedef struct _DXGK_BRIGHTNESS_INTERFACE_3 {
    INTERFACE Header; /* +0x00..+0x1F (32B, Size=72, Version=3) */
    NTSTATUS (*SetBrightness3)(PVOID Context, ULONG ChildUid, DXGK_BRIGHTNESS_SET_IN *pIn);       /* +0x20 */
    NTSTATUS (*GetBrightness3)(PVOID Context, ULONG ChildUid, DXGK_BRIGHTNESS_GET_OUT *pOut);     /* +0x28 */
    NTSTATUS (*GetCaps3)(PVOID Context, ULONG ChildUid, ULONG *pCaps);                            /* +0x30 */
    NTSTATUS (*GetNitRanges3)(PVOID Context, ULONG ChildUid, DXGK_BRIGHTNESS_GET_NIT_RANGES_OUT *pOut); /* +0x38 */
    NTSTATUS (*SetBacklightOptimization3)(PVOID Context, ULONG ChildUid, ULONG OptimizationLevel);/* +0x40 */
} DXGK_BRIGHTNESS_INTERFACE_3;

_Static_assert(sizeof(DXGK_BRIGHTNESS_SET_IN) == 8, "BRIGHTNESS_SET_IN must be 8B");
_Static_assert(sizeof(DXGK_BRIGHTNESS_GET_OUT) == 8, "BRIGHTNESS_GET_OUT must be 8B");
_Static_assert(sizeof(DXGK_BRIGHTNESS_NIT_RANGE) == 12, "BRIGHTNESS_NIT_RANGE must be 12B");
_Static_assert(sizeof(DXGK_BRIGHTNESS_GET_NIT_RANGES_OUT) == 204, "GET_NIT_RANGES_OUT must be 204B");
_Static_assert(sizeof(DXGK_BRIGHTNESS_INTERFACE_3) == 72, "DXGK_BRIGHTNESS_INTERFACE_3 must be 72B");

#define O1_NITS_MIN_MILLI      2000U    /* 2 nits */
#define O1_NITS_MAX_MILLI      800000U  /* 800 nits (dijun normal SDR peak @ DBV 0x1554) */
#define O1_NITS_STEP_MILLI     1000U    /* 1 nit step */
#define O1_NITS_DEFAULT_MILLI  350000U  /* 350 nits default */

/* =========================================================================
 * XRING O1 (dijun / Xiaomi 15S Pro) DPU & Single-DSI0 Hardware Constants
 * Verified against live_fdt.dts (dsi_panel_o2s_42_02_0a_dsc_cmd, port-mask=[01])
 * ========================================================================= */

#define O1_DPU_PHYS_BASE       0x00000000E7000000ULL
#define O1_DPU_MMIO_SIZE       0x5A000ULL
#define O1_MEDIA1_CRG_PHYS     0x00000000E7A00000ULL
#define O1_MEDIA1_CRG_SIZE     0x200ULL
#define O1_DPU_SCENE_OFF       0x00300U
#define O1_DPU_SCENE1_OFF      0x00340U
#define O1_DPU_CTL_TOP_OFF     0x003C0U
#define O1_DPU_INTR_OFF        0x00700U
#define O1_DPU_MIXER_WH_OFF    0x18004U
#define O1_DPU_MIXER1_OFF      0x30000U
#define O1_DPU_MIXER1_TPG_OFF  0x30280U
#define O1_DPU_POSTPIPE1_OFF   0x30300U
#define O1_DPU_POSTPQ1_OFF     0x30400U
#define O1_DPU_DSC1_OFF        0x41100U
#define O1_DPU_DSITMG0_OFF     0x51200U
#define O1_DPU_DPTMG_OFF       0x57000U
#define O1_DP_RCH_ID           6U       /* RCH6 (G4, 0x10000, DPU_PARTITION_2, separate from OLED RCH9) */
#define O1_DP_MAX_WIDTH        2560U
#define O1_DP_MAX_HEIGHT       1440U
#define O1_DP_FALLBACK_WIDTH   1920U
#define O1_DP_FALLBACK_HEIGHT  1080U
#define O1_DP_MAX_MODES        16U
#define O1_DP_EDID_MAX_BYTES   512U

/* Shared kernel bridge ABI with o1dp.sys (\Device\O1Dp) */
#define IOCTL_O1DP_GET_BRIDGE_STATE 0x80003018u
#define IOCTL_O1DP_SET_INPUT_SOURCE 0x8000301Cu
#define IOCTL_O1DP_SET_MODE         0x80003020u
#define O1DP_BRIDGE_MAGIC           0x4F314450u

typedef struct _O1DP_INPUT_SRC_REQ {
    uint32_t use_dpu;
    uint32_t reserved;
} O1DP_INPUT_SRC_REQ;

typedef struct _O1DP_MODE_REQ {
    uint32_t h_active;
    uint32_t h_fp;
    uint32_t h_sync;
    uint32_t h_bp;
    uint32_t v_active;
    uint32_t v_fp;
    uint32_t v_sync;
    uint32_t v_bp;
    uint32_t pclk_khz;
    uint32_t bpc;
    uint32_t use_dpu;
    uint32_t enable_video;
} O1DP_MODE_REQ;

typedef struct _O1DP_BRIDGE_STATE {
    uint32_t magic;
    uint32_t version;
    uint32_t seq;
    uint32_t connected;
    uint32_t input_source;
    uint32_t h_active;
    uint32_t v_active;
    uint32_t h_fp;
    uint32_t h_sync;
    uint32_t h_bp;
    uint32_t v_fp;
    uint32_t v_sync;
    uint32_t v_bp;
    uint32_t pclk_khz;
    uint32_t fps;
    uint32_t bpc;
    uint32_t edid_valid;
    uint32_t edid_len;
    uint8_t  edid[256];
    uint32_t max_pclk_khz;
    uint32_t trained_rate;
    uint32_t trained_lanes;
    uint8_t  edid_ext[256];
} O1DP_BRIDGE_STATE;

typedef struct _O1_DP_MODE_DESC {
    uint32_t width;
    uint32_t height;
    uint32_t hfp;
    uint32_t hsync;
    uint32_t hbp;
    uint32_t vfp;
    uint32_t vsync;
    uint32_t vbp;
    uint32_t pclk_khz;
    uint32_t fps;
    uint32_t preferred;
} O1_DP_MODE_DESC;

#define O1_DSI0_PHYS_BASE      0x00000000E8081000ULL
#define O1_DSI_MMIO_SIZE       0x1000ULL
#define O1_DSI_REG_CORE_STATUS 0x020U /* bit 16 = CRI_BUSY (verified in xring_drm.ko 0x13fcf8) */
#define O1_DSI_REG_CRI_TX_HDR  0x2C0U /* verified in xring_drm.ko 0x141ca4 */
#define O1_DSI_REG_CRI_TX_PLD  0x2C4U /* verified in xring_drm.ko 0x141bfc */
#define O1_DSI_CRI_BUSY_MASK   0x00010000U

#define O1_DEFAULT_FB_PHYS     0x000000002B819000ULL
#define O1_DEFAULT_WIDTH       1440U
#define O1_DEFAULT_HEIGHT      3200U
#define O1_DEFAULT_PITCH       (1440U * 4U)

/* dijun Xiaomi o2s_42_02_0a Single-DSI0 LTPO OLED DBV range (verified from live_fdt.dts):
 *   dsi-panel-brightness-min-level = 0x000F (15)
 *   mi,max-brightness-normal       = 0x1554 (5460, normal SDR peak; 0x3FFF is outdoor HBM overdrive)
 *   dsi-panel-backlight-command    = [39 00 00 00 00 00 03 51 hi lo] (HS mode, NO 0x6C commit) */
#define O1_DBV_MIN             0x000FU
#define O1_DBV_MAX             0x1554U
#define O1_DSI_HDR_LP_BIT      0x01000000U /* bit 24 = LPM (verified in xring_drm.ko 0x141c90) */

typedef struct _O1_DISP_MODE {
    uint32_t width;
    uint32_t height;
    uint32_t h_total;
    uint32_t v_total;
    uint32_t refresh_hz;
    uint8_t  dcs_6d_code; /* DT=0x15 HS Short Write [0x6D, code]: 0x00=120Hz, 0x0B=90Hz, 0x01=60Hz */
    uint8_t  need_8c00;   /* 1 for 60Hz: send [0x8C, 0x00] before TE latch */
    uint8_t  preferred;
    uint8_t  pad0;
    uint16_t timer_ms;
    uint16_t pad1;
    int64_t  period_100ns;
} O1_DISP_MODE;

/* Exact timing-switch codes verified from live_fdt.dts dsi_panel_o2s_42_02_0a_dsc_cmd:
 * All 3 modes share Total=1500x3300 (4,950,000 px/frame, exact multiple of 10kHz):
 *   120 Hz = 594.00 MHz (59400 * 10kHz)
 *    90 Hz = 445.50 MHz (44550 * 10kHz)
 *    60 Hz = 297.00 MHz (29700 * 10kHz) -> 0.000000 Hz EDID/VidPN mismatch! */
static const O1_DISP_MODE g_o1_modes[3] = {
    { 1440U, 3200U, 1500U, 3300U, 120U, 0x00U, 0U, 1U, 0U,  8U, 0U,  83333LL }, /* Default 120 Hz: 594.00 MHz */
    { 1440U, 3200U, 1500U, 3300U,  90U, 0x0BU, 0U, 0U, 0U, 11U, 0U, 111111LL }, /* 90 Hz:          445.50 MHz */
    { 1440U, 3200U, 1500U, 3300U,  60U, 0x01U, 1U, 0U, 0U, 16U, 0U, 166667LL }, /* 60 Hz:          297.00 MHz */
};
#define O1_NUM_MODES 3U

/* Exact XRING O1 DPU RCH0..RCH9 register base offsets (verified against O1GopDxe.c mRchOffsets[10]!).
 * CRITICAL on dijun: ABL/UEFI GOP places the framebuffer on RCH9 (0x13000), NOT 0xA000! */
static const uint32_t g_o1_rch_offsets[10] = {
    0x01000U, 0x02000U, 0x0B000U, 0x0C000U, 0x0D000U,
    0x0E000U, 0x10000U, 0x11000U, 0x12000U, 0x13000U
};

/* =========================================================================
 * Pure C Helpers (Host-Testable!)
 * ========================================================================= */

static void o1d_memzero(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = 0u;
}

static void o1d_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n >= 8u && ((((uintptr_t)d) | ((uintptr_t)s)) & 7u) == 0u) {
        *(uint64_t *)d = *(const uint64_t *)s;
        d += 8; s += 8; n -= 8;
    }
    while (n >= 4u && ((((uintptr_t)d) | ((uintptr_t)s)) & 3u) == 0u) {
        *(uint32_t *)d = *(const uint32_t *)s;
        d += 4; s += 4; n -= 4;
    }
    while (n--) *d++ = *s++;
}

static int o1d_guid_eq(const GUID *a, const GUID *b) {
    if (!a || !b) return 0;
    if (a->Data1 != b->Data1 || a->Data2 != b->Data2 || a->Data3 != b->Data3) return 0;
    for (int i = 0; i < 8; ++i) {
        if (a->Data4[i] != b->Data4[i]) return 0;
    }
    return 1;
}

/* Map Windows brightness percentage [0..100] -> jinghu OLED 14-bit DBV [0x000F..0x1FFF] */
static uint16_t o1d_brightness_pct_to_dbv(uint8_t pct) {
    if (pct > 100u) pct = 100u;
    if (pct == 0u) return O1_DBV_MIN;
    /* Perceptual gamma ~1.6 curve blended with linear floor so low brightness stays usable */
    uint32_t p = (uint32_t)pct;
    uint32_t curved = (p * p * 3u + p * 100u) / 400u; /* 0..100 */
    uint32_t dbv = O1_DBV_MIN + ((O1_DBV_MAX - O1_DBV_MIN) * curved) / 100u;
    if (dbv < O1_DBV_MIN) dbv = O1_DBV_MIN;
    if (dbv > O1_DBV_MAX) dbv = O1_DBV_MAX;
    return (uint16_t)dbv;
}

/* Map Brightness v3 calibrated millinits [2000..800000] -> jinghu OLED 14-bit DBV [0x000F..0x1FFF] */
static uint16_t o1d_millinits_to_dbv(uint32_t millinits) {
    if (millinits <= O1_NITS_MIN_MILLI) return O1_DBV_MIN;
    if (millinits >= O1_NITS_MAX_MILLI) return O1_DBV_MAX;
    uint64_t num = (uint64_t)(millinits - O1_NITS_MIN_MILLI) * (uint64_t)(O1_DBV_MAX - O1_DBV_MIN);
    uint64_t den = (uint64_t)(O1_NITS_MAX_MILLI - O1_NITS_MIN_MILLI);
    uint32_t dbv = O1_DBV_MIN + (uint32_t)(num / den);
    if (dbv < O1_DBV_MIN) dbv = O1_DBV_MIN;
    if (dbv > O1_DBV_MAX) dbv = O1_DBV_MAX;
    return (uint16_t)dbv;
}

/* Build DSI2 CRI_TX_HDR + CRI_TX_PLD for 14-bit DCS Long Write 0x39 [0x51, hi, lo] (HS mode) */
static void o1d_build_dcs_backlight_pkt(uint16_t dbv, uint32_t *hdr_out, uint32_t *pld_out) {
    uint8_t hi = (uint8_t)((dbv >> 8) & 0x3Fu);
    uint8_t lo = (uint8_t)(dbv & 0xFFu);
    /* Payload: byte0=0x51, byte1=hi, byte2=lo, byte3=0x00 */
    *pld_out = 0x51u | ((uint32_t)hi << 8) | ((uint32_t)lo << 16);
    /* Header: DT=0x39 (DCS Long Write), VC=0, WC=3, HS mode (bit24=0) */
    *hdr_out = 0x39u | (3u << 8);
}

/* Build DSI2 CRI_TX_HDR for DCS Short Write 1-param 0x15 [reg, val] in HS mode */
static uint32_t o1d_build_dcs_short1_hs(uint8_t reg, uint8_t val) {
    return 0x15u | ((uint32_t)reg << 8) | ((uint32_t)val << 16);
}

static void o1d_pack_edid_dtd(
    uint8_t d[18], uint16_t pclk_10khz,
    uint16_t h_act, uint16_t h_blk, uint16_t h_fp, uint16_t h_sw,
    uint16_t v_act, uint16_t v_blk, uint16_t v_fp, uint16_t v_sw,
    uint16_t phys_w_mm, uint16_t phys_h_mm)
{
    d[0]  = (uint8_t)(pclk_10khz & 0xFFu);
    d[1]  = (uint8_t)((pclk_10khz >> 8) & 0xFFu);
    d[2]  = (uint8_t)(h_act & 0xFFu);
    d[3]  = (uint8_t)(h_blk & 0xFFu);
    d[4]  = (uint8_t)((((h_act >> 8) & 0x0Fu) << 4) | ((h_blk >> 8) & 0x0Fu));
    d[5]  = (uint8_t)(v_act & 0xFFu);
    d[6]  = (uint8_t)(v_blk & 0xFFu);
    d[7]  = (uint8_t)((((v_act >> 8) & 0x0Fu) << 4) | ((v_blk >> 8) & 0x0Fu));
    d[8]  = (uint8_t)(h_fp & 0xFFu);
    d[9]  = (uint8_t)(h_sw & 0xFFu);
    d[10] = (uint8_t)(((v_fp & 0x0Fu) << 4) | (v_sw & 0x0Fu));
    d[11] = (uint8_t)((((h_fp >> 8) & 0x03u) << 6) | (((h_sw >> 8) & 0x03u) << 4) |
                      (((v_fp >> 4) & 0x03u) << 2) | ((v_sw >> 4) & 0x03u));
    d[12] = (uint8_t)(phys_w_mm & 0xFFu);
    d[13] = (uint8_t)(phys_h_mm & 0xFFu);
    d[14] = (uint8_t)((((phys_w_mm >> 8) & 0x0Fu) << 4) | ((phys_h_mm >> 8) & 0x0Fu));
    d[15] = 0u;
    d[16] = 0u;
    d[17] = 0x1Eu; /* Digital separate sync, +H/+V, non-interlaced */
}

static uint8_t o1d_edid_checksum(const uint8_t blk[128]) {
    uint32_t sum = 0u;
    for (int i = 0; i < 127; ++i) sum += blk[i];
    return (uint8_t)((256u - (sum & 0xFFu)) & 0xFFu);
}

/*
 * Build 256-byte Synthetic EDID 1.4 + CTA-861-G HDR10 Static Metadata Extension Block
 * for Xiaomi 15S Pro (dijun / o2s 6.73" 1440x3200 10-bit DCI-P3 / BT.2020 HDR10 LTPO OLED):
 *   Block 0 (128B): EDID 1.4 Base, XIA/0x0250, 10 bpc digital, 70x156 mm, DCI-P3 primaries,
 *                   DTD1 1440x3200@60Hz (297.00MHz), DTD2 1440x3200@90Hz (445.50MHz), Name "Xiaomi15SPro"
 *   Block 1 (128B): CTA-861-G Rev 3 with Colorimetry (BT.2020 + DCI-P3) + HDR Static Metadata (ST2084 PQ)
 *   (Native 120Hz @ 594.00MHz is injected as Preferred via DxgkDdiRecommendMonitorModes)
 */
static void o1d_build_edid_256(uint8_t edid[256]) {
    o1d_memzero(edid, 256u);

    /* ---- Block 0: EDID 1.4 Base ---- */
    uint8_t *b0 = edid;
    b0[0] = 0x00u; b0[1] = 0xFFu; b0[2] = 0xFFu; b0[3] = 0xFFu;
    b0[4] = 0xFFu; b0[5] = 0xFFu; b0[6] = 0xFFu; b0[7] = 0x00u;
    /* Mfg 'XIA' = (24<<10)|(9<<5)|1 = 0x6121 big-endian */
    b0[8] = 0x61u; b0[9] = 0x21u;
    /* Product 0x0250 (O2S), Serial 1, Week 52, Year 2026 (36) */
    b0[10] = 0x50u; b0[11] = 0x02u;
    b0[12] = 0x01u; b0[13] = 0x00u; b0[14] = 0x00u; b0[15] = 0x00u;
    b0[16] = 52u;   b0[17] = 36u;
    /* EDID v1.4 */
    b0[18] = 0x01u; b0[19] = 0x04u;
    /* Digital | 10 bpc (011 << 4 = 0x30) | DisplayPort/eDP (0x05) = 0xB5 */
    b0[20] = 0xB5u;
    /* Screen size 7 cm x 16 cm (70 mm x 156 mm from live_fdt.dts 0x2bd / 0x616) */
    b0[21] = 7u;    b0[22] = 16u;
    /* Gamma 2.20 */
    b0[23] = 120u;
    /* Features: RGB 4:4:4 + Preferred Timing Mode in DTD1 */
    b0[24] = 0x02u;

    /* DCI-P3 OLED Chromaticity (10-bit fixed-point * 1024):
     * R(0.680, 0.320)=696,328  G(0.265, 0.690)=271,707  B(0.150, 0.060)=154,61  W(0.3127, 0.3290)=320,337 */
    uint16_t rx = 696u, ry = 328u, gx = 271u, gy = 707u;
    uint16_t bx = 154u, by = 61u,  wx = 320u, wy = 337u;
    b0[25] = (uint8_t)(((rx & 3u) << 6) | ((ry & 3u) << 4) | ((gx & 3u) << 2) | (gy & 3u));
    b0[26] = (uint8_t)(((bx & 3u) << 6) | ((by & 3u) << 4) | ((wx & 3u) << 2) | (wy & 3u));
    b0[27] = (uint8_t)(rx >> 2); b0[28] = (uint8_t)(ry >> 2);
    b0[29] = (uint8_t)(gx >> 2); b0[30] = (uint8_t)(gy >> 2);
    b0[31] = (uint8_t)(bx >> 2); b0[32] = (uint8_t)(by >> 2);
    b0[33] = (uint8_t)(wx >> 2); b0[34] = (uint8_t)(wy >> 2);

    /* Standard timings unused (0x01, 0x01) */
    for (int i = 38; i < 54; ++i) b0[i] = 0x01u;

    /* DTD1: 1440x3200 @ 60 Hz (Total 1500x3300, Pclk 297.00 MHz = 29700 * 10kHz, exact 60.000000 Hz) */
    o1d_pack_edid_dtd(&b0[54], 29700u, 1440u, 60u, 20u, 20u, 3200u, 100u, 64u, 4u, 70u, 156u);
    /* DTD2: 1440x3200 @ 90 Hz (Total 1500x3300, Pclk 445.50 MHz = 44550 * 10kHz, exact 90.000000 Hz) */
    o1d_pack_edid_dtd(&b0[72], 44550u, 1440u, 60u, 20u, 20u, 3200u, 100u, 64u, 4u, 70u, 156u);

    /* Descriptor 3: Monitor Name (0xFC) "Xiaomi15SPro" */
    b0[90] = 0u; b0[91] = 0u; b0[92] = 0u; b0[93] = 0xFCu; b0[94] = 0u;
    static const char kMonName[13] = "Xiaomi15SPro\n";
    for (int i = 0; i < 13; ++i) b0[95 + i] = (uint8_t)kMonName[i];

    /* Descriptor 4: Alphanumeric Text (0xFE) "XRING O1 OLED" */
    b0[108] = 0u; b0[109] = 0u; b0[110] = 0u; b0[111] = 0xFEu; b0[112] = 0u;
    static const char kMonStr[13] = "XRING O1 OLED";
    for (int i = 0; i < 13; ++i) b0[113 + i] = (uint8_t)kMonStr[i];

    b0[126] = 1u; /* 1 CTA-861-G Extension Block */
    b0[127] = o1d_edid_checksum(b0);

    /* ---- Block 1: CTA-861-G Extension Block (BT.2020/DCI-P3 + HDR10 ST2084 PQ) ---- */
    uint8_t *b1 = edid + 128;
    b1[0] = 0x02u; /* CTA-861 Tag */
    b1[1] = 0x03u; /* Rev 3 */
    b1[2] = 15u;   /* DTD offset = 4 + 4 (Colorimetry) + 7 (HDR Static Metadata) */
    b1[3] = 0x00u; /* Digital RGB only */

    /* Colorimetry Data Block (Extended Tag 0x05, len=3): BT2020_RGB | BT2020_YCC | DCI-P3 */
    b1[4] = 0xE3u;
    b1[5] = 0x05u;
    b1[6] = 0xC0u; /* BT2020_RGB (bit7) | BT2020_YCC (bit6) */
    b1[7] = 0x80u; /* DCI-P3 (bit7) */

    /* HDR Static Metadata Data Block (Extended Tag 0x06, len=6):
     * EOTF = 0x07 (SDR | HDR Gamma | SMPTE ST 2084 PQ)
     * Static Metadata Descriptor = 0x01 (Type 1)
     * MaxLuminance = 0x7A (~800 nits), MaxFALL = 0x68 (~450 nits), MinLuminance = 0x0A (~0.005 nits) */
    b1[8]  = 0xE6u;
    b1[9]  = 0x06u;
    b1[10] = 0x07u;
    b1[11] = 0x01u;
    b1[12] = 0x7Au;
    b1[13] = 0x68u;
    b1[14] = 0x0Au;

    b1[127] = o1d_edid_checksum(b1);
}

static uint32_t o1d_find_mode_index(uint32_t hz) {
    for (uint32_t i = 0; i < O1_NUM_MODES; ++i) {
        if (g_o1_modes[i].refresh_hz == hz) return i;
    }
    return 0u; /* Default 120 Hz */
}

static void o1d_fill_signal_info(D3DKMDT_VIDEO_SIGNAL_INFO *vsi, const O1_DISP_MODE *m, uint32_t w, uint32_t h) {
    uint32_t ht = (m->h_total >= w) ? m->h_total : w;
    uint32_t vt = (m->v_total >= h) ? m->v_total : h;
    vsi->VideoStandard = D3DKMDT_VSS_OTHER;
    vsi->TotalSize.cx = ht;
    vsi->TotalSize.cy = vt;
    vsi->ActiveSize.cx = w;
    vsi->ActiveSize.cy = h;
    vsi->VSyncFreq.Numerator = m->refresh_hz;
    vsi->VSyncFreq.Denominator = 1U;
    vsi->HSyncFreq.Numerator = vt * m->refresh_hz;
    vsi->HSyncFreq.Denominator = 1U;
    vsi->PixelRate = (SIZE_T)ht * (SIZE_T)vt * (SIZE_T)m->refresh_hz;
    vsi->AdditionalSignalInfo = D3DDDI_VSSLO_PROGRESSIVE;
}

static uint32_t o1d_gcd32(uint32_t a, uint32_t b) {
    while (b != 0U) {
        uint32_t t = a % b;
        a = b;
        b = t;
    }
    return a ? a : 1U;
}

static void o1d_fill_dp_signal_info(
    D3DKMDT_VIDEO_SIGNAL_INFO *vsi,
    uint32_t w, uint32_t h,
    uint32_t hfp, uint32_t hsync, uint32_t hbp,
    uint32_t vfp, uint32_t vsync, uint32_t vbp,
    uint32_t pclk_khz, uint32_t fps)
{
    if (w == 0U) w = 1920U;
    if (h == 0U) h = 1080U;
    if (fps == 0U) fps = 60U;
    uint32_t ht = w + hfp + hsync + hbp;
    uint32_t vt = h + vfp + vsync + vbp;
    if (ht <= w) ht = w + 280U;
    if (vt <= h) vt = h + 45U;
    SIZE_T pr = (pclk_khz > 0U) ? ((SIZE_T)pclk_khz * 1000ULL) : ((SIZE_T)ht * (SIZE_T)vt * (SIZE_T)fps);
    vsi->VideoStandard = D3DKMDT_VSS_OTHER;
    vsi->TotalSize.cx = ht;
    vsi->TotalSize.cy = vt;
    vsi->ActiveSize.cx = w;
    vsi->ActiveSize.cy = h;
    if (pclk_khz > 0U && pr <= 0xFFFFFFFFULL && ((uint64_t)ht * (uint64_t)vt) <= 0xFFFFFFFFULL) {
        uint32_t p32  = (uint32_t)pr;
        uint32_t fpix = ht * vt;
        uint32_t g1   = o1d_gcd32(p32, fpix);
        uint32_t g2   = o1d_gcd32(p32, ht);
        vsi->VSyncFreq.Numerator   = p32 / g1;
        vsi->VSyncFreq.Denominator = fpix / g1;
        vsi->HSyncFreq.Numerator   = p32 / g2;
        vsi->HSyncFreq.Denominator = ht / g2;
    } else {
        vsi->VSyncFreq.Numerator   = fps;
        vsi->VSyncFreq.Denominator = 1U;
        vsi->HSyncFreq.Numerator   = vt * fps;
        vsi->HSyncFreq.Denominator = 1U;
    }
    vsi->PixelRate = pr;
    vsi->AdditionalSignalInfo = D3DDDI_VSSLO_PROGRESSIVE;
}

/* Exact stock dp_hw_tmg_adjust_h_blank() from dp_hw_tmg_ops.c (min hfp=9, hsa=4, hbp=4) */
static void o1d_dp_tmg_adjust_h_blank(uint32_t *hfp_io, uint32_t *hsa_io, uint32_t *hbp_io) {
    int32_t hfp_c = (int32_t)(*hfp_io) - 9;
    int32_t hsa_c = (int32_t)(*hsa_io) - 4;
    int32_t hbp_c = (int32_t)(*hbp_io) - 4;
    int32_t comp = 0;
    if (hfp_c < 0) { comp += -hfp_c; hfp_c = 0; }
    if (hsa_c < 0) { comp += -hsa_c; hsa_c = 0; }
    if (hbp_c < 0) { comp += -hbp_c; hbp_c = 0; }
    if (comp == 0) return;
    if (hfp_c > 0 && comp > 0) { int32_t d = (hfp_c < comp) ? hfp_c : comp; hfp_c -= d; comp -= d; }
    if (hbp_c > 0 && comp > 0) { int32_t d = (hbp_c < comp) ? hbp_c : comp; hbp_c -= d; comp -= d; }
    if (hsa_c > 0 && comp > 0) { int32_t d = (hsa_c < comp) ? hsa_c : comp; hsa_c -= d; comp -= d; }
    *hfp_io = (uint32_t)(9 + hfp_c);
    *hsa_io = (uint32_t)(4 + hsa_c);
    *hbp_io = (uint32_t)(4 + hbp_c);
}

static int o1d_dp_parse_dtd_18(const uint8_t d[18], O1_DP_MODE_DESC *m) {
    uint32_t pclk10k = (uint32_t)d[0] | ((uint32_t)d[1] << 8);
    if (pclk10k == 0U) return 0;
    if (d[17] & 0x80U) return 0; /* Reject interlaced */
    uint32_t hact   = (uint32_t)d[2] | (((uint32_t)(d[4] >> 4)) << 8);
    uint32_t hblank = (uint32_t)d[3] | (((uint32_t)(d[4] & 0x0FU)) << 8);
    uint32_t vact   = (uint32_t)d[5] | (((uint32_t)(d[7] >> 4)) << 8);
    uint32_t vblank = (uint32_t)d[6] | (((uint32_t)(d[7] & 0x0FU)) << 8);
    uint32_t hfp    = (uint32_t)d[8] | (((uint32_t)((d[11] >> 6) & 0x03U)) << 8);
    uint32_t hsync  = (uint32_t)d[9] | (((uint32_t)((d[11] >> 4) & 0x03U)) << 8);
    uint32_t vfp    = (uint32_t)((d[10] >> 4) & 0x0FU) | (((uint32_t)((d[11] >> 2) & 0x03U)) << 4);
    uint32_t vsync  = (uint32_t)(d[10] & 0x0FU) | (((uint32_t)(d[11] & 0x03U)) << 4);
    if (hact < 640U || vact < 480U || hblank < (hfp + hsync + 4U) || vblank < (vfp + vsync + 2U)) return 0;
    o1d_memzero(m, sizeof(*m));
    m->width    = hact;
    m->height   = vact;
    m->hfp      = hfp;
    m->hsync    = hsync;
    m->hbp      = hblank - hfp - hsync;
    m->vfp      = vfp;
    m->vsync    = vsync;
    m->vbp      = vblank - vfp - vsync;
    m->pclk_khz = pclk10k * 10U;
    uint64_t fpix = (uint64_t)(hact + hblank) * (uint64_t)(vact + vblank);
    m->fps = fpix ? (uint32_t)((((uint64_t)m->pclk_khz * 1000ULL) + (fpix / 2ULL)) / fpix) : 60U;
    return 1;
}

static void o1d_dp_add_mode_unique(
    O1_DP_MODE_DESC *modes, uint32_t *cnt, uint32_t max_cnt,
    uint32_t max_w, uint32_t max_h, uint32_t max_pclk_khz, const O1_DP_MODE_DESC *cand)
{
    if (!modes || !cnt || !cand || *cnt >= max_cnt) return;
    uint32_t hblank = cand->hfp + cand->hsync + cand->hbp;
    uint32_t vblank = cand->vfp + cand->vsync + cand->vbp;
    if (cand->width < 640U || cand->width > max_w || cand->height < 480U || cand->height > max_h) return;
    if (hblank < 17U || vblank < 4U) return;
    if (cand->pclk_khz < 25000U || (max_pclk_khz > 0U && cand->pclk_khz > max_pclk_khz)) return;
    if (cand->fps < 24U || cand->fps > 360U) return;
    for (uint32_t i = 0U; i < *cnt; ++i) {
        if (modes[i].width == cand->width && modes[i].height == cand->height) {
            uint32_t diff = (modes[i].fps > cand->fps) ? (modes[i].fps - cand->fps) : (cand->fps - modes[i].fps);
            if (diff <= 1U) return; /* Deduplicate identical mode (e.g. 269/270 or 59/60) */
        }
    }
    modes[*cnt] = *cand;
    if (*cnt > 0U) modes[*cnt].preferred = 0U;
    (*cnt)++;
}

static uint32_t o1d_dp_parse_edid_modes(
    const uint8_t *edid, uint32_t edid_len,
    uint32_t max_w, uint32_t max_h, uint32_t max_pclk_khz,
    O1_DP_MODE_DESC *out, uint32_t max_out)
{
    uint32_t cnt = 0U;
    if (edid && edid_len >= 128U && edid[0] == 0x00U && edid[1] == 0xFFU) {
        /* 1. Block 0 DTDs (offsets 54, 72, 90, 108) */
        for (uint32_t d = 0U; d < 4U; ++d) {
            O1_DP_MODE_DESC m;
            if (o1d_dp_parse_dtd_18(edid + 54U + d * 18U, &m)) {
                m.preferred = (cnt == 0U) ? 1U : 0U;
                o1d_dp_add_mode_unique(out, &cnt, max_out, max_w, max_h, max_pclk_khz, &m);
            }
        }
        /* 2. Extension blocks (CTA-861 0x02 & DisplayID 0x70) */
        uint32_t nblk = edid_len / 128U;
        for (uint32_t b = 1U; b < nblk; ++b) {
            const uint8_t *blk = edid + b * 128U;
            if (blk[0] == 0x02U) {
                /* CTA-861 DTDs starting at blk[2] */
                uint32_t dtd_off = blk[2];
                if (dtd_off >= 4U && dtd_off <= 109U) {
                    for (uint32_t pos = dtd_off; pos + 18U <= 127U; pos += 18U) {
                        O1_DP_MODE_DESC m;
                        if (o1d_dp_parse_dtd_18(blk + pos, &m)) {
                            m.preferred = (cnt == 0U) ? 1U : 0U;
                            o1d_dp_add_mode_unique(out, &cnt, max_out, max_w, max_h, max_pclk_khz, &m);
                        }
                    }
                }
                /* CTA-861 Video Data Block (tag=2) for standard 1080p120 (VIC 63) / 1080p60 (VIC 16) */
                uint32_t pos = 4U;
                uint32_t end = (dtd_off >= 4U && dtd_off <= 127U) ? dtd_off : 4U;
                while (pos < end) {
                    uint8_t hdr = blk[pos];
                    uint32_t tag = (hdr >> 5) & 0x07U;
                    uint32_t len = hdr & 0x1FU;
                    if (pos + 1U + len > end) break;
                    if (tag == 2U) {
                        for (uint32_t k = 0U; k < len; ++k) {
                            uint8_t vic = blk[pos + 1U + k] & 0x7FU;
                            if (vic == 63U) { /* 1920x1080 @ 120Hz CTA-861 */
                                O1_DP_MODE_DESC m = { 1920U, 1080U, 88U, 44U, 148U, 4U, 5U, 36U, 297000U, 120U, 0U };
                                o1d_dp_add_mode_unique(out, &cnt, max_out, max_w, max_h, max_pclk_khz, &m);
                            } else if (vic == 16U) { /* 1920x1080 @ 60Hz CTA-861 */
                                O1_DP_MODE_DESC m = { 1920U, 1080U, 88U, 44U, 148U, 4U, 5U, 36U, 148500U, 60U, 0U };
                                o1d_dp_add_mode_unique(out, &cnt, max_out, max_w, max_h, max_pclk_khz, &m);
                            }
                        }
                    }
                    pos += 1U + len;
                }
            } else if (blk[0] == 0x70U) {
                /* DisplayID 1.3 (tag 0x03 Type I, 10kHz) / 2.0 (tag 0x22 Type VII, 1kHz) detailed timings */
                uint32_t sec_len = blk[2];
                uint32_t end = 5U + sec_len;
                if (end > 126U) end = 126U;
                uint32_t pos = 5U;
                while (pos + 3U <= end) {
                    uint8_t dtag = blk[pos];
                    uint32_t dlen = blk[pos + 2U];
                    if (pos + 3U + dlen > end) break;
                    if (dtag == 0x03U || dtag == 0x22U) {
                        for (uint32_t t = 0U; t + 20U <= dlen; t += 20U) {
                            const uint8_t *p = blk + pos + 3U + t;
                            if (p[3] & 0x10U) continue; /* Reject interlaced */
                            uint32_t raw_pclk = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
                            uint32_t pclk_khz = (dtag == 0x03U) ? ((raw_pclk + 1U) * 10U) : (raw_pclk + 1U);
                            uint32_t hact  = ((uint32_t)p[4]  | ((uint32_t)p[5]  << 8)) + 1U;
                            uint32_t hbl   = ((uint32_t)p[6]  | ((uint32_t)p[7]  << 8)) + 1U;
                            uint32_t hfp   = ((uint32_t)p[8]  | (((uint32_t)(p[9] & 0x7FU)) << 8)) + 1U;
                            uint32_t hsw   = ((uint32_t)p[10] | ((uint32_t)p[11] << 8)) + 1U;
                            uint32_t vact  = ((uint32_t)p[12] | ((uint32_t)p[13] << 8)) + 1U;
                            uint32_t vbl   = ((uint32_t)p[14] | ((uint32_t)p[15] << 8)) + 1U;
                            uint32_t vfp   = ((uint32_t)p[16] | (((uint32_t)(p[17] & 0x7FU)) << 8)) + 1U;
                            uint32_t vsw   = ((uint32_t)p[18] | ((uint32_t)p[19] << 8)) + 1U;
                            if (hbl >= hfp + hsw + 4U && vbl >= vfp + vsw + 2U) {
                                O1_DP_MODE_DESC m;
                                o1d_memzero(&m, sizeof(m));
                                m.width = hact; m.height = vact;
                                m.hfp = hfp; m.hsync = hsw; m.hbp = hbl - hfp - hsw;
                                m.vfp = vfp; m.vsync = vsw; m.vbp = vbl - vfp - vsw;
                                m.pclk_khz = pclk_khz;
                                uint64_t fpix = (uint64_t)(hact + hbl) * (uint64_t)(vact + vbl);
                                m.fps = fpix ? (uint32_t)((((uint64_t)pclk_khz * 1000ULL) + (fpix / 2ULL)) / fpix) : 60U;
                                m.preferred = (cnt == 0U || (p[3] & 0x80U)) ? 1U : 0U;
                                o1d_dp_add_mode_unique(out, &cnt, max_out, max_w, max_h, max_pclk_khz, &m);
                            }
                        }
                    }
                    pos += 3U + dlen;
                }
            }
        }
    }
    /* Always guarantee standard 1920x1080@60Hz as safe fallback mode */
    {
        O1_DP_MODE_DESC def60 = { 1920U, 1080U, 88U, 44U, 148U, 4U, 5U, 36U, 148500U, 60U, (cnt == 0U) ? 1U : 0U };
        o1d_dp_add_mode_unique(out, &cnt, max_out, max_w, max_h, max_pclk_khz, &def60);
    }
    return cnt;
}

static uint32_t o1d_calc_dp_obuf_urgent(uint32_t width, uint32_t vtotal, uint32_t fps) {
    /* Exact dpu_flow_ctrl.c formula: 60us * fps * vtotal * 24bpp * width / 1e6 / 240 */
    uint64_t u = (60ULL * (uint64_t)fps * (uint64_t)vtotal * 24ULL * (uint64_t)width) / (1000000ULL * 240ULL);
    if (u < 64ULL) u = 64ULL;
    if (u > 0x1FFFULL) u = 0x1FFFULL;
    return (uint32_t)u;
}

static void o1d_build_dp_fallback_edid_128(uint8_t edid[128]) {
    o1d_memzero(edid, 128u);
    edid[0] = 0x00u; edid[1] = 0xFFu; edid[2] = 0xFFu; edid[3] = 0xFFu;
    edid[4] = 0xFFu; edid[5] = 0xFFu; edid[6] = 0xFFu; edid[7] = 0x00u;
    edid[8] = 0x61u; edid[9] = 0x21u; /* 'XIA' */
    edid[10] = 0x01u; edid[11] = 0xD1u;
    edid[16] = 52u; edid[17] = 36u;
    edid[18] = 0x01u; edid[19] = 0x04u;
    edid[20] = 0xA5u; /* Digital 8bpc DP */
    edid[21] = 53u; edid[22] = 30u;
    edid[23] = 120u; edid[24] = 0x02u;
    for (int i = 38; i < 54; ++i) edid[i] = 0x01u;
    o1d_pack_edid_dtd(&edid[54], 14850u, 1920u, 280u, 88u, 44u, 1080u, 45u, 4u, 5u, 527u, 296u);
    edid[72] = 0u; edid[73] = 0u; edid[74] = 0u; edid[75] = 0xFCu; edid[76] = 0u;
    static const char kDpName[13] = "XRING O1 DP \n";
    for (int i = 0; i < 13; ++i) edid[77 + i] = (uint8_t)kDpName[i];
    edid[126] = 0u;
    edid[127] = o1d_edid_checksum(edid);
}

static void o1d_fill_colorimetry(DXGK_COLORIMETRY *c) {
    o1d_memzero(c, sizeof(*c));
    /* Xiaomi Pad 7 Ultra DCI-P3 / BT.2020 HDR10 OLED (10-bit CIE 1931 [1..1023], verified vs dxgkrnl 0x14005d518) */
    c->RedPoint.cx   = 696U; c->RedPoint.cy   = 328U; /* (0.680, 0.320) */
    c->GreenPoint.cx = 271U; c->GreenPoint.cy = 707U; /* (0.265, 0.690) */
    c->BluePoint.cx  = 154U; c->BluePoint.cy  =  61U; /* (0.150, 0.060) */
    c->WhitePoint.cx = 320U; c->WhitePoint.cy = 337U; /* D65 (0.3127, 0.3290) */
    /* Luminance in 0.0001 nits (verified vs dxgkrnl 0x140208924): 0.05..800 nits peak, 600 nits full-frame */
    c->MinLuminance          = 500U;
    c->MaxLuminance          = 8000000U;
    c->MaxFullFrameLuminance = 6000000U;
    c->FormatBitDepths       = D3DKMDT_WIRE_RGB_BPC8 | D3DKMDT_WIRE_RGB_BPC10; /* 0x18 (bits[1:0]=0) */
    c->StandardColorimetryFlags = DXGK_COLORIMETRY_FLAG_BT2020RGB | DXGK_COLORIMETRY_FLAG_ST2084; /* 0x06 (< 8) */
}

static void o1d_fill_integrated_display_out2(DXGK_QUERYINTEGRATEDDISPLAYOUT2 *out, uint32_t w, uint32_t h) {
    o1d_memzero(out, sizeof(*out));
    out->Flags = 0U;
    o1d_fill_signal_info(&out->NativeTiming, &g_o1_modes[0], w, h); /* 3200x2136 @ 120 Hz */
    /* Verified vs dxgkrnl 0x140208c2c, 0x140260f7c..0x140261168, 0x140379d60:
     * WideColorSpace | HighColorSpace (required for HDR10) | DynamicColorSpace | DynamicBpc | DynamicColorFmt */
    out->LinkCapabilities = DXGK_MONITORLINKINFO_CAP_WIDECOLORSPACE |
                            DXGK_MONITORLINKINFO_CAP_HIGHCOLORSPACE |
                            DXGK_MONITORLINKINFO_CAP_DYNAMICCOLORSPACE |
                            DXGK_MONITORLINKINFO_CAP_DYNAMICBPC |
                            DXGK_MONITORLINKINFO_CAP_DYNAMICCOLORFMT;
    o1d_fill_colorimetry(&out->Colorimetry);
    out->NativeOrientation = (UCHAR)D3DKMDT_VPPR_IDENTITY; /* 1 (valid 1..4) */
    out->DisplayTechnology = DXGK_DISPLAY_TECH_OLED;       /* 3 (valid 1..5) */
    out->BuiltInPanelIndex = 0U;                           /* 0 (valid 0..16) */
    out->DescriptorType    = DXGK_DISPLAY_DESCRIPTOR_TYPE_EDID; /* 1 = EDID */
    out->DitheringSupport  = 0U;
}

/* Safe clipped dirty-rect copy (32bpp ARGB/XRGB, Identity rotation fast path) */
static void o1d_blit_rect_32bpp(
    uint8_t *dst_fb, uint32_t dst_pitch, uint32_t fb_w, uint32_t fb_h,
    const uint8_t *src_buf, int32_t src_pitch,
    int32_t left, int32_t top, int32_t right, int32_t bottom,
    int32_t src_dx, int32_t src_dy)
{
    if (!dst_fb || !src_buf || dst_pitch == 0u || src_pitch == 0) return;
    if (left < 0) left = 0;
    if (top < 0) top = 0;
    if (right > (int32_t)fb_w) right = (int32_t)fb_w;
    if (bottom > (int32_t)fb_h) bottom = (int32_t)fb_h;
    if (left >= right || top >= bottom) return;

    uint32_t copy_bytes = (uint32_t)(right - left) * 4u;
    for (int32_t y = top; y < bottom; ++y) {
        int32_t sy = y + src_dy;
        int32_t sx = left + src_dx;
        if (sy < 0 || sy >= (int32_t)fb_h || sx < 0 || sx + (right - left) > (int32_t)fb_w) continue;
        uint8_t *d = dst_fb + (size_t)y * (size_t)dst_pitch + (size_t)left * 4u;
        const uint8_t *s = src_buf + (intptr_t)sy * (intptr_t)src_pitch + (size_t)sx * 4u;
        o1d_memcpy(d, s, copy_bytes);
    }
}

/* Pure-integer 10-bit HDR (A2B10G10R10 / A2R10G10B10) -> X8R8G8B8 framebuffer blit (0 SIMD) */
static void o1d_blit_rect_10bit_to_x8r8g8b8(
    uint8_t *dst_fb, uint32_t dst_pitch, uint32_t fb_w, uint32_t fb_h,
    const uint8_t *src_buf, int32_t src_pitch,
    int32_t left, int32_t top, int32_t right, int32_t bottom,
    uint32_t src_fmt)
{
    if (!dst_fb || !src_buf || dst_pitch == 0u || src_pitch == 0) return;
    if (left < 0) left = 0;
    if (top < 0) top = 0;
    if (right > (int32_t)fb_w) right = (int32_t)fb_w;
    if (bottom > (int32_t)fb_h) bottom = (int32_t)fb_h;
    if (left >= right || top >= bottom) return;

    int is_argb10 = (src_fmt == D3DDDIFMT_A2R10G10B10);
    for (int32_t y = top; y < bottom; ++y) {
        uint32_t *d = (uint32_t *)(dst_fb + (size_t)y * (size_t)dst_pitch + (size_t)left * 4u);
        const uint32_t *s = (const uint32_t *)(src_buf + (intptr_t)y * (intptr_t)src_pitch + (size_t)left * 4u);
        int32_t n = right - left;
        if (is_argb10) {
            for (int32_t x = 0; x < n; ++x) {
                uint32_t p = s[x];
                uint32_t r = (p >> 22) & 0xFFu;
                uint32_t g = (p >> 12) & 0xFFu;
                uint32_t b = (p >> 2)  & 0xFFu;
                d[x] = 0xFF000000U | (r << 16) | (g << 8) | b;
            }
        } else {
            /* D3DDDIFMT_A2B10G10R10: R=[9:0], G=[19:10], B=[29:20], A=[31:30] */
            for (int32_t x = 0; x < n; ++x) {
                uint32_t p = s[x];
                uint32_t r = (p >> 2)  & 0xFFu;
                uint32_t g = (p >> 12) & 0xFFu;
                uint32_t b = (p >> 22) & 0xFFu;
                d[x] = 0xFF000000U | (r << 16) | (g << 8) | b;
            }
        }
    }
}

/* Direct-register mode CTL_TOP+0x34 (0x003F4) RDMA/PREPQ/CMPS CFG_RDY mask (O1GopDxe.c:370) */
static inline uint32_t o1d_calc_ctl_cfg_rdy_mask(uint32_t rch_id, uint32_t cmps_id) {
    if (rch_id >= 10U || cmps_id >= 3U) return 0U;
    return (1U << rch_id) | (1U << (10U + rch_id)) | (1U << (20U + cmps_id));
}

/* =========================================================================
 * Windows Kernel Imports & Implementation (Excluded under O1DISP_HOST_TEST)
 * ========================================================================= */
#ifndef O1DISP_HOST_TEST

__declspec(dllimport) PVOID    ExAllocatePool2(ULONGLONG Flags, SIZE_T NumberOfBytes, ULONG Tag);
__declspec(dllimport) void     ExFreePoolWithTag(PVOID P, ULONG Tag);
__declspec(dllimport) PVOID    MmMapIoSpace(ULONGLONG PhysicalAddress, SIZE_T NumberOfBytes, int CacheType);
__declspec(dllimport) void     MmUnmapIoSpace(PVOID BaseAddress, SIZE_T NumberOfBytes);
__declspec(dllimport) PVOID    MmAllocateContiguousMemorySpecifyCache(SIZE_T NumberOfBytes, LARGE_INTEGER LowestAcceptableAddress, LARGE_INTEGER HighestAcceptableAddress, LARGE_INTEGER BoundaryAddressMultiple, int CacheType);
__declspec(dllimport) void     MmFreeContiguousMemory(PVOID BaseAddress);
__declspec(dllimport) LARGE_INTEGER MmGetPhysicalAddress(PVOID BaseAddress);
__declspec(dllimport) NTSTATUS PsCreateSystemThread(HANDLE *ThreadHandle, ULONG DesiredAccess, OBJECT_ATTRIBUTES *ObjectAttributes, HANDLE ProcessHandle, PVOID ClientId, void (*StartRoutine)(PVOID), PVOID StartContext);
__declspec(dllimport) NTSTATUS PsTerminateSystemThread(NTSTATUS ExitStatus);
__declspec(dllimport) NTSTATUS ObReferenceObjectByHandle(HANDLE Handle, ULONG DesiredAccess, PVOID ObjectType, char AccessMode, PVOID *Object, PVOID HandleInformation);
__declspec(dllimport) void     RtlInitUnicodeString(PUNICODE_STRING DestinationString, const WCHAR *SourceString);
__declspec(dllimport) NTSTATUS ZwLoadDriver(PUNICODE_STRING DriverServiceName);
__declspec(dllimport) NTSTATUS IoGetDeviceObjectPointer(PUNICODE_STRING ObjectName, ULONG DesiredAccess, PVOID *FileObject, PVOID *DeviceObject);
__declspec(dllimport) PVOID    IoBuildDeviceIoControlRequest(ULONG IoControlCode, PVOID DeviceObject, PVOID InputBuffer, ULONG InputBufferLength, PVOID OutputBuffer, ULONG OutputBufferLength, BOOLEAN InternalDeviceIoControl, PVOID Event, IO_STATUS_BLOCK *IoStatusBlock);
__declspec(dllimport) NTSTATUS IofCallDriver(PVOID DeviceObject, PVOID Irp);
__declspec(dllimport) void     ObDereferenceObject(PVOID Object);
__declspec(dllimport) void     KeInitializeEvent(PVOID Event, int Type, BOOLEAN State);
__declspec(dllimport) NTSTATUS KeWaitForSingleObject(PVOID Object, int WaitReason, char WaitMode, BOOLEAN Alertable, LARGE_INTEGER *Timeout);
__declspec(dllimport) NTSTATUS KeDelayExecutionThread(char WaitMode, BOOLEAN Alertable, LARGE_INTEGER *Interval);
__declspec(dllimport) void     KeStallExecutionProcessor(ULONG MicroSeconds);
__declspec(dllimport) PVOID    ExAllocateTimer(PVOID Callback, PVOID CallbackContext, ULONG Attributes);
__declspec(dllimport) BOOLEAN  ExSetTimer(PVOID Timer, LONGLONG DueTime, LONGLONG Period, PVOID Parameters);
__declspec(dllimport) BOOLEAN  ExDeleteTimer(PVOID Timer, BOOLEAN Cancel, BOOLEAN Wait, PVOID Parameters);
__declspec(dllimport) LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *PerformanceFrequency);
__declspec(dllimport) void     KeInitializeTimer(PVOID Timer);
__declspec(dllimport) void     KeInitializeDpc(PVOID Dpc, PVOID DeferredRoutine, PVOID DeferredContext);
__declspec(dllimport) BOOLEAN  KeSetTimerEx(PVOID Timer, LONGLONG DueTime, LONG Period, PVOID Dpc);
__declspec(dllimport) BOOLEAN  KeCancelTimer(PVOID Timer);
__declspec(dllimport) NTSTATUS ZwCreateFile(HANDLE *FileHandle, ULONG DesiredAccess, OBJECT_ATTRIBUTES *ObjectAttributes, IO_STATUS_BLOCK *IoStatusBlock, LARGE_INTEGER *AllocationSize, ULONG FileAttributes, ULONG ShareAccess, ULONG CreateDisposition, ULONG CreateOptions, PVOID EaBuffer, ULONG EaLength);
__declspec(dllimport) NTSTATUS ZwWriteFile(HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext, IO_STATUS_BLOCK *IoStatusBlock, PVOID Buffer, ULONG Length, LARGE_INTEGER *ByteOffset, ULONG *Key);
__declspec(dllimport) NTSTATUS ZwClose(HANDLE Handle);

static const GUID GUID_DEVINTERFACE_BRIGHTNESS_V1 = {
    0xFDE5BBA4U, 0xB3F9U, 0x46FBU, { 0xBD, 0xAA, 0x07, 0x28, 0xCE, 0x31, 0x00, 0xB4 }
};
static const GUID GUID_DEVINTERFACE_BRIGHTNESS_V2 = {
    0x148A3C98U, 0x0ECDU, 0x465AU, { 0xB6, 0x34, 0xB0, 0x5F, 0x19, 0x5F, 0x77, 0x39 }
};
static const GUID GUID_DEVINTERFACE_BRIGHTNESS_V3 = {
    0x197A4A6EU, 0x0391U, 0x4322U, { 0x96, 0xEA, 0xC2, 0x76, 0x0F, 0x88, 0x1D, 0x3A }
};

#define O1D_LOG_CAP 16384U

typedef struct _O1DISP_ADAPTER {
    PVOID              PhysicalDeviceObject;
    DXGKRNL_INTERFACE  DxgkIf;
    DXGK_START_INFO    StartInfo;
    BOOLEAN            Started;
    BOOLEAN            Visible;
    UCHAR              BrightnessPct;
    UCHAR              CurrentModeIdx;
    ULONG              BrightnessMillinits;
    ULONG              ActivePixelFormat;

    DXGK_DISPLAY_INFORMATION DispInfo;
    volatile uint8_t  *DpuMmio;
    volatile uint8_t  *Media1CrgMmio;
    volatile uint8_t  *Dsi0Mmio;
    volatile uint8_t  *Dsi1Mmio;
    uint8_t           *FbVa;
    SIZE_T             FbSize;

    ULONG              Dsi0StatusInit;
    ULONG              Dsi1StatusInit;
    ULONG              AcqPostStatus;
    ULONG              PresentCount;
    ULONG              CommitCount;
    ULONG              BrightSetCount;
    ULONG              QaiCount;
    ULONG              QiCount;
    ULONG              DescCount;
    ULONG              SuppCount;
    ULONG              CofuncCount;
    ULONG              VisCount;
    ULONG              HwCapCount;
    ULONG              CtrlIntCount;
    ULONG              TimerTicks;
    ULONG              VSyncTicks;
    ULONG              Rotation; /* 1=Identity, 2=90, 3=180, 4=270 */
    volatile ULONG     VSyncEnabled;
    LARGE_INTEGER      QpcFreq;
    uint8_t            Edid[256];

    PVOID              VSyncTimer;
    __attribute__((aligned(16))) uint8_t RefreshTimer[128];
    __attribute__((aligned(16))) uint8_t RefreshDpc[128];
    BOOLEAN            TimerActive;

    /* External DisplayPort (Target 1 / Source 1) DPU Pipe 1 + o1dp Bridge State */
    volatile ULONG     DpConnected;
    volatile ULONG     DpVisible;
    volatile ULONG     DpDpuActive;
    uint32_t           DpBridgeSeq;
    uint32_t           DpActiveSeq;
    uint32_t           DpWidth;
    uint32_t           DpHeight;
    uint32_t           DpPitch;
    uint32_t           DpHfp;
    uint32_t           DpHsync;
    uint32_t           DpHbp;
    uint32_t           DpVfp;
    uint32_t           DpVsync;
    uint32_t           DpVbp;
    uint32_t           DpPclkKhz;
    uint32_t           DpFps;
    uint32_t           DpBpc;
    uint32_t           DpMaxPclkKhz;
    uint32_t           DpFbMaxW;
    uint32_t           DpFbMaxH;
    uint32_t           DpModeCount;
    uint32_t           DpActiveModeIdx;
    O1_DP_MODE_DESC    DpModes[O1_DP_MAX_MODES];
    uint32_t           DpEdidLen;
    uint8_t            DpEdid[O1_DP_EDID_MAX_BYTES];
    uint8_t           *DpFbVa;
    uint64_t           DpFbPhys;
    SIZE_T             DpFbSize;
    uint32_t           DpPresentCount;
    uint32_t           Dsi0OrigObuf;
    uint32_t           Dsi0ObufShrunk;
    volatile LONG      DpThreadStop;
    PVOID              DpThreadObj;

    uint32_t           LogLen;
    char               LogBuf[O1D_LOG_CAP];
} O1DISP_ADAPTER;

/* ---------- Simple Buffered Logger (\SystemRoot\O1Drivers\o1disp.log) ---------- */

static void o1d_log_char(O1DISP_ADAPTER *a, char c) {
    if (!a || a->LogLen + 1u >= O1D_LOG_CAP) return;
    a->LogBuf[a->LogLen++] = c;
}

static void o1d_log_str(O1DISP_ADAPTER *a, const char *s) {
    if (!a || !s) return;
    while (*s) o1d_log_char(a, *s++);
}

static void o1d_log_hex(O1DISP_ADAPTER *a, uint64_t v, unsigned digits) {
    static const char hx[] = "0123456789abcdef";
    for (int i = (int)digits - 1; i >= 0; --i) {
        o1d_log_char(a, hx[(v >> (i * 4)) & 0xFu]);
    }
}

static void o1d_log_dec(O1DISP_ADAPTER *a, int64_t v) {
    char tmp[24];
    int n = 0;
    uint64_t u;
    if (v < 0) { o1d_log_char(a, '-'); u = (uint64_t)(-v); } else { u = (uint64_t)v; }
    if (u == 0) { o1d_log_char(a, '0'); return; }
    while (u && n < 22) { tmp[n++] = (char)('0' + (u % 10ULL)); u /= 10ULL; }
    while (n > 0) o1d_log_char(a, tmp[--n]);
}

static void o1d_log_flush(O1DISP_ADAPTER *a) {
    if (!a || a->LogLen == 0u) return;
    static const WCHAR kLogPath[] = L"\\??\\C:\\Windows\\O1Drivers\\o1disp.log";
    UNICODE_STRING us;
    RtlInitUnicodeString(&us, kLogPath);
    OBJECT_ATTRIBUTES oa;
    o1d_memzero(&oa, sizeof(oa));
    oa.Length = sizeof(oa);
    oa.ObjectName = &us;
    oa.Attributes = 0x00000240U; /* OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE */
    IO_STATUS_BLOCK iosb;
    o1d_memzero(&iosb, sizeof(iosb));
    HANDLE hFile = NULL;
    NTSTATUS st = ZwCreateFile(&hFile, 0x40100080U /* GENERIC_WRITE | SYNCHRONIZE */,
                               &oa, &iosb, NULL, 0x80U, 0x3U,
                               5U /* FILE_OVERWRITE_IF */, 0x20U /* FILE_SYNCHRONOUS_IO_NONALERT */,
                               NULL, 0U);
    if (NT_SUCCESS(st) && hFile) {
        LARGE_INTEGER off;
        off.QuadPart = 0;
        (void)ZwWriteFile(hFile, NULL, NULL, NULL, &iosb, a->LogBuf, a->LogLen, &off, NULL);
        (void)ZwClose(hFile);
    }
}

/* ---------- Hardware Helpers: DPU & Dual-DSI2 ---------- */

static inline void o1d_dpu_kick_flush(O1DISP_ADAPTER *a) {
    if (!a || !a->DpuMmio) return;
    __asm__ volatile("dsb oshst" ::: "memory");
    volatile uint32_t *scene = (volatile uint32_t *)(a->DpuMmio + O1_DPU_SCENE_OFF);
    scene[1] |= 1U;
    scene[2] |= 1U;
    __asm__ volatile("dsb oshst" ::: "memory");
}

static void o1d_discover_dpu_fb(O1DISP_ADAPTER *a) {
    a->DispInfo.Width = O1_DEFAULT_WIDTH;
    a->DispInfo.Height = O1_DEFAULT_HEIGHT;
    a->DispInfo.Pitch = O1_DEFAULT_PITCH;
    a->DispInfo.ColorFormat = D3DDDIFMT_A8R8G8B8;
    a->DispInfo.PhysicAddress.QuadPart = (LONGLONG)O1_DEFAULT_FB_PHYS;
    a->DispInfo.TargetId = 0U;
    a->DispInfo.AcpiId = 0U;

    if (!a->DpuMmio) return;
    uint32_t sceneRchEn = *(volatile uint32_t *)(a->DpuMmio + O1_DPU_SCENE_OFF);
    uint32_t mixerWh = *(volatile uint32_t *)(a->DpuMmio + O1_DPU_MIXER_WH_OFF);
    uint32_t mw = mixerWh & 0xFFFFU;
    uint32_t mh = (mixerWh >> 16) & 0xFFFFU;
    if (mw >= 640U && mw <= 4096U && mh >= 480U && mh <= 4096U) {
        a->DispInfo.Width = mw;
        a->DispInfo.Height = mh;
        a->DispInfo.Pitch = mw * 4U;
    }
    for (int i = 0; i < 10; ++i) {
        if ((sceneRchEn & (1U << i)) == 0U) continue;
        volatile uint8_t *rch = a->DpuMmio + g_o1_rch_offsets[i];
        uint32_t mode = *(volatile uint32_t *)(rch + 0x00U);
        uint32_t lo   = *(volatile uint32_t *)(rch + 0x34U);
        uint32_t hi   = (*(volatile uint32_t *)(rch + 0x38U)) & 0xFFFU;
        uint64_t addr = ((uint64_t)hi << 32) | (uint64_t)lo;
        uint32_t stride = (*(volatile uint32_t *)(rch + 0x4CU)) & 0xFFFFU;
        if ((mode & 1U) == 0U && addr >= 0x20000000ULL && addr < 0x40000000ULL &&
            stride >= a->DispInfo.Width * 4U && (stride % 4U) == 0U) {
            a->DispInfo.PhysicAddress.QuadPart = (LONGLONG)addr;
            a->DispInfo.Pitch = stride;
            break;
        }
    }
}

static int o1d_dsi_wait_idle(volatile uint8_t *dsi) {
    if (!dsi) return -1;
    for (unsigned i = 0; i < 1000u; ++i) {
        uint32_t st = *(volatile uint32_t *)(dsi + O1_DSI_REG_CORE_STATUS);
        if (st == 0xFFFFFFFFU) return -2; /* DSI powered off / invalid */
        if ((st & O1_DSI_CRI_BUSY_MASK) == 0U) return 0;
        KeStallExecutionProcessor(10U);
    }
    return -3;
}

static int o1d_dsi_send_long(volatile uint8_t *dsi, uint32_t hdr, uint32_t pld) {
    if (o1d_dsi_wait_idle(dsi) != 0) return -1;
    *(volatile uint32_t *)(dsi + O1_DSI_REG_CRI_TX_PLD) = pld;
    __asm__ volatile("dsb oshst" ::: "memory");
    *(volatile uint32_t *)(dsi + O1_DSI_REG_CRI_TX_HDR) = hdr;
    __asm__ volatile("dsb oshst" ::: "memory");
    return o1d_dsi_wait_idle(dsi);
}

static int o1d_dsi_send_short(volatile uint8_t *dsi, uint32_t hdr) {
    if (o1d_dsi_wait_idle(dsi) != 0) return -1;
    *(volatile uint32_t *)(dsi + O1_DSI_REG_CRI_TX_HDR) = hdr;
    __asm__ volatile("dsb oshst" ::: "memory");
    return o1d_dsi_wait_idle(dsi);
}

static void o1d_apply_dbv_hw(O1DISP_ADAPTER *a, uint16_t dbv, const char *tag, uint32_t val) {
    uint32_t hdr = 0, pld = 0;
    o1d_build_dcs_backlight_pkt(dbv, &hdr, &pld);
    /* dijun o2s_42_02_0a Single-DSI0 LTPO OLED: 0x39 [0x51, hi, lo] in HS mode on DSI0 ONLY (no 0x6C commit!) */
    int r0 = o1d_dsi_send_long(a->Dsi0Mmio, hdr, pld);
    a->BrightSetCount++;
    if (a->BrightSetCount <= 28u) {
        o1d_log_str(a, tag); o1d_log_dec(a, val);
        o1d_log_str(a, " dbv=0x"); o1d_log_hex(a, dbv, 4);
        o1d_log_str(a, " rc=("); o1d_log_dec(a, r0);
        o1d_log_str(a, ")\r\n");
        o1d_log_flush(a);
    }
}

static void o1d_apply_brightness_hw(O1DISP_ADAPTER *a, uint8_t pct) {
    if (!a) return;
    a->BrightnessPct = (pct > 100u) ? 100u : pct;
    a->BrightnessMillinits = O1_NITS_MIN_MILLI +
        (ULONG)(((uint64_t)(O1_NITS_MAX_MILLI - O1_NITS_MIN_MILLI) * (uint64_t)a->BrightnessPct) / 100ULL);
    uint16_t dbv = o1d_brightness_pct_to_dbv(a->BrightnessPct);
    o1d_apply_dbv_hw(a, dbv, "BRIGHT pct=", a->BrightnessPct);
}

static void o1d_apply_brightness_millinits_hw(O1DISP_ADAPTER *a, uint32_t millinits) {
    if (!a) return;
    if (millinits < O1_NITS_MIN_MILLI) millinits = O1_NITS_MIN_MILLI;
    if (millinits > O1_NITS_MAX_MILLI) millinits = O1_NITS_MAX_MILLI;
    a->BrightnessMillinits = millinits;
    a->BrightnessPct = (UCHAR)(((uint64_t)(millinits - O1_NITS_MIN_MILLI) * 100ULL) /
                               (uint64_t)(O1_NITS_MAX_MILLI - O1_NITS_MIN_MILLI));
    uint16_t dbv = o1d_millinits_to_dbv(millinits);
    o1d_apply_dbv_hw(a, dbv, "BRIGHT3 mNits=", millinits);
}

static int o1d_dsi_apply_refresh_one(volatile uint8_t *dsi, const O1_DISP_MODE *m) {
    /* Exact live_fdt.dts dsi-panel-timing-switch-command (all HS DT=0x15 Short Write 1-param):
     *   120 Hz: [6D 00]           + [6F 14] [35 00] [6F 04] [35 00]
     *    90 Hz: [6D 0B]           + [6F 14] [35 00] [6F 04] [35 00]
     *    60 Hz: [6D 01] + [8C 00] + [6F 14] [35 00] [6F 04] [35 00] */
    int rc = o1d_dsi_send_short(dsi, o1d_build_dcs_short1_hs(0x6Du, m->dcs_6d_code));
    if (rc != 0) return rc;
    if (m->need_8c00) {
        rc = o1d_dsi_send_short(dsi, o1d_build_dcs_short1_hs(0x8Cu, 0x00u));
        if (rc != 0) return rc;
    }
    rc = o1d_dsi_send_short(dsi, o1d_build_dcs_short1_hs(0x6Fu, 0x14u));
    if (rc != 0) return rc;
    rc = o1d_dsi_send_short(dsi, o1d_build_dcs_short1_hs(0x35u, 0x00u));
    if (rc != 0) return rc;
    rc = o1d_dsi_send_short(dsi, o1d_build_dcs_short1_hs(0x6Fu, 0x04u));
    if (rc != 0) return rc;
    return o1d_dsi_send_short(dsi, o1d_build_dcs_short1_hs(0x35u, 0x00u));
}

static void o1d_apply_refresh_hw(O1DISP_ADAPTER *a, uint8_t mode_idx) {
    if (!a || mode_idx >= O1_NUM_MODES) return;
    if (mode_idx == a->CurrentModeIdx) return;
    const O1_DISP_MODE *m = &g_o1_modes[mode_idx];
    int r0 = o1d_dsi_apply_refresh_one(a->Dsi0Mmio, m);
    a->CurrentModeIdx = mode_idx;
    if (a->VSyncTimer) {
        (void)ExSetTimer(a->VSyncTimer, -m->period_100ns, m->period_100ns, NULL);
    } else if (a->TimerActive) {
        (void)KeSetTimerEx(a->RefreshTimer, -m->period_100ns,
                           (LONG)m->timer_ms, a->RefreshDpc);
    }
    o1d_log_str(a, "REFRESH hz="); o1d_log_dec(a, m->refresh_hz);
    o1d_log_str(a, " dcs6d=0x"); o1d_log_hex(a, m->dcs_6d_code, 2);
    o1d_log_str(a, " rc=("); o1d_log_dec(a, r0);
    o1d_log_str(a, ")\r\n");
    o1d_log_flush(a);
}

static void o1d_vsync_tick(O1DISP_ADAPTER *a) {
    if (!a || !a->Started) return;
    a->TimerTicks++;
    if (a->Visible) {
        o1d_dpu_kick_flush(a);
    }
    if (a->VSyncEnabled && a->DxgkIf.DxgkCbNotifyInterrupt && a->DxgkIf.DxgkCbNotifyDpc) {
        DXGKARGCB_NOTIFY_INTERRUPT_DATA ni;
        o1d_memzero(&ni, sizeof(ni));
        ni.InterruptType = DXGK_INTERRUPT_DISPLAYONLY_VSYNC;
        ni.DisplayOnlyVsync.VidPnTargetId = 0U;
        a->DxgkIf.DxgkCbNotifyInterrupt(a->DxgkIf.DeviceHandle, &ni);
        /* Notify External DP Target 1 VSync (every tick at >=90Hz DP mode, else ~60Hz) */
        if (a->DpDpuActive && (a->DpFps >= 90U || a->CurrentModeIdx != 0U || (a->TimerTicks & 1U) == 0U)) {
            ni.DisplayOnlyVsync.VidPnTargetId = 1U;
            a->DxgkIf.DxgkCbNotifyInterrupt(a->DxgkIf.DeviceHandle, &ni);
        }
        a->DxgkIf.DxgkCbNotifyDpc(a->DxgkIf.DeviceHandle);
        a->VSyncTicks++;
    }
}

/* ---------- External DisplayPort DPU Pipe 1 (RCH6 -> MIXER1 -> POSTPIPE1 -> DP_TMG) & o1dp Bridge ---------- */

static inline uint32_t o1d_dpu_rd32(O1DISP_ADAPTER *a, uint32_t off) {
    if (!a || !a->DpuMmio || off + 4U > O1_DPU_MMIO_SIZE) return 0U;
    uint32_t v = *(const volatile uint32_t *)(a->DpuMmio + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void o1d_dpu_wr32(O1DISP_ADAPTER *a, uint32_t off, uint32_t val) {
    if (!a || !a->DpuMmio || off + 4U > O1_DPU_MMIO_SIZE) return;
    __asm__ volatile("dsb st" ::: "memory");
    *(volatile uint32_t *)(a->DpuMmio + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static NTSTATUS o1d_o1dp_ioctl(ULONG ioctlCode, PVOID inBuf, ULONG inLen, PVOID outBuf, ULONG outLen, ULONGLONG *outInfo) {
    static const WCHAR kDpDev[] = L"\\Device\\O1Dp";
    UNICODE_STRING us;
    RtlInitUnicodeString(&us, kDpDev);
    PVOID fileObj = NULL, devObj = NULL;
    NTSTATUS st = IoGetDeviceObjectPointer(&us, 0x001F01FFU /* FILE_ALL_ACCESS */, &fileObj, &devObj);
    if (!NT_SUCCESS(st) || !devObj) {
        if (fileObj) ObDereferenceObject(fileObj);
        return st;
    }
    __attribute__((aligned(16))) uint8_t ev[64];
    o1d_memzero(ev, sizeof(ev));
    KeInitializeEvent(ev, 0, 0);
    IO_STATUS_BLOCK iosb;
    o1d_memzero(&iosb, sizeof(iosb));
    PVOID irp = IoBuildDeviceIoControlRequest(ioctlCode, devObj, inBuf, inLen, outBuf, outLen, 0, ev, &iosb);
    if (!irp) {
        ObDereferenceObject(fileObj);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    st = IofCallDriver(devObj, irp);
    if (st == STATUS_PENDING) {
        LARGE_INTEGER tmo;
        tmo.QuadPart = -20000000LL; /* 2s safety timeout */
        (void)KeWaitForSingleObject(ev, 0, 0, 0, &tmo);
        st = iosb.Status;
    }
    if (outInfo) *outInfo = (ULONGLONG)iosb.Information;
    ObDereferenceObject(fileObj);
    return st;
}

static void o1d_dp_dpu_stop(O1DISP_ADAPTER *a) {
    if (!a || !a->DpuMmio) return;
    if (!a->DpDpuActive && !a->Dsi0ObufShrunk) return;

    a->DpDpuActive = 0U;
    /* 1. Cleanly sw_clear SCENE_CTL_1 (0x00340) */
    o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x04U, 0U); /* NML_CMD_UPDT_EN = 0 */
    o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x00U, 0U); /* NML_RCH_EN = 0 */
    o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x08U, 2U); /* SW_CLR = 1 */
    for (uint32_t i = 0; i < 20U; ++i) {
        if ((o1d_dpu_rd32(a, O1_DPU_SCENE1_OFF + 0x08U) & 0x04U) == 0U) break;
        KeStallExecutionProcessor(500U);
    }

    /* 2. Disable DP_TMG (0x57000) & release obuf2/obuf3 (matches dp_hw_tmg_enable(false)) */
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x00U, 0U); /* TMG_EN = 0 */
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x40U, 0U); /* OBUF = 0 */
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0xA0U, 1U); /* TRIGGER2 reload */
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x6CU, 1U); /* UNDERFLOW_CNT_CLR */

    /* 3. Disable MIXER_1 Layer 0 & Module */
    o1d_dpu_wr32(a, O1_DPU_MIXER1_OFF + 0x38U, 0U);
    o1d_dpu_wr32(a, O1_DPU_MIXER1_OFF + 0x00U, 0U);

    /* 4. Restore DSI_TMG_0 OBUF back to original 0b1111 */
    if (a->Dsi0ObufShrunk) {
        o1d_dpu_wr32(a, O1_DPU_DSITMG0_OFF + 0x7CU, a->Dsi0OrigObuf);
        o1d_dpu_kick_flush(a);
        a->Dsi0ObufShrunk = 0U;
    }

    o1d_log_str(a, "DP_DPU_STOP clean\r\n");
    o1d_log_flush(a);
}

static inline uint32_t o1d_crg_rd32(O1DISP_ADAPTER *a, uint32_t off) {
    if (!a || !a->Media1CrgMmio || off + 4U > O1_MEDIA1_CRG_SIZE) return 0U;
    uint32_t v = *(const volatile uint32_t *)(a->Media1CrgMmio + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void o1d_crg_wr32(O1DISP_ADAPTER *a, uint32_t off, uint32_t val) {
    if (!a || !a->Media1CrgMmio || off + 4U > O1_MEDIA1_CRG_SIZE) return;
    __asm__ volatile("dsb st" ::: "memory");
    *(volatile uint32_t *)(a->Media1CrgMmio + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void o1d_dpu_force_latch_mode(O1DISP_ADAPTER *a, uint32_t en_off, uint32_t pulse_off, uint32_t final_en) {
    o1d_dpu_wr32(a, en_off,    0x01U); /* FORCE_UPDATE_EN = 1 */
    o1d_dpu_wr32(a, pulse_off, 0x01U); /* FORCE_UPDATE_PULSE = 1 (immediate shadow->active latch) */
    o1d_dpu_wr32(a, en_off,    final_en);
}

static void o1d_dp_program_rch(O1DISP_ADAPTER *a, uint32_t rch_id, uint32_t w, uint32_t h, uint32_t pitch,
                               uint32_t axi_port, uint32_t pix_fmt, uint32_t rcache, uint32_t nsaid,
                               uint32_t qos, uint32_t rch_fup, uint32_t pre_fup) {
    uint32_t rch = g_o1_rch_offsets[rch_id];
    o1d_dpu_wr32(a, O1_DPU_CTL_TOP_OFF + rch_id * 4U, 0U); /* direct-register mode */
    o1d_dpu_wr32(a, rch + 0x284U, 0x00004015U); /* rdma_top_reg_1: dmac0_burst_len=2, osd_num=64 */
    if (rch_id < 6U) {
        o1d_dpu_wr32(a, rch + 0x288U, 0x00004015U); /* P1 rdma_top_reg_2 */
        o1d_dpu_wr32(a, 0x001208U, 0x00000010U);    /* MMU2 dmac0_burst_length=0 */
        o1d_dpu_wr32(a, 0x00120CU, 0x00000010U);    /* MMU2 dmac1_burst_length=0 */
    } else {
        o1d_dpu_wr32(a, 0x010208U, 0x00000010U);    /* MMU3 dmac0_burst_length=0 */
    }
    o1d_dpu_wr32(a, rch + 0x100U, 0U); /* LEFT TBU_EN = 0 (SMMU bypass) */
    o1d_dpu_wr32(a, rch + 0x180U, 0U); /* RIGHT TBU_EN = 0 */
    uint32_t wh_reg = (w & 0xFFFFU) | ((h & 0xFFFFU) << 16);
    uint32_t mode = (31U << 1) | (1U << 6) | (1U << 8) | (1U << 10) /* mixer_id=1 */ |
                    (axi_port << 13) | (31U << 16);
    o1d_dpu_wr32(a, rch + 0x00U, mode);
    o1d_dpu_wr32(a, rch + 0x04U, 0U);
    o1d_dpu_wr32(a, rch + 0x08U, rcache);
    o1d_dpu_wr32(a, rch + 0x0CU, 0U);
    o1d_dpu_wr32(a, rch + 0x10U, 0U);
    o1d_dpu_wr32(a, rch + 0x34U, (uint32_t)(a->DpFbPhys & 0xFFFFFFFFULL));
    o1d_dpu_wr32(a, rch + 0x38U, (uint32_t)((a->DpFbPhys >> 32) & 0xFFFULL));
    o1d_dpu_wr32(a, rch + 0x4CU, pitch & 0xFFFFU);
    o1d_dpu_wr32(a, rch + 0x50U, wh_reg);
    o1d_dpu_wr32(a, rch + 0x54U, ((w - 1U) << 16));
    o1d_dpu_wr32(a, rch + 0x58U, ((h - 1U) << 16));
    o1d_dpu_wr32(a, rch + 0x84U, pix_fmt);
    o1d_dpu_wr32(a, rch + 0x88U, 0U); /* AFBC off */
    /* Even RCHs (0,2,4,6,8) use sram_mem_map=1, base=0, size=2048 (dpu_plane.c:977) */
    o1d_dpu_wr32(a, rch + 0x8CU, ((rch_id & 1U) == 0U) ? ((1U << 28) | 0x0800U) : 0x08000800U);
    o1d_dpu_wr32(a, rch + 0x90U, 0x0800U);
    o1d_dpu_wr32(a, rch + 0x94U, nsaid);
    o1d_dpu_wr32(a, rch + 0xB8U, qos ? qos : 0x44444444U);
    o1d_dpu_wr32(a, rch + 0xBCU, 0xFFFFFFFFU);
    o1d_dpu_wr32(a, rch + 0xC0U, 0xFFFFFFFFU);
    o1d_dpu_wr32(a, rch + 0xC4U, 0x0000FFFFU);
    o1d_dpu_wr32(a, rch + 0xC8U, (24U << 8));
    o1d_dpu_wr32(a, rch + 0xD4U, 0xFFFFFFFFU);
    o1d_dpu_force_latch_mode(a, rch + 0xDCU, rch + 0xE0U, rch_fup);

    /* PREPIPE bypass + latch */
    o1d_dpu_wr32(a, rch + 0x400U, 0U);
    o1d_dpu_wr32(a, rch + 0x440U, 0U);
    o1d_dpu_wr32(a, rch + 0x448U, 0U);
    o1d_dpu_wr32(a, rch + 0x494U, 0U);
    o1d_dpu_force_latch_mode(a, rch + 0x4B0U, rch + 0x4B4U, pre_fup);
}

static void o1d_dp_tmg_program(O1DISP_ADAPTER *a, uint32_t w, uint32_t h,
                               uint32_t hfp, uint32_t hsync, uint32_t hbp,
                               uint32_t vfp, uint32_t vsync, uint32_t vbp,
                               uint32_t fps, int enable_now) {
    /* Enforce DP_TMG hardware minimum H-porch constraints (min hfp=9, hsa=4, hbp=4, preserves h_blank) */
    o1d_dp_tmg_adjust_h_blank(&hfp, &hsync, &hbp);
    uint32_t vtot       = h + vfp + vsync + vbp;
    uint32_t obuf_depth = 2U * 1638U; /* obuf2 + obuf3 = 3276 */
    uint32_t urgent     = o1d_calc_dp_obuf_urgent(w, vtot, fps);
    if (urgent > (obuf_depth * 9U) / 10U) urgent = (obuf_depth * 9U) / 10U; /* safe clamp for 240/270Hz */
    uint32_t sof_ln     = ((vbp + vsync) > 24U) ? 24U : ((1U << 16) | 24U);
    uint32_t cl_start   = (vfp == 1U) ? (vtot - vfp) : (vtot - vfp + 1U);
    uint32_t cl_end     = (vfp <= 2U) ? 0U : (cl_start + 1U);

    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x6CU, 1U);
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x04U, (hsync & 0x3FFFU) | ((hbp & 0x3FFFU) << 16));
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x08U, (w & 0x3FFFU)     | ((hfp & 0x3FFFU) << 16));
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x0CU, (vsync & 0x3FFFU) | ((vbp & 0x3FFFU) << 16));
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x10U, h & 0x3FFFU);
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x14U, vfp & 0xFFFFFU);
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x18U, w & 0x3FFFU);
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x1CU, 100U);
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x20U, sof_ln);
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x28U, 1U | ((((w + 9U) / 10U) & 0x7FFFU) << 16));
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x2CU, (1U << 1) | ((urgent & 0x1FFFU) << 16));
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x30U, (urgent & 0x1FFFU) | (((urgent / 2U) & 0x1FFFU) << 16));
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x34U, ((urgent * 11U) / 20U) & 0x1FFFU);
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x38U, ((obuf_depth / 4U) << 16));
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x3CU, (obuf_depth / 2U) | (((obuf_depth * 3U) / 4U) << 16));
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x40U, (obuf_depth / 20U) | (1U << 16) | (1U << 19) | (1U << 20));
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x48U, cl_start & 0xFFFFFU);
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x4CU, cl_end & 0xFFFFFU);
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x50U, 5U);
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x54U, 0U);
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x58U, 0U);
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x68U, 1U);
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x74U, 0x10U);
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x7CU, 0U);
    o1d_dpu_force_latch_mode(a, O1_DPU_DPTMG_OFF + 0x88U, O1_DPU_DPTMG_OFF + 0x8CU, 0x02U);
    if (enable_now) {
        o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x00U, 1U); /* TMG_EN = 1 */
    }
}

static void o1d_dp_tmg_clean_stop(O1DISP_ADAPTER *a) {
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x00U, 0U); /* TMG_EN = 0 */
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x40U, 0U); /* OBUF = 0 */
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0xA0U, 1U); /* TRIGGER2 reload */
    o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x6CU, 1U); /* UNDERFLOW_CNT_CLR */
    LARGE_INTEGER d; d.QuadPart = -200000LL; /* 20ms (> 1 frame) to let TMG settle */
    (void)KeDelayExecutionThread(0, 0, &d);
}

static inline int o1d_dp_pipe_healthy(uint32_t uf, uint32_t tdbg, uint32_t cmb, uint32_t inf, uint32_t m1loc) {
    int tmg_running = ((tdbg & 1U) != 0U || (cmb & 1U) != 0U) ? 1 : 0;
    int no_uf       = ((uf & 0x3FFFU) == 0U) ? 1 : 0;
    int active_flow = ((cmb & 0x20U) != 0U || inf != 0U || m1loc != 0U) ? 1 : 0;
    return (tmg_running && no_uf && active_flow) ? 1 : 0;
}

static void o1d_dp_dpu_start(O1DISP_ADAPTER *a) {
    if (!a || !a->DpuMmio || !a->DpFbVa || a->DpFbPhys == 0ULL) return;
    if (a->DpDpuActive) o1d_dp_dpu_stop(a);

    uint32_t max_w = a->DpFbMaxW ? a->DpFbMaxW : O1_DP_FALLBACK_WIDTH;
    uint32_t max_h = a->DpFbMaxH ? a->DpFbMaxH : O1_DP_FALLBACK_HEIGHT;
    uint32_t w = (a->DpWidth >= 640U && a->DpWidth <= max_w) ? a->DpWidth : 1920U;
    uint32_t h = (a->DpHeight >= 480U && a->DpHeight <= max_h) ? a->DpHeight : 1080U;
    uint32_t pitch = w * 4U;
    uint32_t hfp   = a->DpHfp   ? a->DpHfp   : 88U;
    uint32_t hsync = a->DpHsync ? a->DpHsync : 44U;
    uint32_t hbp   = a->DpHbp   ? a->DpHbp   : 148U;
    uint32_t vfp   = a->DpVfp   ? a->DpVfp   : 4U;
    uint32_t vsync = a->DpVsync ? a->DpVsync : 5U;
    uint32_t vbp   = a->DpVbp   ? a->DpVbp   : 36U;
    uint32_t pclk  = a->DpPclkKhz ? a->DpPclkKhz : 148500U;
    uint32_t fps   = a->DpFps   ? a->DpFps   : 60U;
    uint32_t wh_reg = (w & 0xFFFFU) | ((h & 0xFFFFU) << 16);
    a->DpPitch = pitch;

    /* Phase 1 (stock dp_display_video_stream_on order): stop DPTX video, disable SCTRL_VG,
     * reprogram DP_PLL to exact pclk_khz/4, and program exact TU/TU_FRAC/INIT_THRESHOLD/HBLANK_INTERVAL */
    O1DP_MODE_REQ mreq;
    o1d_memzero(&mreq, sizeof(mreq));
    mreq.h_active     = w;
    mreq.h_fp         = hfp;
    mreq.h_sync       = hsync;
    mreq.h_bp         = hbp;
    mreq.v_active     = h;
    mreq.v_fp         = vfp;
    mreq.v_sync       = vsync;
    mreq.v_bp         = vbp;
    mreq.pclk_khz     = pclk;
    mreq.bpc          = 8U;
    mreq.use_dpu      = 1U;
    mreq.enable_video = 0U;
    NTSTATUS swSt = o1d_o1dp_ioctl(IOCTL_O1DP_SET_MODE, &mreq, sizeof(mreq), NULL, 0U, NULL);
    if (!NT_SUCCESS(swSt)) {
        /* Fallback for older o1dp without IOCTL_O1DP_SET_MODE */
        O1DP_INPUT_SRC_REQ sreq = { 1U, 0U };
        swSt = o1d_o1dp_ioctl(IOCTL_O1DP_SET_INPUT_SOURCE, &sreq, sizeof(sreq), NULL, 0U, NULL);
    }

    /* Snapshot live MEDIA1_CRG, DPU_TOP, and OLED Pipe-0 reference registers */
    uint32_t crg_gt1  = o1d_crg_rd32(a, 0x048U); /* CLKGT1_RO */
    uint32_t crg_st3  = o1d_crg_rd32(a, 0x050U); /* CLKST3 */
    uint32_t crg_rst0 = o1d_crg_rd32(a, 0x088U); /* RST0_RO */
    uint32_t crg_rst1 = o1d_crg_rd32(a, 0x098U); /* RST1_RO */
    uint32_t crg_110  = o1d_crg_rd32(a, 0x110U); /* DPU_TOP_CLK_AUTO_CG */

    /* 0a. Ensure ALL DPU Pipe-1/DP0 clocks & resets in MEDIA1_CRG are enabled */
    uint32_t want_gt1  = 0x01282F0FU; /* CORE0..3 | AXI0..3 | BUS_DATA | PCLK_CFG | BUS_CFG | DP0 */
    uint32_t want_rst0 = 0x001E0100U; /* IP_RST_DPU_DP_N | IP_RST_DPU_CORE0..3_N */
    if ((crg_gt1 & want_gt1) != want_gt1) {
        o1d_crg_wr32(a, 0x040U, want_gt1 & ~crg_gt1);
    }
    if ((crg_rst0 & want_rst0) != want_rst0) {
        o1d_crg_wr32(a, 0x080U, want_rst0 & ~crg_rst0);
    }
    if (a->Media1CrgMmio) {
        o1d_crg_wr32(a, 0x110U, 0x00FF00FFU);
    }

    uint32_t top110   = o1d_dpu_rd32(a, 0x000110U);
    uint32_t top114   = o1d_dpu_rd32(a, 0x000114U);
    uint32_t top16c   = o1d_dpu_rd32(a, 0x00016CU);
    uint32_t top170   = o1d_dpu_rd32(a, 0x000170U);
    uint32_t top180   = o1d_dpu_rd32(a, 0x000180U);
    uint32_t sc0_r0   = o1d_dpu_rd32(a, O1_DPU_SCENE_OFF + 0x00U);
    uint32_t sc0_r3   = o1d_dpu_rd32(a, O1_DPU_SCENE_OFF + 0x0CU);
    uint32_t sc0_dbg  = o1d_dpu_rd32(a, O1_DPU_SCENE_OFF + 0x34U);
    /* Preserve TIMING_INTER0/TIMING_INTER1 (0x0820) in SCENE_CTL_1 + 0x0C (dpu_hw_ctl_ops.c:105 DPU_BIT_WRITE)! */
    uint32_t sc1_vid_val = ((sc0_r3 & 0x3FFCU) ? (sc0_r3 & 0x3FFCU) : 0x0820U) | 1U;

    /* 0b. Disable DPU_TOP auto-CG (dpu_hw_init_module_ops.c) */
    o1d_dpu_wr32(a, 0x000110U, 0U);
    o1d_dpu_wr32(a, 0x000114U, 0U);
    o1d_dpu_wr32(a, 0x000118U, 0U);
    o1d_dpu_wr32(a, 0x00011CU, 0U);
    o1d_dpu_wr32(a, 0x000120U, 0U);
    o1d_dpu_wr32(a, 0x000124U, 0U);
    o1d_dpu_wr32(a, 0x000128U, 0U);
    o1d_dpu_wr32(a, 0x00012CU, 0U);
    o1d_dpu_wr32(a, 0x000144U, 0U);
    o1d_dpu_wr32(a, 0x000148U, 0U);
    o1d_dpu_wr32(a, 0x00014CU, 0U);
    o1d_dpu_wr32(a, 0x000150U, 0U);
    o1d_dpu_wr32(a, 0x000160U, 0U);
    o1d_dpu_wr32(a, 0x000164U, 0U);
    o1d_dpu_wr32(a, 0x00016CU, 0U);
    o1d_dpu_wr32(a, 0x000170U, 0U);
    o1d_dpu_wr32(a, 0x000174U, 0U);
    o1d_dpu_wr32(a, 0x00017CU, 0U);
    o1d_dpu_wr32(a, 0x000180U, 0U);
    o1d_dpu_wr32(a, 0x000184U, 0U);

    uint32_t rch9_off    = g_o1_rch_offsets[9];
    uint32_t rch9_mode   = o1d_dpu_rd32(a, rch9_off + 0x00U);
    uint32_t rch9_rcache = o1d_dpu_rd32(a, rch9_off + 0x08U);
    uint32_t rch9_fmt    = o1d_dpu_rd32(a, rch9_off + 0x84U);
    uint32_t rch9_nsaid  = o1d_dpu_rd32(a, rch9_off + 0x94U);
    uint32_t rch9_qos    = o1d_dpu_rd32(a, rch9_off + 0xB8U);
    uint32_t rch9_fup    = o1d_dpu_rd32(a, rch9_off + 0xDCU) & 0x3U;
    uint32_t pre9_fup    = o1d_dpu_rd32(a, rch9_off + 0x4B0U) & 0x3U;
    uint32_t m0_fup      = o1d_dpu_rd32(a, 0x18000U + 0x22CU) & 0x3U;
    uint32_t pq0_fup     = o1d_dpu_rd32(a, 0x18400U + 0xB8U) & 0x3U;
    /* POSTPIPE_FULL_TOP (0x18300) FORCE_UPDATE_EN is at +0xB8 (NOT +0xA0 which is CRC1_STA_DATA!) */
    uint32_t pp0_fup     = o1d_dpu_rd32(a, 0x18300U + 0xB8U) & 0x3U;
    if (rch9_fup == 0U) rch9_fup = 0x02U;
    if (pre9_fup == 0U) pre9_fup = 0x02U;
    if (m0_fup   == 0U) m0_fup   = 0x02U;
    if (pq0_fup  == 0U) pq0_fup  = 0x02U;
    if (pp0_fup  == 0U) pp0_fup  = 0x02U;
    uint32_t dsi0_obuf   = o1d_dpu_rd32(a, O1_DPU_DSITMG0_OFF + 0x7CU);
    uint32_t axi_port    = (rch9_mode >> 13) & 1U;
    uint32_t pix_fmt     = (rch9_fmt & 0x3FU) ? (rch9_fmt & 0x3FU) : 8U;

    /* 1. Ensure direct-register mode (no cmdlist) on MIXER1 (CMPS1) & disable DSC1 */
    o1d_dpu_wr32(a, O1_DPU_CTL_TOP_OFF + 0x2CU, 0U); /* CMDLIST_CMPS1_EN = 0 */
    o1d_dpu_wr32(a, O1_DPU_DSC1_OFF + 0xA0U, 0U);    /* dpu_hw_dsc_disable(DSC1) */

    /* 2. Shrink DSI_TMG_0 OBUF from 0b1111 -> 0b0011 to free obuf2 & obuf3 for DP_TMG (dpu_obuf.c) */
    if (!a->Dsi0ObufShrunk) {
        a->Dsi0OrigObuf = dsi0_obuf;
        uint32_t shrunk = (dsi0_obuf & ~0x18U) | 0x06U;
        o1d_dpu_wr32(a, O1_DPU_DSITMG0_OFF + 0x7CU, shrunk);
        o1d_dpu_kick_flush(a);
        a->Dsi0ObufShrunk = 1U;
        LARGE_INTEGER d; d.QuadPart = -200000LL; /* 20ms for DSI0 frame latch */
        (void)KeDelayExecutionThread(0, 0, &d);
    }

    /* 3. Program RCH6 (0x10000, G4) -> MIXER_1 -> POST_PQ_1 -> POST_PIPE_1 */
    uint32_t cur_rch = O1_DP_RCH_ID;
    o1d_dp_program_rch(a, cur_rch, w, h, pitch, axi_port, pix_fmt,
                       rch9_rcache, rch9_nsaid, rch9_qos, rch9_fup, pre9_fup);

    /* 4. Program MIXER_1 (0x30000, secondary mixer -> Layer 0 = cur_rch) */
    o1d_dpu_wr32(a, O1_DPU_MIXER1_OFF + 0x00U, 1U); /* MODULE_ENABLE = 1 */
    o1d_dpu_wr32(a, O1_DPU_MIXER1_OFF + 0x04U, wh_reg);
    o1d_dpu_wr32(a, O1_DPU_MIXER1_OFF + 0x08U, 0U);
    o1d_dpu_wr32(a, O1_DPU_MIXER1_OFF + 0x0CU, 0U);
    o1d_dpu_wr32(a, O1_DPU_MIXER1_OFF + 0x10U, 0U);
    o1d_dpu_wr32(a, O1_DPU_MIXER1_OFF + 0x14U, 0xFFU);
    for (uint32_t lz = 1U; lz < 16U; ++lz) {
        o1d_dpu_wr32(a, O1_DPU_MIXER1_OFF + 0x38U + lz * 0x1CU, 0U);
    }
    o1d_dpu_wr32(a, O1_DPU_MIXER1_OFF + 0x20U, ((w - 1U) << 16));
    o1d_dpu_wr32(a, O1_DPU_MIXER1_OFF + 0x24U, ((h - 1U) << 16));
    o1d_dpu_wr32(a, O1_DPU_MIXER1_OFF + 0x34U, (1U << 17));
    o1d_dpu_wr32(a, O1_DPU_MIXER1_OFF + 0x38U, 1U | (cur_rch << 4) | (0xFFU << 8));
    o1d_dpu_force_latch_mode(a, O1_DPU_MIXER1_OFF + 0x22CU, O1_DPU_MIXER1_OFF + 0x230U, m0_fup);

    /* 5. Program POST_PQ_TOP_1 (0x30400) & POST_PIPE_TOP_1 (0x30300, LITE -> TMG2_DP, RGB888) */
    o1d_dpu_wr32(a, O1_DPU_POSTPQ1_OFF + 0x00U, 0U);
    o1d_dpu_wr32(a, O1_DPU_POSTPQ1_OFF + 0x04U, wh_reg);
    o1d_dpu_wr32(a, O1_DPU_POSTPQ1_OFF + 0x08U, wh_reg);
    o1d_dpu_force_latch_mode(a, O1_DPU_POSTPQ1_OFF + 0xB8U, O1_DPU_POSTPQ1_OFF + 0xBCU, pq0_fup);

    o1d_dpu_wr32(a, O1_DPU_POSTPIPE1_OFF + 0x00U, 0U);
    o1d_dpu_wr32(a, O1_DPU_POSTPIPE1_OFF + 0x04U, 2U | (1U << 4)); /* LITE: TMG0_SEL=2(DP), PACK_FMT=1(RGB888) */
    o1d_dpu_wr32(a, O1_DPU_POSTPIPE1_OFF + 0x30U, 0U);             /* DSC1_P0_EN = 0 */
    o1d_dpu_force_latch_mode(a, O1_DPU_POSTPIPE1_OFF + 0xA0U, O1_DPU_POSTPIPE1_OFF + 0xA4U, pp0_fup);

    /* 6. Program & enable DP_TMG (0x57000) */
    o1d_dp_tmg_program(a, w, h, hfp, hsync, hbp, vfp, vsync, vbp, fps, 1);

    /* Phase 2 (stock dp_display_video_stream_on order): enable DPTX VIDEO_STREAM_ENABLE AFTER DP_TMG is live! */
    mreq.enable_video = 1U;
    (void)o1d_o1dp_ioctl(IOCTL_O1DP_SET_MODE, &mreq, sizeof(mreq), NULL, 0U, NULL);

    /* Clear CMB (Pipe 1) interrupt status before Mode 1 */
    o1d_dpu_wr32(a, O1_DPU_INTR_OFF + 0x30U, 0xFFFFFFFFU);
    o1d_dpu_wr32(a, O1_DPU_INTR_OFF + 0x34U, 0xFFFFFFFFU);
    o1d_dpu_wr32(a, O1_DPU_INTR_OFF + 0x38U, 0xFFFFFFFFU);

    /* Mode 1: Canonical litexdm + dpu_kms direct-register launch (with TIMING_INTER0/1=0x0820 preserved!) */
    o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x0CU, sc1_vid_val); /* VIDEO_MOD=1 + TIMING_INTER0/1=8 */
    o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x1CU, 0U);          /* CMD_AUTO_REFRESH_EN = 0 */
    o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x00U, (1U << cur_rch) | (1U << 18) | (4U << 23));
    o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x18U, 0U);          /* NML_INIT_EN = 0 */
    o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x04U, 1U);          /* NML_CMD_UPDT_EN = 1 */
    o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x08U, 1U);          /* BOTH_CFG_RDY = 1 */
    o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x10U, 1U);          /* SW_START = 1 */

    LARGE_INTEGER d2; d2.QuadPart = -500000LL; /* 50ms (~3 video frames) */
    (void)KeDelayExecutionThread(0, 0, &d2);
    uint32_t ufA   = o1d_dpu_rd32(a, O1_DPU_DPTMG_OFF + 0x70U);
    uint32_t tdA   = o1d_dpu_rd32(a, O1_DPU_DPTMG_OFF + 0x78U);
    uint32_t infA  = o1d_dpu_rd32(a, g_o1_rch_offsets[cur_rch] + 0xF8U);
    uint32_t m1A   = o1d_dpu_rd32(a, O1_DPU_MIXER1_OFF + 0x224U);
    uint32_t cmbA  = o1d_dpu_rd32(a, O1_DPU_INTR_OFF + 0x58U);
    uint32_t mode_used = 1U;
    int healthy = o1d_dp_pipe_healthy(ufA, tdA, cmbA, infA, m1A);

    /* Mode 2: If Mode 1 not healthy, clean TMG stop + NML_INIT_EN=1 bootstrap + arm BEFORE TMG_EN=1 */
    uint32_t ufB = ufA, tdB = tdA, infB = infA, cmbB = cmbA;
    if (!healthy) {
        o1d_dp_tmg_clean_stop(a);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x04U, 0U);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x00U, 0U);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x08U, 2U); /* SW_CLR */
        KeStallExecutionProcessor(2000U);
        o1d_dpu_wr32(a, O1_DPU_INTR_OFF + 0x30U, 0xFFFFFFFFU);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x0CU, sc1_vid_val);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x00U, (1U << cur_rch) | (1U << 18) | (4U << 23));
        /* Step 2a: NML_INIT_EN=1 init pulse + SW_START before TMG_EN */
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x18U, 1U);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x04U, 0U);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x08U, 1U);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x10U, 1U);
        o1d_dp_tmg_program(a, w, h, hfp, hsync, hbp, vfp, vsync, vbp, fps, 1);
        LARGE_INTEGER d1; d1.QuadPart = -250000LL; /* 25ms */
        (void)KeDelayExecutionThread(0, 0, &d1);
        /* Step 2b: Normal frame commit (NML_INIT_EN=0, NML_CMD_UPDT_EN=1, BOTH_CFG_RDY=1, SW_START=1) */
        o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x6CU, 1U);
        o1d_dpu_wr32(a, O1_DPU_INTR_OFF + 0x30U, 0xFFFFFFFFU);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x18U, 0U);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x04U, 1U);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x08U, 1U);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x10U, 1U);
        (void)KeDelayExecutionThread(0, 0, &d2);
        ufB  = o1d_dpu_rd32(a, O1_DPU_DPTMG_OFF + 0x70U);
        tdB  = o1d_dpu_rd32(a, O1_DPU_DPTMG_OFF + 0x78U);
        infB = o1d_dpu_rd32(a, g_o1_rch_offsets[cur_rch] + 0xF8U);
        uint32_t m1B = o1d_dpu_rd32(a, O1_DPU_MIXER1_OFF + 0x224U);
        cmbB = o1d_dpu_rd32(a, O1_DPU_INTR_OFF + 0x58U);
        mode_used = 2U;
        healthy = o1d_dp_pipe_healthy(ufB, tdB, cmbB, infB, m1B);
    }

    /* Mode 3: If still not healthy AND RCH0 (P1) is free, try RCH0 -> MIXER_1 -> SCENE_CTL_1 */
    uint32_t ufC = ufB, tdC = tdB, infC = infB, cmbC = cmbB;
    if (!healthy && (sc0_r0 & 1U) == 0U) {
        cur_rch = 0U;
        o1d_dp_program_rch(a, cur_rch, w, h, pitch, axi_port, pix_fmt,
                           rch9_rcache, rch9_nsaid, rch9_qos, rch9_fup, pre9_fup);
        o1d_dpu_wr32(a, O1_DPU_MIXER1_OFF + 0x38U, 1U | (cur_rch << 4) | (0xFFU << 8));
        o1d_dpu_force_latch_mode(a, O1_DPU_MIXER1_OFF + 0x22CU, O1_DPU_MIXER1_OFF + 0x230U, m0_fup);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x04U, 0U);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x00U, 0U);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x08U, 2U); /* SW_CLR */
        KeStallExecutionProcessor(2000U);
        o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x6CU, 1U);
        o1d_dpu_wr32(a, O1_DPU_INTR_OFF + 0x30U, 0xFFFFFFFFU);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x0CU, sc1_vid_val);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x00U, (1U << cur_rch) | (1U << 18) | (4U << 23));
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x18U, 0U);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x04U, 1U);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x08U, 1U);
        o1d_dpu_wr32(a, O1_DPU_SCENE1_OFF + 0x10U, 1U);
        (void)KeDelayExecutionThread(0, 0, &d2);
        ufC  = o1d_dpu_rd32(a, O1_DPU_DPTMG_OFF + 0x70U);
        tdC  = o1d_dpu_rd32(a, O1_DPU_DPTMG_OFF + 0x78U);
        infC = o1d_dpu_rd32(a, g_o1_rch_offsets[cur_rch] + 0xF8U);
        uint32_t m1C = o1d_dpu_rd32(a, O1_DPU_MIXER1_OFF + 0x224U);
        cmbC = o1d_dpu_rd32(a, O1_DPU_INTR_OFF + 0x58U);
        mode_used = 3U;
        healthy = o1d_dp_pipe_healthy(ufC, tdC, cmbC, infC, m1C);
    }

    /* Mode 4 (50ms silent bisections ONLY if 1/2/3 all failed): MIXER_1 TPG + DP_TMG self-test */
    uint32_t tpg_uf = 0xFFFFFFFFU, tpg_pq = 0U, tst_uf = 0xFFFFFFFFU;
    if (!healthy) {
        /* 4a. MIXER_1 TPG (0x30280, H_BLANK=0 verbatim dpu_tpg_param_set) */
        o1d_dpu_wr32(a, O1_DPU_MIXER1_TPG_OFF + 0x30U, 2U); /* BPC_10BIT verbatim dpu_tpg_param_set */
        o1d_dpu_wr32(a, O1_DPU_MIXER1_TPG_OFF + 0x0CU, 0U); /* H_BLANK = 0 */
        o1d_dpu_wr32(a, O1_DPU_MIXER1_TPG_OFF + 0x10U, wh_reg);
        o1d_dpu_wr32(a, O1_DPU_MIXER1_TPG_OFF + 0x04U, 2U); /* TPG_MODE_2 solid */
        o1d_dpu_wr32(a, O1_DPU_MIXER1_TPG_OFF + 0x20U, 0x000003FFU); /* blue */
        o1d_dpu_wr32(a, O1_DPU_MIXER1_TPG_OFF + 0x28U, (1U << 8) | 0xFFU);
        o1d_dpu_wr32(a, O1_DPU_MIXER1_TPG_OFF + 0x40U, 1U); /* VSYNC_UPDATE_EN */
        o1d_dpu_wr32(a, O1_DPU_MIXER1_TPG_OFF + 0x00U, 1U); /* PATTERN_EN = 1 */
        o1d_dpu_wr32(a, O1_DPU_MIXER1_TPG_OFF + 0x38U, 1U); /* FORCE_UPDATE_EN */
        o1d_dpu_wr32(a, O1_DPU_MIXER1_TPG_OFF + 0x3CU, 1U); /* FORCE_UPDATE_PULSE */
        o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x6CU, 1U);
        (void)KeDelayExecutionThread(0, 0, &d2);
        tpg_uf = o1d_dpu_rd32(a, O1_DPU_DPTMG_OFF + 0x70U);
        tpg_pq = o1d_dpu_rd32(a, O1_DPU_POSTPQ1_OFF + 0x80U);
        o1d_dpu_wr32(a, O1_DPU_MIXER1_TPG_OFF + 0x00U, 0U);
        o1d_dpu_wr32(a, O1_DPU_MIXER1_TPG_OFF + 0x3CU, 1U);

        /* 4b. DP_TMG built-in self-test (0x57058, 50ms check) */
        o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x5CU, 0x0000FFU);
        o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x58U, (3U << 1) | 1U); /* custom solid blue */
        o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x6CU, 1U);
        (void)KeDelayExecutionThread(0, 0, &d2);
        tst_uf = o1d_dpu_rd32(a, O1_DPU_DPTMG_OFF + 0x70U);
        o1d_dpu_wr32(a, O1_DPU_DPTMG_OFF + 0x58U, 0U); /* back off */
    }

    a->DpDpuActive = 1U;
    a->DpActiveSeq = a->DpBridgeSeq;

    uint32_t sc1_r0  = o1d_dpu_rd32(a, O1_DPU_SCENE1_OFF + 0x00U);
    uint32_t sc1_r3  = o1d_dpu_rd32(a, O1_DPU_SCENE1_OFF + 0x0CU);
    uint32_t sc1_dbg = o1d_dpu_rd32(a, O1_DPU_SCENE1_OFF + 0x34U);
    uint32_t sc1_rdy = o1d_dpu_rd32(a, O1_DPU_SCENE1_OFF + 0x08U);
    uint32_t tmg_dbg = o1d_dpu_rd32(a, O1_DPU_DPTMG_OFF + 0x78U);
    uint32_t cmb_r0  = o1d_dpu_rd32(a, O1_DPU_INTR_OFF + 0x58U);
    uint32_t cmb_r1  = o1d_dpu_rd32(a, O1_DPU_INTR_OFF + 0x5CU);
    uint32_t onl0_r0 = o1d_dpu_rd32(a, O1_DPU_INTR_OFF + 0x48U);
    uint32_t r_irq   = o1d_dpu_rd32(a, g_o1_rch_offsets[cur_rch] + 0xCCU);
    uint32_t m1_loc  = o1d_dpu_rd32(a, O1_DPU_MIXER1_OFF + 0x224U);
    uint32_t pq1_loc = o1d_dpu_rd32(a, O1_DPU_POSTPQ1_OFF + 0x80U);
    uint32_t ct_act  = o1d_dpu_rd32(a, O1_DPU_CTL_TOP_OFF + 0x40U);
    uint32_t ct_r6   = o1d_dpu_rd32(a, O1_DPU_CTL_TOP_OFF + cur_rch * 4U);
    uint32_t ct_c1   = o1d_dpu_rd32(a, O1_DPU_CTL_TOP_OFF + 0x2CU);

    o1d_log_str(a, "DP_DPU_START "); o1d_log_dec(a, w); o1d_log_str(a, "x"); o1d_log_dec(a, h);
    o1d_log_str(a, "@"); o1d_log_dec(a, fps);
    o1d_log_str(a, " m="); o1d_log_dec(a, mode_used);
    o1d_log_str(a, " ok="); o1d_log_dec(a, healthy);
    o1d_log_str(a, " rch="); o1d_log_dec(a, cur_rch);
    o1d_log_str(a, " uf="); o1d_log_hex(a, ufA, 8);
    o1d_log_str(a, "/"); o1d_log_hex(a, ufB, 8);
    o1d_log_str(a, "/"); o1d_log_hex(a, ufC, 8);
    o1d_log_str(a, " tpg="); o1d_log_hex(a, tpg_uf, 8);
    o1d_log_str(a, "/"); o1d_log_hex(a, tpg_pq, 6);
    o1d_log_str(a, " tst="); o1d_log_hex(a, tst_uf, 8);
    o1d_log_str(a, " inf="); o1d_log_hex(a, infA, 6);
    o1d_log_str(a, "/"); o1d_log_hex(a, infB, 6);
    o1d_log_str(a, "/"); o1d_log_hex(a, infC, 6);
    o1d_log_str(a, " sw=0x"); o1d_log_hex(a, (uint32_t)swSt, 8);
    o1d_log_str(a, "\r\nDP_CRG gt1=0x"); o1d_log_hex(a, crg_gt1, 8);
    o1d_log_str(a, " st3=0x"); o1d_log_hex(a, crg_st3, 8);
    o1d_log_str(a, " rst=0x"); o1d_log_hex(a, crg_rst0, 8);
    o1d_log_str(a, "/0x"); o1d_log_hex(a, crg_rst1, 8);
    o1d_log_str(a, " c110=0x"); o1d_log_hex(a, crg_110, 8);
    o1d_log_str(a, " top=0x"); o1d_log_hex(a, top110, 4);
    o1d_log_str(a, "/"); o1d_log_hex(a, top114, 2);
    o1d_log_str(a, "/"); o1d_log_hex(a, top16c, 2);
    o1d_log_str(a, "/"); o1d_log_hex(a, top170, 6);
    o1d_log_str(a, "/"); o1d_log_hex(a, top180, 2);
    o1d_log_str(a, " fup="); o1d_log_hex(a, (rch9_fup<<16)|(pre9_fup<<12)|(m0_fup<<8)|(pq0_fup<<4)|pp0_fup, 5);
    o1d_log_str(a, "\r\nDP_SC sc0=0x"); o1d_log_hex(a, sc0_r0, 8);
    o1d_log_str(a, "/"); o1d_log_hex(a, sc0_r3, 4);
    o1d_log_str(a, "/"); o1d_log_hex(a, sc0_dbg, 8);
    o1d_log_str(a, " sc1=0x"); o1d_log_hex(a, sc1_r0, 8);
    o1d_log_str(a, "/"); o1d_log_hex(a, sc1_r3, 4);
    o1d_log_str(a, "/"); o1d_log_hex(a, sc1_dbg, 8);
    o1d_log_str(a, " rdy=0x"); o1d_log_hex(a, sc1_rdy, 2);
    o1d_log_str(a, " ctl=0x"); o1d_log_hex(a, ct_r6, 2);
    o1d_log_str(a, "/"); o1d_log_hex(a, ct_c1, 2);
    o1d_log_str(a, " cmb=0x"); o1d_log_hex(a, cmbA, 4);
    o1d_log_str(a, "/"); o1d_log_hex(a, cmbB, 4);
    o1d_log_str(a, "/"); o1d_log_hex(a, cmb_r0, 4);
    o1d_log_str(a, "/"); o1d_log_hex(a, cmb_r1, 6);
    o1d_log_str(a, " onl0=0x"); o1d_log_hex(a, onl0_r0, 4);
    o1d_log_str(a, " rirq=0x"); o1d_log_hex(a, r_irq, 8);
    o1d_log_str(a, " loc=0x"); o1d_log_hex(a, m1_loc, 8);
    o1d_log_str(a, "/"); o1d_log_hex(a, pq1_loc, 8);
    o1d_log_str(a, " act=0x"); o1d_log_hex(a, ct_act, 8);
    o1d_log_str(a, " tdbg=0x"); o1d_log_hex(a, tdA, 2);
    o1d_log_str(a, "/"); o1d_log_hex(a, tdB, 2);
    o1d_log_str(a, "/"); o1d_log_hex(a, tmg_dbg, 2);
    o1d_log_str(a, "\r\n");
    o1d_log_flush(a);
}

static void o1d_dp_indicate_child(O1DISP_ADAPTER *a, BOOLEAN connected) {
    if (!a || !a->DxgkIf.DxgkCbIndicateChildStatus || !a->DxgkIf.DeviceHandle) return;
    DXGK_CHILD_STATUS cs;
    o1d_memzero(&cs, sizeof(cs));
    cs.Type = StatusConnection;
    cs.ChildUid = 1U;
    cs.HotPlug.Connected = connected ? 1U : 0U;
    NTSTATUS st = a->DxgkIf.DxgkCbIndicateChildStatus(a->DxgkIf.DeviceHandle, &cs);
    o1d_log_str(a, "DP_HPD conn="); o1d_log_dec(a, connected ? 1 : 0);
    o1d_log_str(a, " st=0x"); o1d_log_hex(a, (uint32_t)st, 8);
    o1d_log_str(a, "\r\n");
    o1d_log_flush(a);
}

static void o1d_dp_bridge_thread(PVOID ctx) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)ctx;
    LARGE_INTEGER d;
    d.QuadPart = -15000000LL; /* 1.5s initial settle after StartDevice */
    (void)KeDelayExecutionThread(0, 0, &d);

    while (!__atomic_load_n(&a->DpThreadStop, __ATOMIC_ACQUIRE)) {
        O1DP_BRIDGE_STATE bs;
        o1d_memzero(&bs, sizeof(bs));
        ULONGLONG got = 0;
        NTSTATUS st = o1d_o1dp_ioctl(IOCTL_O1DP_GET_BRIDGE_STATE, NULL, 0U, &bs, sizeof(bs), &got);
        if (NT_SUCCESS(st) && got >= sizeof(bs) && bs.magic == O1DP_BRIDGE_MAGIC) {
            uint32_t wantConn = bs.connected ? 1U : 0U;
            if (wantConn && (!a->DpConnected || bs.seq != a->DpBridgeSeq)) {
                if (a->DpConnected) {
                    a->DpConnected = 0U;
                    o1d_dp_dpu_stop(a);
                    o1d_dp_indicate_child(a, 0);
                    d.QuadPart = -2500000LL; /* 250ms pulse */
                    (void)KeDelayExecutionThread(0, 0, &d);
                }
                a->DpBridgeSeq  = bs.seq;
                a->DpMaxPclkKhz = (bs.version >= 2U && bs.max_pclk_khz >= 148500U) ? bs.max_pclk_khz : 720000U;
                if (bs.edid_valid && bs.edid[0] == 0x00u && bs.edid[1] == 0xFFu) {
                    o1d_memzero(a->DpEdid, sizeof(a->DpEdid));
                    o1d_memcpy(a->DpEdid, bs.edid, 256u);
                    if (bs.version >= 2U && bs.edid_len > 256u) {
                        o1d_memcpy(a->DpEdid + 256u, bs.edid_ext, 256u);
                    }
                    uint32_t elen = bs.edid_len;
                    if (elen < 128u) elen = 128u;
                    if (elen > O1_DP_EDID_MAX_BYTES) elen = O1_DP_EDID_MAX_BYTES;
                    a->DpEdidLen = elen;
                } else {
                    o1d_memzero(a->DpEdid, sizeof(a->DpEdid));
                    o1d_build_dp_fallback_edid_128(a->DpEdid);
                    a->DpEdidLen = 128u;
                }
                uint32_t max_w = a->DpFbMaxW ? a->DpFbMaxW : O1_DP_FALLBACK_WIDTH;
                uint32_t max_h = a->DpFbMaxH ? a->DpFbMaxH : O1_DP_FALLBACK_HEIGHT;
                a->DpModeCount = o1d_dp_parse_edid_modes(a->DpEdid, a->DpEdidLen,
                                                         max_w, max_h, a->DpMaxPclkKhz,
                                                         a->DpModes, O1_DP_MAX_MODES);
                a->DpActiveModeIdx = 0U;
                const O1_DP_MODE_DESC *pm = &a->DpModes[0];
                a->DpWidth   = pm->width;
                a->DpHeight  = pm->height;
                a->DpPitch   = pm->width * 4U;
                a->DpHfp     = pm->hfp;
                a->DpHsync   = pm->hsync;
                a->DpHbp     = pm->hbp;
                a->DpVfp     = pm->vfp;
                a->DpVsync   = pm->vsync;
                a->DpVbp     = pm->vbp;
                a->DpPclkKhz = pm->pclk_khz;
                a->DpFps     = pm->fps;
                a->DpBpc     = 8U;
                a->DpConnected = 1U;
                o1d_log_str(a, "DP_BRIDGE_CONN seq="); o1d_log_dec(a, bs.seq);
                o1d_log_str(a, " maxPclk="); o1d_log_dec(a, a->DpMaxPclkKhz);
                o1d_log_str(a, " edid="); o1d_log_dec(a, a->DpEdidLen);
                o1d_log_str(a, "B modes="); o1d_log_dec(a, a->DpModeCount);
                for (uint32_t mi = 0U; mi < a->DpModeCount && mi < 6U; ++mi) {
                    o1d_log_str(a, " ["); o1d_log_dec(a, a->DpModes[mi].width);
                    o1d_log_str(a, "x"); o1d_log_dec(a, a->DpModes[mi].height);
                    o1d_log_str(a, "@"); o1d_log_dec(a, a->DpModes[mi].fps);
                    o1d_log_str(a, "]");
                }
                o1d_log_str(a, "\r\n");
                o1d_log_flush(a);
                o1d_dp_indicate_child(a, 1);
            } else if (!wantConn && a->DpConnected) {
                a->DpBridgeSeq = bs.seq;
                a->DpConnected = 0U;
                o1d_dp_dpu_stop(a);
                o1d_log_str(a, "DP_BRIDGE_DISC seq="); o1d_log_dec(a, bs.seq);
                o1d_log_str(a, "\r\n");
                o1d_log_flush(a);
                o1d_dp_indicate_child(a, 0);
            }
        } else if (a->DpConnected) {
            a->DpConnected = 0U;
            o1d_dp_dpu_stop(a);
            o1d_dp_indicate_child(a, 0);
        }
        d.QuadPart = -3000000LL; /* 300ms poll */
        (void)KeDelayExecutionThread(0, 0, &d);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static void o1d_vsync_timer_cb(PVOID Timer, PVOID Context) {
    (void)Timer;
    o1d_vsync_tick((O1DISP_ADAPTER *)Context);
}

static void o1d_refresh_dpc(PVOID Dpc, PVOID DeferredContext, PVOID SysArg1, PVOID SysArg2) {
    (void)Dpc; (void)SysArg1; (void)SysArg2;
    o1d_vsync_tick((O1DISP_ADAPTER *)DeferredContext);
}

/* ---------- Brightness Interface Callbacks ---------- */

static void o1d_iface_ref(PVOID Context)   { (void)Context; }
static void o1d_iface_deref(PVOID Context) { (void)Context; }

static NTSTATUS o1d_bright_get_possible(PVOID Context, ULONG BufferSize, UCHAR *LevelCount, UCHAR *Levels) {
    (void)Context;
    if (!LevelCount || !Levels) return STATUS_INVALID_PARAMETER;
    if (BufferSize < 101U) return STATUS_BUFFER_TOO_SMALL;
    for (ULONG i = 0; i <= 100U; ++i) Levels[i] = (UCHAR)i;
    *LevelCount = 101U;
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_bright_set(PVOID Context, UCHAR Brightness) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a) return STATUS_INVALID_PARAMETER;
    o1d_apply_brightness_hw(a, Brightness);
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_bright_get(PVOID Context, UCHAR *Brightness) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !Brightness) return STATUS_INVALID_PARAMETER;
    *Brightness = a->BrightnessPct;
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_bright_get_caps(PVOID Context, ULONG *BrightnessCaps) {
    (void)Context;
    if (!BrightnessCaps) return STATUS_INVALID_PARAMETER;
    *BrightnessCaps = 1U; /* SmoothBrightness */
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_bright_set_state(PVOID Context, ULONG State) {
    (void)Context; (void)State;
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_bright_set_opt(PVOID Context, ULONG OptLevel) {
    (void)Context; (void)OptLevel;
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_bright_get_reduction(PVOID Context, PVOID Info) {
    (void)Context;
    if (Info) o1d_memzero(Info, 12u);
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_bright3_set(PVOID Context, ULONG ChildUid, DXGK_BRIGHTNESS_SET_IN *pIn) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || ChildUid != 0U || !pIn) return STATUS_INVALID_PARAMETER;
    o1d_apply_brightness_millinits_hw(a, pIn->BrightnessMillinits);
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_bright3_get(PVOID Context, ULONG ChildUid, DXGK_BRIGHTNESS_GET_OUT *pOut) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || ChildUid != 0U || !pOut) return STATUS_INVALID_PARAMETER;
    pOut->CurrentBrightnessMillinits = a->BrightnessMillinits;
    pOut->TargetBrightnessMillinits = a->BrightnessMillinits;
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_bright3_get_caps(PVOID Context, ULONG ChildUid, ULONG *pCaps) {
    (void)Context;
    if (ChildUid != 0U || !pCaps) return STATUS_INVALID_PARAMETER;
    *pCaps = 0x05U; /* SmoothBrightness (bit0) | NitsBrightness (bit2) */
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_bright3_get_nit_ranges(PVOID Context, ULONG ChildUid, DXGK_BRIGHTNESS_GET_NIT_RANGES_OUT *pOut) {
    (void)Context;
    if (ChildUid != 0U || !pOut) return STATUS_INVALID_PARAMETER;
    o1d_memzero(pOut, sizeof(*pOut));
    pOut->NormalRangeCount = 1U;
    pOut->RangeCount = 1U;
    pOut->PreferredMaximumBrightness = O1_NITS_MAX_MILLI;
    pOut->SupportedRanges[0].MinimumLevelMillinit = O1_NITS_MIN_MILLI;
    pOut->SupportedRanges[0].MaximumLevelMillinit = O1_NITS_MAX_MILLI;
    pOut->SupportedRanges[0].StepSizeMillinit = O1_NITS_STEP_MILLI;
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_bright3_set_opt(PVOID Context, ULONG ChildUid, ULONG OptLevel) {
    (void)Context; (void)ChildUid; (void)OptLevel;
    return STATUS_SUCCESS;
}

/* =========================================================================
 * KMDOD DDI Callbacks
 * ========================================================================= */

static NTSTATUS o1d_AddDevice(PVOID PhysicalDeviceObject, PVOID *MiniportDeviceContext) {
    if (!PhysicalDeviceObject || !MiniportDeviceContext) return STATUS_INVALID_PARAMETER;
    *MiniportDeviceContext = NULL;
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(O1DISP_ADAPTER), O1DISP_POOL_TAG);
    if (!a) return STATUS_NO_MEMORY;
    o1d_memzero(a, sizeof(O1DISP_ADAPTER));
    a->PhysicalDeviceObject = PhysicalDeviceObject;
    a->BrightnessPct = 75U;
    a->BrightnessMillinits = O1_NITS_DEFAULT_MILLI;
    a->ActivePixelFormat = D3DDDIFMT_A8R8G8B8;
    a->CurrentModeIdx = 0U; /* 120 Hz default */
    a->Rotation = D3DKMDT_VPPR_IDENTITY;
    o1d_build_edid_256(a->Edid);
    o1d_build_dp_fallback_edid_128(a->DpEdid);
    a->DpEdidLen = 128U;
    a->DpWidth = 1920U; a->DpHeight = 1080U; a->DpPitch = 1920U * 4U;
    a->DpHfp = 88U; a->DpHsync = 44U; a->DpHbp = 148U;
    a->DpVfp = 4U;  a->DpVsync = 5U;  a->DpVbp = 36U;
    a->DpPclkKhz = 148500U; a->DpFps = 60U; a->DpBpc = 8U;
    a->DpMaxPclkKhz = 720000U;
    a->DpFbMaxW = O1_DP_FALLBACK_WIDTH; a->DpFbMaxH = O1_DP_FALLBACK_HEIGHT;
    a->DpModes[0] = (O1_DP_MODE_DESC){ 1920U, 1080U, 88U, 44U, 148U, 4U, 5U, 36U, 148500U, 60U, 1U };
    a->DpModeCount = 1U;
    o1d_log_str(a, "=== o1disp-dijun v1.0.0.7 AddDevice (1440x3200 OLED + External DP DPU Pipe1 Multi-Mode) ===\r\n");
    o1d_log_flush(a);
    *MiniportDeviceContext = a;
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_StartDevice(
    PVOID Context,
    DXGK_START_INFO *DxgkStartInfo,
    DXGKRNL_INTERFACE *DxgkInterface,
    ULONG *NumberOfVideoPresentSources,
    ULONG *NumberOfChildren)
{
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !DxgkStartInfo || !DxgkInterface || !NumberOfVideoPresentSources || !NumberOfChildren) {
        return STATUS_INVALID_PARAMETER;
    }

    o1d_memcpy(&a->StartInfo, DxgkStartInfo, sizeof(DXGK_START_INFO));
    o1d_memcpy(&a->DxgkIf, DxgkInterface, sizeof(DXGKRNL_INTERFACE));

    /* Map DPU (0xE7000000), MEDIA1_CRG (0xE7A00000), and Single-DSI0 (0xE8081000) — NEVER touch DSI1! */
    a->DpuMmio       = (volatile uint8_t *)MmMapIoSpace(O1_DPU_PHYS_BASE,  O1_DPU_MMIO_SIZE, 0);
    a->Media1CrgMmio = (volatile uint8_t *)MmMapIoSpace(O1_MEDIA1_CRG_PHYS, O1_MEDIA1_CRG_SIZE, 0);
    a->Dsi0Mmio      = (volatile uint8_t *)MmMapIoSpace(O1_DSI0_PHYS_BASE, O1_DSI_MMIO_SIZE, 0);
    a->Dsi1Mmio = NULL;
    if (a->Dsi0Mmio) a->Dsi0StatusInit = *(volatile uint32_t *)(a->Dsi0Mmio + O1_DSI_REG_CORE_STATUS);
    a->Dsi1StatusInit = 0U;

    /* Discover fallback framebuffer from DPU RCH0 hardware */
    o1d_discover_dpu_fb(a);

    /* Acquire true POST Display Ownership from BasicDisplay.sys via DXGKRNL_INTERFACE+0xD8 */
    a->AcqPostStatus = (ULONG)STATUS_NOT_SUPPORTED;
    if (a->DxgkIf.DxgkCbAcquirePostDisplayOwnership) {
        DXGK_DISPLAY_INFORMATION postInfo;
        o1d_memzero(&postInfo, sizeof(postInfo));
        NTSTATUS ast = a->DxgkIf.DxgkCbAcquirePostDisplayOwnership(a->DxgkIf.DeviceHandle, &postInfo);
        a->AcqPostStatus = (ULONG)ast;
        if (NT_SUCCESS(ast) && postInfo.Width >= 640U && postInfo.Height >= 480U &&
            postInfo.PhysicAddress.QuadPart != 0) {
            o1d_memcpy(&a->DispInfo, &postInfo, sizeof(DXGK_DISPLAY_INFORMATION));
            if (a->DispInfo.ColorFormat == 0U) a->DispInfo.ColorFormat = D3DDDIFMT_A8R8G8B8;
            if (a->DispInfo.TargetId == D3DDDI_ID_UNINITIALIZED) a->DispInfo.TargetId = 0U;
        }
    }

    /* Map framebuffer Write-Combined (cache type 2 = MmWriteCombined, fallback 0 = NonCached) */
    a->FbSize = (SIZE_T)a->DispInfo.Pitch * (SIZE_T)a->DispInfo.Height;
    if (a->FbSize == 0) a->FbSize = (SIZE_T)O1_DEFAULT_PITCH * (SIZE_T)O1_DEFAULT_HEIGHT;
    a->FbVa = (uint8_t *)MmMapIoSpace((ULONGLONG)a->DispInfo.PhysicAddress.QuadPart, a->FbSize, 2);
    if (!a->FbVa) {
        a->FbVa = (uint8_t *)MmMapIoSpace((ULONGLONG)a->DispInfo.PhysicAddress.QuadPart, a->FbSize, 0);
    }

    *NumberOfVideoPresentSources = 2U;
    *NumberOfChildren = 2U;
    a->Started = 1U;
    a->Visible = 1U;
    a->DpVisible = 1U;
    a->VSyncEnabled = 0U;
    (void)KeQueryPerformanceCounter(&a->QpcFreq);

    /* Allocate physically contiguous Write-Combined framebuffer (try 2560x1440x4 first, fallback 1920x1080x4) */
    {
        LARGE_INTEGER lo, hi32, hi64, bnd;
        lo.QuadPart   = 0LL;
        hi32.QuadPart = 0x00000000FFFFFFFFLL;
        hi64.QuadPart = 0x00000FFFFFFFFFFFLL; /* 44-bit DPU RDMA PA limit */
        bnd.QuadPart  = 0LL;
        SIZE_T sz2k   = (SIZE_T)O1_DP_MAX_WIDTH * (SIZE_T)O1_DP_MAX_HEIGHT * 4U;
        SIZE_T sz1080 = (SIZE_T)O1_DP_FALLBACK_WIDTH * (SIZE_T)O1_DP_FALLBACK_HEIGHT * 4U;
        a->DpFbVa = (uint8_t *)MmAllocateContiguousMemorySpecifyCache(sz2k, lo, hi32, bnd, 2);
        if (!a->DpFbVa) a->DpFbVa = (uint8_t *)MmAllocateContiguousMemorySpecifyCache(sz2k, lo, hi64, bnd, 2);
        if (a->DpFbVa) {
            a->DpFbSize = sz2k;
            a->DpFbMaxW = O1_DP_MAX_WIDTH;
            a->DpFbMaxH = O1_DP_MAX_HEIGHT;
        } else {
            a->DpFbSize = sz1080;
            a->DpFbMaxW = O1_DP_FALLBACK_WIDTH;
            a->DpFbMaxH = O1_DP_FALLBACK_HEIGHT;
            a->DpFbVa = (uint8_t *)MmAllocateContiguousMemorySpecifyCache(sz1080, lo, hi32, bnd, 2);
            if (!a->DpFbVa) a->DpFbVa = (uint8_t *)MmAllocateContiguousMemorySpecifyCache(sz1080, lo, hi64, bnd, 2);
            if (!a->DpFbVa) a->DpFbVa = (uint8_t *)MmAllocateContiguousMemorySpecifyCache(sz1080, lo, hi64, bnd, 0);
        }
        if (a->DpFbVa) {
            LARGE_INTEGER pa = MmGetPhysicalAddress(a->DpFbVa);
            a->DpFbPhys = (uint64_t)pa.QuadPart;
            o1d_memzero(a->DpFbVa, a->DpFbSize);
            __asm__ volatile("dmb ishst" ::: "memory");
        }
    }

    /* Launch lightweight background bridge thread to sync External DP hotplug & EDID from o1dp.sys */
    __atomic_store_n(&a->DpThreadStop, 0, __ATOMIC_RELEASE);
    {
        HANDLE th = NULL;
        if (NT_SUCCESS(PsCreateSystemThread(&th, 0x001F03FFU, NULL, NULL, NULL, o1d_dp_bridge_thread, a))) {
            (void)ObReferenceObjectByHandle(th, 0x001F03FFU, NULL, 0, &a->DpThreadObj, NULL);
            (void)ZwClose(th);
        }
    }

    /* Start precision 120 Hz (8.3333 ms) High-Resolution VSync + DPU scanout timer */
    a->VSyncTimer = ExAllocateTimer((PVOID)o1d_vsync_timer_cb, a, EX_TIMER_HIGH_RESOLUTION);
    if (a->VSyncTimer) {
        (void)ExSetTimer(a->VSyncTimer, -g_o1_modes[0].period_100ns, g_o1_modes[0].period_100ns, NULL);
    } else {
        KeInitializeDpc(a->RefreshDpc, (PVOID)o1d_refresh_dpc, a);
        KeInitializeTimer(a->RefreshTimer);
        (void)KeSetTimerEx(a->RefreshTimer, -g_o1_modes[0].period_100ns, (LONG)g_o1_modes[0].timer_ms, a->RefreshDpc);
        a->TimerActive = 1U;
    }

    o1d_log_str(a, "StartDevice OK if_sz="); o1d_log_dec(a, a->DxgkIf.Size);
    o1d_log_str(a, " if_ver=0x"); o1d_log_hex(a, a->DxgkIf.Version, 8);
    o1d_log_str(a, " acq_post=0x"); o1d_log_hex(a, a->AcqPostStatus, 8);
    o1d_log_str(a, " hrt="); o1d_log_dec(a, a->VSyncTimer ? 1 : 0);
    o1d_log_str(a, " qpc="); o1d_log_dec(a, a->QpcFreq.QuadPart);
    o1d_log_str(a, "\r\nFB phys=0x"); o1d_log_hex(a, (uint64_t)a->DispInfo.PhysicAddress.QuadPart, 10);
    o1d_log_str(a, " w="); o1d_log_dec(a, a->DispInfo.Width);
    o1d_log_str(a, " h="); o1d_log_dec(a, a->DispInfo.Height);
    o1d_log_str(a, " pitch="); o1d_log_dec(a, a->DispInfo.Pitch);
    o1d_log_str(a, " fmt="); o1d_log_dec(a, a->DispInfo.ColorFormat);
    o1d_log_str(a, " va="); o1d_log_hex(a, (uint64_t)(uintptr_t)a->FbVa, 16);
    o1d_log_str(a, "\r\nDSI0_ST=0x"); o1d_log_hex(a, a->Dsi0StatusInit, 8);
    o1d_log_str(a, " DP_FB pa=0x"); o1d_log_hex(a, a->DpFbPhys, 10);
    o1d_log_str(a, " va="); o1d_log_hex(a, (uint64_t)(uintptr_t)a->DpFbVa, 16);
    o1d_log_str(a, "\r\n");
    o1d_log_flush(a);
    return STATUS_SUCCESS;
}

static void o1d_cleanup_hw(O1DISP_ADAPTER *a) {
    if (!a) return;
    a->VSyncEnabled = 0U;
    a->Started = 0U;
    __atomic_store_n(&a->DpThreadStop, 1, __ATOMIC_RELEASE);
    if (a->DpThreadObj) {
        (void)KeWaitForSingleObject(a->DpThreadObj, 0, 0, 0, NULL);
        ObDereferenceObject(a->DpThreadObj);
        a->DpThreadObj = NULL;
    }
    o1d_dp_dpu_stop(a);
    if (a->VSyncTimer) {
        (void)ExDeleteTimer(a->VSyncTimer, 1U, 1U, NULL);
        a->VSyncTimer = NULL;
    }
    if (a->TimerActive) {
        (void)KeCancelTimer(a->RefreshTimer);
        a->TimerActive = 0U;
    }
    if (a->DpFbVa) { MmFreeContiguousMemory(a->DpFbVa); a->DpFbVa = NULL; a->DpFbPhys = 0ULL; }
    if (a->FbVa) { MmUnmapIoSpace(a->FbVa, a->FbSize); a->FbVa = NULL; }
    if (a->Dsi1Mmio) { MmUnmapIoSpace((PVOID)a->Dsi1Mmio, O1_DSI_MMIO_SIZE); a->Dsi1Mmio = NULL; }
    if (a->Dsi0Mmio)      { MmUnmapIoSpace((PVOID)a->Dsi0Mmio,      O1_DSI_MMIO_SIZE);   a->Dsi0Mmio      = NULL; }
    if (a->Media1CrgMmio) { MmUnmapIoSpace((PVOID)a->Media1CrgMmio, O1_MEDIA1_CRG_SIZE); a->Media1CrgMmio = NULL; }
    if (a->DpuMmio)       { MmUnmapIoSpace((PVOID)a->DpuMmio,       O1_DPU_MMIO_SIZE);   a->DpuMmio       = NULL; }
}

static NTSTATUS o1d_StopDevice(PVOID Context) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (a) {
        o1d_log_str(a, "StopDevice pres="); o1d_log_dec(a, a->PresentCount);
        o1d_log_str(a, " ticks="); o1d_log_dec(a, a->TimerTicks);
        o1d_log_str(a, "\r\n");
        o1d_log_flush(a);
        o1d_cleanup_hw(a);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_RemoveDevice(PVOID Context) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (a) {
        o1d_cleanup_hw(a);
        ExFreePoolWithTag(a, O1DISP_POOL_TAG);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_DispatchIoRequest(PVOID Context, ULONG VidPnSourceId, PVOID VideoRequestPacket) {
    (void)Context; (void)VidPnSourceId; (void)VideoRequestPacket;
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS o1d_QueryChildRelations(PVOID Context, DXGK_CHILD_DESCRIPTOR *ChildRelations, ULONG ChildRelationsSize) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !ChildRelations || ChildRelationsSize < 3U * sizeof(DXGK_CHILD_DESCRIPTOR)) {
        return STATUS_INVALID_PARAMETER;
    }
    o1d_memzero(ChildRelations, ChildRelationsSize);
    /* Child 0: Internal OLED panel (TypeIntegratedDisplay, 256B EDID, HDR10/120Hz) */
    ChildRelations[0].ChildDeviceType = TypeIntegratedDisplay;
    ChildRelations[0].IntegratedDisplay.InterfaceTechnology = D3DKMDT_VOT_INTERNAL;
    ChildRelations[0].IntegratedDisplay.DescriptorLength = 256U;
    ChildRelations[0].HpdAwareness = HpdAwarenessAlwaysConnected;
    ChildRelations[0].AcpiUid = a->DispInfo.AcpiId;
    ChildRelations[0].ChildUid = 0U;
    /* Child 1: External USB-C DisplayPort (TypeVideoOutput, dynamic HPD via o1dp bridge) */
    ChildRelations[1].ChildDeviceType = TypeVideoOutput;
    ChildRelations[1].VideoOutput.InterfaceTechnology = D3DKMDT_VOT_DISPLAYPORT_EXTERNAL;
    ChildRelations[1].VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
    ChildRelations[1].VideoOutput.SupportsSdtvModes = 0U;
    ChildRelations[1].HpdAwareness = HpdAwarenessInterruptible;
    ChildRelations[1].AcpiUid = 0U;
    ChildRelations[1].ChildUid = 1U;
    /* ChildRelations[2] remains zero-filled sentinel */
    o1d_log_str(a, "QueryChildRelations Dual: Child0=OLED Child1=ExternalDP\r\n");
    o1d_log_flush(a);
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_QueryChildStatus(PVOID Context, DXGK_CHILD_STATUS *ChildStatus, BOOLEAN NonDestructiveOnly) {
    (void)NonDestructiveOnly;
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !ChildStatus || ChildStatus->ChildUid > 1U) return STATUS_INVALID_PARAMETER;
    if (ChildStatus->Type == StatusConnection) {
        if (ChildStatus->ChildUid == 0U) {
            ChildStatus->HotPlug.Connected = a->Started ? 1U : 0U;
        } else {
            ChildStatus->HotPlug.Connected = (a->Started && a->DpConnected) ? 1U : 0U;
        }
        return STATUS_SUCCESS;
    }
    if (ChildStatus->Type == StatusRotation) {
        ChildStatus->Rotation.Angle = 0U;
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS o1d_QueryDeviceDescriptor(PVOID Context, ULONG ChildUid, DXGK_DEVICE_DESCRIPTOR *DeviceDescriptor) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || ChildUid > 1U || !DeviceDescriptor || !DeviceDescriptor->DescriptorBuffer) {
        return STATUS_INVALID_PARAMETER;
    }
    const uint8_t *edid = (ChildUid == 0U) ? a->Edid : a->DpEdid;
    ULONG edidLen       = (ChildUid == 0U) ? 256U    : (a->DpEdidLen ? a->DpEdidLen : 128U);
    if (ChildUid == 1U && !a->DpConnected) {
        return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
    }
    if (a->DescCount < 16U) {
        a->DescCount++;
        o1d_log_str(a, "QueryDesc uid="); o1d_log_dec(a, ChildUid);
        o1d_log_str(a, " off="); o1d_log_dec(a, DeviceDescriptor->DescriptorOffset);
        o1d_log_str(a, " len="); o1d_log_dec(a, DeviceDescriptor->DescriptorLength);
        o1d_log_str(a, " tot="); o1d_log_dec(a, edidLen);
        o1d_log_str(a, "\r\n");
        o1d_log_flush(a);
    }
    if (DeviceDescriptor->DescriptorOffset >= edidLen) {
        return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
    }
    ULONG avail = edidLen - DeviceDescriptor->DescriptorOffset;
    ULONG n = (DeviceDescriptor->DescriptorLength < avail) ? DeviceDescriptor->DescriptorLength : avail;
    o1d_memcpy(DeviceDescriptor->DescriptorBuffer, edid + DeviceDescriptor->DescriptorOffset, n);
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_SetPowerState(PVOID Context, ULONG HardwareUid, ULONG DevicePowerState, ULONG ActionType) {
    (void)Context; (void)HardwareUid; (void)DevicePowerState; (void)ActionType;
    return STATUS_SUCCESS;
}

static void o1d_ResetDevice(PVOID Context) { (void)Context; }
static void o1d_Unload(void) {}

static NTSTATUS o1d_QueryInterface(PVOID Context, DXGK_QUERY_INTERFACE *QueryInterface) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !QueryInterface || !QueryInterface->InterfaceType || !QueryInterface->Interface) {
        return STATUS_INVALID_PARAMETER;
    }
    if (o1d_guid_eq(QueryInterface->InterfaceType, &GUID_DEVINTERFACE_BRIGHTNESS_V3) &&
        QueryInterface->Size >= sizeof(DXGK_BRIGHTNESS_INTERFACE_3) && QueryInterface->Version >= 3U) {
        DXGK_BRIGHTNESS_INTERFACE_3 *bi = (DXGK_BRIGHTNESS_INTERFACE_3 *)QueryInterface->Interface;
        o1d_memzero(bi, sizeof(*bi));
        bi->Header.Size = sizeof(*bi);
        bi->Header.Version = 3U;
        bi->Header.Context = a;
        bi->Header.InterfaceReference = o1d_iface_ref;
        bi->Header.InterfaceDereference = o1d_iface_deref;
        bi->SetBrightness3 = o1d_bright3_set;
        bi->GetBrightness3 = o1d_bright3_get;
        bi->GetCaps3 = o1d_bright3_get_caps;
        bi->GetNitRanges3 = o1d_bright3_get_nit_ranges;
        bi->SetBacklightOptimization3 = o1d_bright3_set_opt;
        o1d_log_str(a, "QueryInterface BRIGHTNESS_V3 (Nits) OK\r\n");
        o1d_log_flush(a);
        return STATUS_SUCCESS;
    }
    if (o1d_guid_eq(QueryInterface->InterfaceType, &GUID_DEVINTERFACE_BRIGHTNESS_V2) &&
        QueryInterface->Size >= sizeof(DXGK_BRIGHTNESS_INTERFACE_2) && QueryInterface->Version >= 2U) {
        DXGK_BRIGHTNESS_INTERFACE_2 *bi = (DXGK_BRIGHTNESS_INTERFACE_2 *)QueryInterface->Interface;
        o1d_memzero(bi, sizeof(*bi));
        bi->Header.Size = sizeof(*bi);
        bi->Header.Version = 2U;
        bi->Header.Context = a;
        bi->Header.InterfaceReference = o1d_iface_ref;
        bi->Header.InterfaceDereference = o1d_iface_deref;
        bi->GetPossibleBrightness = o1d_bright_get_possible;
        bi->SetBrightness = o1d_bright_set;
        bi->GetBrightness = o1d_bright_get;
        bi->GetBrightnessCaps = o1d_bright_get_caps;
        bi->SetBrightnessState = o1d_bright_set_state;
        bi->SetBacklightOptimization = o1d_bright_set_opt;
        bi->GetBacklightReduction = o1d_bright_get_reduction;
        o1d_log_str(a, "QueryInterface BRIGHTNESS_V2 OK\r\n");
        o1d_log_flush(a);
        return STATUS_SUCCESS;
    }
    if (o1d_guid_eq(QueryInterface->InterfaceType, &GUID_DEVINTERFACE_BRIGHTNESS_V1) &&
        QueryInterface->Size >= sizeof(DXGK_BRIGHTNESS_INTERFACE) && QueryInterface->Version >= 1U) {
        DXGK_BRIGHTNESS_INTERFACE *bi = (DXGK_BRIGHTNESS_INTERFACE *)QueryInterface->Interface;
        o1d_memzero(bi, sizeof(*bi));
        bi->Header.Size = sizeof(*bi);
        bi->Header.Version = 1U;
        bi->Header.Context = a;
        bi->Header.InterfaceReference = o1d_iface_ref;
        bi->Header.InterfaceDereference = o1d_iface_deref;
        bi->GetPossibleBrightness = o1d_bright_get_possible;
        bi->SetBrightness = o1d_bright_set;
        bi->GetBrightness = o1d_bright_get;
        o1d_log_str(a, "QueryInterface BRIGHTNESS_V1 OK\r\n");
        o1d_log_flush(a);
        return STATUS_SUCCESS;
    }
    if (a->QiCount < 16U) {
        a->QiCount++;
        o1d_log_str(a, "QI guid="); o1d_log_hex(a, QueryInterface->InterfaceType->Data1, 8);
        o1d_log_str(a, "-"); o1d_log_hex(a, QueryInterface->InterfaceType->Data2, 4);
        o1d_log_str(a, " sz="); o1d_log_dec(a, QueryInterface->Size);
        o1d_log_str(a, " ver="); o1d_log_dec(a, QueryInterface->Version);
        o1d_log_str(a, "\r\n");
        o1d_log_flush(a);
    }
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS o1d_QueryAdapterInfo(PVOID Context, const DXGKARG_QUERYADAPTERINFO *pQai) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!pQai || !pQai->pOutputData) return STATUS_INVALID_PARAMETER;
    if (a && a->QaiCount < 24U) {
        a->QaiCount++;
        o1d_log_str(a, "QAI type="); o1d_log_dec(a, pQai->Type);
        o1d_log_str(a, " out="); o1d_log_dec(a, pQai->OutputDataSize);
        o1d_log_str(a, "\r\n");
        o1d_log_flush(a);
    }

    if (pQai->Type == DXGKQAITYPE_DRIVERCAPS) {
        if (pQai->OutputDataSize < 592U) return STATUS_BUFFER_TOO_SMALL;
        uint8_t *caps = (uint8_t *)pQai->pOutputData;
        o1d_memzero(caps, pQai->OutputDataSize);
        /* Verified exact offsets from Build 26200 BasicDisplay.sys + dxgkrnl.sys (0x1400e87e4 / 0x1400f6c40) */
        *(uint64_t *)(caps + 0)   = 0xFFFFFFFFFFFFFFFFULL; /* HighestAcceptableAddress */
        *(uint32_t *)(caps + 24)  = 64U;                   /* MaxPointerWidth */
        *(uint32_t *)(caps + 28)  = 64U;                   /* MaxPointerHeight */
        *(uint32_t *)(caps + 32)  = 7U;                    /* PointerCaps: Mono|Color|Masked */
        *(uint32_t *)(caps + 64)  = 1U;                    /* SchedulingCaps.MultiEngineAware */
        /* Build 26200 dxgkrnl DpiInitializeEx (0x1401f8d84) caps KMDOD (IOCTL 0x230043) below WDDM 2.4
         * (DxgkDdiUpdateMonitorLinkInfo & DxgkDdiSetTimingsFromVidPn are zeroed for KMDOD, making WDDM >= 2.4
         * abort in _UpdateMonitorLinkInfo with 0xC00000BB). WDDM 2.3 (0x2300) enables 120/90/60Hz + BRIGHTNESS_V3. */
        *(uint32_t *)(caps + 336) = DXGKDDI_WDDMv2_3;      /* WDDMVersion = 0x2300 (max safe KMDOD WDDM) */
        *(uint16_t *)(caps + 536) = 0x0101U;               /* SupportNonVGA=1 | SupportSmoothRotation=1 */
        return STATUS_SUCCESS;
    }
    if (pQai->Type == DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION) {
        if (pQai->OutputDataSize < 4U) return STATUS_BUFFER_TOO_SMALL;
        *(uint32_t *)pQai->pOutputData = 0x0AU; /* VirtualModeSupport (0x02) | HdrARGB10ScanoutSupport (0x08) */
        return STATUS_SUCCESS;
    }
    if (pQai->Type == DXGKQAITYPE_INTEGRATED_DISPLAY_DESCRIPTOR2) {
        if (pQai->OutputDataSize < sizeof(DXGK_QUERYINTEGRATEDDISPLAYOUT2)) return STATUS_BUFFER_TOO_SMALL;
        if (pQai->pInputData && pQai->InputDataSize >= 4U && *(const ULONG *)pQai->pInputData != 0U) {
            return STATUS_INVALID_PARAMETER;
        }
        uint32_t w = (a && a->DispInfo.Width >= 640U) ? a->DispInfo.Width : O1_DEFAULT_WIDTH;
        uint32_t h = (a && a->DispInfo.Height >= 480U) ? a->DispInfo.Height : O1_DEFAULT_HEIGHT;
        o1d_fill_integrated_display_out2((DXGK_QUERYINTEGRATEDDISPLAYOUT2 *)pQai->pOutputData, w, h);
        if (a) {
            o1d_log_str(a, "QAI23 IntegratedDisplay2 OK link=0x003e hdr10=1\r\n");
            o1d_log_flush(a);
        }
        return STATUS_SUCCESS;
    }
    if (pQai->Type == DXGKQAITYPE_QUERYCOLORIMETRYOVERRIDES) {
        if (pQai->OutputDataSize < sizeof(DXGK_COLORIMETRY)) return STATUS_BUFFER_TOO_SMALL;
        o1d_fill_colorimetry((DXGK_COLORIMETRY *)pQai->pOutputData);
        if (a) {
            o1d_log_str(a, "QAI19 Colorimetry OK\r\n");
            o1d_log_flush(a);
        }
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS o1d_SetPointerPosition(PVOID Context, const PVOID pPos) {
    (void)Context; (void)pPos;
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS o1d_SetPointerShape(PVOID Context, const PVOID pShape) {
    (void)Context; (void)pShape;
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS o1d_Escape(PVOID Context, const PVOID pEscape) {
    (void)Context; (void)pEscape;
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS o1d_IsSupportedVidPn(PVOID Context, DXGKARG_ISSUPPORTEDVIDPN *pArg) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !pArg) return STATUS_INVALID_PARAMETER;
    pArg->IsVidPnSupported = 0U;
    if (!pArg->hDesiredVidPn || !a->DxgkIf.DxgkCbQueryVidPnInterface) {
        pArg->IsVidPnSupported = 1U;
        return STATUS_SUCCESS;
    }
    const DXGK_VIDPN_INTERFACE *pVidPnIf = NULL;
    NTSTATUS st = a->DxgkIf.DxgkCbQueryVidPnInterface(pArg->hDesiredVidPn, 1U, &pVidPnIf);
    if (!NT_SUCCESS(st) || !pVidPnIf) return st;

    HANDLE hTop = NULL;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *pTopIf = NULL;
    st = pVidPnIf->pfnGetTopology(pArg->hDesiredVidPn, &hTop, &pTopIf);
    if (!NT_SUCCESS(st) || !hTop || !pTopIf) return st;

    /* Dual-display 1-to-1 topology check: allow Source 0->Target 0 and/or Source 1->Target 1 only */
    const D3DKMDT_VIDPN_PRESENT_PATH *pPath = NULL;
    st = pTopIf->pfnAcquireFirstPathInfo(hTop, &pPath);
    if (st == STATUS_GRAPHICS_DATASET_IS_EMPTY) {
        pArg->IsVidPnSupported = 1U;
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(st)) return st;

    int ok = 1;
    uint32_t seenSrc = 0U, seenTgt = 0U, cnt = 0U;
    while (pPath) {
        ULONG sId = pPath->VidPnSourceId;
        ULONG tId = pPath->VidPnTargetId;
        cnt++;
        if (sId > 1U || tId > 1U || sId != tId ||
            (seenSrc & (1U << sId)) != 0U || (seenTgt & (1U << tId)) != 0U) {
            ok = 0;
        } else {
            seenSrc |= (1U << sId);
            seenTgt |= (1U << tId);
        }
        const D3DKMDT_VIDPN_PRESENT_PATH *pNext = NULL;
        NTSTATUS nst = pTopIf->pfnAcquireNextPathInfo(hTop, pPath, &pNext);
        (void)pTopIf->pfnReleasePathInfo(hTop, pPath);
        if (nst == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET || !NT_SUCCESS(nst)) break;
        pPath = pNext;
    }
    pArg->IsVidPnSupported = ok ? 1U : 0U;
    if (a->SuppCount < 12U) {
        a->SuppCount++;
        o1d_log_str(a, "IsSupp paths="); o1d_log_dec(a, cnt);
        o1d_log_str(a, " m=0x"); o1d_log_hex(a, seenSrc, 1);
        o1d_log_str(a, " ok="); o1d_log_dec(a, pArg->IsVidPnSupported);
        o1d_log_str(a, "\r\n");
        o1d_log_flush(a);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_RecommendFunctionalVidPn(PVOID Context, const DXGKARG_RECOMMENDFUNCTIONALVIDPN *pArg) {
    (void)Context; (void)pArg;
    return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
}

static NTSTATUS o1d_fill_source_modes(O1DISP_ADAPTER *a, ULONG srcId, HANDLE hSet, const DXGK_VIDPNSOURCEMODESET_INTERFACE *pIf) {
    if (srcId == 1U && a->DpModeCount > 0U) {
        for (uint32_t i = 0U; i < a->DpModeCount; ++i) {
            uint32_t w = a->DpModes[i].width;
            uint32_t h = a->DpModes[i].height;
            int dup = 0;
            for (uint32_t j = 0U; j < i; ++j) {
                if (a->DpModes[j].width == w && a->DpModes[j].height == h) { dup = 1; break; }
            }
            if (dup) continue;
            D3DKMDT_VIDPN_SOURCE_MODE *pMode = NULL;
            NTSTATUS st = pIf->pfnCreateNewModeInfo(hSet, &pMode);
            if (!NT_SUCCESS(st) || !pMode) return st;
            pMode->Type = D3DKMDT_RMT_GRAPHICS;
            pMode->PrimSurfSize.cx = w;
            pMode->PrimSurfSize.cy = h;
            pMode->VisibleRegionSize.cx = w;
            pMode->VisibleRegionSize.cy = h;
            pMode->Stride = w * 4U;
            pMode->PixelFormat = D3DDDIFMT_A8R8G8B8;
            pMode->ColorBasis = D3DKMDT_CB_SRGB;
            pMode->PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
            st = pIf->pfnAddMode(hSet, pMode);
            if (!NT_SUCCESS(st)) {
                (void)pIf->pfnReleaseModeInfo(hSet, pMode);
                if (st != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) return st;
            }
        }
        return STATUS_SUCCESS;
    }
    D3DKMDT_VIDPN_SOURCE_MODE *pMode = NULL;
    NTSTATUS st = pIf->pfnCreateNewModeInfo(hSet, &pMode);
    if (!NT_SUCCESS(st) || !pMode) return st;
    uint32_t w = (srcId == 1U) ? a->DpWidth  : a->DispInfo.Width;
    uint32_t h = (srcId == 1U) ? a->DpHeight : a->DispInfo.Height;
    uint32_t p = (srcId == 1U) ? a->DpPitch  : a->DispInfo.Pitch;
    pMode->Type = D3DKMDT_RMT_GRAPHICS;
    pMode->PrimSurfSize.cx = w;
    pMode->PrimSurfSize.cy = h;
    pMode->VisibleRegionSize.cx = w;
    pMode->VisibleRegionSize.cy = h;
    pMode->Stride = p;
    pMode->PixelFormat = D3DDDIFMT_A8R8G8B8;
    pMode->ColorBasis = D3DKMDT_CB_SRGB;
    pMode->PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
    st = pIf->pfnAddMode(hSet, pMode);
    if (!NT_SUCCESS(st)) {
        (void)pIf->pfnReleaseModeInfo(hSet, pMode);
        if (st != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) return st;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_fill_target_modes(O1DISP_ADAPTER *a, ULONG tgtId, HANDLE hSet, const DXGK_VIDPNTARGETMODESET_INTERFACE *pIf) {
    if (tgtId == 1U) {
        uint32_t n = a->DpModeCount ? a->DpModeCount : 1U;
        for (uint32_t i = 0U; i < n; ++i) {
            const O1_DP_MODE_DESC *dm = &a->DpModes[i];
            D3DKMDT_VIDPN_TARGET_MODE *pMode = NULL;
            NTSTATUS st = pIf->pfnCreateNewModeInfo(hSet, &pMode);
            if (!NT_SUCCESS(st) || !pMode) return st;
            o1d_fill_dp_signal_info(&pMode->VideoSignalInfo, dm->width, dm->height,
                                    dm->hfp, dm->hsync, dm->hbp,
                                    dm->vfp, dm->vsync, dm->vbp,
                                    dm->pclk_khz, dm->fps);
            ULONG pref = dm->preferred ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
            pMode->WireFormatAndPreference = pref | D3DKMDT_WIRE_RGB_BPC8;
            st = pIf->pfnAddMode(hSet, pMode);
            if (!NT_SUCCESS(st)) {
                (void)pIf->pfnReleaseModeInfo(hSet, pMode);
                if (st != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) return st;
            }
        }
        return STATUS_SUCCESS;
    }
    /* Target 0: Internal OLED 120/90/60 Hz */
    for (uint32_t i = 0; i < O1_NUM_MODES; ++i) {
        D3DKMDT_VIDPN_TARGET_MODE *pMode = NULL;
        NTSTATUS st = pIf->pfnCreateNewModeInfo(hSet, &pMode);
        if (!NT_SUCCESS(st) || !pMode) return st;
        o1d_fill_signal_info(&pMode->VideoSignalInfo, &g_o1_modes[i], a->DispInfo.Width, a->DispInfo.Height);
        ULONG pref = g_o1_modes[i].preferred ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
        pMode->WireFormatAndPreference = pref | D3DKMDT_WIRE_RGB_BPC8 | D3DKMDT_WIRE_RGB_BPC10;
        st = pIf->pfnAddMode(hSet, pMode);
        if (!NT_SUCCESS(st)) {
            (void)pIf->pfnReleaseModeInfo(hSet, pMode);
            if (st != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) return st;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_EnumVidPnCofuncModality(PVOID Context, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *pArg) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !pArg || !pArg->hConstrainingVidPn || !a->DxgkIf.DxgkCbQueryVidPnInterface) {
        return STATUS_INVALID_PARAMETER;
    }

    const DXGK_VIDPN_INTERFACE *pVidPnIf = NULL;
    NTSTATUS st = a->DxgkIf.DxgkCbQueryVidPnInterface(pArg->hConstrainingVidPn, 1U, &pVidPnIf);
    if (!NT_SUCCESS(st) || !pVidPnIf) return st;

    HANDLE hTop = NULL;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *pTopIf = NULL;
    st = pVidPnIf->pfnGetTopology(pArg->hConstrainingVidPn, &hTop, &pTopIf);
    if (!NT_SUCCESS(st) || !hTop || !pTopIf) return st;

    const D3DKMDT_VIDPN_PRESENT_PATH *pPath = NULL;
    st = pTopIf->pfnAcquireFirstPathInfo(hTop, &pPath);
    if (st == STATUS_GRAPHICS_DATASET_IS_EMPTY) return STATUS_SUCCESS;
    if (!NT_SUCCESS(st)) return st;

    while (pPath) {
        ULONG srcId = pPath->VidPnSourceId;
        ULONG tgtId = pPath->VidPnTargetId;
        NTSTATUS srcSt = 1, tgtSt = 1, updSt = 1;

        /* 1. Source Mode Set (if not pinned and not source pivot) */
        if (!(pArg->EnumPivotType == D3DKMDT_EPT_VIDPNSOURCE && pArg->PivotSourceId == srcId)) {
            HANDLE hSrcSet = NULL;
            const DXGK_VIDPNSOURCEMODESET_INTERFACE *pSrcIf = NULL;
            if (NT_SUCCESS(pVidPnIf->pfnAcquireSourceModeSet(pArg->hConstrainingVidPn, srcId, &hSrcSet, &pSrcIf))) {
                const D3DKMDT_VIDPN_SOURCE_MODE *pPinned = NULL;
                NTSTATUS pst = pSrcIf->pfnAcquirePinnedModeInfo(hSrcSet, &pPinned);
                if (NT_SUCCESS(pst) && pPinned) {
                    (void)pSrcIf->pfnReleaseModeInfo(hSrcSet, pPinned);
                    (void)pVidPnIf->pfnReleaseSourceModeSet(pArg->hConstrainingVidPn, hSrcSet);
                    srcSt = 2; /* already pinned */
                } else {
                    (void)pVidPnIf->pfnReleaseSourceModeSet(pArg->hConstrainingVidPn, hSrcSet);
                    HANDLE hNewSrc = NULL;
                    const DXGK_VIDPNSOURCEMODESET_INTERFACE *pNewSrcIf = NULL;
                    srcSt = pVidPnIf->pfnCreateNewSourceModeSet(pArg->hConstrainingVidPn, srcId, &hNewSrc, &pNewSrcIf);
                    if (NT_SUCCESS(srcSt)) {
                        srcSt = o1d_fill_source_modes(a, srcId, hNewSrc, pNewSrcIf);
                        if (NT_SUCCESS(srcSt)) {
                            srcSt = pVidPnIf->pfnAssignSourceModeSet(pArg->hConstrainingVidPn, srcId, hNewSrc);
                        } else {
                            (void)pVidPnIf->pfnReleaseSourceModeSet(pArg->hConstrainingVidPn, hNewSrc);
                        }
                    }
                }
            }
        }

        /* 2. Target Mode Set (if not pinned and not target pivot) */
        if (!(pArg->EnumPivotType == D3DKMDT_EPT_VIDPNTARGET && pArg->PivotTargetId == tgtId)) {
            HANDLE hTgtSet = NULL;
            const DXGK_VIDPNTARGETMODESET_INTERFACE *pTgtIf = NULL;
            if (NT_SUCCESS(pVidPnIf->pfnAcquireTargetModeSet(pArg->hConstrainingVidPn, tgtId, &hTgtSet, &pTgtIf))) {
                const D3DKMDT_VIDPN_TARGET_MODE *pPinned = NULL;
                NTSTATUS pst = pTgtIf->pfnAcquirePinnedModeInfo(hTgtSet, &pPinned);
                if (NT_SUCCESS(pst) && pPinned) {
                    (void)pTgtIf->pfnReleaseModeInfo(hTgtSet, pPinned);
                    (void)pVidPnIf->pfnReleaseTargetModeSet(pArg->hConstrainingVidPn, hTgtSet);
                    tgtSt = 2; /* already pinned */
                } else {
                    (void)pVidPnIf->pfnReleaseTargetModeSet(pArg->hConstrainingVidPn, hTgtSet);
                    HANDLE hNewTgt = NULL;
                    const DXGK_VIDPNTARGETMODESET_INTERFACE *pNewTgtIf = NULL;
                    tgtSt = pVidPnIf->pfnCreateNewTargetModeSet(pArg->hConstrainingVidPn, tgtId, &hNewTgt, &pNewTgtIf);
                    if (NT_SUCCESS(tgtSt)) {
                        tgtSt = o1d_fill_target_modes(a, tgtId, hNewTgt, pNewTgtIf);
                        if (NT_SUCCESS(tgtSt)) {
                            tgtSt = pVidPnIf->pfnAssignTargetModeSet(pArg->hConstrainingVidPn, tgtId, hNewTgt);
                        } else {
                            (void)pVidPnIf->pfnReleaseTargetModeSet(pArg->hConstrainingVidPn, hNewTgt);
                        }
                    }
                }
            }
        }

        /* 3. Path Scaling & Rotation Support (Exact BasicDisplay.sys 0x1c000fcc4..0x1c000fd74 ABI:
         *    WDDM 1.3+ requires bit 4 = Offset0 (0x10) in RotationSupport -> 0x11 = Identity | Offset0!) */
        D3DKMDT_VIDPN_PRESENT_PATH modPath;
        o1d_memcpy(&modPath, pPath, sizeof(modPath));
        int needUpd = 0;
        if (!(pArg->EnumPivotType == D3DKMDT_EPT_SCALING &&
              pArg->PivotSourceId == srcId && pArg->PivotTargetId == tgtId)) {
            if (modPath.ContentTransformationScaling == D3DKMDT_VPPS_UNPINNED) {
                modPath.ScalingSupport = 0x1U; /* Identity */
                needUpd = 1;
            }
        }
        if (!(pArg->EnumPivotType == D3DKMDT_EPT_ROTATION &&
              pArg->PivotSourceId == srcId && pArg->PivotTargetId == tgtId)) {
            if (modPath.ContentTransformationRotation == D3DKMDT_VPPR_UNPINNED) {
                modPath.RotationSupport = (modPath.RotationSupport & ~0x0FU) | 0x11U; /* Identity | Offset0 */
                needUpd = 1;
            }
        }
        if (needUpd) {
            updSt = pTopIf->pfnUpdatePathSupportInfo(hTop, &modPath);
        }

        if (a->CofuncCount < 10U) {
            a->CofuncCount++;
            o1d_log_str(a, "Cofunc piv="); o1d_log_dec(a, pArg->EnumPivotType);
            o1d_log_str(a, " s="); o1d_log_hex(a, (uint32_t)srcSt, 8);
            o1d_log_str(a, " t="); o1d_log_hex(a, (uint32_t)tgtSt, 8);
            o1d_log_str(a, " u="); o1d_log_hex(a, (uint32_t)updSt, 8);
            o1d_log_str(a, " sc="); o1d_log_dec(a, pPath->ContentTransformationScaling);
            o1d_log_str(a, " rt="); o1d_log_dec(a, pPath->ContentTransformationRotation);
            o1d_log_str(a, "\r\n");
            o1d_log_flush(a);
        }

        const D3DKMDT_VIDPN_PRESENT_PATH *pNext = NULL;
        NTSTATUS nst = pTopIf->pfnAcquireNextPathInfo(hTop, pPath, &pNext);
        (void)pTopIf->pfnReleasePathInfo(hTop, pPath);
        if (nst == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET || !NT_SUCCESS(nst)) break;
        pPath = pNext;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_SetVidPnSourceVisibility(PVOID Context, const DXGKARG_SETVIDPNSOURCEVISIBILITY *pArg) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !pArg) return STATUS_INVALID_PARAMETER;
    if (pArg->VidPnSourceId == 0U) {
        a->Visible = pArg->Visible ? 1U : 0U;
    } else if (pArg->VidPnSourceId == 1U) {
        a->DpVisible = pArg->Visible ? 1U : 0U;
    } else if (pArg->VidPnSourceId == D3DDDI_ID_ALL) {
        a->Visible   = pArg->Visible ? 1U : 0U;
        a->DpVisible = pArg->Visible ? 1U : 0U;
    } else {
        return STATUS_INVALID_PARAMETER;
    }
    if (a->VisCount < 8U) {
        a->VisCount++;
        o1d_log_str(a, "SetVis src="); o1d_log_dec(a, pArg->VidPnSourceId);
        o1d_log_str(a, " vis="); o1d_log_dec(a, pArg->Visible ? 1 : 0);
        o1d_log_str(a, "\r\n");
        o1d_log_flush(a);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_CommitVidPn(PVOID Context, const DXGKARG_COMMITVIDPN *pArg) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !pArg) return STATUS_INVALID_PARAMETER;
    if (pArg->Flags & 0x2U) { /* PathPoweredOff */
        if (pArg->AffectedVidPnSourceId == 1U || pArg->AffectedVidPnSourceId == D3DDDI_ID_ALL) {
            o1d_dp_dpu_stop(a);
        }
        return STATUS_SUCCESS;
    }
    uint32_t committed_hz = g_o1_modes[a->CurrentModeIdx].refresh_hz;
    uint32_t committed_fmt = a->ActivePixelFormat;
    uint32_t pin_w = 0, pin_h = 0, pin_num = 0, pin_den = 0;
    uint32_t pin1_w = 0, pin1_h = 0, pin1_fps = 0, pin1_pclk = 0;
    int hasPath0 = 0, hasPath1 = 0;
    if (pArg->hFunctionalVidPn && a->DxgkIf.DxgkCbQueryVidPnInterface) {
        const DXGK_VIDPN_INTERFACE *pVidPnIf = NULL;
        if (NT_SUCCESS(a->DxgkIf.DxgkCbQueryVidPnInterface(pArg->hFunctionalVidPn, 1U, &pVidPnIf)) && pVidPnIf) {
            HANDLE hTop = NULL;
            const DXGK_VIDPNTOPOLOGY_INTERFACE *pTopIf = NULL;
            if (NT_SUCCESS(pVidPnIf->pfnGetTopology(pArg->hFunctionalVidPn, &hTop, &pTopIf)) && hTop && pTopIf) {
                const D3DKMDT_VIDPN_PRESENT_PATH *pPath = NULL;
                if (NT_SUCCESS(pTopIf->pfnAcquireFirstPathInfo(hTop, &pPath))) {
                    while (pPath) {
                        if (pPath->VidPnSourceId == 0U && pPath->VidPnTargetId == 0U) hasPath0 = 1;
                        if (pPath->VidPnSourceId == 1U && pPath->VidPnTargetId == 1U) hasPath1 = 1;
                        const D3DKMDT_VIDPN_PRESENT_PATH *pNext = NULL;
                        NTSTATUS nst = pTopIf->pfnAcquireNextPathInfo(hTop, pPath, &pNext);
                        (void)pTopIf->pfnReleasePathInfo(hTop, pPath);
                        if (nst == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET || !NT_SUCCESS(nst)) break;
                        pPath = pNext;
                    }
                }
            }
            if (hasPath0) {
                HANDLE hSrcSet = NULL;
                const DXGK_VIDPNSOURCEMODESET_INTERFACE *pSrcIf = NULL;
                if (NT_SUCCESS(pVidPnIf->pfnAcquireSourceModeSet(pArg->hFunctionalVidPn, 0U, &hSrcSet, &pSrcIf)) && pSrcIf) {
                    const D3DKMDT_VIDPN_SOURCE_MODE *pSrcMode = NULL;
                    if (NT_SUCCESS(pSrcIf->pfnAcquirePinnedModeInfo(hSrcSet, &pSrcMode)) && pSrcMode) {
                        committed_fmt = pSrcMode->PixelFormat;
                        (void)pSrcIf->pfnReleaseModeInfo(hSrcSet, pSrcMode);
                    }
                    (void)pVidPnIf->pfnReleaseSourceModeSet(pArg->hFunctionalVidPn, hSrcSet);
                }
                HANDLE hTgtSet = NULL;
                const DXGK_VIDPNTARGETMODESET_INTERFACE *pTgtIf = NULL;
                if (NT_SUCCESS(pVidPnIf->pfnAcquireTargetModeSet(pArg->hFunctionalVidPn, 0U, &hTgtSet, &pTgtIf)) && pTgtIf) {
                    const D3DKMDT_VIDPN_TARGET_MODE *pMode = NULL;
                    if (NT_SUCCESS(pTgtIf->pfnAcquirePinnedModeInfo(hTgtSet, &pMode)) && pMode) {
                        pin_w = pMode->VideoSignalInfo.ActiveSize.cx;
                        pin_h = pMode->VideoSignalInfo.ActiveSize.cy;
                        pin_num = pMode->VideoSignalInfo.VSyncFreq.Numerator;
                        pin_den = pMode->VideoSignalInfo.VSyncFreq.Denominator;
                        if (pin_den != 0U && pin_num != D3DKMDT_FREQUENCY_NOTSPECIFIED) {
                            uint32_t hz = pin_num / pin_den;
                            if (hz == 120U || hz == 90U || hz == 60U) {
                                committed_hz = hz;
                            }
                        }
                        (void)pTgtIf->pfnReleaseModeInfo(hTgtSet, pMode);
                    }
                    (void)pVidPnIf->pfnReleaseTargetModeSet(pArg->hFunctionalVidPn, hTgtSet);
                }
            }
            if (hasPath1) {
                HANDLE hTgt1Set = NULL;
                const DXGK_VIDPNTARGETMODESET_INTERFACE *pTgt1If = NULL;
                if (NT_SUCCESS(pVidPnIf->pfnAcquireTargetModeSet(pArg->hFunctionalVidPn, 1U, &hTgt1Set, &pTgt1If)) && pTgt1If) {
                    const D3DKMDT_VIDPN_TARGET_MODE *pM1 = NULL;
                    if (NT_SUCCESS(pTgt1If->pfnAcquirePinnedModeInfo(hTgt1Set, &pM1)) && pM1) {
                        pin1_w = pM1->VideoSignalInfo.ActiveSize.cx;
                        pin1_h = pM1->VideoSignalInfo.ActiveSize.cy;
                        pin1_pclk = (uint32_t)(pM1->VideoSignalInfo.PixelRate / 1000ULL);
                        uint32_t n1 = pM1->VideoSignalInfo.VSyncFreq.Numerator;
                        uint32_t d1 = pM1->VideoSignalInfo.VSyncFreq.Denominator;
                        if (d1 != 0U && n1 != D3DKMDT_FREQUENCY_NOTSPECIFIED) {
                            pin1_fps = (n1 + d1 / 2U) / d1;
                        }
                        (void)pTgt1If->pfnReleaseModeInfo(hTgt1Set, pM1);
                    }
                    (void)pVidPnIf->pfnReleaseTargetModeSet(pArg->hFunctionalVidPn, hTgt1Set);
                }
            }
        }
    }
    a->CommitCount++;
    o1d_log_str(a, "CommitVidPn #"); o1d_log_dec(a, a->CommitCount);
    o1d_log_str(a, " p0="); o1d_log_dec(a, hasPath0);
    o1d_log_str(a, " p1="); o1d_log_dec(a, hasPath1);
    o1d_log_str(a, " dpConn="); o1d_log_dec(a, a->DpConnected);
    o1d_log_str(a, " "); o1d_log_dec(a, pin_w);
    o1d_log_str(a, "x"); o1d_log_dec(a, pin_h);
    o1d_log_str(a, " hz="); o1d_log_dec(a, committed_hz);
    if (hasPath1) {
        o1d_log_str(a, " dp="); o1d_log_dec(a, pin1_w);
        o1d_log_str(a, "x"); o1d_log_dec(a, pin1_h);
        o1d_log_str(a, "@"); o1d_log_dec(a, pin1_fps);
        o1d_log_str(a, " pclk="); o1d_log_dec(a, pin1_pclk);
    }
    o1d_log_str(a, "\r\n");
    o1d_log_flush(a);

    if (hasPath0) {
        a->ActivePixelFormat = committed_fmt;
        uint32_t midx = o1d_find_mode_index(committed_hz);
        o1d_apply_refresh_hw(a, (uint8_t)midx);
        o1d_dpu_kick_flush(a);
    }
    if (hasPath1 && a->DpConnected) {
        uint32_t best_idx = 0U;
        uint32_t best_diff = 0xFFFFFFFFU;
        if (pin1_w > 0U && pin1_h > 0U && a->DpModeCount > 0U) {
            for (uint32_t i = 0U; i < a->DpModeCount; ++i) {
                const O1_DP_MODE_DESC *dm = &a->DpModes[i];
                if (dm->width != pin1_w || dm->height != pin1_h) continue;
                uint32_t fd = (pin1_fps > 0U)
                              ? ((dm->fps > pin1_fps) ? (dm->fps - pin1_fps) : (pin1_fps - dm->fps))
                              : 0U;
                if (fd < best_diff) { best_diff = fd; best_idx = i; }
            }
        }
        const O1_DP_MODE_DESC *sel = &a->DpModes[best_idx];
        int mode_changed = (!a->DpDpuActive || a->DpActiveSeq != a->DpBridgeSeq ||
                            a->DpWidth != sel->width || a->DpHeight != sel->height ||
                            a->DpPclkKhz != sel->pclk_khz || a->DpFps != sel->fps);
        if (mode_changed) {
            a->DpActiveModeIdx = best_idx;
            a->DpWidth   = sel->width;
            a->DpHeight  = sel->height;
            a->DpPitch   = sel->width * 4U;
            a->DpHfp     = sel->hfp;
            a->DpHsync   = sel->hsync;
            a->DpHbp     = sel->hbp;
            a->DpVfp     = sel->vfp;
            a->DpVsync   = sel->vsync;
            a->DpVbp     = sel->vbp;
            a->DpPclkKhz = sel->pclk_khz;
            a->DpFps     = sel->fps;
            o1d_dp_dpu_start(a);
        }
    } else if (!hasPath1 && a->DpDpuActive) {
        o1d_dp_dpu_stop(a);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_UpdateActiveVidPnPresentPath(PVOID Context, const PVOID pArg) {
    (void)Context; (void)pArg;
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_RecommendMonitorModes(PVOID Context, const DXGKARG_RECOMMENDMONITORMODES *pArg) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !pArg || !pArg->pMonitorSourceModeSetInterface || !pArg->hMonitorSourceModeSet) {
        return STATUS_INVALID_PARAMETER;
    }
    const DXGK_MONITORSOURCEMODESET_INTERFACE *pIf = pArg->pMonitorSourceModeSetInterface;
    if (pArg->VideoPresentTargetId == 1U) {
        uint32_t n = a->DpModeCount ? a->DpModeCount : 1U;
        for (uint32_t i = 0U; i < n; ++i) {
            const O1_DP_MODE_DESC *dm = &a->DpModes[i];
            D3DKMDT_MONITOR_SOURCE_MODE *pMode = NULL;
            NTSTATUS st = pIf->pfnCreateNewModeInfo(pArg->hMonitorSourceModeSet, &pMode);
            if (!NT_SUCCESS(st) || !pMode) return st;
            o1d_fill_dp_signal_info(&pMode->VideoSignalInfo, dm->width, dm->height,
                                    dm->hfp, dm->hsync, dm->hbp,
                                    dm->vfp, dm->vsync, dm->vbp,
                                    dm->pclk_khz, dm->fps);
            pMode->ColorBasis = D3DKMDT_CB_SRGB;
            pMode->RedDynamicRange = 8U;
            pMode->GreenDynamicRange = 8U;
            pMode->BlueDynamicRange = 8U;
            pMode->FourthDynamicRange = 8U;
            pMode->Origin = D3DKMDT_MCO_DRIVER;
            pMode->Preference = dm->preferred ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
            st = pIf->pfnAddMode(pArg->hMonitorSourceModeSet, pMode);
            if (!NT_SUCCESS(st)) {
                (void)pIf->pfnReleaseModeInfo(pArg->hMonitorSourceModeSet, pMode);
                if (st != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) return st;
            }
        }
        o1d_log_str(a, "RecommendMonitorModes Target1 DP cnt="); o1d_log_dec(a, n);
        o1d_log_str(a, " OK\r\n");
        o1d_log_flush(a);
        return STATUS_SUCCESS;
    }
    for (uint32_t i = 0; i < O1_NUM_MODES; ++i) {
        D3DKMDT_MONITOR_SOURCE_MODE *pMode = NULL;
        NTSTATUS st = pIf->pfnCreateNewModeInfo(pArg->hMonitorSourceModeSet, &pMode);
        if (!NT_SUCCESS(st) || !pMode) return st;
        o1d_fill_signal_info(&pMode->VideoSignalInfo, &g_o1_modes[i], a->DispInfo.Width, a->DispInfo.Height);
        pMode->ColorBasis = D3DKMDT_CB_SRGB;
        pMode->RedDynamicRange = 10U;
        pMode->GreenDynamicRange = 10U;
        pMode->BlueDynamicRange = 10U;
        pMode->FourthDynamicRange = 2U;
        pMode->Origin = D3DKMDT_MCO_DRIVER;
        pMode->Preference = g_o1_modes[i].preferred ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
        st = pIf->pfnAddMode(pArg->hMonitorSourceModeSet, pMode);
        if (!NT_SUCCESS(st)) {
            (void)pIf->pfnReleaseModeInfo(pArg->hMonitorSourceModeSet, pMode);
            if (st != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) return st;
        }
    }
    o1d_log_str(a, "RecommendMonitorModes Target0 120/90/60Hz OK\r\n");
    o1d_log_flush(a);
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_GetScanLine(PVOID Context, DXGKARG_GETSCANLINE *pArg) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !pArg) return STATUS_INVALID_PARAMETER;
    LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);
    uint64_t freq = (a->QpcFreq.QuadPart > 0) ? (uint64_t)a->QpcFreq.QuadPart : 19200000ULL;
    uint32_t hz, vtot, hact;
    if (pArg->VidPnTargetId == 1U) {
        hz   = a->DpFps ? a->DpFps : 60U;
        hact = a->DpHeight ? a->DpHeight : 1080U;
        vtot = hact + a->DpVfp + a->DpVsync + a->DpVbp;
        if (vtot <= hact) vtot = hact + 45U;
    } else {
        uint8_t idx = (a->CurrentModeIdx < O1_NUM_MODES) ? a->CurrentModeIdx : 0u;
        hz   = g_o1_modes[idx].refresh_hz;
        vtot = g_o1_modes[idx].v_total;
        hact = a->DispInfo.Height;
    }
    uint64_t frame_ticks = freq / (uint64_t)hz;
    if (frame_ticks == 0ULL) frame_ticks = 1ULL;
    uint64_t pos = ((uint64_t)now.QuadPart) % frame_ticks;
    uint32_t line = (uint32_t)((pos * (uint64_t)vtot) / frame_ticks);
    pArg->ScanLine = line;
    pArg->InVerticalBlank = (line >= hact) ? 1U : 0U;
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_ControlInterrupt(PVOID Context, ULONG InterruptType, BOOLEAN Enable) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a) return STATUS_INVALID_PARAMETER;
    if (InterruptType == DXGK_INTERRUPT_DISPLAYONLY_VSYNC ||
        InterruptType == DXGK_INTERRUPT_CRTC_VSYNC) {
        a->VSyncEnabled = Enable ? 1U : 0U;
    }
    /* Note: may run at DISPATCH_LEVEL, so write only to non-paged LogBuf (never call ZwCreateFile here!) */
    if (a->CtrlIntCount < 16U) {
        a->CtrlIntCount++;
        o1d_log_str(a, "CtrlInt type="); o1d_log_dec(a, InterruptType);
        o1d_log_str(a, " en="); o1d_log_dec(a, Enable ? 1 : 0);
        o1d_log_str(a, "\r\n");
    }
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_QueryVidPnHWCapability(PVOID Context, DXGKARG_QUERYVIDPNHWCAPABILITY *pCap) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!pCap) return STATUS_INVALID_PARAMETER;
    pCap->Capabilities = (pCap->Capabilities & ~0x3FU) | 0x09U; /* DriverRotation | DriverColorConvert (matches BasicDisplay 0x1c000cca8) */
    if (a && a->HwCapCount < 4U) {
        a->HwCapCount++;
        o1d_log_str(a, "HwCap src="); o1d_log_dec(a, pCap->SourceId);
        o1d_log_str(a, " tgt="); o1d_log_dec(a, pCap->TargetId);
        o1d_log_str(a, "\r\n");
        o1d_log_flush(a);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_PresentDisplayOnly(PVOID Context, const DXGKARG_PRESENT_DISPLAYONLY *pPres) {
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !pPres) return STATUS_INVALID_PARAMETER;
    if (pPres->BytesPerPixel < 4U) return STATUS_INVALID_PARAMETER;
    if (!pPres->pSource) return STATUS_SUCCESS;

    /* Source 1: External DisplayPort (continuous DPU Pipe 1 video-mode scanout from DpFbVa) */
    if (pPres->VidPnSourceId == 1U) {
        if (!a->DpFbVa || !a->DpVisible) return STATUS_SUCCESS;
        const uint8_t *src = (const uint8_t *)pPres->pSource;
        uint32_t w = a->DpWidth;
        uint32_t h = a->DpHeight;
        uint32_t pitch = a->DpPitch;
        for (ULONG i = 0; i < pPres->NumMoves; ++i) {
            const RECT *r = &pPres->pMoves[i].DestRect;
            o1d_blit_rect_32bpp(a->DpFbVa, pitch, w, h, src, pPres->Pitch,
                                r->left, r->top, r->right, r->bottom, 0, 0);
        }
        for (ULONG i = 0; i < pPres->NumDirtyRects; ++i) {
            const RECT *r = &pPres->pDirtyRect[i];
            o1d_blit_rect_32bpp(a->DpFbVa, pitch, w, h, src, pPres->Pitch,
                                r->left, r->top, r->right, r->bottom, 0, 0);
        }
        __asm__ volatile("dsb oshst" ::: "memory");
        a->DpPresentCount++;
        if (a->DpPresentCount == 1U || a->DpPresentCount == 10U || a->DpPresentCount == 60U) {
            uint32_t pxMid = ((const volatile uint32_t *)a->DpFbVa)[(h / 2U) * w + (w / 2U)];
            o1d_log_str(a, "DpPresent cnt="); o1d_log_dec(a, a->DpPresentCount);
            o1d_log_str(a, " pitch="); o1d_log_dec(a, pPres->Pitch);
            o1d_log_str(a, " moves="); o1d_log_dec(a, pPres->NumMoves);
            o1d_log_str(a, " dirty="); o1d_log_dec(a, pPres->NumDirtyRects);
            o1d_log_str(a, " dpu="); o1d_log_dec(a, a->DpDpuActive);
            o1d_log_str(a, " px=0x"); o1d_log_hex(a, pxMid, 8);
            o1d_log_str(a, "\r\n");
            o1d_log_flush(a);
        }
        return STATUS_SUCCESS;
    }

    /* Source 0: Internal OLED panel */
    if (!a->FbVa || !a->Visible) return STATUS_SUCCESS;

    const uint8_t *src = (const uint8_t *)pPres->pSource;
    uint32_t w = a->DispInfo.Width;
    uint32_t h = a->DispInfo.Height;
    int is_hdr10 = (a->ActivePixelFormat == D3DDDIFMT_A2B10G10R10 ||
                    a->ActivePixelFormat == D3DDDIFMT_A2R10G10B10);

    /* Copy MoveRects from source surface (matches BasicDisplay.sys 0x1c00126e4) */
    for (ULONG i = 0; i < pPres->NumMoves; ++i) {
        const RECT *r = &pPres->pMoves[i].DestRect;
        if (is_hdr10) {
            o1d_blit_rect_10bit_to_x8r8g8b8(a->FbVa, a->DispInfo.Pitch, w, h, src, pPres->Pitch,
                                            r->left, r->top, r->right, r->bottom, a->ActivePixelFormat);
        } else {
            o1d_blit_rect_32bpp(a->FbVa, a->DispInfo.Pitch, w, h, src, pPres->Pitch,
                                r->left, r->top, r->right, r->bottom, 0, 0);
        }
    }

    /* Copy DirtyRects */
    for (ULONG i = 0; i < pPres->NumDirtyRects; ++i) {
        const RECT *r = &pPres->pDirtyRect[i];
        if (is_hdr10) {
            o1d_blit_rect_10bit_to_x8r8g8b8(a->FbVa, a->DispInfo.Pitch, w, h, src, pPres->Pitch,
                                            r->left, r->top, r->right, r->bottom, a->ActivePixelFormat);
        } else {
            o1d_blit_rect_32bpp(a->FbVa, a->DispInfo.Pitch, w, h, src, pPres->Pitch,
                                r->left, r->top, r->right, r->bottom, 0, 0);
        }
    }

    o1d_dpu_kick_flush(a);
    a->PresentCount++;
    if (a->PresentCount == 1U || a->PresentCount == 10U || a->PresentCount == 120U) {
        o1d_log_str(a, "PresentDisplayOnly cnt="); o1d_log_dec(a, a->PresentCount);
        o1d_log_str(a, " fmt="); o1d_log_dec(a, a->ActivePixelFormat);
        o1d_log_str(a, " pitch="); o1d_log_dec(a, pPres->Pitch);
        o1d_log_str(a, " bpp="); o1d_log_dec(a, pPres->BytesPerPixel);
        o1d_log_str(a, " flg="); o1d_log_hex(a, pPres->Flags, 2);
        o1d_log_str(a, " moves="); o1d_log_dec(a, pPres->NumMoves);
        o1d_log_str(a, " dirty="); o1d_log_dec(a, pPres->NumDirtyRects);
        o1d_log_str(a, " vsync="); o1d_log_dec(a, a->VSyncTicks);
        o1d_log_str(a, "/"); o1d_log_dec(a, a->TimerTicks);
        o1d_log_str(a, "\r\n");
        o1d_log_flush(a);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS o1d_StopDeviceAndReleasePostDisplayOwnership(
    PVOID Context, ULONG TargetId, DXGK_DISPLAY_INFORMATION *DisplayInfo)
{
    (void)TargetId;
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !DisplayInfo) return STATUS_INVALID_PARAMETER;
    o1d_memcpy(DisplayInfo, &a->DispInfo, sizeof(DXGK_DISPLAY_INFORMATION));
    o1d_log_str(a, "StopDeviceAndReleasePostDisplayOwnership\r\n");
    o1d_log_flush(a);
    return o1d_StopDevice(Context);
}

static NTSTATUS o1d_SystemDisplayEnable(
    PVOID Context, ULONG TargetId, PVOID SourceId, ULONG *Width, ULONG *Height, ULONG *ColorFormat)
{
    (void)TargetId; (void)SourceId;
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !Width || !Height || !ColorFormat) return STATUS_INVALID_PARAMETER;
    *Width = a->DispInfo.Width;
    *Height = a->DispInfo.Height;
    *ColorFormat = a->DispInfo.ColorFormat;
    a->Visible = 1U;
    return STATUS_SUCCESS;
}

static void o1d_SystemDisplayWrite(
    PVOID Context, PVOID Source, ULONG SourceWidth, ULONG SourceHeight,
    ULONG SourceStride, ULONG PositionX, ULONG PositionY)
{
    O1DISP_ADAPTER *a = (O1DISP_ADAPTER *)Context;
    if (!a || !a->FbVa || !Source) return;
    uint32_t w = a->DispInfo.Width;
    uint32_t h = a->DispInfo.Height;
    for (ULONG y = 0; y < SourceHeight; ++y) {
        ULONG dy = PositionY + y;
        if (dy >= h) break;
        ULONG copyW = SourceWidth;
        if (PositionX >= w) break;
        if (PositionX + copyW > w) copyW = w - PositionX;
        uint8_t *dst = a->FbVa + (size_t)dy * (size_t)a->DispInfo.Pitch + (size_t)PositionX * 4u;
        const uint8_t *src = (const uint8_t *)Source + (size_t)y * (size_t)SourceStride;
        o1d_memcpy(dst, src, (size_t)copyW * 4u);
    }
    o1d_dpu_kick_flush(a);
}

/* =========================================================================
 * Freestanding DxgkInitializeDisplayOnlyDriver (\Device\DxgKrnl IOCTL 0x230043)
 * Matches BasicDisplay.sys 0x1c0002058..0x1c00023c8 + 0x1c0012258
 * ========================================================================= */

typedef NTSTATUS (*PFN_DXGK_INIT_DOD)(PVOID DriverObject, PUNICODE_STRING RegistryPath, KMDDOD_INITIALIZATION_DATA *InitData);

static NTSTATUS o1d_register_kmdod(PVOID DriverObject, PUNICODE_STRING RegistryPath, KMDDOD_INITIALIZATION_DATA *InitData) {
    static const WCHAR kDxgSvc[] = L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\DXGKrnl";
    static const WCHAR kDxgDev[] = L"\\Device\\DxgKrnl";
    UNICODE_STRING usSvc, usDev;
    RtlInitUnicodeString(&usSvc, kDxgSvc);
    RtlInitUnicodeString(&usDev, kDxgDev);

    NTSTATUS loadSt = ZwLoadDriver(&usSvc);
    if (!NT_SUCCESS(loadSt) && loadSt != STATUS_IMAGE_ALREADY_LOADED) {
        return loadSt;
    }

    PVOID fileObj = NULL;
    PVOID devObj = NULL;
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    for (int retry = 0; retry < 10; ++retry) {
        st = IoGetDeviceObjectPointer(&usDev, 0xC0000000U /* GENERIC_READ|WRITE */, &fileObj, &devObj);
        if (NT_SUCCESS(st)) break;
        if (loadSt != STATUS_IMAGE_ALREADY_LOADED) break;
        LARGE_INTEGER delay;
        delay.QuadPart = -50000LL; /* 5 ms */
        (void)KeDelayExecutionThread(0, 0, &delay);
    }
    if (!NT_SUCCESS(st) || !devObj) return st;

    __attribute__((aligned(16))) uint8_t ev[64];
    o1d_memzero(ev, sizeof(ev));
    KeInitializeEvent(ev, 0 /* NotificationEvent */, 0);

    IO_STATUS_BLOCK iosb;
    o1d_memzero(&iosb, sizeof(iosb));
    PFN_DXGK_INIT_DOD pfnInit = NULL;

    PVOID irp = IoBuildDeviceIoControlRequest(
        IOCTL_VIDEO_DDI_INITIALIZE_DISPLAY_ONLY,
        devObj, NULL, 0U, &pfnInit, (ULONG)sizeof(pfnInit),
        1U /* InternalDeviceIoControl = TRUE */, ev, &iosb);
    if (!irp) {
        if (fileObj) ObDereferenceObject(fileObj);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    st = IofCallDriver(devObj, irp);
    if (st == STATUS_PENDING) {
        (void)KeWaitForSingleObject(ev, 0 /* Executive */, 0 /* KernelMode */, 0, NULL);
        st = iosb.Status;
    }
    if (fileObj) ObDereferenceObject(fileObj);

    if (!NT_SUCCESS(st) || !pfnInit) {
        return NT_SUCCESS(st) ? STATUS_UNSUCCESSFUL : st;
    }
    return pfnInit(DriverObject, RegistryPath, InitData);
}

NTSTATUS DriverEntry(PVOID DriverObject, PUNICODE_STRING RegistryPath) {
    KMDDOD_INITIALIZATION_DATA init;
    o1d_memzero(&init, sizeof(init));
    init.Version                                        = DXGKDDI_INTERFACE_VERSION_WDDM3_2;
    init.DxgkDdiAddDevice                               = o1d_AddDevice;
    init.DxgkDdiStartDevice                             = o1d_StartDevice;
    init.DxgkDdiStopDevice                              = o1d_StopDevice;
    init.DxgkDdiRemoveDevice                            = o1d_RemoveDevice;
    init.DxgkDdiDispatchIoRequest                       = o1d_DispatchIoRequest;
    init.DxgkDdiQueryChildRelations                     = o1d_QueryChildRelations;
    init.DxgkDdiQueryChildStatus                        = o1d_QueryChildStatus;
    init.DxgkDdiQueryDeviceDescriptor                   = o1d_QueryDeviceDescriptor;
    init.DxgkDdiSetPowerState                           = o1d_SetPowerState;
    init.DxgkDdiResetDevice                             = o1d_ResetDevice;
    init.DxgkDdiUnload                                  = o1d_Unload;
    init.DxgkDdiQueryInterface                          = o1d_QueryInterface;
    init.DxgkDdiQueryAdapterInfo                        = o1d_QueryAdapterInfo;
    init.DxgkDdiSetPointerPosition                      = o1d_SetPointerPosition;
    init.DxgkDdiSetPointerShape                         = o1d_SetPointerShape;
    init.DxgkDdiEscape                                  = o1d_Escape;
    init.DxgkDdiIsSupportedVidPn                        = o1d_IsSupportedVidPn;
    init.DxgkDdiRecommendFunctionalVidPn                = o1d_RecommendFunctionalVidPn;
    init.DxgkDdiEnumVidPnCofuncModality                 = o1d_EnumVidPnCofuncModality;
    init.DxgkDdiSetVidPnSourceVisibility                = o1d_SetVidPnSourceVisibility;
    init.DxgkDdiCommitVidPn                             = o1d_CommitVidPn;
    init.DxgkDdiUpdateActiveVidPnPresentPath            = o1d_UpdateActiveVidPnPresentPath;
    init.DxgkDdiRecommendMonitorModes                   = o1d_RecommendMonitorModes;
    init.DxgkDdiGetScanLine                             = o1d_GetScanLine;
    init.DxgkDdiQueryVidPnHWCapability                  = o1d_QueryVidPnHWCapability;
    init.DxgkDdiPresentDisplayOnly                      = o1d_PresentDisplayOnly;
    init.DxgkDdiStopDeviceAndReleasePostDisplayOwnership = o1d_StopDeviceAndReleasePostDisplayOwnership;
    init.DxgkDdiSystemDisplayEnable                     = o1d_SystemDisplayEnable;
    init.DxgkDdiSystemDisplayWrite                      = o1d_SystemDisplayWrite;
    init.DxgkDdiControlInterrupt                        = o1d_ControlInterrupt;

    return o1d_register_kmdod(DriverObject, RegistryPath, &init);
}

#endif /* !O1DISP_HOST_TEST */
