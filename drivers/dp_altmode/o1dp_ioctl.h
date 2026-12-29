/*
 * o1dp_ioctl.h - Shared User/Kernel ABI for o1dp.sys (Xiaomi Pad 7 Ultra / XRING O1 DisplayPort Alt-Mode)
 */

#ifndef O1DP_IOCTL_H
#define O1DP_IOCTL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IOCTL_O1DP_GET_STATUS       0x80003000u /* out: O1DP_STATUS_INFO */
#define IOCTL_O1DP_PROBE_HW         0x80003004u /* out: O1DP_STATUS_INFO (read-only HW probe) */
#define IOCTL_O1DP_AUTO_START       0x80003008u /* in: O1DP_START_REQ, out: O1DP_STATUS_INFO */
#define IOCTL_O1DP_FORCE_START      0x8000300Cu /* in: O1DP_START_REQ, out: O1DP_STATUS_INFO */
#define IOCTL_O1DP_SET_PATTERN      0x80003010u /* in: O1DP_PATTERN_REQ */
#define IOCTL_O1DP_STOP             0x80003014u /* no payload */
#define IOCTL_O1DP_GET_BRIDGE_STATE 0x80003018u /* out: O1DP_BRIDGE_STATE (consumed by o1disp KMDOD) */
#define IOCTL_O1DP_SET_INPUT_SOURCE 0x8000301Cu /* in: O1DP_INPUT_SRC_REQ (0=SCTRL_VG, 1=DPU_TMG) */
#define IOCTL_O1DP_SET_MODE         0x80003020u /* in: O1DP_MODE_REQ (dynamic DP_PLL + DPTX video timing) */

#define O1DP_BRIDGE_MAGIC           0x4F314450u /* 'O1DP' */
#define O1DP_BRIDGE_VERSION         2u

typedef struct _O1DP_INPUT_SRC_REQ {
    uint32_t use_dpu;       /* 1 = DPU DP_TMG live desktop, 0 = DP_SCTRL VG self-test */
    uint32_t reserved;
} O1DP_INPUT_SRC_REQ;

typedef struct _O1DP_MODE_REQ {
    uint32_t h_active;      /* Active width (e.g. 1920) */
    uint32_t h_fp;          /* Horizontal front porch */
    uint32_t h_sync;        /* Horizontal sync width */
    uint32_t h_bp;          /* Horizontal back porch */
    uint32_t v_active;      /* Active height (e.g. 1080) */
    uint32_t v_fp;          /* Vertical front porch */
    uint32_t v_sync;        /* Vertical sync width */
    uint32_t v_bp;          /* Vertical back porch */
    uint32_t pclk_khz;      /* Pixel clock in kHz (e.g. 148500 or 630120) */
    uint32_t bpc;           /* Bits per component (8 or 10) */
    uint32_t use_dpu;       /* 1 = DPU_TMG, 0 = SCTRL_VG */
    uint32_t enable_video;  /* 0 = prepare (PLL+DPTX off), 1 = enable VIDEO_STREAM_ENABLE */
} O1DP_MODE_REQ;

typedef struct _O1DP_BRIDGE_STATE {
    uint32_t magic;         /* O1DP_BRIDGE_MAGIC */
    uint32_t version;       /* O1DP_BRIDGE_VERSION (2) */
    uint32_t seq;           /* Increments on every DP connect/disconnect */
    uint32_t connected;     /* 1 = DP link trained & active */
    uint32_t input_source;  /* 0 = DPU_TMG, 1 = SCTRL_VG */
    uint32_t h_active;      /* Active width (e.g. 1920) */
    uint32_t v_active;      /* Active height (e.g. 1080) */
    uint32_t h_fp;          /* Horizontal front porch (88) */
    uint32_t h_sync;        /* Horizontal sync width (44) */
    uint32_t h_bp;          /* Horizontal back porch (148) */
    uint32_t v_fp;          /* Vertical front porch (4) */
    uint32_t v_sync;        /* Vertical sync width (5) */
    uint32_t v_bp;          /* Vertical back porch (36) */
    uint32_t pclk_khz;      /* Pixel clock in kHz (148500) */
    uint32_t fps;           /* Refresh rate in Hz (60) */
    uint32_t bpc;           /* Bits per component (8) */
    uint32_t edid_valid;    /* 1 if real monitor EDID read via AUX */
    uint32_t edid_len;      /* 128, 256, 384, or 512 */
    uint8_t  edid[256];     /* Real monitor EDID blocks 0..1 */
    /* v2 extension fields */
    uint32_t max_pclk_khz;  /* Max 8bpc RGB pixel clock supported by trained link */
    uint32_t trained_rate;  /* 0=RBR, 1=HBR, 2=HBR2, 3=HBR3 */
    uint32_t trained_lanes; /* 1, 2, or 4 */
    uint8_t  edid_ext[256]; /* Real monitor EDID blocks 2..3 (DisplayID / CTA ext) */
} O1DP_BRIDGE_STATE;

typedef struct _O1DP_START_REQ {
    uint32_t mode_id;       /* 0 = 1080p60 (148.5 MHz), 1 = 4K60 (594 MHz) */
    uint32_t pattern;       /* 0 = Colorbar, 1 = Red, 2 = Green, 3 = Blue */
    uint32_t force_orient;  /* 0 = CC1 normal, 1 = CC2 flipped (used by FORCE_START) */
    uint32_t force_lanes;   /* 4 = 4-lane DP, 2 = 2-lane USB+DP (used by FORCE_START) */
    uint32_t prefer_4lane;  /* 1 = prefer Pin C/E 4-lane DP during PD negotiation */
    uint32_t max_stage;     /* 0 = full bringup, 1..12 = stop cleanly after stage N for stepwise diag */
} O1DP_START_REQ;

typedef struct _O1DP_PATTERN_REQ {
    uint32_t pattern;       /* 0 = Colorbar, 1 = Red, 2 = Green, 3 = Blue */
    uint32_t bpc;           /* 8 or 10 */
} O1DP_PATTERN_REQ;

typedef struct _O1DP_STATUS_INFO {
    uint32_t abi_version;       /* 1 */
    int32_t  last_rc;           /* 0 = OK, negative = O1DpStatus/O1PdStatus */
    uint32_t stage_mask;        /* bit0=I2C, bit1=SC6601A, bit2=PD_DP, bit3=HL5281, bit4=PS5169, bit5=COMBO, bit6=HSS1/PLL, bit7=AUX/EDID, bit8=LT, bit9=VG_ON */
    uint32_t active;            /* 1 = live DP output active */

    /* Hardware IDs & Live Probe */
    uint16_t sc6601a_vid;
    uint16_t sc6601a_pid;
    uint16_t ps5169_chip_id;
    uint8_t  ps5169_rev;
    uint8_t  hl5281_dev_id;
    uint8_t  hl5281_sw_status;  /* Expect 0x1C (CC1) or 0x23 (CC2) when active */
    uint8_t  cc_status;
    uint8_t  pwr_status;
    uint8_t  orientation;       /* 0=CC1, 1=CC2 */

    /* USB-PD Negotiation */
    uint8_t  pd_power_role;     /* 0=Sink, 1=Source */
    uint8_t  pd_data_role;      /* 0=UFP, 1=DFP */
    uint8_t  pd_dp_pin;         /* 0x04(C), 0x08(D), 0x10(E) */
    uint8_t  pd_hpd_high;
    uint32_t pd_dp_mode_vdo;
    uint32_t pd_dp_status_vdo;

    /* ComboPHY / Clocks / Link */
    uint32_t usb_sctrl_bypass;
    uint32_t dp_pll_rate_hz;
    uint32_t dp_pll_locked;
    uint8_t  dpcd_rev;
    uint8_t  dpcd_max_bw;
    uint8_t  dpcd_max_lanes;
    uint8_t  trained_lanes;
    uint32_t trained_rate;      /* 0=RBR, 1=HBR, 2=HBR2 */
    uint32_t pattern;           /* 0..3 */

    /* Monitor EDID Summary */
    uint32_t edid_valid;
    char     edid_mfr[4];       /* 3-char PNP ID + NUL */
    char     edid_name[16];     /* ASCII monitor name from 0xFC descriptor */
    uint32_t edid_pref_w;
    uint32_t edid_pref_h;
    uint32_t edid_pref_pclk_khz;
    uint8_t  edid_raw[256];
} O1DP_STATUS_INFO;

#ifdef __cplusplus
}
#endif

#endif /* O1DP_IOCTL_H */
