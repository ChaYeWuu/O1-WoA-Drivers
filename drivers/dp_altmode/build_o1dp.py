#!/usr/bin/env python3
r"""
Compile, host-test (11 unit tests covering SC6601A PD Source/Sink SVDM, HL5281 BBM+GPIO_111,
PS5169, ComboPHY TCA, clk_dp_pll Quad-Pixel FF-A+Vote, AUX/EDID, Link Training + fallback,
DP_SCTRL VG Colorbar, and PRJ-060 Firewall), verify Build 26200 ntoskrnl.exe imports + 0 SIMD,
and Authenticode-sign P1-A o1dp.sys + o1dpctl.exe:
  F:\WOA\jinghu_woa\v2_reboot\out\p1_pkg\o1dp\{o1dp.sys, o1dpctl.exe}
"""
import argparse
import hashlib
import os
import re
import subprocess
import sys
from pathlib import Path

sys.stdout.reconfigure(encoding="utf-8", errors="replace")

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
sys.path.insert(0, str(TOOLS_DIR))
import o1_cat_signer as signer

SRC_C = SCRIPT_DIR / "o1dp.c"
SRC_CTL_C = SCRIPT_DIR / "o1dpctl.c"
SRC_INF = SCRIPT_DIR / "o1dp.inf"
REF_NTOS_EXE = Path(os.environ.get("O1_REF_NTOSKRNL", str(TOOLS_DIR / "ntoskrnl.exe")))
CACHED_NTOS_EXPORTS = Path(os.environ.get("O1_NTOS_EXPORTS", str(TOOLS_DIR / "ntoskrnl_26200_exports.txt")))

OUT_DIR = SCRIPT_DIR / "out"
BUILD_DIR = SCRIPT_DIR / "build"
OUT_DIR.mkdir(parents=True, exist_ok=True)
BUILD_DIR.mkdir(parents=True, exist_ok=True)

LLVM_BIN = Path(os.environ.get("O1_LLVM_BIN", r"C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\native\llvm\bin"))
CLANG = LLVM_BIN / "clang.exe"
LLD_LINK = LLVM_BIN / "lld-link.exe"
LLVM_READOBJ = LLVM_BIN / "llvm-readobj.exe"
LLVM_OBJDUMP = LLVM_BIN / "llvm-objdump.exe"

NTOS_DEF = """LIBRARY ntoskrnl.exe
EXPORTS
ExAllocatePool2
ExFreePoolWithTag
IoAttachDeviceToDeviceStack
IoCreateDevice
IoCreateSymbolicLink
IoCreateSynchronizationEvent
IoDeleteDevice
IoDeleteSymbolicLink
IoDetachDevice
IofCallDriver
IofCompleteRequest
KeDelayExecutionThread
KeInitializeEvent
KeInitializeMutex
KeReleaseMutex
KeRevertToUserGroupAffinityThread
KeSetEvent
KeSetSystemGroupAffinityThread
KeStallExecutionProcessor
KeWaitForSingleObject
MmMapIoSpace
MmUnmapIoSpace
ObDereferenceObject
ObReferenceObjectByHandle
PoCallDriver
PoStartNextPowerIrp
PsCreateSystemThread
PsTerminateSystemThread
RtlInitUnicodeString
ZwClose
ZwCreateFile
ZwFlushBuffersFile
ZwWriteFile
"""

KERNEL32_DEF = """LIBRARY kernel32.dll
EXPORTS
CloseHandle
CreateFileW
DeviceIoControl
ExitProcess
GetCommandLineW
GetLastError
GetStdHandle
Sleep
WriteFile
"""

HOST_TEST_C = r"""
#define O1DP_HOST_TEST 1
#include "o1dp_core.h"
#include "o1dp_pd.h"
#include "o1dp_ioctl.h"
#include <stdio.h>
#include <string.h>
#include <assert.h>

/* ---- Mock Hardware Bus for DP Core ---- */
typedef struct {
    uint32_t regs[O1DP_BLK_COUNT][0x2000];
    uint8_t  ps5169[256];
    uint8_t  hl5281[64];
    int      gpio_val[256];
    int      smc_on_count;
    uint64_t ffa_pll_hz;
    uint8_t  dpcd[0x700];
    uint8_t  edid[256];
    uint8_t  edid_off;
    int      aux_defer_once;
    int      tca_ack_pending;
    uint32_t tca_modes[8];
    int      tca_mode_cnt;
    int      fail_hbr2_eq;
    uint32_t cur_bw_code;
    int      tca_u2only_mode;   /* 1 = simulate UEFI USB2-only decoupled DWC3 (ss_rxdet_disable_ack stuck 0) */
    uint32_t tca_rxdet_dbg2_k;  /* which bit k in DBG2 overrides DBG0 bit 5 */
    int      tca_nc_done;
    int      tca_sysmode_hi_req; /* 1 = require bits[5:4] == 0x20 (DP4) or 0x10 (DP2) in SYSMODE_CFG */
} MockDp;

static uint32_t mock_rd32(void *c, O1DpMmioBlock blk, uint32_t off) {
    MockDp *m = (MockDp *)c;
    assert(off < 0x8000u);
    if (blk == O1DP_BLK_TCA && off == O1DP_TCA_CTRLSSYNC_DBG0 && m->tca_u2only_mode) {
        uint32_t d2 = m->regs[O1DP_BLK_TCA][O1DP_TCA_CTRLSSYNC_DBG2 / 4u];
        uint32_t k  = m->tca_rxdet_dbg2_k;
        uint32_t d0 = 0x00002cd0u; /* ss_rxdet_disable=1(bit4), ack1=1(bit7), req1=1(bit6) */
        if (!m->tca_nc_done || (m->regs[O1DP_BLK_TCA][O1DP_TCA_TCPC / 4u] & 7u) < 2u) {
            d0 |= O1DP_TCA_DBG0_DPALT_DIS;
        }
        if ((d2 & O1DP_TCA_DBG2_DPALT_EN) && (d2 & O1DP_TCA_DBG2_DPALT_VAL)) d0 |= (1u << 2);
        if ((d2 & (1u << k)) && (d2 & (1u << (k + 16u)))) d0 |= O1DP_TCA_DBG0_SS_RXDET_ACK;
        return d0;
    }
    if (blk == O1DP_BLK_TCA && off == O1DP_TCA_INTR_STS) return m->tca_ack_pending ? O1DP_TCA_XA_ACK_EVT : 0u;
    if (blk == O1DP_BLK_HSS1_CRG && off == O1DP_HSS1_PERISTAT0) return O1DP_HSS1_IPI_DIV_DONE_BIT;
    if (blk == O1DP_BLK_HSS1_CRG && off == O1DP_HSS1_PLL_LOCK_STATE)
        return (m->regs[blk][O1DP_HSS1_DP_PLL_VOTE_EN / 4u] == 0x00010001u) ? O1DP_HSS1_DP_PLL_LOCK_BIT : 0u;
    if (blk == O1DP_BLK_DP_SCTRL && off == O1DP_SCTRL_PHY_STATUS) {
        uint32_t cfg = m->regs[O1DP_BLK_DP_SCTRL][O1DP_SCTRL_COMBO_CTRL / 4u];
        uint32_t pclk_ack = ((cfg >> 3) & 0xFu) << 26;
        uint32_t pclk_ok  = ((cfg & (3u << 1)) != 0u) ? 0u : (3u << 24);
        uint32_t dp_obs   = 0u;
        uint32_t gcfg     = m->regs[O1DP_BLK_TCA][O1DP_TCA_GCFG / 4u];
        if ((gcfg & O1DP_TCA_GCFG_OP_MODE_MASK) == O1DP_TCA_GCFG_OP_SYSMODE) {
            uint32_t sys = m->regs[O1DP_BLK_TCA][O1DP_TCA_SYSMODE_CFG / 4u];
            if (m->tca_sysmode_hi_req == 2) {
                /* Simulate DP4 requiring TYPEC_DISABLE(bit3)=1 AND DPALT_DP4(bit4)=1 */
                if ((sys & O1DP_TCA_SYSMODE_TYPEC_DIS) == 0u || (sys & (1u << 4)) == 0u) {
                    dp_obs = O1DP_SCTRL_OBS_DPALT_DIS | ((sys & (1u << 4)) ? O1DP_SCTRL_OBS_DPALT_DP4 : 0u);
                } else {
                    dp_obs = O1DP_SCTRL_OBS_DPALT_DP4;
                }
            } else if (m->tca_sysmode_hi_req == 1) {
                if ((sys & O1DP_TCA_SYSMODE_TYPEC_DIS) != 0u || ((sys >> 4) & 3u) == 0u) {
                    dp_obs = O1DP_SCTRL_OBS_DPALT_DIS;
                } else if (((sys >> 4) & 3u) == 3u) {
                    dp_obs = O1DP_SCTRL_OBS_DPALT_DP4;
                }
            } else {
                if ((sys & O1DP_TCA_SYSMODE_TYPEC_DIS) != 0u || (sys & 3u) == 0u) {
                    dp_obs = O1DP_SCTRL_OBS_DPALT_DIS;
                } else if ((sys & 3u) == 2u) {
                    dp_obs = O1DP_SCTRL_OBS_DPALT_DP4;
                }
            }
        }
        return pclk_ok | pclk_ack | dp_obs;
    }
    if (blk == O1DP_BLK_DPTX && off == O1DP_DPTX_AUX_STATUS) return m->regs[blk][off / 4u];
    return m->regs[blk][off / 4u];
}

static void mock_wr32(void *c, O1DpMmioBlock blk, uint32_t off, uint32_t val) {
    MockDp *m = (MockDp *)c;
    assert(off < 0x8000u);
    if (blk == O1DP_BLK_HSS1_CRG) assert(off < 0x800u);
    if (blk == O1DP_BLK_DP_SCTRL) assert(off < 0x800u);
    if (blk == O1DP_BLK_DPTX && off == O1DP_DPTX_GEN_INT) {
        m->regs[blk][off / 4u] &= ~val;
        return;
    }
    m->regs[blk][off / 4u] = val;

    if (blk == O1DP_BLK_TCA && off == O1DP_TCA_CTRLSSYNC_DBG2 && m->tca_u2only_mode) {
        uint32_t k = m->tca_rxdet_dbg2_k;
        uint32_t allowed = O1DP_TCA_DBG2_DPALT_EN | O1DP_TCA_DBG2_DPALT_VAL | (1u << k) | (1u << (k + 16u));
        val &= allowed;
        m->regs[blk][off / 4u] = val;
        if (!m->tca_nc_done &&
            (val & (1u << k)) && (val & (1u << (k + 16u))) &&
            (val & O1DP_TCA_DBG2_DPALT_EN) && (val & O1DP_TCA_DBG2_DPALT_VAL)) {
            m->tca_nc_done = 1;
            m->tca_ack_pending = 1;
        }
        return;
    }
    if (blk == O1DP_BLK_TCA && off == O1DP_TCA_INTR_STS && (val & O1DP_TCA_XA_ACK_EVT)) {
        m->tca_ack_pending = 0;
    }
    if (blk == O1DP_BLK_TCA && off == O1DP_TCA_TCPC && (val & O1DP_TCA_TCPC_VALID_BIT)) {
        if (m->tca_mode_cnt < 8) m->tca_modes[m->tca_mode_cnt++] = val & O1DP_TCA_TCPC_MUX_MASK;
        if (m->tca_u2only_mode) {
            uint32_t d2 = m->regs[O1DP_BLK_TCA][O1DP_TCA_CTRLSSYNC_DBG2 / 4u];
            uint32_t k  = m->tca_rxdet_dbg2_k;
            /* Verify DPALT_DIS_CTRL (bit2/18) is cleared BEFORE TCA_TCPC=DP_4L! */
            int dpalt_ovrd_clear = ((d2 & (O1DP_TCA_DBG2_DPALT_EN | O1DP_TCA_DBG2_DPALT_VAL)) == 0u);
            if (m->tca_nc_done && dpalt_ovrd_clear && (d2 & (1u << k)) && (d2 & (1u << (k + 16u)))) {
                m->tca_ack_pending = 1;
            }
        } else {
            m->tca_ack_pending = 1;
        }
    }

    if (blk == O1DP_BLK_DPTX && off == O1DP_DPTX_AUX_CMD) {
        uint8_t cmd = (uint8_t)((val >> 28) & 0xFu);
        uint32_t addr = (val >> 8) & 0xFFFFFu;
        uint8_t len = (val & 0x10u) ? 0u : (uint8_t)((val & 0xFu) + 1u);
        if (m->aux_defer_once) {
            m->aux_defer_once = 0;
            m->regs[blk][O1DP_DPTX_AUX_STATUS / 4u] = (O1DP_AUX_REPLY_DEFER << 4);
            m->regs[blk][O1DP_DPTX_GEN_INT / 4u] |= (1u << 1);
            return;
        }
        if (cmd == O1DP_AUX_CMD_NATIVE_READ) {
            uint8_t tmp[16] = { 0 };
            for (uint8_t i = 0; i < len; ++i) {
                uint32_t a = addr + i;
                if (a >= 0x202u && a <= 0x204u && m->fail_hbr2_eq && m->cur_bw_code == 0x14u &&
                    (m->dpcd[0x102u] & 0x0Fu) >= 2u) {
                    tmp[i] = (a == 0x204u) ? 0x00u : 0x11u; /* CR ok, EQ fail on HBR2 */
                } else {
                    tmp[i] = (a < sizeof(m->dpcd)) ? m->dpcd[a] : 0u;
                }
            }
            for (uint32_t w = 0; w < 4u; ++w) {
                m->regs[blk][(O1DP_DPTX_AUX_DATA0 / 4u) + w] =
                    (uint32_t)tmp[w*4] | ((uint32_t)tmp[w*4+1]<<8) | ((uint32_t)tmp[w*4+2]<<16) | ((uint32_t)tmp[w*4+3]<<24);
            }
            m->regs[blk][O1DP_DPTX_AUX_STATUS / 4u] = (O1DP_AUX_REPLY_ACK << 4);
        } else if (cmd == O1DP_AUX_CMD_NATIVE_WRITE) {
            uint8_t tmp[16];
            for (uint32_t w = 0; w < 4u; ++w) {
                uint32_t d = m->regs[blk][(O1DP_DPTX_AUX_DATA0 / 4u) + w];
                tmp[w*4+0] = (uint8_t)(d & 0xFFu); tmp[w*4+1] = (uint8_t)((d>>8)&0xFFu);
                tmp[w*4+2] = (uint8_t)((d>>16)&0xFFu); tmp[w*4+3] = (uint8_t)((d>>24)&0xFFu);
            }
            for (uint8_t i = 0; i < len; ++i) {
                if (addr + i < sizeof(m->dpcd)) m->dpcd[addr + i] = tmp[i];
            }
            if (addr == O1DP_DPCD_LINK_BW_SET && len >= 1u) m->cur_bw_code = tmp[0];
            m->regs[blk][O1DP_DPTX_AUX_STATUS / 4u] = (O1DP_AUX_REPLY_ACK << 4);
        } else if ((cmd & 0x3u) == O1DP_AUX_CMD_I2C_WRITE && addr == 0x50u) {
            m->edid_off = (uint8_t)(m->regs[blk][O1DP_DPTX_AUX_DATA0 / 4u] & 0xFFu);
            m->regs[blk][O1DP_DPTX_AUX_STATUS / 4u] = (O1DP_AUX_REPLY_ACK << 4);
        } else if ((cmd & 0x3u) == O1DP_AUX_CMD_I2C_READ && addr == 0x50u) {
            uint8_t tmp[16] = { 0 };
            for (uint8_t i = 0; i < len; ++i) tmp[i] = m->edid[(m->edid_off + i) & 0xFFu];
            m->edid_off = (uint8_t)((m->edid_off + len) & 0xFFu);
            for (uint32_t w = 0; w < 4u; ++w) {
                m->regs[blk][(O1DP_DPTX_AUX_DATA0 / 4u) + w] =
                    (uint32_t)tmp[w*4] | ((uint32_t)tmp[w*4+1]<<8) | ((uint32_t)tmp[w*4+2]<<16) | ((uint32_t)tmp[w*4+3]<<24);
            }
            m->regs[blk][O1DP_DPTX_AUX_STATUS / 4u] = (O1DP_AUX_REPLY_ACK << 4);
        }
        m->regs[blk][O1DP_DPTX_GEN_INT / 4u] |= (1u << 1); /* AUX_REPLY_EVENT */
    }
}

static void mock_delay(void *c, uint32_t us) { (void)c; (void)us; }
static int  mock_gpio(void *c, uint32_t g, int hi) { MockDp *m = (MockDp *)c; m->gpio_val[g] = hi; return 0; }
static int  mock_smc(void *c, int on) { MockDp *m = (MockDp *)c; if (on) m->smc_on_count++; return 0; }
static int  mock_ffa_pll(void *c, uint64_t hz) {
    MockDp *m = (MockDp *)c;
    /* XSP1 enforces DP_PLL must be disabled (vote bit 0 == 0) before SET_RATE, else returns 0x1009! */
    assert((m->regs[O1DP_BLK_HSS1_CRG][O1DP_HSS1_DP_PLL_VOTE_EN / 4u] & 1u) == 0u);
    m->ffa_pll_hz = hz;
    return 0;
}

static int mock_i2c_rd8(void *c, uint8_t bus, uint8_t addr, uint8_t reg, uint8_t *out) {
    MockDp *m = (MockDp *)c;
    if (bus == 11u && addr == 0x28u) { *out = m->ps5169[reg]; return 0; }
    if (bus == 13u && addr == 0x42u) { *out = m->hl5281[reg]; return 0; }
    return -1;
}

static int mock_i2c_wr8(void *c, uint8_t bus, uint8_t addr, uint8_t reg, uint8_t val) {
    MockDp *m = (MockDp *)c;
    if (bus == 11u && addr == 0x28u) { m->ps5169[reg] = val; return 0; }
    if (bus == 13u && addr == 0x42u) {
        m->hl5281[reg] = val;
        if (reg == 0x04u && val == 0xF8u) {
            m->hl5281[0x07u] = (m->hl5281[0x05u] == 0x78u) ? 0x23u : 0x1Cu;
        } else if (reg == 0x04u && val == 0x98u) {
            m->hl5281[0x07u] = 0x05u;
        }
        return 0;
    }
    return -1;
}

/* ---- Mock SC6601A TCPC + Peer DP Monitor ---- */
typedef struct {
    uint8_t regs[256];
    int     peer_is_source;   /* 1=monitor is Source (Rp), 0=monitor is Sink (Rd) */
    int     peer_flipped;     /* 1=CC2, 0=CC1 */
    int     peer_silent_boot; /* 1=silent until Hard Reset (0x50=0x05) */
    int     peer_send_svdm;   /* 1=send peer Discover Identity REQ right after PS_RDY */
    int     hard_reset_cnt;
    int     peer_svdm_acked;
    uint8_t rx_queue[8][36];
    uint8_t rx_len[8];
    int     rx_head, rx_tail;
    int     quirk1_checked;
    int     quirk2_checked;
    int     tx_count;
} MockPd;

static void mock_pd_push_rx(MockPd *m, uint8_t msg_type, uint8_t pr, uint8_t dr, const uint32_t *vdos, uint8_t ndo) {
    int idx = m->rx_tail % 8;
    uint16_t hdr = (uint16_t)((msg_type & 0x1Fu) | ((dr & 1u) << 5) | (2u << 6) | ((pr & 1u) << 8) | ((ndo & 7u) << 12));
    uint8_t *p = m->rx_queue[idx];
    p[0] = (uint8_t)(3u + 4u * ndo); /* RX_BYTE_CNT */
    p[1] = 0u;                       /* SOP */
    p[2] = (uint8_t)(hdr & 0xFFu);
    p[3] = (uint8_t)(hdr >> 8);
    for (uint8_t i = 0; i < ndo; ++i) {
        p[4 + i*4 + 0] = (uint8_t)(vdos[i] & 0xFFu);
        p[4 + i*4 + 1] = (uint8_t)((vdos[i] >> 8) & 0xFFu);
        p[4 + i*4 + 2] = (uint8_t)((vdos[i] >> 16) & 0xFFu);
        p[4 + i*4 + 3] = (uint8_t)((vdos[i] >> 24) & 0xFFu);
    }
    m->rx_len[idx] = (uint8_t)(4u + 4u * ndo);
    m->rx_tail++;
    uint16_t al = (uint16_t)(m->regs[0x10] | ((uint16_t)m->regs[0x11] << 8));
    al |= O1PD_ALERT_RX_SOP;
    m->regs[0x10] = (uint8_t)(al & 0xFFu);
    m->regs[0x11] = (uint8_t)(al >> 8);
}

static int mock_pd_rd(void *c, uint8_t bus, uint8_t addr, uint8_t reg, uint8_t *buf, uint32_t len) {
    MockPd *m = (MockPd *)c;
    assert(bus == 6u && addr == 0x62u);
    if (reg == 0x30u && m->rx_head < m->rx_tail) {
        memcpy(buf, m->rx_queue[m->rx_head % 8], len);
        return 0;
    }
    if (reg == 0x34u && m->rx_head < m->rx_tail) {
        memcpy(buf, m->rx_queue[m->rx_head % 8] + 4, len);
        return 0;
    }
    for (uint32_t i = 0; i < len; ++i) buf[i] = m->regs[(reg + i) & 0xFFu];
    return 0;
}

static int mock_pd_wr(void *c, uint8_t bus, uint8_t addr, uint8_t reg, const uint8_t *buf, uint32_t len) {
    MockPd *m = (MockPd *)c;
    assert(bus == 6u && addr == 0x62u);
    if (reg == 0x10u && len == 2u) {
        uint16_t clr = (uint16_t)(buf[0] | ((uint16_t)buf[1] << 8));
        uint16_t cur = (uint16_t)(m->regs[0x10] | ((uint16_t)m->regs[0x11] << 8));
        if ((clr & O1PD_ALERT_RX_SOP) && m->rx_head < m->rx_tail) m->rx_head++;
        cur &= (uint16_t)~clr;
        if (m->rx_head < m->rx_tail) cur |= O1PD_ALERT_RX_SOP;
        m->regs[0x10] = (uint8_t)(cur & 0xFFu);
        m->regs[0x11] = (uint8_t)(cur >> 8);
        return 0;
    }
    for (uint32_t i = 0; i < len; ++i) m->regs[(reg + i) & 0xFFu] = buf[i];

    if (reg == O1PD_REG_SC_MSG_HDR_ROLE && len == 2u) {
        assert(m->regs[O1PD_REG_MSG_HDR_INFO] == 0x02u); /* Southchip Quirk #2! */
        m->quirk2_checked++;
    }
    if (reg == O1PD_REG_COMMAND && buf[0] == O1PD_CMD_LOOK4CONNECTION) {
        /* Resolve DRP connection */
        if (m->peer_is_source) {
            m->regs[O1PD_REG_CC_STATUS] = (uint8_t)(0x10u | (m->peer_flipped ? (3u << 2) : 3u));
            m->regs[O1PD_REG_PWR_STATUS] = 0x04u;
            uint32_t pdo = 0x080190C8u; /* 5V 2A */
            mock_pd_push_rx(m, O1PD_DATA_SRC_CAP, 1u, 1u, &pdo, 1u);
        } else {
            m->regs[O1PD_REG_CC_STATUS] = (uint8_t)(m->peer_flipped ? (2u << 2) : 2u); /* CONNECT_RESULT=0, Rd=2 */
        }
    }
    if (reg == O1PD_REG_TRANSMIT && buf[0] == 0x05u) {
        /* TCPCI Hard Reset: clears RX_DETECT (0x2F) and wakes silent pre-plugged Source monitor */
        m->regs[O1PD_REG_RX_DETECT] = 0x00u;
        m->hard_reset_cnt++;
        uint16_t al = (uint16_t)(m->regs[0x10] | ((uint16_t)m->regs[0x11] << 8));
        al |= O1PD_ALERT_TX_SUCCESS;
        m->regs[0x10] = (uint8_t)(al & 0xFFu);
        m->regs[0x11] = (uint8_t)(al >> 8);
        if (m->peer_is_source) {
            uint32_t pdo = 0x080190C8u;
            mock_pd_push_rx(m, O1PD_DATA_SRC_CAP, 1u, 1u, &pdo, 1u);
        }
        return 0;
    }
    if (reg == O1PD_REG_TRANSMIT && buf[0] == 0x30u) {
        /* Verify Southchip Quirk #1: TX_BYTE_CNT == 6 + 4*NDO! */
        uint16_t hdr = (uint16_t)(m->regs[0x52] | ((uint16_t)m->regs[0x53] << 8));
        uint8_t ndo = (uint8_t)((hdr >> 12) & 7u);
        uint8_t mtype = (uint8_t)(hdr & 0x1Fu);
        assert(m->regs[0x51] == (uint8_t)(6u + 4u * ndo));
        m->quirk1_checked++;
        m->tx_count++;

        uint16_t al = (uint16_t)(m->regs[0x10] | ((uint16_t)m->regs[0x11] << 8));
        al |= O1PD_ALERT_TX_SUCCESS;
        m->regs[0x10] = (uint8_t)(al & 0xFFu);
        m->regs[0x11] = (uint8_t)(al >> 8);

        /* Simulate peer monitor PD response */
        uint8_t peer_pr = m->peer_is_source ? 1u : 0u;
        uint8_t peer_dr = 0u; /* UFP */
        if (ndo == 0u && mtype == O1PD_CTRL_DR_SWAP) {
            mock_pd_push_rx(m, O1PD_CTRL_ACCEPT, peer_pr, 1u, NULL, 0u);
        } else if (ndo == 1u && mtype == O1PD_DATA_SRC_CAP) {
            uint32_t rdo = (1u << 28) | (100u << 10) | 100u;
            mock_pd_push_rx(m, O1PD_DATA_REQUEST, 0u, 0u, &rdo, 1u);
        } else if (ndo == 1u && mtype == O1PD_DATA_REQUEST) {
            mock_pd_push_rx(m, O1PD_CTRL_ACCEPT, 1u, 1u, NULL, 0u);
            mock_pd_push_rx(m, O1PD_CTRL_PS_RDY, 1u, 1u, NULL, 0u);
            if (m->peer_send_svdm) {
                uint32_t req = 0xFF00A801u; /* Peer DFP sends Discover Identity REQ */
                mock_pd_push_rx(m, O1PD_DATA_VDM, 1u, 1u, &req, 1u);
            }
        } else if (ndo >= 1u && mtype == O1PD_DATA_VDM) {
            uint32_t v0 = (uint32_t)m->regs[0x54] | ((uint32_t)m->regs[0x55]<<8) |
                          ((uint32_t)m->regs[0x56]<<16) | ((uint32_t)m->regs[0x57]<<24);
            uint16_t svid = (uint16_t)(v0 >> 16);
            uint8_t cmd = (uint8_t)(v0 & 0x1Fu);
            uint8_t ctype = (uint8_t)((v0 >> 6) & 3u);
            uint8_t pos = (uint8_t)((v0 >> 8) & 7u);
            if (svid == 0xFF00u && cmd == 0x01u && ctype == 1u) {
                /* Tablet replied ACK to peer-initiated Discover Identity */
                m->peer_svdm_acked++;
                return 0;
            }
            uint32_t ack0 = ((uint32_t)svid << 16) | 0xA800u | ((uint32_t)pos << 8) | (1u << 6) | cmd;
            if (svid == 0xFF00u && cmd == 0x01u) {
                uint32_t rep[2] = { ack0, 0x04001234u }; /* Modal supported */
                mock_pd_push_rx(m, O1PD_DATA_VDM, peer_pr, peer_dr, rep, 2u);
            } else if (svid == 0xFF00u && cmd == 0x02u) {
                uint32_t rep[2] = { ack0, 0xFF010000u }; /* DP SVID */
                mock_pd_push_rx(m, O1PD_DATA_VDM, peer_pr, peer_dr, rep, 2u);
            } else if (svid == 0xFF01u && cmd == 0x03u) {
                uint32_t rep[2] = { ack0, 0x00001C46u }; /* UFP_D, DPv1.3, receptacle, pins C+D+E */
                mock_pd_push_rx(m, O1PD_DATA_VDM, peer_pr, peer_dr, rep, 2u);
            } else if (svid == 0xFF01u && cmd == 0x04u) {
                mock_pd_push_rx(m, O1PD_DATA_VDM, peer_pr, peer_dr, &ack0, 1u);
            } else if (svid == 0xFF01u && cmd == 0x10u) {
                uint32_t rep[2] = { ack0, 0x0000008Au }; /* UFP_D connected + HPD High (bit7) */
                mock_pd_push_rx(m, O1PD_DATA_VDM, peer_pr, peer_dr, rep, 2u);
            } else if (svid == 0xFF01u && cmd == 0x11u) {
                mock_pd_push_rx(m, O1PD_DATA_VDM, peer_pr, peer_dr, &ack0, 1u);
            }
        }
    }
    return 0;
}

static void init_mock_pd(MockPd *mp, int peer_is_source, int peer_flipped) {
    memset(mp, 0, sizeof(*mp));
    mp->regs[0x00] = 0x1Cu; mp->regs[0x01] = 0x31u; /* VID 0x311C */
    mp->regs[0x02] = 0x10u; mp->regs[0x03] = 0x66u; /* PID 0x6610 */
    mp->peer_is_source = peer_is_source;
    mp->peer_flipped   = peer_flipped;
    if (peer_is_source) {
        /* Monitor presenting Rp immediately visible under Rd/Rd */
        mp->regs[O1PD_REG_CC_STATUS] = (uint8_t)(0x10u | (peer_flipped ? (3u << 2) : 3u));
        mp->regs[O1PD_REG_PWR_STATUS] = 0x04u;
        uint32_t pdo = 0x080190C8u;
        mock_pd_push_rx(mp, O1PD_DATA_SRC_CAP, 1u, 1u, &pdo, 1u);
    }
}

static void build_test_edid(uint8_t edid[256]) {
    memset(edid, 0, 256);
    edid[0]=0x00; edid[1]=0xFF; edid[2]=0xFF; edid[3]=0xFF;
    edid[4]=0xFF; edid[5]=0xFF; edid[6]=0xFF; edid[7]=0x00;
    /* 'DEL' = D(4), E(5), L(12) -> (4<<10)|(5<<5)|12 = 0x10AC */
    edid[8]=0x10; edid[9]=0xAC;
    /* DTD1: 1920x1080 @ 148.50 MHz (14850) */
    edid[54] = (uint8_t)(14850 & 0xFF); edid[55] = (uint8_t)(14850 >> 8);
    edid[56] = 1920 & 0xFF; edid[58] = (uint8_t)((1920 >> 8) << 4);
    edid[59] = 1080 & 0xFF; edid[61] = (uint8_t)((1080 >> 8) << 4);
    /* Monitor Name descriptor @ offset 72 (0xFC) */
    edid[72]=0; edid[73]=0; edid[74]=0; edid[75]=0xFC; edid[76]=0;
    memcpy(edid + 77, "DELL U2723QE\n", 13);
    edid[126] = 1u;
    uint32_t s = 0; for (int i = 0; i < 127; ++i) s += edid[i];
    edid[127] = (uint8_t)((256u - (s & 0xFFu)) & 0xFFu);
    edid[128] = 0x02; edid[129] = 0x03;
    s = 0; for (int i = 128; i < 255; ++i) s += edid[i];
    edid[255] = (uint8_t)((256u - (s & 0xFFu)) & 0xFFu);
}

int main(void) {
    /* 1. PRJ-060 Firewall Guard */
    MockDp md;
    memset(&md, 0, sizeof(md));
    O1DpOps dpOps = { &md, mock_rd32, mock_wr32, mock_delay, mock_gpio, mock_i2c_rd8, mock_i2c_wr8, mock_smc, mock_ffa_pll };
    assert(o1dp_wr32(&dpOps, O1DP_BLK_HSS1_CRG, 0x800u, 1u) == O1DP_ERR_PRJ060_BLOCKED);
    assert(o1dp_wr32(&dpOps, O1DP_BLK_DP_SCTRL, 0x840u, 1u) == O1DP_ERR_PRJ060_BLOCKED);
    assert(o1dp_rd32(&dpOps, O1DP_BLK_HSS1_CRG, 0x91Cu) == 0xDEAD0600u);
    printf("[PASS 1/10] PRJ-060 Firewall blocks HSS1_CRG/DP_SCTRL >= 0x800\n");

    /* 2. SC6601A USB-PD DP Alt-Mode as Source+DFP (bus-powered monitor / C-to-DP adapter, CC1) */
    {
        MockPd mp;
        init_mock_pd(&mp, 0 /* peer is Sink Rd */, 0 /* CC1 */);
        O1PdOps pdOps = { &mp, mock_pd_rd, mock_pd_wr, mock_delay };
        O1PdState pst;
        memset(&pst, 0, sizeof(pst));
        assert(o1pd_init_tcpc(&pdOps, &pst, 1) == O1PD_OK);
        assert(o1pd_negotiate_dp_altmode(&pdOps, &pst, 1) == O1PD_OK);
        assert(pst.power_role == 1u && pst.data_role == 1u && pst.orientation == 0u);
        assert(pst.dp_configured == 1u && pst.dp_pin == O1PD_DP_PIN_C && pst.dp_is_4lane == 1u && pst.dp_hpd_high == 1u);
        assert(mp.quirk1_checked >= 7 && mp.quirk2_checked >= 1);
        printf("[PASS 2/10] SC6601A Source+DFP PD DP Alt-Mode (Pin C 4-lane, Quirk#1/#2/#4 verified)\n");
    }

    /* 3. SC6601A USB-PD DP Alt-Mode as Sink+UFP -> DR_Swap -> DFP (self-powered Type-C monitor, CC2 flipped!) */
    {
        MockPd mp;
        init_mock_pd(&mp, 1 /* peer is Source Rp */, 1 /* CC2 flipped */);
        O1PdOps pdOps = { &mp, mock_pd_rd, mock_pd_wr, mock_delay };
        O1PdState pst;
        memset(&pst, 0, sizeof(pst));
        assert(o1pd_init_tcpc(&pdOps, &pst, 0) == O1PD_OK);
        assert(o1pd_negotiate_dp_altmode(&pdOps, &pst, 1) == O1PD_OK);
        assert(pst.power_role == 0u && pst.data_role == 1u && pst.orientation == 1u);
        assert(pst.dp_configured == 1u && pst.dp_pin == O1PD_DP_PIN_C && pst.dp_hpd_high == 1u);
        assert(mp.quirk1_checked >= 8 && mp.quirk2_checked >= 2);
        printf("[PASS 3/10] SC6601A Sink->DR_Swap->DFP PD DP Alt-Mode (CC2 flipped, Quirk#1/#2/#3/#4 verified)\n");
    }

    /* 4. HL5281 (0x42) PAD_GPIO_111 HIGH + BBM + 0x07 verify (CC1=0x1C, CC2=0x23) + restore */
    O1DpState dst;
    memset(&dst, 0, sizeof(dst));
    md.hl5281[0x00] = 0x09u;
    assert(o1dp_hl5281_enable_dp(&dpOps, &dst, 0u) == O1DP_OK);
    assert(md.gpio_val[O1DP_GPIO_HL5281_UART] == 1 && dst.hl5281_sw_status == 0x1Cu);
    assert(o1dp_hl5281_enable_dp(&dpOps, &dst, 1u) == O1DP_OK);
    assert(dst.hl5281_sw_status == 0x23u);
    assert(o1dp_hl5281_restore(&dpOps) == O1DP_OK && md.gpio_val[O1DP_GPIO_HL5281_UART] == 0);
    printf("[PASS 4/10] HL5281 (0x42) PAD_GPIO_111 + BBM + 0x07 verification (0x1C/0x23) & restore\n");

    /* 5. PS5169 (0x28) + ComboPHY TCA (fresh_boot=1 initial NC ACK) */
    md.ps5169[0xAC] = 0x87u; md.ps5169[0xAD] = 0x69u; md.ps5169[0xAE] = 0x01u;
    assert(o1dp_ps5169_init_and_configure(&dpOps, &dst, O1DP_COMBO_DP_4L, 1u) == O1DP_OK);
    assert(md.gpio_val[O1DP_GPIO_PS5169_EN] == 1 && md.ps5169[0x40] == 0xB0u && md.ps5169[0x3A] == 0x01u);
    md.tca_ack_pending = 1; /* Fresh boot emits initial NC ACK */
    assert(o1dp_tca_toggle_mode(&dpOps, O1DP_COMBO_DP_4L, 1u) == O1DP_OK);
    assert(md.tca_mode_cnt == 1 && md.tca_modes[0] == O1DP_COMBO_DP_4L);
    printf("[PASS 5/10] PS5169 (0x6987) + ComboPHY TCA DP 4-lane flipped (fresh boot)\n");

    /* 6. Quad-Pixel clk_dp_pll (xsp1 FF-A + NS Vote 0x400 + Lock 0x200 + IPI) */
    uint32_t pll_hz = 0, div = 0;
    o1dp_calc_ipi_clock(148500u, &pll_hz, &div);
    assert(pll_hz == 37125000u && div == 1u);
    o1dp_calc_ipi_clock(594000u, &pll_hz, &div);
    assert(pll_hz == 148500000u && div == 1u);
    o1dp_calc_ipi_clock(25175u, &pll_hz, &div);
    assert(div == 4u && pll_hz == 25175000u);
    assert(o1dp_hss1_power_on(&dpOps, &dst) == O1DP_OK && md.smc_on_count == 1);
    assert(o1dp_hss1_set_pixel_clock(&dpOps, &dst, 148500u) == O1DP_OK);
    assert(md.ffa_pll_hz == 37125000ULL && dst.dp_pll_locked == 1u);
    printf("[PASS 6/10] Quad-Pixel clk_dp_pll (37.125MHz 1080p60 / 148.5MHz 4K60) FF-A + NS Vote\n");

    /* 7. AUX EDID (with DEFER retry) + EDID Parser + Link Training with HBR2->HBR Fallback */
    build_test_edid(md.edid);
    md.aux_defer_once = 1;
    assert(o1dp_sctrl_init(&dpOps, 1, 1u) == O1DP_OK);
    assert(o1dp_read_edid_block(&dpOps, 0u, dst.edid) == O1DP_OK);
    assert(o1dp_read_edid_block(&dpOps, 1u, dst.edid + 128u) == O1DP_OK);
    char mfr[4] = {0}, name[16] = {0}; uint32_t pw = 0, ph = 0, pp = 0;
    assert(o1dp_parse_edid_summary(dst.edid, mfr, name, &pw, &ph, &pp) == 1);
    assert(strcmp(mfr, "DEL") == 0 && strcmp(name, "DELL U2723QE") == 0 && pw == 1920u && ph == 1080u && pp == 148500u);

    md.dpcd[0x000] = 0x12u; md.dpcd[0x001] = 0x14u; md.dpcd[0x002] = 0xC4u; /* DP1.2 HBR2 4L TPS3+EF */
    md.dpcd[0x202] = 0x77u; md.dpcd[0x203] = 0x77u; md.dpcd[0x204] = 0x01u;
    md.fail_hbr2_eq = 1; /* Force HBR2 EQ failure -> verify automatic fallback to HBR! */
    dst.combo_mode = O1DP_COMBO_DP_4L;
    assert(o1dp_link_train(&dpOps, &dst) == O1DP_OK);
    assert(dst.trained_rate == O1DP_RATE_HBR && dst.trained_lanes == 4u);
    printf("[PASS 7/10] AUX EDID (DEFER retry + DELL U2723QE parse) + Link Training HBR2->HBR fallback\n");

    /* 8. DP_SCTRL Video Generator (1080p60 8bpc Colorbar exact register check) */
    O1DpVideoTiming t1080 = o1dp_timing_1080p60();
    assert(o1dp_sctrl_vg_enable(&dpOps, &dst, &t1080, 0u, 8u) == O1DP_OK);
    assert(md.regs[O1DP_BLK_DP_SCTRL][O1DP_SCTRL_VG_HSW_HBP / 4u]  == 0x002C0094u);
    assert(md.regs[O1DP_BLK_DP_SCTRL][O1DP_SCTRL_VG_HACT_HFP / 4u] == 0x07800058u);
    assert(md.regs[O1DP_BLK_DP_SCTRL][O1DP_SCTRL_VG_VSW_VBP / 4u]  == 0x00050024u);
    assert(md.regs[O1DP_BLK_DP_SCTRL][O1DP_SCTRL_VG_VACT_VFP / 4u] == 0x04380004u);
    assert((md.regs[O1DP_BLK_DP_SCTRL][O1DP_SCTRL_VG_CTRL / 4u] & 0x1Fu) == 0x09u);
    assert((md.regs[O1DP_BLK_DP_SCTRL][O1DP_SCTRL_IPI_SRC / 4u] & 0x02u) == 0x02u);
    assert((md.regs[O1DP_BLK_DPTX][O1DP_DPTX_VIDEO_CONFIG0 / 4u] & 0x03u) == 0x03u);
    assert((md.regs[O1DP_BLK_DPTX][O1DP_DPTX_VSAMPLE_CTRL / 4u] & (1u << 5)) != 0u);
    printf("[PASS 8/10] DP_SCTRL Built-In Video Generator 1080p60 8bpc Colorbar verified\n");

    /* 9. ComboPHY TCA replug / repeated mode switch (fresh_boot=0 must explicitly write NC -> target) */
    assert(md.tca_ack_pending == 0);
    md.tca_mode_cnt = 0;
    assert(o1dp_tca_toggle_mode_ex(&dpOps, O1DP_COMBO_USB_DP, 0u, 0) == O1DP_OK);
    assert(md.tca_mode_cnt == 2 && md.tca_modes[0] == O1DP_COMBO_NC && md.tca_modes[1] == O1DP_COMBO_USB_DP);
    printf("[PASS 9/10] ComboPHY TCA repeat/replug mode switch (DP_4L -> NC -> USB_DP) verified\n");

    /* 10. Silent pre-plugged Source monitor (Hard Reset wakeup + RX_DETECT re-arm) + Peer SVDM DiscIdent ACK */
    {
        MockPd mp;
        init_mock_pd(&mp, 1 /* peer is Source Rp */, 0 /* CC1 */);
        /* Wipe initial Source_Cap as if monitor stopped advertising before Windows booted */
        mp.rx_head = mp.rx_tail = 0;
        mp.regs[0x10] = mp.regs[0x11] = 0;
        mp.peer_silent_boot = 1;
        mp.peer_send_svdm   = 1;
        O1PdOps pdOps = { &mp, mock_pd_rd, mock_pd_wr, mock_delay };
        O1PdState pst;
        memset(&pst, 0, sizeof(pst));
        assert(o1pd_init_tcpc(&pdOps, &pst, 0) == O1PD_OK);
        assert(o1pd_negotiate_dp_altmode(&pdOps, &pst, 1) == O1PD_OK);
        assert(mp.hard_reset_cnt == 1);
        assert(mp.regs[O1PD_REG_RX_DETECT] == 0x21u);
        assert(mp.peer_svdm_acked == 1);
        assert(pst.dp_configured == 1u && pst.dp_pin == O1PD_DP_PIN_C && pst.dp_hpd_high == 1u);
        printf("[PASS 10/11] Silent pre-plugged Source monitor HardReset wakeup + RX_DETECT re-arm + Peer SVDM ACK\n");
    }

    /* ---- Test 11: dijun direct-ComboPHY pipeline (NO PS5169, HL5281 + TCA + DPTX + VG only) ---- */
    {
        MockDp m;
        memset(&m, 0, sizeof(m));
        m.hl5281[0x00] = 0x09u;
        m.tca_ack_pending = 1;
        m.dpcd[0x000] = 0x14u; m.dpcd[0x001] = 0x14u; m.dpcd[0x002] = 0xC4u;
        m.dpcd[0x202] = 0x77u; m.dpcd[0x203] = 0x77u; m.dpcd[0x204] = 0x01u;
        O1DpOps ops = { &m, mock_rd32, mock_wr32, mock_delay, mock_gpio, mock_i2c_rd8, mock_i2c_wr8, mock_smc, mock_ffa_pll };
        O1DpState st;
        memset(&st, 0, sizeof(st));
        st.combo_mode = O1DP_COMBO_DP_4L;
        st.orientation = 0u;
        /* dijun path skips o1dp_ps5169_init_and_configure completely and never touches GPIO_225 or I2C11! */
        assert(o1dp_hl5281_enable_dp(&ops, &st, 0u) == O1DP_OK);
        assert(m.gpio_val[O1DP_GPIO_HL5281_UART] == 1);
        assert(m.gpio_val[O1DP_GPIO_PS5169_EN] == 0);
        assert(o1dp_tca_toggle_mode_ex(&ops, O1DP_COMBO_DP_4L, 0u, 1) == O1DP_OK);
        assert(o1dp_hss1_power_on(&ops, &st) == O1DP_OK);
        O1DpVideoTiming t1080 = o1dp_timing_1080p60();
        assert(o1dp_hss1_set_pixel_clock(&ops, &st, t1080.pclk_khz) == O1DP_OK);
        assert(o1dp_sctrl_init(&ops, 1, 0u) == O1DP_OK);
        assert(o1dp_link_train(&ops, &st) == O1DP_OK);
        assert(st.trained_rate == O1DP_RATE_HBR2 && st.trained_lanes == 4u);
        assert(o1dp_sctrl_vg_enable(&ops, &st, &t1080, 0u, 8u) == O1DP_OK);
        printf("[PASS 11/12] dijun direct-ComboPHY DP Alt-Mode pipeline (0 PS5169/GPIO225 touches, HBR2 4L) verified\n");
    }

    /* ---- Test 12: Non-destructive PD init (preserves live OTG ROLE_CTRL=0x15 & static Rd/Rd cc=0x02 Sink!) ---- */
    {
        /* 12a: Bus-powered dongle already powered by o1batt OTG (ROLE_CTRL=0x15, CC=0x02) -> MUST NOT touch 0x0A!
         * Also verify SC6601A LPM bit (0x90 bit 3) is cleared and TCPC_CTRL (0x19) upper bits are preserved! */
        MockPd mp;
        init_mock_pd(&mp, 0 /* peer is Sink Rd */, 0 /* CC1 */);
        mp.regs[O1PD_REG_ROLE_CTRL]    = 0x15u;
        mp.regs[O1PD_REG_CC_STATUS]    = 0x02u;
        mp.regs[O1PD_REG_SC_VEND_CTRL] = 0x0Fu; /* LPM bit3=1 before init */
        mp.regs[O1PD_REG_TCPC_CTRL]    = 0x20u; /* upper bit must be preserved by RMW */
        O1PdOps pdOps = { &mp, mock_pd_rd, mock_pd_wr, mock_delay };
        O1PdState pst;
        memset(&pst, 0, sizeof(pst));
        assert(o1pd_init_tcpc(&pdOps, &pst, 0) == O1PD_OK);
        assert(mp.regs[O1PD_REG_ROLE_CTRL] == 0x15u);
        assert((mp.regs[O1PD_REG_SC_VEND_CTRL] & 0x08u) == 0u && pst.reg90_pre == 0x0Fu && pst.reg90_post == 0x07u);
        assert(o1pd_negotiate_dp_altmode(&pdOps, &pst, 1) == O1PD_OK);
        assert(pst.power_role == 1u && pst.data_role == 1u && pst.dp_configured == 1u && pst.tx_ok_count > 0u);
        assert(mp.regs[O1PD_REG_TCPC_CTRL] == 0x20u); /* bit0=0 (CC1), upper bit 0x20 preserved */

        /* 12b: Self-powered monitor under static Rd/Rd (ROLE_CTRL=0x0A, DRP=0 -> real SC6601A CC_STATUS=0x02 bit4=0!) */
        init_mock_pd(&mp, 1 /* peer is Source Rp */, 0 /* CC1 */);
        mp.regs[O1PD_REG_ROLE_CTRL] = 0x0Au;
        mp.regs[O1PD_REG_CC_STATUS] = 0x02u; /* bit4=0 because DRP=0! */
        memset(&pst, 0, sizeof(pst));
        assert(o1pd_init_tcpc(&pdOps, &pst, 0) == O1PD_OK);
        assert(o1pd_negotiate_dp_altmode(&pdOps, &pst, 1) == O1PD_OK);
        assert(pst.power_role == 0u && pst.data_role == 1u && pst.dp_configured == 1u);
        printf("[PASS 12/13] Non-destructive OTG + SC6601A LPM exit (0x90) + 0x19 RMW + static Rd/Rd Sink verified\n");

        /* 13: Hotplug Sink/PC-cable filter (cc=0x14 must NEVER auto-trigger!) + Source+Rd+Ra VCONN enable */
        assert(o1pd_cc_is_sink(0x55u, 0x14u) == 1);      /* DRP + ConnectResult=1 (PC USB-C cable) -> Sink */
        assert(o1pd_cc_is_source_rd(0x55u, 0x14u) == 0); /* PC USB-C cable -> SKIPPED */
        assert(o1pd_cc_is_sink(0x1Au, 0x14u) == 1);      /* Static Rd/Rd + cc=0x14 -> Sink */
        assert(o1pd_cc_is_source_rd(0x1Au, 0x14u) == 0); /* Static Rd/Rd -> SKIPPED */
        assert(o1pd_cc_is_sink(0x15u, 0x02u) == 0);      /* Static Rp/Rp + CC1=Rd -> Source */
        assert(o1pd_cc_is_source_rd(0x15u, 0x02u) == 1); /* Unpowered C-to-DP CC1=Rd -> AUTO-TRIGGER */
        assert(o1pd_cc_is_source_rd(0x55u, 0x09u) == 1); /* DRP Source CC2=Rd(2), CC1=Ra(1) -> AUTO-TRIGGER */
        assert(o1pd_cc_is_source_rd(0x55u, 0x20u) == 0); /* LOOKING4CONNECTION -> SKIPPED */

        /* Verify VCONN (PWR_CTRL 0x1C bit 0) is enabled when Source sees Rd on CC1 + Ra on CC2 */
        init_mock_pd(&mp, 0 /* peer is Sink Rd */, 0 /* CC1 */);
        mp.regs[O1PD_REG_ROLE_CTRL] = 0x15u;
        mp.regs[O1PD_REG_CC_STATUS] = 0x06u; /* CC1=Rd(2), CC2=Ra(1) */
        mp.regs[O1PD_REG_PWR_CTRL]  = 0x00u;
        memset(&pst, 0, sizeof(pst));
        assert(o1pd_init_tcpc(&pdOps, &pst, 0) == O1PD_OK);
        assert(o1pd_detect_connection(&pdOps, &pst) == O1PD_OK);
        assert(pst.orientation == 0u && (mp.regs[O1PD_REG_PWR_CTRL] & 0x01u) == 0x01u);
        printf("[PASS 13/14] Sink/PC-cable filter (cc=0x14 safe-skip) + Source Rd+Ra VCONN enable verified\n");
    }

    /* ---- Test 14: Vendor ASIC invariants (DPALT_DISABLE_ACK=0, PLL re-cfg without 0x1009, RGB8 mapping=1, AUX swap=0) ---- */
    {
        MockDp m;
        memset(&m, 0, sizeof(m));
        m.regs[O1DP_BLK_DP_SCTRL][O1DP_SCTRL_COMBO_CTRL / 4u] = 0x01u; /* Start with DPALT_DISABLE_ACK=1 */
        O1DpOps ops = { &m, mock_rd32, mock_wr32, mock_delay, mock_gpio, mock_i2c_rd8, mock_i2c_wr8, mock_smc, mock_ffa_pll };
        O1DpState st;
        memset(&st, 0, sizeof(st));
        st.combo_mode = O1DP_COMBO_DP_4L;
        st.orientation = 1u;

        /* 14a: prepare_combo_mode must clear DPALT_DISABLE_ACK (bit 0 = 0) and release 0xFC resets */
        o1dp_sctrl_prepare_combo_mode(&ops, 1);
        assert((m.regs[O1DP_BLK_DP_SCTRL][O1DP_SCTRL_COMBO_CTRL / 4u] & 1u) == 0u);
        assert(m.regs[O1DP_BLK_DP_SCTRL][O1DP_SCTRL_RST_DEASSERT / 4u] == 0xFCu);
        assert((m.regs[O1DP_BLK_DP_SCTRL][O1DP_SCTRL_AUX_CTRL / 4u] & (1u << 9)) == 0u);

        /* 14b: Repeated DP_PLL set_pixel_clock (1080p60 -> 4K60 -> 1080p60) must disable PLL vote before each FF-A call */
        assert(o1dp_hss1_set_pixel_clock(&ops, &st, 148500u) == O1DP_OK && m.ffa_pll_hz == 37125000ULL);
        assert(o1dp_hss1_set_pixel_clock(&ops, &st, 594000u) == O1DP_OK && m.ffa_pll_hz == 148500000ULL);
        assert(o1dp_hss1_set_pixel_clock(&ops, &st, 148500u) == O1DP_OK && m.ffa_pll_hz == 37125000ULL);

        /* 14c: sctrl_init on CC2 flip keeps DP_AUX_DP_DN_SWAP=0 (HL5281 handles swap) & DPALT_DISABLE_ACK=0 */
        assert(o1dp_sctrl_init(&ops, 1, 1u) == O1DP_OK);
        assert((m.regs[O1DP_BLK_DP_SCTRL][O1DP_SCTRL_AUX_CTRL / 4u] & (1u << 4)) == 0u);
        assert((m.regs[O1DP_BLK_DP_SCTRL][O1DP_SCTRL_COMBO_CTRL / 4u] & 1u) == 0u);

        /* 14d: Video stream uses RGB 8bpc mapping=1, ASYNC MISC0 bit0=0, and COMBO_APB PMA EQ writes */
        m.dpcd[0x000] = 0x14u; m.dpcd[0x001] = 0x14u; m.dpcd[0x002] = 0xC4u;
        m.dpcd[0x202] = 0x77u; m.dpcd[0x203] = 0x77u; m.dpcd[0x204] = 0x01u;
        assert(o1dp_link_train(&ops, &st) == O1DP_OK);
        assert((m.regs[O1DP_BLK_COMBO_APB][0x4810u / 4u] & 0x4000u) != 0u);
        O1DpVideoTiming t1080 = o1dp_timing_1080p60();
        assert(o1dp_sctrl_vg_enable(&ops, &st, &t1080, 0u, 8u) == O1DP_OK);
        assert(((m.regs[O1DP_BLK_DPTX][O1DP_DPTX_VSAMPLE_CTRL / 4u] >> 16) & 0x1Fu) == 1u);
        assert(((m.regs[O1DP_BLK_DPTX][O1DP_DPTX_VIDEO_MSA2 / 4u] >> 24) & 0x01u) == 0u);
        printf("[PASS 14/15] Vendor ASIC invariants (DPALT_DISABLE_ACK=0, PLL re-cfg, RGB8=1, AUX_SWAP=0, COMBO_APB EQ) verified\n");
    }

    /* ---- Test 15: Synopsys TCA SYSMODE fallback (OP_MODE=0 -> TCA_SYSMODE_CFG -> DPALT_DISABLE=0 & DPALT_DP4=1) ---- */
    {
        MockDp m;
        memset(&m, 0, sizeof(m));
        m.regs[O1DP_BLK_TCA][O1DP_TCA_GCFG / 4u] = 0x00001001u; /* Start in CTRL_SYNC + AUTO_MODE */
        O1DpOps ops = { &m, mock_rd32, mock_wr32, mock_delay, mock_gpio, mock_i2c_rd8, mock_i2c_wr8, mock_smc, mock_ffa_pll };
        uint32_t obs = 0u, sys_used = 0u;
        assert(o1dp_tca_sysmode_set(&ops, O1DP_COMBO_DP_4L, 1u, &obs, &sys_used) == O1DP_OK);
        assert((m.regs[O1DP_BLK_TCA][O1DP_TCA_GCFG / 4u] & (O1DP_TCA_GCFG_OP_MODE_MASK | O1DP_TCA_GCFG_AUTO_MODE_EN)) == 0u);
        assert(sys_used == (O1DP_TCA_SYSMODE_TYPEC_FLIP | 2u));
        assert((obs & O1DP_SCTRL_OBS_DPALT_DIS) == 0u && (obs & O1DP_SCTRL_OBS_DPALT_DP4) != 0u);
        assert(o1dp_tca_sysmode_set(&ops, O1DP_COMBO_USB_DP, 0u, &obs, &sys_used) == O1DP_OK);
        assert(sys_used == 1u && (obs & O1DP_SCTRL_OBS_DPALT_DIS) == 0u && (obs & O1DP_SCTRL_OBS_DPALT_DP4) == 0u);
        printf("[PASS 15/16] Synopsys TCA SYSMODE fallback (4L flipped + 2L normal + DP_SCTRL observe sensor) verified\n");
    }

    /* ---- Test 16: RX_HARD_RESET alert latched before TX must clear alert, reset msg_id=0 & re-arm RX_DETECT=0x21 ---- */
    {
        MockPd mp;
        init_mock_pd(&mp, 0 /* peer is Sink Rd */, 0 /* CC1 */);
        O1PdOps pdOps = { &mp, mock_pd_rd, mock_pd_wr, mock_delay };
        O1PdState pst;
        memset(&pst, 0, sizeof(pst));
        assert(o1pd_init_tcpc(&pdOps, &pst, 0) == O1PD_OK);
        assert(o1pd_detect_connection(&pdOps, &pst) == O1PD_OK);
        /* Simulate peer Hard Reset clearing RX_DETECT and latching bit 3 in ALERT */
        mp.regs[O1PD_REG_RX_DETECT] = 0x00u;
        mp.regs[O1PD_REG_ALERT]     = O1PD_ALERT_RX_HARD_RESET;
        pst.msg_id = 5u;
        uint32_t pdo = 0x0E019096u;
        assert(o1pd_tx_sop(&pdOps, &pst, O1PD_DATA_SRC_CAP, &pdo, 1u) == O1PD_OK);
        assert((mp.regs[O1PD_REG_ALERT] & O1PD_ALERT_RX_HARD_RESET) == 0u);
        assert(mp.regs[O1PD_REG_RX_DETECT] == 0x21u);
        assert(pst.msg_id == 1u);
        printf("[PASS 16/17] RX_HARD_RESET recovery inside o1pd_tx_sop (clear alert + msg_id=0 + RX_DETECT=0x21) verified\n");
    }

    /* ---- Test 17: TCA_CTRLSSYNC_DBG2 ss_rxdet_disable_ack self-discovery & 2-phase NC->DP4 handshake (k=0 & k=5) ---- */
    {
        uint32_t ks[2] = { 0u, 5u };
        for (int ti = 0; ti < 2; ++ti) {
            MockDp m;
            memset(&m, 0, sizeof(m));
            m.tca_u2only_mode = 1;
            m.tca_rxdet_dbg2_k = ks[ti];
            m.regs[O1DP_BLK_TCA][O1DP_TCA_GCFG / 4u] = 0x00001001u;
            O1DpOps ops = { &m, mock_rd32, mock_wr32, mock_delay, mock_gpio, mock_i2c_rd8, mock_i2c_wr8, mock_smc, mock_ffa_pll };
            O1DpTcaDbg2Probe pr;
            memset(&pr, 0, sizeof(pr));
            assert(o1dp_tca_toggle_mode_diag(&ops, O1DP_COMBO_DP_4L, 1u, 1, &pr) == O1DP_OK);
            assert(pr.rxdet_ack_bit == (int32_t)ks[ti]);
            assert(pr.rxdet_override == ((1u << ks[ti]) | (1u << (ks[ti] + 16u))));
            assert((pr.dbg0_before & O1DP_TCA_DBG0_SS_RXDET_ACK) == 0u);
            assert((pr.dbg0_after  & O1DP_TCA_DBG0_SS_RXDET_ACK) != 0u);
            assert(m.tca_nc_done == 1);
            /* Final DBG2 keeps rxdet_override + DPALT_DIS_CTRL_EN=1, DPALT_DIS_CTRL_VAL=0 */
            uint32_t d2_end = m.regs[O1DP_BLK_TCA][O1DP_TCA_CTRLSSYNC_DBG2 / 4u];
            assert((d2_end & pr.rxdet_override) == pr.rxdet_override);
            assert((d2_end & O1DP_TCA_DBG2_DPALT_EN) != 0u && (d2_end & O1DP_TCA_DBG2_DPALT_VAL) == 0u);
        }
        printf("[PASS 17/18] TCA DBG2 ss_rxdet_disable_ack self-discovery (k=0 & k=5) + 2-phase NC->DP4 handshake verified\n");
    }

    /* ---- Test 18: 6-bit TCA_SYSMODE_CFG (bits[5:4] DPALT + bits[1:0] CONN) discovery ---- */
    {
        MockDp m;
        memset(&m, 0, sizeof(m));
        m.tca_sysmode_hi_req = 1;
        m.regs[O1DP_BLK_TCA][O1DP_TCA_GCFG / 4u] = 0x00001001u;
        O1DpOps ops = { &m, mock_rd32, mock_wr32, mock_delay, mock_gpio, mock_i2c_rd8, mock_i2c_wr8, mock_smc, mock_ffa_pll };
        uint32_t obs = 0u, sys_used = 0u;
        assert(o1dp_tca_sysmode_set(&ops, O1DP_COMBO_DP_4L, 1u, &obs, &sys_used) == O1DP_OK);
        assert(((sys_used >> 4) & 3u) == 3u && (sys_used & O1DP_TCA_SYSMODE_TYPEC_FLIP) != 0u);
        assert((obs & O1DP_SCTRL_OBS_DPALT_DIS) == 0u && (obs & O1DP_SCTRL_OBS_DPALT_DP4) != 0u);

        /* Also verify TYPEC_DISABLE(bit3)=1 + DPALT_DP4(bit4)=1 (32-state sweep) */
        m.tca_sysmode_hi_req = 2;
        assert(o1dp_tca_sysmode_set(&ops, O1DP_COMBO_DP_4L, 1u, &obs, &sys_used) == O1DP_OK);
        assert((sys_used & O1DP_TCA_SYSMODE_TYPEC_DIS) != 0u && (sys_used & (1u << 4)) != 0u);
        assert((obs & O1DP_SCTRL_OBS_DPALT_DIS) == 0u && (obs & O1DP_SCTRL_OBS_DPALT_DP4) != 0u);
        printf("[PASS 18/19] 6-bit 32-state TCA_SYSMODE_CFG (TYPEC_DIS=0/1 x bits[5:4] DPALT) verified\n");
    }

    /* ---- Test 19: Exact stock TU + TU_FRAC + INIT_THRESHOLD + HBLANK_INTERVAL (1080p60 & 1080p270) ---- */
    {
        uint32_t tu = 0, frac = 0, init_th = 0, hbi = 0;
        /* 1080p60 (148.5 MHz, hblank=280) @ HBR2 4L: exact TU=13.2 (tu=13, frac=2), init=19, hbi=254 */
        o1dp_calc_video_params(148500u, 280u, O1DP_RATE_HBR2, 4u, 8u, &tu, &frac, &init_th, &hbi);
        assert(tu == 13u && frac == 2u && init_th == 19u && hbi == 254u);
        assert(o1dp_calc_max_pclk_khz(O1DP_RATE_HBR2, 4u, 8u) == 720000u);

        /* ASUS VG259QM 1080p270 (630.12 MHz, hblank=160) @ HBR2 4L: exact TU=56.0, hbi=34 */
        o1dp_calc_video_params(630120u, 160u, O1DP_RATE_HBR2, 4u, 8u, &tu, &frac, &init_th, &hbi);
        assert(tu == 56u && frac == 0u && init_th == 17u && hbi == 34u);

        /* Verify VIDEO_CONFIG5 register packing + HBLANK_INTERVAL write in o1dp_configure_video_stream */
        MockDp m;
        memset(&m, 0, sizeof(m));
        O1DpOps ops = { &m, mock_rd32, mock_wr32, mock_delay, mock_gpio, mock_i2c_rd8, mock_i2c_wr8, mock_smc, mock_ffa_pll };
        O1DpState st;
        memset(&st, 0, sizeof(st));
        st.trained_rate = O1DP_RATE_HBR2;
        st.trained_lanes = 4u;
        O1DpVideoTiming t = o1dp_timing_1080p60();
        assert(o1dp_configure_video_stream(&ops, &st, &t, 0) == O1DP_OK);
        uint32_t vc5 = m.regs[O1DP_BLK_DPTX][O1DP_DPTX_VIDEO_CONFIG5 / 4u];
        assert((vc5 & 0x7Fu) == 13u && ((vc5 >> 7) & 0x7Fu) == 19u && ((vc5 >> 16) & 0x0Fu) == 2u);
        assert(m.regs[O1DP_BLK_DPTX][O1DP_DPTX_HBLANK_INTERVAL / 4u] == 254u);
        assert(m.regs[O1DP_BLK_DPTX][O1DP_DPTX_VIDEO_CONFIG0 / 4u] == 3u);
        assert((m.regs[O1DP_BLK_DPTX][O1DP_DPTX_VSAMPLE_CTRL / 4u] & (1u << 5)) == 0u);
        o1dp_ctrl_enable_video(&ops, 1);
        assert((m.regs[O1DP_BLK_DPTX][O1DP_DPTX_VSAMPLE_CTRL / 4u] & (1u << 5)) != 0u);
        printf("[PASS 19/19] Exact stock TU/TU_FRAC/INIT_THRESHOLD/HBLANK_INTERVAL (1080p60=13.2/254, 1080p270=56.0/34) verified\n");
    }
    return 0;
}
"""


def run(cmd, **kw):
    res = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", **kw)
    if res.returncode != 0:
        print("FAILED:", " ".join(map(str, cmd)))
        if res.stdout:
            print(res.stdout)
        if res.stderr:
            print(res.stderr)
        sys.exit(res.returncode)
    return res


def read_exports(pe_path: Path) -> set[str]:
    out = run([str(LLVM_READOBJ), "--coff-exports", str(pe_path)]).stdout
    exps = set()
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("Name:"):
            exps.add(s.split(":", 1)[1].strip())
    return exps


def read_imports(pe_path: Path) -> dict[str, set[str]]:
    out = run([str(LLVM_READOBJ), "--coff-imports", str(pe_path)]).stdout
    imps: dict[str, set[str]] = {}
    cur = None
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("Name:"):
            cur = s.split(":", 1)[1].strip().lower()
            imps.setdefault(cur, set())
        elif s.startswith("Symbol:") and cur is not None:
            imps[cur].add(s.split(":", 1)[1].strip().split()[0])
    return imps


def check_zero_simd(sys_path: Path):
    out = run([str(LLVM_OBJDUMP), "-d", str(sys_path)]).stdout
    bad = []
    simd_re = re.compile(r"\b([vqsdh]\d+|fmov|fadd|fmul|movi|ld1|st1)\b")
    for line in out.splitlines():
        if "\t" not in line:
            continue
        parts = line.split("\t", 2)
        if len(parts) < 3:
            continue
        insn = parts[1].strip() + " " + parts[2].strip()
        if simd_re.search(insn):
            bad.append(line.strip())
    if bad:
        print(f"FATAL: Found {len(bad)} SIMD/FP instructions in {sys_path}:")
        for b in bad[:20]:
            print("  ", b)
        sys.exit(1)
    print(f"[SIMD] {sys_path.name}: 0 SIMD/FP instructions verified!")


def win_to_wsl(p: Path) -> str:
    s = str(p.resolve())
    return f"/mnt/{s[0].lower()}/{s[3:].replace(chr(92), '/')}"


def load_ntos_exports() -> set[str]:
    if REF_NTOS_EXE.exists():
        exps = read_exports(REF_NTOS_EXE)
        if exps:
            return exps
    if CACHED_NTOS_EXPORTS.exists():
        return {ln.strip() for ln in CACHED_NTOS_EXPORTS.read_text(encoding="utf-8").splitlines() if ln.strip()}
    raise RuntimeError("Missing Build 26200 ntoskrnl.exe export reference!")


def build_dp_target(target: str, ntos_lib: Path, ntos_exps: set[str], skip_sign: bool):
    macro = "-DO1DP_TARGET_JINGHU=1" if target == "jinghu" else "-DO1DP_TARGET_DIJUN=1"
    pkg_dir = OUT_DIR / target / "o1dp"
    pkg_dir.mkdir(parents=True, exist_ok=True)
    dp_obj = BUILD_DIR / f"o1dp_{target}.obj"
    dp_sys = pkg_dir / "o1dp.sys"
    dp_inf = pkg_dir / "o1dp.inf"
    dp_cat = pkg_dir / "o1dp.cat"

    run([
        str(CLANG), "--target=aarch64-pc-windows-msvc",
        "-O2", "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
        "-mgeneral-regs-only", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
        macro, f"-I{SCRIPT_DIR}", f"-I{DWC3_REF}",
        "-c", str(SRC_C), "-o", str(dp_obj),
    ])
    run([
        str(LLD_LINK), "/dll", "/driver", "/nodefaultlib", "/subsystem:native",
        "/entry:DriverEntry", "/machine:arm64", "/base:0x140000000",
        str(dp_obj), str(ntos_lib), f"/out:{dp_sys}",
    ])

    hdr = run([str(LLVM_READOBJ), "--file-headers", str(dp_sys)]).stdout
    assert "IMAGE_FILE_MACHINE_ARM64" in hdr, "Not ARM64 PE!"
    assert "IMAGE_FILE_DLL" in hdr, "Missing IMAGE_FILE_DLL!"
    assert "BaseRelocationTableSize: 0x0\n" not in hdr, "Missing .reloc table!"
    imps = read_imports(dp_sys)
    ntos_imps = imps.get("ntoskrnl.exe", set())
    missing = sorted(ntos_imps - ntos_exps)
    if missing:
        print(f"FATAL ({target}): Missing ntoskrnl.exe imports:", missing)
        sys.exit(1)
    print(f"[IMPORTS] {target}/o1dp.sys: {len(ntos_imps)}/{len(ntos_imps)} ntoskrnl.exe imports verified against Build 26200!")
    check_zero_simd(dp_sys)

    inf_txt = SRC_INF.read_text(encoding="utf-8")
    if target == "dijun":
        inf_txt = inf_txt.replace(
            "XRING O1 USB-C DisplayPort Alt-Mode Controller",
            "Xiaomi 15S Pro USB-C DisplayPort Alt-Mode Controller",
        )
    else:
        inf_txt = inf_txt.replace(
            "XRING O1 USB-C DisplayPort Alt-Mode Controller",
            "Xiaomi Pad 7 Ultra USB-C DisplayPort Alt-Mode Controller",
        )
    dp_inf.write_bytes(inf_txt.replace("\r\n", "\n").replace("\n", "\r\n").encode("utf-8"))

    if not skip_sign:
        signer.sign_authenticode_sha256(dp_sys)
        cat_info = signer.build_and_sign_cat(dp_cat, [dp_inf, dp_sys])
        print(f"  [OK] {target}/o1dp.cat ({cat_info['size']} B) sha256={cat_info['sha256']}")
    for p in (dp_sys, dp_inf, dp_cat):
        if p.exists():
            print(f"  [OK] {target}/{p.name:10s} ({p.stat().st_size:>7d} B) sha256={hashlib.sha256(p.read_bytes()).hexdigest()}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--skip-sign", action="store_true")
    args = ap.parse_args()

    print("[1/5] Running Host TDD unit tests (13 suites) in WSL2 GCC...")
    test_c = BUILD_DIR / "test_o1dp.c"
    test_c.write_text(HOST_TEST_C, encoding="utf-8")
    wsl_cmd = (
        f"gcc -O2 -Wall -Wextra -Werror -Wno-unused-function "
        f"-I'{win_to_wsl(SCRIPT_DIR)}' '{win_to_wsl(test_c)}' "
        f"-o /tmp/test_o1dp && /tmp/test_o1dp"
    )
    res = run(["wsl", "-e", "bash", "-lc", wsl_cmd])
    print(res.stdout.strip())

    print("[2/5] Generating ARM64 import libs...")
    ntos_def = BUILD_DIR / "ntoskrnl.def"
    ntos_lib = BUILD_DIR / "ntoskrnl.lib"
    k32_def = BUILD_DIR / "kernel32.def"
    k32_lib = BUILD_DIR / "kernel32.lib"
    ntos_def.write_text(NTOS_DEF, encoding="ascii")
    k32_def.write_text(KERNEL32_DEF, encoding="ascii")
    run([str(LLD_LINK), "/dll", "/noentry", "/machine:arm64", f"/def:{ntos_def}", f"/out:{BUILD_DIR / 'ntos_dummy.dll'}", f"/implib:{ntos_lib}"])
    run([str(LLD_LINK), "/dll", "/noentry", "/machine:arm64", f"/def:{k32_def}", f"/out:{BUILD_DIR / 'k32_dummy.dll'}", f"/implib:{k32_lib}"])

    print("[3/5] Compiling jinghu & dijun o1dp.sys + o1dpctl.exe (ARM64 freestanding, -mgeneral-regs-only)...")
    ntos_exps = load_ntos_exports()
    build_dp_target("jinghu", ntos_lib, ntos_exps, args.skip_sign)
    build_dp_target("dijun", ntos_lib, ntos_exps, args.skip_sign)

    ctl_obj = BUILD_DIR / "o1dpctl.obj"
    ctl_exe = OUT_DIR / "o1dpctl.exe"
    run([
        str(CLANG), "--target=aarch64-pc-windows-msvc",
        "-O2", "-ffreestanding", "-fno-builtin", "-fno-stack-protector", "-fno-stack-check",
        "-Wall", "-Wextra", "-Werror",
        f"-I{SCRIPT_DIR}",
        "-c", str(SRC_CTL_C), "-o", str(ctl_obj),
    ])
    run([
        str(LLD_LINK), "/nodefaultlib", "/subsystem:console",
        "/entry:o1dpctl_entry", "/machine:arm64",
        str(ctl_obj), str(k32_lib), f"/out:{ctl_exe}",
    ])
    ctl_hdr = run([str(LLVM_READOBJ), "--file-headers", str(ctl_exe)]).stdout
    assert "IMAGE_FILE_MACHINE_ARM64" in ctl_hdr, "o1dpctl.exe not ARM64 PE"
    import re as _re
    m_idt = _re.search(r"ImportTableRVA:\s*(0x[0-9A-Fa-f]+)", ctl_hdr)
    idt_rva = int(m_idt.group(1), 16) if m_idt else 1
    assert (idt_rva % 4) == 0, f"o1dpctl.exe ImportTableRVA 0x{idt_rva:x} is not 4-byte aligned!"
    print(f"  [OK] {ctl_exe.name:14s} ({ctl_exe.stat().st_size:>7d} B, IDT=0x{idt_rva:x}) sha256={hashlib.sha256(ctl_exe.read_bytes()).hexdigest()}")


if __name__ == "__main__":
    main()
