/*
 * test_o1batt_v2.c - Host unit tests for o1batt v1.0.0.8 (violin / O81A) core logic.
 *
 * Tests:
 *   1. SC6601A adc_live stale-VBAT fix + ADC_FREEZE (0x0F[5]) bracket + OVP(0x04)/VINDPM(0x33)/FLT reads
 *   2. SC6601A register write allowlist (0x04/0x0F/0x10/0x08/0x33/0x35 allowed; 0x3B/0x31/0x3C[7]/0xFC blocked)
 *      + VINDPM LUT verification against stock subpmic_sc6601a_driver.ko vindpm[]
 *   3. SC8585 5-reg allowlist + CHG_EN=0 hard safety fence (Master 0x6E & Slave 0x6F)
 *   4. USB-PD 14V OVP hardware interlock (5V without interlock, 9V<=9500mV with interlock, 12V/15V/20V ALWAYS blocked)
 *      + TCPC RX 0x30..0x33 + 0x34 header/PDO parser fix + UEFI ROLE=0x15 auto-exit
 *   5. O1BATT_BOARD_VIOLIN 1S2P dual-parallel bq27z561 combiner + emergency SC6601A fallback (1S)
 *   6. PRJ-060 NS-EL1 < 0x800 fence for GPIO_107 (0x0BC), GPIO_119 (0x0E4), I2C9 (0x190/0x194) + ABI layout checks
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "o1batt_ioctl.h"
#include "o1batt_core.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg)); } \
} while (0)

typedef struct {
    uint8_t  addr;
    uint8_t  reg;
    uint8_t  val;
} MOCK_I2C_WRITE_EVENT;

typedef struct {
    uint8_t  regs[128][256];
    uint8_t  slave_present[128];

    uint32_t con;
    uint32_t tar;
    uint32_t enable;
    uint32_t hcnt;
    uint32_t lcnt;
    uint32_t raw_intr;
    uint32_t tx_abrt;

    int      have_reg;
    uint8_t  cur_reg;
    uint8_t  rx_fifo[64];
    uint32_t rx_head;
    uint32_t rx_tail;

    MOCK_I2C_WRITE_EVENT wlog[128];
    uint32_t wlog_cnt;
} MOCK_I2C;

static void mock_i2c_init(MOCK_I2C *m) {
    memset(m, 0, sizeof(*m));
    m->hcnt = DW_I2C_FS_HCNT_DEFAULT;
    m->lcnt = DW_I2C_FS_LCNT_DEFAULT;
}

static uint32_t mock_rd32(void *ctx, uint32_t off) {
    MOCK_I2C *m = (MOCK_I2C *)ctx;
    switch (off) {
    case DW_I2C_CON:            return m->con;
    case DW_I2C_TAR:            return m->tar;
    case DW_I2C_FS_SCL_HCNT:    return m->hcnt;
    case DW_I2C_FS_SCL_LCNT:    return m->lcnt;
    case DW_I2C_ENABLE:         return m->enable;
    case DW_I2C_ENABLE_STATUS:  return m->enable & 1U;
    case DW_I2C_RAW_INTR_STAT:  return m->raw_intr;
    case DW_I2C_TX_ABRT_SOURCE: return m->tx_abrt;
    case DW_I2C_CLR_INTR:
        m->raw_intr = 0U;
        m->tx_abrt  = 0U;
        return 0U;
    case DW_I2C_CLR_TX_ABRT:
        m->raw_intr &= ~DW_I2C_INTR_TX_ABRT;
        m->tx_abrt   = 0U;
        return 0U;
    case DW_I2C_STATUS: {
        uint32_t st = DW_I2C_STAT_TFNF | DW_I2C_STAT_TFE;
        if (m->rx_head != m->rx_tail) st |= DW_I2C_STAT_RFNE;
        return st;
    }
    case DW_I2C_DATA_CMD:
        if (m->rx_head != m->rx_tail) {
            uint8_t v = m->rx_fifo[m->rx_head];
            m->rx_head = (m->rx_head + 1U) & 63U;
            return (uint32_t)v;
        }
        return 0U;
    default:
        return 0U;
    }
}

static void mock_wr32(void *ctx, uint32_t off, uint32_t val) {
    MOCK_I2C *m = (MOCK_I2C *)ctx;
    switch (off) {
    case DW_I2C_CON:         m->con  = val; break;
    case DW_I2C_TAR:         m->tar  = val & 0x7FU; break;
    case DW_I2C_FS_SCL_HCNT: m->hcnt = val; break;
    case DW_I2C_FS_SCL_LCNT: m->lcnt = val; break;
    case DW_I2C_ENABLE:
        m->enable = val & 1U;
        if (m->enable == 0U) {
            m->have_reg = 0;
            m->rx_head  = 0U;
            m->rx_tail  = 0U;
        }
        break;
    case DW_I2C_DATA_CMD: {
        uint8_t slave = (uint8_t)(m->tar & 0x7FU);
        if (!m->slave_present[slave]) {
            m->raw_intr |= DW_I2C_INTR_TX_ABRT;
            m->tx_abrt   = 1U;
            break;
        }
        if ((val & DW_I2C_CMD_READ) != 0U) {
            uint8_t v = m->regs[slave][m->cur_reg];
            m->cur_reg = (uint8_t)(m->cur_reg + 1U);
            m->rx_fifo[m->rx_tail] = v;
            m->rx_tail = (m->rx_tail + 1U) & 63U;
        } else {
            uint8_t b = (uint8_t)(val & 0xFFU);
            if (!m->have_reg) {
                m->cur_reg  = b;
                m->have_reg = 1;
            } else {
                m->regs[slave][m->cur_reg] = b;
                if (m->wlog_cnt < 128U) {
                    m->wlog[m->wlog_cnt].addr = slave;
                    m->wlog[m->wlog_cnt].reg  = m->cur_reg;
                    m->wlog[m->wlog_cnt].val  = b;
                    m->wlog_cnt++;
                }
                m->cur_reg = (uint8_t)(m->cur_reg + 1U);
            }
        }
        if ((val & DW_I2C_CMD_STOP) != 0U) {
            m->raw_intr |= DW_I2C_INTR_STOP_DET;
            m->have_reg  = 0;
        }
        break;
    }
    default:
        break;
    }
}

static void mock_delay_us(void *ctx, uint32_t us) { (void)ctx; (void)us; }
static const O1BATT_MMIO_OPS g_mock_ops = { mock_rd32, mock_wr32, mock_delay_us };

static void bind_bus(O1BATT_I2C_BUS *bus, MOCK_I2C *m) {
    memset(bus, 0, sizeof(*bus));
    bus->ops        = &g_mock_ops;
    bus->i2c_ctx    = m;
    bus->poll_limit = 100U;
}

static void set_be16(MOCK_I2C *m, uint8_t slave, uint8_t reg, uint16_t v) {
    m->regs[slave][reg]      = (uint8_t)((v >> 8) & 0xFFU);
    m->regs[slave][reg + 1U] = (uint8_t)(v & 0xFFU);
}

static void set_le16(MOCK_I2C *m, uint8_t slave, uint8_t reg, uint16_t v) {
    m->regs[slave][reg]      = (uint8_t)(v & 0xFFU);
    m->regs[slave][reg + 1U] = (uint8_t)((v >> 8) & 0xFFU);
}

static void set_le32(MOCK_I2C *m, uint8_t slave, uint8_t reg, uint32_t v) {
    m->regs[slave][reg + 0U] = (uint8_t)(v & 0xFFU);
    m->regs[slave][reg + 1U] = (uint8_t)((v >> 8) & 0xFFU);
    m->regs[slave][reg + 2U] = (uint8_t)((v >> 16) & 0xFFU);
    m->regs[slave][reg + 3U] = (uint8_t)((v >> 24) & 0xFFU);
}

/* =========================================================================
 * Test 1: SC6601A adc_live Stale-VBAT Fix, ADC_FREEZE, OVP/VINDPM reads
 * ========================================================================= */
static void test_sc6601_adc_live_and_freeze(void) {
    MOCK_I2C m;
    O1BATT_I2C_BUS bus;
    O1BATT_SC6601A_SAMPLE s;

    mock_i2c_init(&m);
    bind_bus(&bus, &m);
    m.slave_present[SC6601A_ADDR] = 1U;
    m.regs[SC6601A_ADDR][SC6601A_REG_DEV_ID]        = 0x62U;
    m.regs[SC6601A_ADDR][SC6601A_REG_VAC_VBUS_OVP]  = 0x43U;
    m.regs[SC6601A_ADDR][SC6601A_REG_HK_CTRL2]      = 0x20U;
    m.regs[SC6601A_ADDR][SC6601A_REG_HK_INT_STAT]   = 0x4FU;
    m.regs[SC6601A_ADDR][SC6601A_REG_CHG_INT_STAT0] = 0x08U;
    m.regs[SC6601A_ADDR][SC6601A_REG_CHG_INT_STAT1] = 0x00U;
    m.regs[SC6601A_ADDR][SC6601A_REG_ADC_CTRL]      = 0x00U;
    m.regs[SC6601A_ADDR][SC6601A_REG_VINDPM]        = 0x06U;
    m.regs[SC6601A_ADDR][SC6601A_REG_IINDPM]        = 0x3AU;
    m.regs[SC6601A_ADDR][SC6601A_REG_ICHG]          = 0x3CU;
    m.regs[SC6601A_ADDR][SC6601A_REG_CHG_CTRL]      = 0x01U;
    set_le16(&m, SC6601A_ADDR, SC6601A_REG_CHG_FAULT, 0x0104U);
    set_be16(&m, SC6601A_ADDR, SC6601A_REG_VBUS_ADC, 1U);
    set_be16(&m, SC6601A_ADDR, SC6601A_REG_VBAT_ADC, 3180U);
    set_be16(&m, SC6601A_ADDR, SC6601A_REG_TDIE_ADC, 382U);

    CHECK(o1batt_sc6601_read_sample(&bus, &s) == O1BATT_I2C_OK, "Case A read_sample OK");
    CHECK(s.valid == 1U && s.online == 1U, "Case A: stale VBAT with ADC_EN=0 does NOT override HK=0x4F");
    CHECK(s.reg_ovp == 0x43U && s.reg_vindpm == 0x06U && s.chg_fault == 0x0104U, "Case A OVP/VINDPM/FLT read");
    CHECK(m.wlog_cnt == 0U, "Case A: ADC_EN=0 does not write ADC_FREEZE");

    m.regs[SC6601A_ADDR][SC6601A_REG_ADC_CTRL] = 0x80U;
    m.wlog_cnt = 0U;
    CHECK(o1batt_sc6601_read_sample(&bus, &s) == O1BATT_I2C_OK, "Case B read_sample OK");
    CHECK(s.online == 0U, "Case B: live ADC_EN=1 VBUS=3mV overrides stale HK to online=0");
    CHECK(m.wlog_cnt == 2U && m.wlog[0].val == 0xA0U && m.wlog[1].val == 0x80U, "Case B: freeze+unfreeze bracket");

    m.regs[SC6601A_ADDR][SC6601A_REG_CHG_INT_STAT0] = 0x01U;
    m.regs[SC6601A_ADDR][SC6601A_REG_CHG_INT_STAT1] = 0x65U;
    set_be16(&m, SC6601A_ADDR, SC6601A_REG_VBUS_ADC, 2400U); /* 9000 mV */
    set_be16(&m, SC6601A_ADDR, SC6601A_REG_IBUS_ADC, 1000U); /* 2500 mA */
    CHECK(o1batt_sc6601_read_sample(&bus, &s) == O1BATT_I2C_OK, "Case C 9V read_sample OK");
    CHECK(s.online == 1U && s.chg_phase == O1BATT_CHG_STAT_CC && s.vbus_mv == 9000U && s.ibus_ma == 2500U,
          "Case C: 9V/2.5A decoded accurately");
}

/* =========================================================================
 * Test 2: SC6601A Allowlist + VINDPM LUT + OVP14 Readback Verification
 * ========================================================================= */
static void test_sc6601_allowlist_and_ovp14(void) {
    MOCK_I2C m;
    O1BATT_I2C_BUS bus;
    uint32_t blocked = 0U;
    uint8_t rb = 0U;

    CHECK(o1batt_sc6601_encode_vindpm_idx(4600U) == 6U, "VINDPM 4600mV -> idx 6");
    CHECK(o1batt_sc6601_encode_vindpm_idx(8200U) == 10U, "VINDPM 8200mV -> idx 10 (0x0A)");
    CHECK((o1batt_sc6601_encode_vindpm_idx(8200U) & 0x10U) == 0U, "VINDPM clears F_VINDPM_DIS bit4");

    CHECK(o1batt_sc6601_reg_write_allowed(SC6601A_REG_VAC_VBUS_OVP, 0xFFU) == 1, "0x04 full-byte allowed");
    CHECK(o1batt_sc6601_reg_write_allowed(SC6601A_REG_VAC_VBUS_OVP, 0x0FU) == 0, "0x04 partial mask blocked");
    CHECK(o1batt_sc6601_reg_write_allowed(SC6601A_REG_VINDPM, 0x1FU) == 1, "0x33 [4:0] allowed");
    CHECK(o1batt_sc6601_reg_write_allowed(SC6601A_REG_VINDPM, 0xE0U) == 0, "0x33 [7:5] blocked");
    CHECK(o1batt_sc6601_reg_write_allowed(SC6601A_REG_ICO_CTRL, 0x40U) == 1, "0x35 bit6 ICO_EN allowed");
    CHECK(o1batt_sc6601_reg_write_allowed(SC6601A_REG_ICO_CTRL, 0x80U) == 0, "0x35 bit7 blocked");
    CHECK(o1batt_sc6601_reg_write_allowed(SC6601A_REG_ADC_CTRL, 0xA0U) == 1, "0x0F ADC_EN|FREEZE allowed");
    CHECK(o1batt_sc6601_reg_write_allowed(SC6601A_REG_HK_CTRL2, 0x20U) == 1, "0x08 VAC_PD allowed");

    /* Red lines remain strictly blocked */
    CHECK(o1batt_sc6601_reg_write_allowed(0x3BU, 0xFFU) == 0, "0x3B SHIP_MODE blocked");
    CHECK(o1batt_sc6601_reg_write_allowed(0x31U, 0xFFU) == 0, "0x31 VBAT_REG blocked");
    CHECK(o1batt_sc6601_reg_write_allowed(SC6601A_REG_CHG_CTRL, 0x80U) == 0, "0x3C bit7 HIZ blocked");
    CHECK(o1batt_sc6601_reg_write_allowed(SC6601A_REG_CHG_CTRL, 0x02U) == 0, "0x3C bit1 OTG blocked");
    CHECK(o1batt_sc6601_reg_write_allowed(0xFCU, 0xFFU) == 0, "0xFC TEST_MODE blocked");

    mock_i2c_init(&m);
    bind_bus(&bus, &m);
    m.slave_present[SC6601A_ADDR] = 1U;
    m.regs[SC6601A_ADDR][SC6601A_REG_VAC_VBUS_OVP] = 0x00U;
    CHECK(o1batt_sc6601_set_ovp14_verified(&bus, &rb, &blocked) == O1BATT_I2C_OK && rb == 0x43U,
          "set_ovp14_verified programs and reads back 0x43");
    CHECK(blocked == 0U, "no guard trips for valid OVP14 write");
}

/* =========================================================================
 * Test 3: SC8585 5-Reg Allowlist & CHG_EN=0 Hard Safety Fence
 * ========================================================================= */
static void test_sc8585_safety_fence(void) {
    MOCK_I2C m;
    O1BATT_I2C_BUS bus;
    uint32_t blocked = 0U;

    mock_i2c_init(&m);
    bind_bus(&bus, &m);
    m.slave_present[SC8585_MASTER_ADDR] = 1U;
    m.slave_present[SC8585_SLAVE_ADDR]  = 1U;
    m.regs[SC8585_MASTER_ADDR][SC8585_REG_DEV_ID] = SC8585_DEV_ID_EXPECTED;

    CHECK(o1batt_sc8585_encode_ovpgate_only(0x00U) == 0x28U, "encode(0x00) == 0x28");
    CHECK((o1batt_sc8585_encode_ovpgate_only(0xFFU) & 0xB8U) == 0x28U, "encode(0xFF) strips CHG_EN & WPCGATE_EN");

    /* Verified 5-reg allowlist */
    CHECK(o1batt_sc8585_reg_write_allowed(SC8585_REG_USB_OVP,     0x03U) == 1, "SC8585 0x03=0x03 allowed");
    CHECK(o1batt_sc8585_reg_write_allowed(SC8585_REG_USB_OVP,     0x83U) == 0, "SC8585 0x03=0x83 rejected (bit7 dis)");
    CHECK(o1batt_sc8585_reg_write_allowed(SC8585_REG_WPC_OVP,     0x0AU) == 1, "SC8585 0x04=0x0A allowed");
    CHECK(o1batt_sc8585_reg_write_allowed(SC8585_REG_BUS_OUT_OVP, 0x2DU) == 1, "SC8585 0x05=0x2D allowed");
    CHECK(o1batt_sc8585_reg_write_allowed(SC8585_REG_BUS_OUT_OVP, 0x03U) == 0, "SC8585 0x05=0x03 rejected");
    CHECK(o1batt_sc8585_reg_write_allowed(SC8585_REG_MODE,        0x01U) == 1, "SC8585 0x0E=0x01 allowed");
    CHECK(o1batt_sc8585_reg_write_allowed(SC8585_REG_CTRL1,       0x28U) == 1, "SC8585 0x0B=0x28 allowed");
    CHECK(o1batt_sc8585_reg_write_allowed(SC8585_REG_CTRL1,       0xA8U) == 0, "SC8585 0x0B=0xA8 (CHG_EN=1) BLOCKED!");
    CHECK(o1batt_sc8585_reg_write_allowed(0x0CU,                  0x00U) == 0, "SC8585 non-allowlisted reg BLOCKED");

    CHECK(o1batt_sc8585_safe_write_u8(&bus, SC8585_REG_CTRL1, 0xA8U, &blocked) == O1BATT_I2C_ERR_GUARD,
          "safe_write_u8 rejects CHG_EN=1");
    CHECK(blocked == 1U && m.wlog_cnt == 0U, "no I2C write issued for blocked CHG_EN=1");
    CHECK(o1batt_sc8585_safe_write_addr_u8(&bus, 0x55U, SC8585_REG_CTRL1, 0x28U, &blocked) == O1BATT_I2C_ERR_GUARD,
          "wrong slave address rejected");
    CHECK(o1batt_sc8585_safe_write_u8(&bus, SC8585_REG_USB_OVP, 0x03U, &blocked) == O1BATT_I2C_OK &&
          m.regs[SC8585_MASTER_ADDR][SC8585_REG_USB_OVP] == 0x03U, "Master 0x03=0x03 written");
    CHECK(o1batt_sc8585_safe_write_addr_u8(&bus, SC8585_SLAVE_ADDR, SC8585_REG_CTRL1, 0x28U, &blocked) == O1BATT_I2C_OK,
          "Slave 0x6F CTRL1=0x28 written");
}

/* =========================================================================
 * Test 4: PD 14V OVP Interlock + TCPC RX 0x30..0x33/0x34 Fix + UEFI ROLE=0x15 Auto-Exit
 * ========================================================================= */
typedef struct { int calls; int last_enable; uint32_t last_board; } MOCK_OTG_CTX;
static void mock_otg_cb(void *ctx, uint32_t board_id, int enable) {
    MOCK_OTG_CTX *c = (MOCK_OTG_CTX *)ctx;
    c->calls++; c->last_board = board_id; c->last_enable = enable;
}

static void test_pd_9v_interlock_rx_and_uefi_exit(void) {
    MOCK_I2C m;
    O1BATT_I2C_BUS bus;
    O1BATT_PD_STATE pd;
    MOCK_OTG_CTX otg;

    /* 4a. PDO selector interlock test */
    {
        uint32_t pdos[4];
        uint32_t rdo = 0U, mv = 0U, ma = 0U;
        pdos[0] = ((5000U / 50U)  << 10) | (3000U / 10U);
        pdos[1] = ((9000U / 50U)  << 10) | (3000U / 10U);
        pdos[2] = ((15000U / 50U) << 10) | (3000U / 10U);
        pdos[3] = ((20000U / 50U) << 10) | (3250U / 10U);

        /* WITHOUT 14V OVP interlock: MUST pick 5V PDO#1 */
        CHECK(o1batt_pd_select_safe_rdo_ex(pdos, 4U, 3000U, 0U, &rdo, &mv, &ma) == 0, "no-interlock selects PDO");
        CHECK(mv == 5000U && ma == 3000U && ((rdo >> 28) == 1U), "no-interlock strictly caps at 5V");

        /* WITH 14V OVP interlock: picks 9V PDO#2 and STILL rejects 15V/20V */
        CHECK(o1batt_pd_select_safe_rdo_ex(pdos, 4U, 3000U, 1U, &rdo, &mv, &ma) == 0, "ovp14 interlock selects PDO");
        CHECK(mv == 9000U && ma == 3000U && ((rdo >> 28) == 2U), "ovp14 interlock selects Fixed 9V/3A PDO#2");

        /* 12V/15V/20V-only PDOs MUST be rejected EVEN WITH ovp14_verified==1! */
        pdos[0] = ((12000U / 50U) << 10) | (3000U / 10U);
        pdos[1] = ((15000U / 50U) << 10) | (3000U / 10U);
        pdos[2] = ((20000U / 50U) << 10) | (3000U / 10U);
        CHECK(o1batt_pd_select_safe_rdo_ex(pdos, 3U, 3000U, 1U, &rdo, &mv, &ma) < 0,
              "12V/15V/20V ALWAYS rejected even with ovp14_verified=1");
    }

    /* 4b. Silicon-verified TCPC RX 0x30..0x33 + 0x34 header/PDO parser */
    {
        uint16_t hdr = 0U;
        uint32_t out_pdos[7];
        uint8_t ndo = 0U;
        uint32_t pdo1 = ((5000U / 50U) << 10) | (3000U / 10U);
        uint32_t pdo2 = ((9000U / 50U) << 10) | (2500U / 10U);

        mock_i2c_init(&m);
        bind_bus(&bus, &m);
        m.slave_present[SC6601A_PD_ADDR] = 1U;
        /* RX_BYTE_CNT = 1(frame_type) + 2(hdr) + 8(2 PDOs) = 11 */
        m.regs[SC6601A_PD_ADDR][TCPC_REG_RX_BYTE_CNT]   = 11U;
        m.regs[SC6601A_PD_ADDR][TCPC_REG_RX_FRAME_TYPE] = 0x00U; /* SOP */
        set_le16(&m, SC6601A_PD_ADDR, TCPC_REG_RX_HDR, (uint16_t)((2U << 12) | 0x0041U)); /* NDO=2, SOURCE_CAP */
        set_le32(&m, SC6601A_PD_ADDR, TCPC_REG_RX_DATA + 0U, pdo1);
        set_le32(&m, SC6601A_PD_ADDR, TCPC_REG_RX_DATA + 4U, pdo2);

        CHECK(o1batt_pd_read_rx_msg(&bus, &hdr, out_pdos, &ndo) == O1BATT_I2C_OK, "read_rx_msg OK");
        CHECK((hdr & 0x1FU) == PD_DATA_SOURCE_CAP && ndo == 2U, "read_rx_msg decodes 0x32..0x33 header (NDO=2, SOURCE_CAP)");
        CHECK(out_pdos[0] == pdo1 && out_pdos[1] == pdo2, "read_rx_msg decodes 0x34.. RX_DATA PDOs");
    }

    /* 4c. UEFI booted plugged in with ROLE=0x15, CC=0x01 (Ra), PWR=0x0C, RXDET=0x21 -> MUST NOT set DP_PRESERVED! */
    {
        mock_i2c_init(&m);
        bind_bus(&bus, &m);
        memset(&pd, 0, sizeof(pd));
        memset(&otg, 0, sizeof(otg));
        m.slave_present[SC6601A_PD_ADDR] = 1U;
        set_le16(&m, SC6601A_PD_ADDR, TCPC_REG_VID, SC6601A_TCPC_VID);
        set_le16(&m, SC6601A_PD_ADDR, TCPC_REG_PID, SC6601A_TCPC_PID_BASE);
        m.regs[SC6601A_PD_ADDR][TCPC_REG_RX_DETECT]  = 0x21U;
        m.regs[SC6601A_PD_ADDR][TCPC_REG_ROLE_CTRL]  = 0x15U; /* UEFI forced Rp 1.5A! */
        m.regs[SC6601A_PD_ADDR][TCPC_REG_CC_STATUS]  = 0x01U; /* Ra on CC1, ConnectResult=0 */
        m.regs[SC6601A_PD_ADDR][TCPC_REG_PWR_STATUS] = 0x0CU; /* VBUS_PRESENT */

        pd.board_id    = O1BATT_BOARD_VIOLIN;
        pd.drp_mode    = O1BATT_DRP_AUTO;
        pd.max_sink_ma = O1BATT_MAX_SAFE_ICL_MA;

        CHECK(o1batt_pd_step(&bus, &pd, 4500U, 50U, 2982U, mock_otg_cb, &otg) == O1BATT_I2C_OK, "UEFI ROLE=0x15 pd_step OK");
        CHECK((pd.flags & O1BATT_PD_FLAG_DP_PRESERVED) == 0U, "UEFI ROLE=0x15+CC=0x01 MUST NOT trigger false DP_PRESERVED");
        CHECK(m.regs[SC6601A_PD_ADDR][TCPC_REG_ROLE_CTRL] == 0x0AU, "Auto-switches UEFI ROLE=0x15 -> Sink 0x0A when VBUS present");
        CHECK(otg.calls == 1 && otg.last_enable == 0, "UEFI OTG GPIOs cleared on ROLE=0x15 exit");
    }
}

/* =========================================================================
 * Test 5: O1BATT_BOARD_VIOLIN 1S2P Dual-Parallel Combiner + 1S Fallback
 * ========================================================================= */
static void test_violin_1s2p_combiner(void) {
    O1BATT_FG_SAMPLE fg_m, fg_s;
    O1BATT_SC6601A_SAMPLE sc;
    O1BATT_STATUS_INFO st;

    memset(&fg_m, 0, sizeof(fg_m));
    memset(&fg_s, 0, sizeof(fg_s));
    memset(&sc,   0, sizeof(sc));
    memset(&st,   0, sizeof(st));

    fg_m.valid = 1U; fg_m.voltage_mv = 3920U; fg_m.current_ma = 1200; fg_m.avg_current_ma = 1150;
    fg_m.soc_pct = 60U; fg_m.soh_pct = 98U; fg_m.rm_mah = 3180U; fg_m.fcc_mah = 5300U; fg_m.dc_mah = 5305U;
    fg_m.temp_dk = 3012U; fg_m.tte_min = 0xFFFFU; fg_m.ttf_min = 90U;

    fg_s.valid = 1U; fg_s.voltage_mv = 3900U; fg_s.current_ma = 1180; fg_s.avg_current_ma = 1140;
    fg_s.soc_pct = 62U; fg_s.soh_pct = 97U; fg_s.rm_mah = 3290U; fg_s.fcc_mah = 5300U; fg_s.dc_mah = 5305U;
    fg_s.temp_dk = 3022U; fg_s.tte_min = 0xFFFFU; fg_s.ttf_min = 85U;

    sc.valid = 1U; sc.online = 1U; sc.chg_phase = O1BATT_CHG_STAT_CC; sc.vbus_mv = 9000U; sc.ibus_ma = 2500U;
    sc.vbat_mv = 3910U; sc.die_temp_c = 55;

    o1batt_combine_telemetry(O1BATT_BOARD_VIOLIN, O1BATT_TOPO_DUAL_PARALLEL, &fg_m, &fg_s, &sc, 0U, &st);
    CHECK(st.topology == O1BATT_TOPO_DUAL_PARALLEL && st.series_cells == 1U, "violin 1S2P topology");
    CHECK(st.current_ma == 2380 && st.design_mah == 10610U, "violin sums +2380mA net charging & 10610mAh");
    CHECK((st.power_state & (O1BATT_PWR_ON_LINE | O1BATT_PWR_CHARGING)) ==
          (O1BATT_PWR_ON_LINE | O1BATT_PWR_CHARGING), "power_state ON_LINE | CHARGING");

    memset(&fg_m, 0, sizeof(fg_m));
    memset(&fg_s, 0, sizeof(fg_s));
    memset(&st,   0, sizeof(st));
    o1batt_combine_telemetry(O1BATT_BOARD_VIOLIN, O1BATT_TOPO_DUAL_PARALLEL, &fg_m, &fg_s, &sc, 0U, &st);
    CHECK(st.series_cells == 1U && st.voltage_mv == 3910U, "violin SC6601A fallback uses 1S ratio");
}

/* =========================================================================
 * Test 6: PRJ-060 NS-EL1 Fence & ABI Layout
 * ========================================================================= */
static void test_prj060_and_abi(void) {
    CHECK(o1batt_prj060_offset_allowed(O1_PERI_IOM_GPIO107) == 1, "GPIO_107 0x0BC NS-safe");
    CHECK(o1batt_prj060_offset_allowed(O1_PERI_IOM_GPIO119) == 1, "GPIO_119 0x0E4 NS-safe");
    CHECK(o1batt_prj060_offset_allowed(O1_PERI_IOM_I2C9_SCL) == 1, "I2C9 SCL 0x190 NS-safe");
    CHECK(o1batt_prj060_offset_allowed(O1_PERI_IOM_I2C9_SDA) == 1, "I2C9 SDA 0x194 NS-safe");
    CHECK(o1batt_prj060_offset_allowed(0x0800U) == 0, "0x0800 TZ boundary BLOCKED");
    CHECK(sizeof(O1BATT_DIAG_INFO) == 108U, "O1BATT_DIAG_INFO size stable (108 bytes)");
}

/* =========================================================================
 * Test 7: OTG 5V Boost / Unpowered C-to-DP Cable MUST NOT Report Charging
 * ========================================================================= */
static void test_otg_sourcing_masks_online(void) {
    O1BATT_FG_SAMPLE fg_m, fg_s;
    O1BATT_SC6601A_SAMPLE sc;
    O1BATT_STATUS_INFO st;

    memset(&fg_m, 0, sizeof(fg_m));
    memset(&fg_s, 0, sizeof(fg_s));
    memset(&sc,   0, sizeof(sc));

    fg_m.valid = 1U; fg_m.voltage_mv = 4048U; fg_m.current_ma = -1238; fg_m.avg_current_ma = -1200;
    fg_m.soc_pct = 70U; fg_m.soh_pct = 99U; fg_m.rm_mah = 4270U; fg_m.fcc_mah = 6100U; fg_m.dc_mah = 6100U;
    fg_m.temp_dk = 3012U;

    /* Case 1: Unpowered C-to-DP cable with GPIO6 OTG_BOOST_EN=1, VBUS=4803mV, pd=9 */
    sc.valid = 1U; sc.online = 1U; sc.chg_phase = O1BATT_CHG_STAT_CC; sc.vbus_mv = 4803U; sc.ibus_ma = 1125U;
    uint32_t src1 = o1batt_is_otg_vbus_sourcing(&sc, 1U, 1U, O1BATT_PD_FLAG_ATTACHED | O1BATT_PD_FLAG_OTG_BOOST_ON, 0x02U, 1U);
    CHECK(src1 == 1U, "OTG GPIO+pd_flag detected as sourcing");
    o1batt_apply_otg_online_mask(&sc, src1);
    memset(&st, 0, sizeof(st));
    o1batt_combine_telemetry(O1BATT_BOARD_DIJUN, O1BATT_TOPO_DIJUN_1S, &fg_m, &fg_s, &sc, 0U, &st);
    CHECK(st.sc_online == 0U, "OTG DP cable masks sc_online to 0");
    CHECK((st.power_state & O1BATT_PWR_ON_LINE) == 0U, "OTG DP cable clears BATTERY_POWER_ON_LINE");
    CHECK((st.power_state & O1BATT_PWR_CHARGING) == 0U, "OTG DP cable clears BATTERY_CHARGING");
    CHECK((st.power_state & O1BATT_PWR_DISCHARGING) != 0U, "OTG DP cable reports BATTERY_DISCHARGING");

    /* Case 2: o1dp holds Source+Rd (cc=0x08) even if o1batt pd_state.otg_boost_on==0 */
    sc.valid = 1U; sc.online = 1U; sc.chg_phase = O1BATT_CHG_STAT_CC; sc.vbus_mv = 4803U;
    uint32_t src2 = o1batt_is_otg_vbus_sourcing(&sc, 1U, 0U, 0U, 0x08U, 0U);
    CHECK(src2 == 1U, "Source+Rd cc=0x08 detected as OTG sourcing");
    o1batt_apply_otg_online_mask(&sc, src2);
    memset(&st, 0, sizeof(st));
    o1batt_combine_telemetry(O1BATT_BOARD_DIJUN, O1BATT_TOPO_DIJUN_1S, &fg_m, &fg_s, &sc, 0U, &st);
    CHECK((st.power_state & (O1BATT_PWR_ON_LINE | O1BATT_PWR_CHARGING)) == 0U, "Source+Rd cc=0x08 clears charging");

    /* Case 3: Real charger / powered PD dock (cc=0x14 Rp, GPIO=0, i=+850mA) */
    fg_m.current_ma = 850;
    sc.valid = 1U; sc.online = 1U; sc.chg_phase = O1BATT_CHG_STAT_CC; sc.vbus_mv = 5000U;
    uint32_t src3 = o1batt_is_otg_vbus_sourcing(&sc, 1U, 0U, O1BATT_PD_FLAG_ATTACHED, 0x14U, 0U);
    CHECK(src3 == 0U, "Real charger Rp cc=0x14 is NOT OTG sourcing");
    o1batt_apply_otg_online_mask(&sc, src3);
    memset(&st, 0, sizeof(st));
    o1batt_combine_telemetry(O1BATT_BOARD_DIJUN, O1BATT_TOPO_DIJUN_1S, &fg_m, &fg_s, &sc, 0U, &st);
    CHECK((st.power_state & (O1BATT_PWR_ON_LINE | O1BATT_PWR_CHARGING)) ==
          (O1BATT_PWR_ON_LINE | O1BATT_PWR_CHARGING), "Real charger keeps ON_LINE | CHARGING");

    /* Case 4: SC6601A OTG buck isolate clears CHG_EN(0x3C[0]) + VAC_PD(0x08[5]) safely & restores on detach */
    {
        MOCK_I2C m;
        O1BATT_I2C_BUS bus;
        uint32_t blocked = 0U;
        mock_i2c_init(&m);
        bind_bus(&bus, &m);
        m.slave_present[SC6601A_ADDR] = 1U;
        m.regs[SC6601A_ADDR][SC6601A_REG_CHG_CTRL] = 0x01U; /* CHG_EN=1 */
        m.regs[SC6601A_ADDR][SC6601A_REG_HK_CTRL2] = 0x20U; /* VAC_PD=1 */

        CHECK(o1batt_sc6601_set_otg_buck_isolate(&bus, 1, 0, &blocked) == O1BATT_I2C_OK, "OTG buck isolate ON OK");
        CHECK(blocked == 0U, "OTG buck isolate uses allowlisted regs only");
        CHECK((m.regs[SC6601A_ADDR][SC6601A_REG_CHG_CTRL] & 0x01U) == 0U, "OTG buck isolate clears CHG_EN=0");
        CHECK((m.regs[SC6601A_ADDR][SC6601A_REG_HK_CTRL2] & 0x20U) == 0U, "OTG buck isolate clears VAC_PD=0");

        CHECK(o1batt_sc6601_set_otg_buck_isolate(&bus, 0, 1, &blocked) == O1BATT_I2C_OK, "OTG buck restore OK");
        CHECK((m.regs[SC6601A_ADDR][SC6601A_REG_CHG_CTRL] & 0x01U) == 1U, "OTG buck restore sets CHG_EN=1");
        CHECK((m.regs[SC6601A_ADDR][SC6601A_REG_HK_CTRL2] & 0x20U) == 0x20U, "OTG buck restore sets VAC_PD=1");
    }
}

int main(void) {
    test_sc6601_adc_live_and_freeze();
    test_sc6601_allowlist_and_ovp14();
    test_sc8585_safety_fence();
    test_pd_9v_interlock_rx_and_uefi_exit();
    test_violin_1s2p_combiner();
    test_prj060_and_abi();
    test_otg_sourcing_masks_online();

    printf("[HOST TESTS] passed=%d failed=%d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
