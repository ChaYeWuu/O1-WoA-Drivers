/* Host unit tests for o1audio_violin_core.h */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "o1audio_violin_core.h"
#include "o1audio_portcls_abi.h"

typedef struct {
    uint32_t vote_ack;
    uint32_t vote_w[4];
    uint32_t vote_trig;
    uint32_t ring[O1V_ADSP_IPC_RING_SIZE / 4];
    uint32_t ipcm[0x1000 / 4];
    uint32_t spmi_cmd_reads;
    uint32_t spmi_data0;
    uint32_t mute_writes;
    uint32_t irq_mask_writes;
} MockHw;

static uint32_t m_rd32(void *ctx, O1VBlk blk, uint32_t off) {
    MockHw *m = (MockHw *)ctx;
    assert(o1v_mmio_offset_safe(blk, off));
    if (blk == O1V_BLK_VOTE_MNG) {
        if (off == O1V_VM_M1_ACK_REG) return m->vote_ack;
        if (off == O1V_VM_M1_CH2_W2)  return 0u; /* ack = 0 */
    } else if (blk == O1V_BLK_IPC_RING) {
        return m->ring[off / 4];
    } else if (blk == O1V_BLK_IPC1_NS) {
        if (off == O1V_IPCM_SEND(O1V_IPCM_TX_MBOX)) return 2u; /* ACK */
        return m->ipcm[off / 4];
    } else if (blk == O1V_BLK_SPMI) {
        if (off == O1V_SPMI_CH1_CMD) {
            m->spmi_cmd_reads++;
            return (m->spmi_cmd_reads & 1u) ? O1V_SPMI_TRANS_DONE : 0u;
        }
        if (off == O1V_SPMI_CH1_DATA0) return m->spmi_data0;
    }
    return 0u;
}

static void m_wr32(void *ctx, O1VBlk blk, uint32_t off, uint32_t val) {
    MockHw *m = (MockHw *)ctx;
    assert(o1v_mmio_offset_safe(blk, off));
    if (blk == O1V_BLK_VOTE_MNG) {
        if (off == O1V_VM_M1_TRIG_REG) m->vote_trig = val;
        if (off >= O1V_VM_M1_CH2_W0 && off <= O1V_VM_M1_CH2_W3)
            m->vote_w[(off - O1V_VM_M1_CH2_W0) / 4] = val;
    } else if (blk == O1V_BLK_IPC_RING) {
        m->ring[off / 4] = val;
    } else if (blk == O1V_BLK_IPC1_NS) {
        m->ipcm[off / 4] = val;
    }
}

static int m_i2c_rd(void *ctx, uint8_t bus, uint8_t addr7, uint32_t reg32, uint32_t *out) {
    (void)ctx;
    assert(o1v_i2c_allowed(bus, addr7));
    if (reg32 == CS35L43_REG_DEVID) *out = 0x0035A430u;
    else if (reg32 == CS35L43_REG_REVID8) *out = 0x000000B2u;
    else *out = 0u;
    return 0;
}

static int m_i2c_wr(void *ctx, uint8_t bus, uint8_t addr7, uint32_t reg32, uint32_t val) {
    MockHw *m = (MockHw *)ctx;
    assert(o1v_i2c_allowed(bus, addr7));
    if (reg32 == CS35L43_REG_AMP_DIG_VOL && val == CS35L43_DIG_VOL_MUTE_VAL) m->mute_writes++;
    if (reg32 >= CS35L43_REG_IRQ1_MASK1 && reg32 <= CS35L43_REG_IRQ1_MASK8 && val == 0xFFFFFFFFu)
        m->irq_mask_writes++;
    return 0;
}

static void m_delay(void *ctx, uint32_t us) { (void)ctx; (void)us; }

int main(void) {
    /* 1. PRJ-060 Firewall tests */
    assert(o1v_mmio_offset_safe(O1V_BLK_PERI_CRG, 0x010u) == 1);
    assert(o1v_mmio_offset_safe(O1V_BLK_PERI_CRG, 0x800u) == 0);
    assert(o1v_mmio_offset_safe(O1V_BLK_PERI_IOM, 0x084u) == 1);
    assert(o1v_mmio_offset_safe(O1V_BLK_PERI_IOM, 0x810u) == 0); /* PAD_GPIO_227 blocked */
    assert(o1v_mmio_offset_safe(O1V_BLK_LPIS_IOM, 0x0D8u) == 1);
    assert(o1v_mmio_offset_safe(O1V_BLK_LPIS_IOM, 0x848u) == 0); /* PAD_GPIO_069 blocked */

    /* 2. I2C allowlist tests */
    assert(o1v_i2c_allowed(0, 0x40) == 1);
    assert(o1v_i2c_allowed(1, 0x42) == 1);
    assert(o1v_i2c_allowed(0, 0x43) == 0); /* forbidden */
    assert(o1v_i2c_allowed(2, 0x1A) == 0);
    assert(o1v_i2c_allowed(13, 0x42) == 0);

    /* 3. SPMI NS fence */
    assert(o1v_spmi_addr_safe(0x0A1Cu, 4u) == 1);
    assert(o1v_spmi_addr_safe(0x2000u, 1u) == 0);

    MockHw hw;
    memset(&hw, 0, sizeof(hw));
    hw.vote_ack = (1u << O1V_VM_M1_CH_ASP);
    hw.spmi_data0 = 0x00001201u;

    O1VOps ops = { &hw, m_rd32, m_wr32, m_i2c_rd, m_i2c_wr, NULL, m_delay };

    /* 4. SPMI mldo8 read */
    uint8_t mbuf[4] = { 0 };
    assert(o1v_spmi_read(&ops, O1V_SPMI_USID_MPMIC, O1V_SPMI_REG_MLDO8_EN, mbuf, 4u) == 0);
    assert(mbuf[0] == 0x01u && mbuf[1] == 0x12u);

    /* 5. 6x CS35L43 probe + mandatory mute + IRQ mask */
    O1AudProbeResult pr;
    assert(o1v_cs35l43_probe_all(&ops, &pr) == 0);
    assert(pr.amps_found == 6u);
    assert(hw.mute_writes == 6u);
    assert(hw.irq_mask_writes == 30u);

    /* 6. VoteMng M1 asp ON */
    uint32_t ack = 0xFFu;
    assert(o1v_vote_asp(&ops, 1u, &ack) == 0);
    assert(ack == 0u);
    assert(hw.vote_w[0] == 0x10u && hw.vote_w[1] == 1u && hw.vote_trig == (1u << 2));

    /* 7. IPC ring init + 13 puts (wraparound test) */
    o1v_ipc_ring_init(&ops);
    assert(hw.ring[0] == (uint32_t)(O1V_PA_ADSP_IPC_RING + 0x20u));
    assert(hw.ring[1] == ((0x100u << 16) | 12u));
    assert(hw.ring[O1V_IPC_RX_HDR_OFF / 4] == (uint32_t)(O1V_PA_ADSP_IPC_RING + 0xC40u));
    assert(hw.ring[O1V_IPC_RX_HDR_OFF / 4 + 1] == ((0x100u << 16) | 28u));

    uint8_t msg[8] = { 1, 2, 3, 4, 8, 0, 0, 0 };
    for (int i = 0; i < 13; ++i) assert(o1v_ipc_ring_put(&ops, msg, 8u) == 0);
    assert(hw.ring[2] == 13u);
    assert(hw.ring[3] == 1u); /* wrapped 12 -> 0 -> 1 */

    /* 8. PERI_IPC1_NS doorbell */
    assert(o1v_ipcm_send_doorbell(&ops, msg, 8u) == 0);
    assert(hw.ipcm[O1V_IPCM_DEST(5) / 4] == (1u << 0x17));

    /* 9. Verified CS35L43 IRQ addresses + ADSP RX ring drain */
    assert(CS35L43_REG_IRQ1_STATUS1 == 0x00010010u);
    assert(CS35L43_REG_IRQ1_MASK1   == 0x00010110u);
    assert(CS35L43_FAULT_CRIT_MASK  == 0x18700000u);
    hw.ring[O1V_IPC_RX_HDR_OFF / 4 + 2] = 30u; /* wr_cnt = 30 (> 28 slots -> resync) */
    hw.ring[O1V_IPC_RX_HDR_OFF / 4 + 3] = 2u;  /* wr_idx = 2 */
    hw.ring[(O1V_IPC_RX_DATA_OFF + 1u * O1V_IPC_SLOT_SIZE) / 4] = 0xCAFEBABEu;
    hw.ipcm[O1V_IPCM_SEND(O1V_IPCM_RX_MBOX) / 4] = 1u;
    uint32_t last_rx[4] = { 0 };
    assert(o1v_ipc_rx_drain(&ops, last_rx) == 28u);
    assert(hw.ring[O1V_IPC_RX_HDR_OFF / 4 + 4] == 30u); /* rd_cnt == wr_cnt */
    assert(hw.ring[O1V_IPC_RX_HDR_OFF / 4 + 5] == 2u);  /* rd_idx == wr_idx */
    assert(last_rx[0] == 0xCAFEBABEu);
    assert(hw.ipcm[O1V_IPCM_SEND(O1V_IPCM_RX_MBOX) / 4] == 0u);

    /* 10. PortCls WaveRT + Topology ABI & anti-burn volume clamping */
    assert(sizeof(KSDATAFORMAT) == 64u);
    assert(sizeof(KSDATARANGE_AUDIO) == 88u);
    assert(sizeof(WAVEFORMATEX) == 18u);
    assert(sizeof(KSDATAFORMAT_WAVEFORMATEX) == 82u);
    assert(sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE) == 104u);
    assert(sizeof(KSPIN_DESCRIPTOR) == 88u);
    assert(sizeof(PCPIN_DESCRIPTOR) == 112u);
    assert(sizeof(PCNODE_DESCRIPTOR) == 32u);
    assert(sizeof(PCFILTER_DESCRIPTOR) == 80u);
    assert(sizeof(PCPROPERTY_REQUEST) == 72u);
    assert(o1_is_iunknown(&O1_IID_IUnknown) == 1);
    assert(o1_is_iunknown(&O1_IID_IUnknown_PortCls) == 1);
    assert(o1_is_iunknown(&O1_CLSID_PortWaveRT) == 0);
    assert(o1v_cs35l43_encode_safe_vol(0) == o1v_cs35l43_encode_safe_vol(-72)); /* hard ceiling <= -9.0 dB */

    printf("ALL violin audio core + PortCls ABI unit tests PASSED (10/10 groups)!\n");
    return 0;
}
