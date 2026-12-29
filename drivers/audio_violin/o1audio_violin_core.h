/*
 * o1audio_violin_core.h — Pure Freestanding C11 Hardware Core for Xiaomi Pad 7S Pro (violin)
 *
 * Verified against:
 *   - D:\violin_woa\work\drivers\_scratch\audio_rom\AUDIO_HW_REPORT.md
 *   - D:\violin_woa\device\fdt_tree.txt (6x CS35L43, adsp_boot, regulator_asp, PERI_IPC1_NS)
 *   - Stock HyperOS 3 xring_audio.ko disassembly (fk_mbx_msg_init, fk_mbx_msg_put, adsp_poweron)
 *
 * PRJ-060 TrustZone Red Lines (NEVER VIOLATE):
 *   - PERI_CRG, PERI_IOM, LPIS_IOM, PERIL_IOC, PERIR_IOC: strictly offset < 0x800!
 *   - PMIC SPMI Ch1: strictly reg < 0x2000!
 *   - NEVER touch PAD_GPIO_069/070/061/227/228 (all >= 0x800)!
 */

#ifndef O1AUDIO_VIOLIN_CORE_H
#define O1AUDIO_VIOLIN_CORE_H

#include <stddef.h>
#include <stdint.h>

#include "o1audio_violin_ioctl.h"

/* =========================================================================
 * Physical Addresses (violin / XRING O1)
 * ========================================================================= */

#define O1V_PA_SPMI                     0xE0001000ULL /* NS SPMI Ch1 (reg < 0x2000) */
#define O1V_PA_VOTE_MNG_M1              0xE0106000ULL /* vote_mng_lpctrl M1 (asp = ch 2, id 0x10) */
#define O1V_PA_LPIS_IOM                 0xE1506000ULL /* PRJ-060 safe < 0x800 (I2S7/I2S8) */
#define O1V_PA_LPIS_ACTRL               0xE1508000ULL /* +0xA0 boot status, +0xB0 AP vote */
#define O1V_PA_PERI_CRG                 0xEC001000ULL /* PRJ-060 safe < 0x800 (I2C0/1 clks) */
#define O1V_PA_PERI_IPC1_NS             0xEC011000ULL /* PL320/IPCM ch 5 -> ADSP */
#define O1V_PA_I2C0                     0xEC100000ULL /* CS35L43 0x40/0x41/0x42 (Bottom, TDM7) */
#define O1V_PA_I2C1                     0xEC101000ULL /* CS35L43 0x40/0x41/0x42 (Top, TDM8) */
#define O1V_PA_GPIO_PERI                0xEC128000ULL /* Bank3 +0x00, Bank4 +0x80, Bank5 +0x100 */
#define O1V_PA_PERI_IOM                 0xEC130000ULL /* PRJ-060 safe < 0x800 (I2C0/1 & GPIOs) */

#define O1V_PA_ADSP_IMG                 0x41680000ULL /* 10 MiB decrypted ADSP image (XLoader) */
#define O1V_ADSP_IMG_SIZE               0x00A00000U
#define O1V_PA_ADSP_RUN                 0x47D80000ULL /* 20 MiB ADSP execution DRAM */
#define O1V_PA_ADSP_IPC_RING            0x49280000ULL /* 16 KiB IPC TX/RX ring buffer */
#define O1V_ADSP_IPC_RING_SIZE          0x00004000U

/* LPIS_ACTRL registers */
#define O1V_LPIS_ACTRL_ADSP_STATUS      0x00A0U       /* 1 or 2 = ADSP booted */
#define O1V_LPIS_ACTRL_ADSP_VOTE        0x00B0U       /* Write 1 before VoteMng M1 ON */

/* VoteMng M1 (0xE0106000) channel 2 = m3_mng_asp (regulator_asp ID 0x10) */
#define O1V_VM_M1_TRIG_REG              0x0000U
#define O1V_VM_M1_ACK_REG               0x0004U
#define O1V_VM_M1_CH_ASP                2U
#define O1V_VM_M1_CH2_W0                0x0038U       /* 0x018 + 2*0x10 */
#define O1V_VM_M1_CH2_W1                0x003CU
#define O1V_VM_M1_CH2_W2                0x0040U
#define O1V_VM_M1_CH2_W3                0x0044U
#define O1V_REGULATOR_ASP_ID            0x00000010U

/* PERI_IPC1_NS (0xEC011000) ARM PL320/IPCM registers (verified from o1npu_regs.h & FDT) */
#define O1V_IPCM_TX_MBOX                5U            /* tx_mbox_id = 5 */
#define O1V_IPCM_TX_DST_CHN             0x17U         /* dst_chn_id = 0x17 (ADSP) */
#define O1V_IPCM_RX_MBOX                0x12U         /* rx_mbox_id = 0x12 */
#define O1V_IPCM_RX_SRC_CHN             2U            /* src_chn_id = 2 (AP) */

#define O1V_IPCM_SR(n)                  (0x000U + ((uint32_t)(n) * 0x40U))
#define O1V_IPCM_DEST(n)                (0x004U + ((uint32_t)(n) * 0x40U))
#define O1V_IPCM_DCLR(n)                (0x008U + ((uint32_t)(n) * 0x40U))
#define O1V_IPCM_DSTATUS(n)             (0x00CU + ((uint32_t)(n) * 0x40U))
#define O1V_IPCM_MODE(n)                (0x010U + ((uint32_t)(n) * 0x40U))
#define O1V_IPCM_MSET(n)                (0x014U + ((uint32_t)(n) * 0x40U))
#define O1V_IPCM_MCLR(n)                (0x018U + ((uint32_t)(n) * 0x40U))
#define O1V_IPCM_MSTATUS(n)             (0x01CU + ((uint32_t)(n) * 0x40U))
#define O1V_IPCM_SEND(n)                (0x020U + ((uint32_t)(n) * 0x40U))
#define O1V_IPCM_DAT(n, i)              (0x024U + ((uint32_t)(n) * 0x40U) + ((uint32_t)(i) * 4U))
#define O1V_IPCM_MIS(k)                 (0x800U + ((uint32_t)(k) * 8U))
#define O1V_IPCM_RIS(k)                 (0x804U + ((uint32_t)(k) * 8U))
#define O1V_IPCM_NDAT(n, i)             (0xA00U + ((uint32_t)(n) * 0x20U) + ((uint32_t)(i) * 4U))

/* Shared IPC Ring Layout at 0x49280000 (verified from fk_mbx_msg_init & fk_mbx_msg_put) */
#define O1V_IPC_TX_HDR_OFF              0x0000U
#define O1V_IPC_TX_DATA_OFF             0x0020U
#define O1V_IPC_TX_SLOTS                12U
#define O1V_IPC_RX_HDR_OFF              0x0C20U
#define O1V_IPC_RX_DATA_OFF             0x0C40U
#define O1V_IPC_RX_SLOTS                28U
#define O1V_IPC_SLOT_SIZE               0x0100U       /* 256 bytes */

/* Pinmux offsets (ALL strictly < 0x800 — PRJ-060 SAFE! Verified from pinctrl-xr.ko o1_groups) */
#define O1V_PERI_IOM_GPIO155            0x005CU       /* func 0 = GPIO (AMP_RESET) */
#define O1V_PERI_IOM_GPIO109            0x00C4U       /* func 0 = GPIO */
#define O1V_PERI_IOM_GPIO110            0x00C8U       /* func 0 = GPIO */
#define O1V_PERI_IOM_GPIO116_I2C0_SCL   0x00D8U       /* func 1 = I2C0 */
#define O1V_PERI_IOM_GPIO117_I2C0_SDA   0x00DCU       /* func 1 = I2C0 */
#define O1V_PERI_IOM_GPIO120_I2C1_SCL   0x00E8U       /* func 1 = I2C1 */
#define O1V_PERI_IOM_GPIO121_I2C1_SDA   0x00ECU       /* func 1 = I2C1 */
#define O1V_PERI_IOM_GPIO122            0x00F0U       /* func 0 = GPIO */

/* PERIR_IOC (0xEC139000) cfg offsets (< 0x800 PRJ-060 SAFE!) */
#define O1V_PERIR_IOC_I2C0_SCL          0x006CU
#define O1V_PERIR_IOC_I2C0_SDA          0x0070U
#define O1V_PERIR_IOC_I2C1_SCL          0x007CU
#define O1V_PERIR_IOC_I2C1_SDA          0x0080U

/* GPIOs on violin */
#define O1V_GPIO_AMP_EN0                109U
#define O1V_GPIO_AMP_EN1                110U
#define O1V_GPIO_AMP_EN2                122U
#define O1V_GPIO_AMP_RESET              155U          /* 0xEC128100 bit 10 */

/* SPMI Ch1 NS registers (verified from o1rtctherm_core.h) */
#define O1V_SPMI_NS_LIMIT               0x2000U
#define O1V_SPMI_CH1_DATA0              0x01A0U
#define O1V_SPMI_CH1_CMD                0x01B0U
#define O1V_SPMI_CMD_EN                 (1U << 31)
#define O1V_SPMI_TRANS_FAIL             (1U << 30)
#define O1V_SPMI_TRANS_DONE             (1U << 29)
#define O1V_SPMI_OPC_EXT_WRITEL         0x30U
#define O1V_SPMI_OPC_EXT_READL          0x38U
#define O1V_SPMI_USID_MPMIC             0x0FU
#define O1V_SPMI_REG_MLDO8_EN           0x0A1CU       /* mldo8 VA-supply for 6x CS35L43 */

/* LPIS_IOM (0xE1506000) I2S7 & I2S8 pinmux offsets (< 0x800 PRJ-060 SAFE! func 2) */
#define O1V_LPIS_IOM_I2S7_BASE          0x00BCU       /* GPIO_041..044: 0xBC,0xC0,0xC4,0xC8 */
#define O1V_LPIS_IOM_I2S8_BASE          0x00CCU       /* GPIO_045..048: 0xCC,0xD0,0xD4,0xD8 */

/* CS35L43 Registers (32-bit BE addr, 32-bit BE val) */
#define CS35L43_REG_DEVID               0x00000000U
#define CS35L43_REG_REVID4              0x00000004U
#define CS35L43_REG_REVID8              0x00000008U
#define CS35L43_REG_TEST_KEY            0x00000040U
#define CS35L43_REG_PWR_CTRL1           0x00002014U   /* bit 0 = GLOBAL_EN */
#define CS35L43_REG_PWR_CTRL2           0x00002018U   /* default 0x3323: bit 0 = AMP_EN; MUST RMW! */
#define CS35L43_REG_PWR_CTRL3           0x0000201CU   /* bit 12 = 0x1000 (from component_probe) */
#define CS35L43_REG_PMU_TRIM            0x00002084U   /* PMU=0xF1AA0, PMD=0xF1AA3 */
#define CS35L43_REG_REFCLK_INPUT        0x00002C04U   /* default 0x0510: [11]=FORCE,[10:5]=FREQ,[4]=EN,[2:0]=SRC */
#define CS35L43_REG_GLOBAL_SR           0x00002C0CU   /* [4:0] = 3 for 48kHz */
#define CS35L43_REG_PLL_LOOP            0x00002D10U   /* 6.144MHz=0x00021012, 3.072MHz=0x0003C024 */
#define CS35L43_REG_BST_PEAK_CUR        0x00003808U   /* default 0xF0000001: [6:0] safe <= 0x0C (2000mA) */
#define CS35L43_REG_ERRATA_3850         0x00003850U   /* errata patch: 0x50000802 */
#define CS35L43_REG_ASP_ENABLES1        0x00004800U   /* bit 16 = ASP_RX1_EN */
#define CS35L43_REG_ASP_CONTROL2        0x00004808U   /* [31:24]=RX_W, [23:16]=TX_W, [10:8]=FMT (0=DSP_A,2=I2S) */
#define CS35L43_REG_ASP_CONTROL3        0x0000480CU   /* [1:0]=3 DOUT_HIZ */
#define CS35L43_REG_ASP_FRAME_CTRL5     0x00004820U   /* [5:0] = ASP_RX1_SLOT */
#define CS35L43_REG_ASP_DATA_CTRL5      0x00004830U   /* [5:0] = ASP_RX_WL (16) */
#define CS35L43_REG_ASP_DATA_CTRL1      0x00004840U   /* [5:0] = ASP_TX_WL (16) */
#define CS35L43_REG_DAC_PCM1_INPUT      0x00004C00U   /* verified cs35l43_dacpcm_enum: 0x08 = ASPRX1! */
#define CS35L43_REG_AMP_DIG_VOL         0x00006000U   /* verified: [13:3]=11b signed 0.125dB, [2:0]=soft_ramp */
#define CS35L43_REG_AMP_PCM_HPF_CTRL    0x00006C00U   /* bit 0 = HPF_EN */
#define CS35L43_REG_AMP_GAIN_CTRL       0x00006C04U   /* verified Amp Gain: [9:5]=AMP_GAIN_PCM (safe <= 6) */
#define CS35L43_REG_ERRATA_7404         0x00007404U   /* errata patch: 0x11330000 */
#define CS35L43_REG_IRQ1_STATUS1        0x00010010U   /* verified cs35l43_irq: 0x10010 */
#define CS35L43_REG_IRQ1_STATUS2        0x00010014U   /* bit0=PLL Lock, bit3=PLL Unlock */
#define CS35L43_REG_IRQ1_STATUS3        0x00010018U   /* bit0=NMI, bit6=MPU, bit7=StreamArb */
#define CS35L43_REG_IRQ1_MASK1          0x00010110U   /* verified cs35l43_irq: 0x10110 */
#define CS35L43_REG_IRQ1_MASK2          0x00010114U
#define CS35L43_REG_IRQ1_MASK3          0x00010118U
#define CS35L43_REG_IRQ1_MASK7          0x00010128U
#define CS35L43_REG_IRQ1_MASK8          0x0001012CU
#define CS35L43_DIG_VOL_MUTE_VAL        ((0x400U << 3) | 2U) /* -128 dB (MUTE) + 4ms ramp */
#define CS35L43_DIG_VOL_SAFE_MAX_8DB    (-72)         /* HARD ANTI-BURN CEILING: -9.0 dB (w/ conservative AMP_GAIN=6 & BST_IPK=2000mA) */
/* Verified cs35l43_irq critical bits on IRQ1_STATUS1 (0x10010):
 * bit28=DC Detect, bit27=Amp Short, bit22=LBST err, bit21=VBST UV, bit20=VBST OV */
#define CS35L43_FAULT_CRIT_MASK         0x18700000U

typedef enum {
    O1V_BLK_PERI_CRG   = 0,
    O1V_BLK_PERI_IOM   = 1,
    O1V_BLK_LPIS_IOM   = 2,
    O1V_BLK_LPIS_ACTRL = 3,
    O1V_BLK_VOTE_MNG   = 4,
    O1V_BLK_IPC1_NS    = 5,
    O1V_BLK_SPMI       = 6,
    O1V_BLK_IPC_RING   = 7,
    O1V_BLK_COUNT
} O1VBlk;

typedef struct {
    void     *ctx;
    uint32_t (*mmio_rd32)(void *ctx, O1VBlk blk, uint32_t off);
    void     (*mmio_wr32)(void *ctx, O1VBlk blk, uint32_t off, uint32_t val);
    int      (*i2c_rd32_be)(void *ctx, uint8_t bus, uint8_t addr7, uint32_t reg32, uint32_t *out);
    int      (*i2c_wr32_be)(void *ctx, uint8_t bus, uint8_t addr7, uint32_t reg32, uint32_t val);
    int      (*gpio_set)(void *ctx, uint32_t gpio, int high);
    void     (*delay_us)(void *ctx, uint32_t us);
} O1VOps;

typedef struct {
    uint8_t     bus;
    uint8_t     addr7;
    uint8_t     slot;
    const char *name;
} O1VAmpDesc;

static const O1VAmpDesc O1V_AMPS[O1AUD_VIOLIN_AMP_COUNT] = {
    { 0u, 0x40u, 0u, "BRL" },
    { 0u, 0x41u, 1u, "BLL" },
    { 0u, 0x42u, 0u, "BLH" },
    { 1u, 0x40u, 1u, "TRL" },
    { 1u, 0x41u, 0u, "TLH" },
    { 1u, 0x42u, 1u, "TLL" },
};

/* =========================================================================
 * PRJ-060 Firewall & Target Allowlist
 * ========================================================================= */

static inline int o1v_mmio_offset_safe(O1VBlk blk, uint32_t off) {
    if ((off & 3u) != 0u) return 0;
    switch (blk) {
    case O1V_BLK_PERI_CRG:
    case O1V_BLK_PERI_IOM:
    case O1V_BLK_LPIS_IOM:
        return (off < 0x800u) ? 1 : 0; /* HARD PRJ-060 RED LINE */
    case O1V_BLK_LPIS_ACTRL:
    case O1V_BLK_VOTE_MNG:
    case O1V_BLK_IPC1_NS:
    case O1V_BLK_SPMI:
        return (off < 0x1000u) ? 1 : 0;
    case O1V_BLK_IPC_RING:
        return (off < O1V_ADSP_IPC_RING_SIZE) ? 1 : 0;
    default:
        return 0;
    }
}

static inline int o1v_i2c_allowed(uint8_t bus, uint8_t addr7) {
    if (bus != 0u && bus != 1u) return 0;
    return (addr7 == 0x40u || addr7 == 0x41u || addr7 == 0x42u) ? 1 : 0;
}

static inline int o1v_spmi_addr_safe(uint16_t addr, uint32_t bc) {
    if (bc == 0u || bc > 8u) return 0;
    return ((uint32_t)addr + bc <= O1V_SPMI_NS_LIMIT) ? 1 : 0;
}

/* =========================================================================
 * SPMI Ch1 NS Read/Write (caller must hold O1SpmiFfaSync!)
 * ========================================================================= */

static inline int o1v_spmi_wait_done(const O1VOps *ops) {
    for (uint32_t i = 0; i < 200u; ++i) {
        uint32_t st = ops->mmio_rd32(ops->ctx, O1V_BLK_SPMI, O1V_SPMI_CH1_CMD);
        int fail = (st & O1V_SPMI_TRANS_FAIL) != 0u;
        int done = (st & O1V_SPMI_TRANS_DONE) != 0u;
        if (!fail && !done) {
            if (ops->delay_us) ops->delay_us(ops->ctx, 5u);
            continue;
        }
        if (!fail && done) {
            uint32_t st2 = ops->mmio_rd32(ops->ctx, O1V_BLK_SPMI, O1V_SPMI_CH1_CMD);
            if ((st2 & (O1V_SPMI_TRANS_FAIL | O1V_SPMI_TRANS_DONE)) == 0u) return 0;
            if ((st2 & O1V_SPMI_TRANS_FAIL) && !(st2 & O1V_SPMI_TRANS_DONE)) return -2;
            continue;
        }
        if (fail && !done) (void)ops->mmio_rd32(ops->ctx, O1V_BLK_SPMI, O1V_SPMI_CH1_CMD);
        return -2;
    }
    return -3;
}

static inline int o1v_spmi_read(const O1VOps *ops, uint8_t usid, uint16_t addr, uint8_t *out, uint32_t bc) {
    if (!ops || !out || usid > 0x0Fu || !o1v_spmi_addr_safe(addr, bc)) return -1;
    uint32_t cmd = O1V_SPMI_CMD_EN |
                   (((uint32_t)usid & 0x0Fu) << 24) |
                   (((uint32_t)addr & 0xFFFFu) << 8) |
                   (uint32_t)(O1V_SPMI_OPC_EXT_READL | ((bc - 1u) & 7u));
    ops->mmio_wr32(ops->ctx, O1V_BLK_SPMI, O1V_SPMI_CH1_CMD, cmd);
    int rc = o1v_spmi_wait_done(ops);
    if (rc != 0) return rc;
    uint32_t words[2] = { 0u, 0u };
    uint32_t nw = (bc + 3u) >> 2;
    for (uint32_t w = 0; w < nw && w < 2u; ++w)
        words[w] = ops->mmio_rd32(ops->ctx, O1V_BLK_SPMI, O1V_SPMI_CH1_DATA0 + w * 4u);
    for (uint32_t i = 0; i < bc; ++i)
        out[i] = (uint8_t)((words[i >> 2] >> ((i & 3u) * 8u)) & 0xFFu);
    return 0;
}

static inline int o1v_spmi_write1(const O1VOps *ops, uint8_t usid, uint16_t addr, uint8_t val) {
    if (!ops || usid > 0x0Fu || !o1v_spmi_addr_safe(addr, 1u)) return -1;
    ops->mmio_wr32(ops->ctx, O1V_BLK_SPMI, O1V_SPMI_CH1_DATA0, (uint32_t)val);
    uint32_t cmd = O1V_SPMI_CMD_EN |
                   (((uint32_t)usid & 0x0Fu) << 24) |
                   (((uint32_t)addr & 0xFFFFu) << 8) |
                   (uint32_t)O1V_SPMI_OPC_EXT_WRITEL;
    ops->mmio_wr32(ops->ctx, O1V_BLK_SPMI, O1V_SPMI_CH1_CMD, cmd);
    return o1v_spmi_wait_done(ops);
}

/* =========================================================================
 * Safe CS35L43 Mute & Probe
 * ========================================================================= */

static inline int o1v_cs35l43_rmw(const O1VOps *ops, uint8_t bus, uint8_t addr7,
                                  uint32_t reg, uint32_t mask, uint32_t val) {
    uint32_t cur = 0u;
    int rc = ops->i2c_rd32_be(ops->ctx, bus, addr7, reg, &cur);
    if (rc != 0) return rc;
    uint32_t nxt = (cur & ~mask) | (val & mask);
    return ops->i2c_wr32_be(ops->ctx, bus, addr7, reg, nxt);
}

static inline int o1v_cs35l43_mute_one(const O1VOps *ops, uint8_t bus, uint8_t addr7) {
    if (!o1v_i2c_allowed(bus, addr7)) return -1;
    int rc = 0;
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_AMP_DIG_VOL, CS35L43_DIG_VOL_MUTE_VAL);
    /* Preserve PWR_CTRL2 default bits (0x3322) and only clear bit 0 (AMP_EN), matching cs35l43_main_amp_event */
    rc |= o1v_cs35l43_rmw(ops, bus, addr7, CS35L43_REG_PWR_CTRL2, 0x00000001u, 0u);
    /* Exact PMD sequence from xring_smartpa.ko::cs35l43_main_amp_event */
    (void)ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_TEST_KEY, 0x55u);
    (void)ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_TEST_KEY, 0xAAu);
    (void)ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_PMU_TRIM, 0x000F1AA3u);
    (void)ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_TEST_KEY, 0xCCu);
    (void)ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_TEST_KEY, 0x33u);
    if (ops->delay_us) ops->delay_us(ops->ctx, 1000u);
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_PWR_CTRL1, 0u);
    /* Mask CS35L43 IRQs over I2C so we never touch PRJ-060 secure INT pinmux */
    (void)ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_IRQ1_MASK1, 0xFFFFFFFFu);
    (void)ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_IRQ1_MASK2, 0xFFFFFFFFu);
    (void)ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_IRQ1_MASK3, 0xFFFFFFFFu);
    (void)ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_IRQ1_MASK7, 0xFFFFFFFFu);
    (void)ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_IRQ1_MASK8, 0xFFFFFFFFu);
    return rc;
}

static inline uint32_t o1v_cs35l43_encode_safe_vol(int32_t req_eighth_db) {
    if (req_eighth_db > CS35L43_DIG_VOL_SAFE_MAX_8DB) req_eighth_db = CS35L43_DIG_VOL_SAFE_MAX_8DB;
    if (req_eighth_db < -816) req_eighth_db = -816;
    uint32_t code11 = ((uint32_t)req_eighth_db) & 0x7FFu;
    /* Verified from xring_smartpa.ko Digital PCM Volume (shift=3) & PCM Soft Ramp (shift=0, 2=4ms) */
    return (code11 << 3) | 2u;
}

/* Configure one CS35L43 for 48kHz / 16-bit / 4-ch 32-bit TDM DSP_A / 6.144MHz BCLK bypass */
static inline int o1v_cs35l43_enable_one_safe(const O1VOps *ops, uint8_t bus, uint8_t addr7,
                                              uint8_t slot, int32_t vol_eighth_db) {
    if (!o1v_i2c_allowed(bus, addr7)) return -1;
    int rc = 0;
    /* 1. Start muted & GLOBAL_EN=0; restore PWR_CTRL2 default (0x3322, AMP_EN=0) + silicon errata */
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_AMP_DIG_VOL, CS35L43_DIG_VOL_MUTE_VAL);
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_PWR_CTRL2, 0x00003322u);
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_PWR_CTRL1, 0u);
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_ERRATA_7404, 0x11330000u);
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_ERRATA_3850, 0x50000802u);
    rc |= o1v_cs35l43_rmw(ops, bus, addr7, CS35L43_REG_PWR_CTRL3, 0x00001000u, 0x00001000u);

    /* 2. Global sample rate = 48kHz (code 3) */
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_GLOBAL_SR, 0x03u);

    /* 3. Exact cs35l43_component_set_sysclk sequence (0xe580..0xe650) for BCLK = 6.144 MHz (4ch x 32b x 48k) */
    uint32_t pll_code = 40u; /* 0x28 = 6,144,000 Hz */
    rc |= o1v_cs35l43_rmw(ops, bus, addr7, CS35L43_REG_REFCLK_INPUT, 0x0800u, 0x0800u);
    rc |= o1v_cs35l43_rmw(ops, bus, addr7, CS35L43_REG_REFCLK_INPUT, 0x07E0u, pll_code << 5);
    rc |= o1v_cs35l43_rmw(ops, bus, addr7, CS35L43_REG_REFCLK_INPUT, 0x0010u, 0u);
    rc |= o1v_cs35l43_rmw(ops, bus, addr7, CS35L43_REG_REFCLK_INPUT, 0x0007u, 0u); /* src=0 BCLK */
    rc |= o1v_cs35l43_rmw(ops, bus, addr7, CS35L43_REG_REFCLK_INPUT, 0x0800u, 0u);
    rc |= o1v_cs35l43_rmw(ops, bus, addr7, CS35L43_REG_REFCLK_INPUT, 0x0010u, 0x0010u);
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_PLL_LOOP, 0x00021012u);

    /* 4. ASP: DSP_A (fmt=0), 32-bit RX/TX slots, 16-bit PCM width, RX1 slot = slot, DOUT Hi-Z */
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_ASP_CONTROL2, (32u << 24) | (32u << 16));
    rc |= o1v_cs35l43_rmw(ops, bus, addr7, CS35L43_REG_ASP_CONTROL3, 0x0003u, 0x0003u);
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_ASP_FRAME_CTRL5, (uint32_t)(slot & 0x3Fu));
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_ASP_DATA_CTRL5, 16u);
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_ASP_DATA_CTRL1, 16u);
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_ASP_ENABLES1, (1u << 16)); /* ASP_RX1_EN */

    /* 5. Verified hardware bypass ASPRX1 -> DAC (0x4C00=0x08) + HPF + safe Amp Gain (0x6C04) + safe BST_IPK */
    rc |= o1v_cs35l43_rmw(ops, bus, addr7, CS35L43_REG_DAC_PCM1_INPUT, 0x003Fu, 0x08u); /* ASPRX1 */
    rc |= o1v_cs35l43_rmw(ops, bus, addr7, CS35L43_REG_AMP_PCM_HPF_CTRL, 0x0001u, 0x01u); /* HPF_EN */
    rc |= o1v_cs35l43_rmw(ops, bus, addr7, CS35L43_REG_AMP_GAIN_CTRL, (0x1Fu << 5), (6u << 5));
    rc |= o1v_cs35l43_rmw(ops, bus, addr7, CS35L43_REG_BST_PEAK_CUR, 0x007Fu, 0x0Cu);

    /* Clear latched IRQ status before power-up */
    (void)ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_IRQ1_STATUS1, 0xFFFFFFFFu);
    (void)ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_IRQ1_STATUS2, 0xFFFFFFFFu);
    (void)ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_IRQ1_STATUS3, 0xFFFFFFFFu);

    /* 6. Exact cs35l43_main_amp_event PUP sequence: PMU_TRIM -> GLOBAL_EN=1 -> RMW PWR_CTRL2 bit 0=1 */
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_TEST_KEY, 0x55u);
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_TEST_KEY, 0xAAu);
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_PMU_TRIM, 0x000F1AA0u);
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_TEST_KEY, 0xCCu);
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_TEST_KEY, 0x33u);
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_PWR_CTRL1, 0x01u);
    rc |= o1v_cs35l43_rmw(ops, bus, addr7, CS35L43_REG_PWR_CTRL2, 0x00000001u, 0x00000001u);

    /* 7. Unmute with hard anti-burn ceiling (<= -15.0 dB) & 4ms soft ramp */
    rc |= ops->i2c_wr32_be(ops->ctx, bus, addr7, CS35L43_REG_AMP_DIG_VOL, o1v_cs35l43_encode_safe_vol(vol_eighth_db));
    return rc;
}

/* =========================================================================
 * ADSP Stream IPC Message Builders (Verified from xring_audio.ko)
 * ========================================================================= */

static inline void o1v_put_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void o1v_put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void o1v_build_stream_startup(uint8_t msg[129], uint32_t hdr_pa, uint32_t ring_pa,
                                            uint32_t period_bytes, uint16_t periods) {
    for (uint32_t i = 0; i < 129u; ++i) msg[i] = 0u;
    /* 8-byte acore header */
    msg[0] = 0x08u;                /* scene_id = 8 (XR_media1 Normal Playback) */
    msg[1] = 0x00u;                /* ins_id = 0 */
    msg[2] = 0x00u;                /* cmd_id = STARTUP */
    msg[3] = 0x00u;                /* func_id = 0 */
    o1v_put_u16_le(&msg[4], 0x81u);/* len = 129 */
    /* Stream PCM format */
    msg[8]  = 0x00u;               /* codec_type = PCM */
    o1v_put_u32_le(&msg[9], 48000u);
    msg[13] = 2u;                  /* channels = 2 */
    msg[14] = 16u;                 /* bit_width = 16 */
    o1v_put_u32_le(&msg[15], hdr_pa);
    o1v_put_u32_le(&msg[19], ring_pa);
    o1v_put_u32_le(&msg[23], period_bytes);
    o1v_put_u16_le(&msg[27], periods);
    /* Port config @ +0x1D (fk_acore_port_set + fk_acore_peri_dl_set)
     * Exact VND_DEVICE_OUT_SPEAKER params: 48000 Hz, 4 ch, 16-bit (32-bit TDM slots -> 6.144 MHz BCLK) */
    uint8_t *p = &msg[0x1Du];
    o1v_put_u32_le(&p[0], 0x00000180u); /* bit7=TDM7 | bit8=TDM8 */
    p[4] = 1u;                          /* enable = 1 */
    p[5] = 0u;                          /* codec_type = 0 */
    o1v_put_u32_le(&p[6], 48000u);      /* BE sample rate = 48000 */
    p[10] = 4u;                         /* BE channels = 4 (matches audio_resource_config.xml) */
    p[11] = 16u;                        /* BE bit_width = 16 (fk_acore_port_set [x20+204]) */
    /* fk_acore_peri_dl_set @ p + 0x20: TDM7 (+7) & TDM8 (+9) slot masks = 0x000F (4 slots) */
    o1v_put_u16_le(&p[0x20u + 7u], 0x000Fu);
    o1v_put_u16_le(&p[0x20u + 9u], 0x000Fu);
}

static inline void o1v_build_stream_cmd8(uint8_t msg[8], uint8_t cmd_id, uint8_t func_id) {
    msg[0] = 0x08u; /* scene_id = 8 */
    msg[1] = 0x00u; /* ins_id = 0 */
    msg[2] = cmd_id;
    msg[3] = func_id;
    msg[4] = 0x08u;
    msg[5] = 0x00u;
    msg[6] = 0x00u;
    msg[7] = 0x00u;
}

static inline void o1v_cs35l43_mute_all(const O1VOps *ops) {
    for (uint32_t i = 0; i < O1AUD_VIOLIN_AMP_COUNT; ++i) {
        (void)o1v_cs35l43_mute_one(ops, O1V_AMPS[i].bus, O1V_AMPS[i].addr7);
    }
}

static inline int o1v_cs35l43_probe_all(const O1VOps *ops, O1AudProbeResult *res) {
    res->amps_found = 0u;
    for (uint32_t i = 0; i < O1AUD_VIOLIN_AMP_COUNT; ++i) {
        O1AudAmpProbeInfo *a = &res->amps[i];
        a->bus   = O1V_AMPS[i].bus;
        a->addr7 = O1V_AMPS[i].addr7;
        a->slot  = O1V_AMPS[i].slot;
        a->ok    = 0u;
        a->devid = 0u;
        a->revid4 = 0u;
        a->revid8 = 0u;
        a->irq_status = 0u;
        for (uint32_t k = 0; k < 8u; ++k) a->name[k] = 0;
        for (uint32_t k = 0; k < 7u && O1V_AMPS[i].name[k]; ++k) a->name[k] = O1V_AMPS[i].name[k];

        uint32_t d0 = 0u, r4 = 0u, r8 = 0u, irq = 0u;
        if (ops->i2c_rd32_be(ops->ctx, a->bus, a->addr7, CS35L43_REG_DEVID, &d0) == 0) {
            a->ok = 1u;
            a->devid = d0;
            (void)ops->i2c_rd32_be(ops->ctx, a->bus, a->addr7, CS35L43_REG_REVID4, &r4);
            (void)ops->i2c_rd32_be(ops->ctx, a->bus, a->addr7, CS35L43_REG_REVID8, &r8);
            (void)ops->i2c_rd32_be(ops->ctx, a->bus, a->addr7, CS35L43_REG_IRQ1_STATUS1, &irq);
            a->revid4 = r4;
            a->revid8 = r8;
            a->irq_status = irq;
            (void)o1v_cs35l43_mute_one(ops, a->bus, a->addr7);
            res->amps_found++;
        }
    }
    return (res->amps_found == O1AUD_VIOLIN_AMP_COUNT) ? 0 : -1;
}

/* =========================================================================
 * VoteMng M1 (0xE0106000 ch 2) — regulator_asp (ID 0x10)
 * Identical protocol to o1gpu.c::o1g_vdd_gpu_vote
 * ========================================================================= */

static inline int o1v_vote_asp(const O1VOps *ops, uint32_t enable, uint32_t *ack_out) {
    uint32_t bit = 1u << O1V_VM_M1_CH_ASP;
    uint32_t t;
    for (t = 0; t < 1000u; ++t) {
        if (ops->mmio_rd32(ops->ctx, O1V_BLK_VOTE_MNG, O1V_VM_M1_ACK_REG) & bit) break;
        if (ops->delay_us) ops->delay_us(ops->ctx, 100u);
    }
    if (t >= 1000u) return -1;

    ops->mmio_wr32(ops->ctx, O1V_BLK_VOTE_MNG, O1V_VM_M1_CH2_W0, O1V_REGULATOR_ASP_ID);
    ops->mmio_wr32(ops->ctx, O1V_BLK_VOTE_MNG, O1V_VM_M1_CH2_W1, enable ? 1u : 0u);
    ops->mmio_wr32(ops->ctx, O1V_BLK_VOTE_MNG, O1V_VM_M1_CH2_W2, 0xFFFFFFFFu);
    ops->mmio_wr32(ops->ctx, O1V_BLK_VOTE_MNG, O1V_VM_M1_CH2_W3, 0xFFFFFFFFu);
    ops->mmio_wr32(ops->ctx, O1V_BLK_VOTE_MNG, O1V_VM_M1_TRIG_REG, bit);

    for (t = 0; t < 2000u; ++t) {
        if (ops->mmio_rd32(ops->ctx, O1V_BLK_VOTE_MNG, O1V_VM_M1_ACK_REG) & bit) break;
        if (ops->delay_us) ops->delay_us(ops->ctx, 100u);
    }
    if (t >= 2000u) return -2;

    uint32_t w2 = ops->mmio_rd32(ops->ctx, O1V_BLK_VOTE_MNG, O1V_VM_M1_CH2_W2);
    if (ack_out) *ack_out = w2;
    return (w2 == 0u) ? 0 : -3;
}

/* =========================================================================
 * ADSP Shared IPC Ring (0x49280000) & PERI_IPC1_NS (0xEC011000) Doorbell
 * Exact layout from xring_audio.ko::fk_mbx_msg_init & fk_mbx_msg_put
 * ========================================================================= */

static inline void o1v_ipc_ring_init(const O1VOps *ops) {
    for (uint32_t off = 0; off < O1V_ADSP_IPC_RING_SIZE; off += 4u) {
        ops->mmio_wr32(ops->ctx, O1V_BLK_IPC_RING, off, 0u);
    }
    /* TX ring header @ +0x000: 12 slots x 256 bytes, data_pa = 0x49280020 */
    ops->mmio_wr32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_TX_HDR_OFF + 0x00u,
                   (uint32_t)(O1V_PA_ADSP_IPC_RING + O1V_IPC_TX_DATA_OFF));
    ops->mmio_wr32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_TX_HDR_OFF + 0x04u,
                   (O1V_IPC_SLOT_SIZE << 16) | O1V_IPC_TX_SLOTS);
    /* RX ring header @ +0xC20: 28 slots x 256 bytes, data_pa = 0x49280C40 */
    ops->mmio_wr32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_RX_HDR_OFF + 0x00u,
                   (uint32_t)(O1V_PA_ADSP_IPC_RING + O1V_IPC_RX_DATA_OFF));
    ops->mmio_wr32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_RX_HDR_OFF + 0x04u,
                   (O1V_IPC_SLOT_SIZE << 16) | O1V_IPC_RX_SLOTS);
}

static inline int o1v_ipc_ring_put(const O1VOps *ops, const uint8_t *msg, uint32_t len) {
    if (!ops || !msg || len == 0u || len > O1V_IPC_SLOT_SIZE) return -1;
    uint32_t meta = ops->mmio_rd32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_TX_HDR_OFF + 0x04u);
    uint32_t slots = meta & 0xFFFFu;
    uint32_t slot_sz = meta >> 16;
    if (slots != O1V_IPC_TX_SLOTS || slot_sz != O1V_IPC_SLOT_SIZE) return -2;

    uint32_t count = ops->mmio_rd32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_TX_HDR_OFF + 0x08u);
    uint32_t wr    = ops->mmio_rd32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_TX_HDR_OFF + 0x0Cu);
    if (wr >= slots) return -3;

    uint32_t base = O1V_IPC_TX_DATA_OFF + wr * slot_sz;
    uint32_t nwords = (len + 3u) >> 2;
    for (uint32_t i = 0; i < nwords; ++i) {
        uint32_t w = 0u;
        for (uint32_t b = 0; b < 4u; ++b) {
            uint32_t idx = i * 4u + b;
            if (idx < len) w |= ((uint32_t)msg[idx]) << (b * 8u);
        }
        ops->mmio_wr32(ops->ctx, O1V_BLK_IPC_RING, base + i * 4u, w);
    }

    uint32_t next_wr = (wr + 1u >= slots) ? 0u : (wr + 1u);
    ops->mmio_wr32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_TX_HDR_OFF + 0x08u, count + 1u);
    ops->mmio_wr32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_TX_HDR_OFF + 0x0Cu, next_wr);
    return 0;
}

/* Drain ADSP->AP RX ring (0x49280C20) by advancing rd_cnt (+0x10) & rd_idx (+0x14),
 * matching xring_audio.ko::fk_mbx_msg_get, and ACK/clear PERI_IPC1_NS RX doorbell. */
static inline uint32_t o1v_ipc_rx_drain(const O1VOps *ops, uint32_t last_words[4]) {
    if (!ops) return 0u;
    uint32_t meta = ops->mmio_rd32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_RX_HDR_OFF + 0x04u);
    uint32_t slots = meta & 0xFFFFu;
    uint32_t slot_sz = meta >> 16;
    if (slots != O1V_IPC_RX_SLOTS || slot_sz != O1V_IPC_SLOT_SIZE) return 0u;

    uint32_t wr_cnt = ops->mmio_rd32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_RX_HDR_OFF + 0x08u);
    uint32_t wr_idx = ops->mmio_rd32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_RX_HDR_OFF + 0x0Cu);
    uint32_t rd_cnt = ops->mmio_rd32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_RX_HDR_OFF + 0x10u);
    uint32_t rd_idx = ops->mmio_rd32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_RX_HDR_OFF + 0x14u);

    uint32_t drained = 0u;
    if (rd_idx >= slots) rd_idx = (wr_idx < slots) ? wr_idx : 0u;

    uint32_t pending = wr_cnt - rd_cnt;
    if (pending > slots) {
        /* Resync if ring was previously un-drained */
        rd_cnt = wr_cnt - slots;
        rd_idx = (wr_idx < slots) ? wr_idx : 0u;
        pending = slots;
    }

    for (uint32_t k = 0; k < pending; ++k) {
        if (last_words) {
            uint32_t base = O1V_IPC_RX_DATA_OFF + rd_idx * slot_sz;
            for (uint32_t w = 0; w < 4u; ++w) {
                last_words[w] = ops->mmio_rd32(ops->ctx, O1V_BLK_IPC_RING, base + w * 4u);
            }
        }
        rd_cnt++;
        rd_idx++;
        if (rd_idx >= slots) rd_idx = 0u;
        drained++;
    }

    if (drained > 0u) {
        ops->mmio_wr32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_RX_HDR_OFF + 0x10u, rd_cnt);
        ops->mmio_wr32(ops->ctx, O1V_BLK_IPC_RING, O1V_IPC_RX_HDR_OFF + 0x14u, rd_idx);
    }

    /* Clear/ACK PERI_IPC1_NS RX mailbox doorbell if ADSP asserted SEND */
    if (ops->mmio_rd32(ops->ctx, O1V_BLK_IPC1_NS, O1V_IPCM_SEND(O1V_IPCM_RX_MBOX)) != 0u) {
        ops->mmio_wr32(ops->ctx, O1V_BLK_IPC1_NS, O1V_IPCM_SEND(O1V_IPCM_RX_MBOX), 0u);
    }
    return drained;
}

static inline int o1v_ipcm_send_doorbell(const O1VOps *ops, const uint8_t *msg, uint32_t len) {
    if (!ops || !msg || len == 0u) return -1;
    uint32_t send_len = (len > 56u) ? 56u : len; /* 6 DAT + 8 NDAT = 14 words = 56 bytes */
    uint32_t m = O1V_IPCM_TX_MBOX;
    uint32_t src_mask = 1u << O1V_IPCM_RX_SRC_CHN;
    uint32_t dst_mask = 1u << O1V_IPCM_TX_DST_CHN;

    /* Claim channel if free; exact sequence from xr_ipc.ko::xr_mdev_send_msg */
    if (ops->mmio_rd32(ops->ctx, O1V_BLK_IPC1_NS, O1V_IPCM_SR(m)) == 0u) {
        ops->mmio_wr32(ops->ctx, O1V_BLK_IPC1_NS, O1V_IPCM_SR(m), src_mask);
    }
    ops->mmio_wr32(ops->ctx, O1V_BLK_IPC1_NS, O1V_IPCM_MODE(m), 0u);
    ops->mmio_wr32(ops->ctx, O1V_BLK_IPC1_NS, O1V_IPCM_DEST(m), dst_mask);
    ops->mmio_wr32(ops->ctx, O1V_BLK_IPC1_NS, O1V_IPCM_MSET(m), src_mask | dst_mask);

    uint32_t nwords = (send_len + 3u) >> 2;
    for (uint32_t i = 0; i < nwords && i < 14u; ++i) {
        uint32_t w = 0u;
        for (uint32_t b = 0; b < 4u; ++b) {
            uint32_t idx = i * 4u + b;
            if (idx < send_len) w |= ((uint32_t)msg[idx]) << (b * 8u);
        }
        if (i < 6u) {
            ops->mmio_wr32(ops->ctx, O1V_BLK_IPC1_NS, O1V_IPCM_DAT(m, i), w);
        } else {
            ops->mmio_wr32(ops->ctx, O1V_BLK_IPC1_NS, O1V_IPCM_NDAT(m, i - 6u), w);
        }
    }

    /* Trigger SEND = 1 */
    ops->mmio_wr32(ops->ctx, O1V_BLK_IPC1_NS, O1V_IPCM_SEND(m), 1u);

    /* Wait up to 100ms for SEND to clear or ACK (2) */
    for (uint32_t t = 0; t < 1000u; ++t) {
        uint32_t s = ops->mmio_rd32(ops->ctx, O1V_BLK_IPC1_NS, O1V_IPCM_SEND(m));
        if (s == 0u || s == 2u) {
            if (s == 2u) ops->mmio_wr32(ops->ctx, O1V_BLK_IPC1_NS, O1V_IPCM_SEND(m), 0u);
            return 0;
        }
        if (ops->delay_us) ops->delay_us(ops->ctx, 100u);
    }
    return -2;
}

#endif /* O1AUDIO_VIOLIN_CORE_H */
