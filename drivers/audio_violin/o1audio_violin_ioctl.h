/*
 * o1audio_violin_ioctl.h — Xiaomi Pad 7S Pro (violin / O81A) Audio Bringup IOCTLs
 * Phase 0+1: ADSP image verify, 6x CS35L43 probe (all muted), HiFi5 ADSP boot & IPC ping
 */

#ifndef O1AUDIO_VIOLIN_IOCTL_H
#define O1AUDIO_VIOLIN_IOCTL_H

#include <stdint.h>

#define O1AUD_DEVICE_PATH_W             L"\\\\.\\O1AudioViolin"
#define O1AUD_NT_DEVICE_NAME_W          L"\\Device\\O1AudioViolin"
#define O1AUD_DOS_DEVICE_NAME_W         L"\\DosDevices\\O1AudioViolin"

/* FILE_DEVICE_UNKNOWN (0x22), METHOD_BUFFERED (0), FILE_ANY_ACCESS (0) */
#define O1AUD_CTL_CODE(fn)              ((0x00000022u << 16) | ((fn) << 2))

#define IOCTL_O1AUD_PROBE               O1AUD_CTL_CODE(0x801u)
#define IOCTL_O1AUD_ADSP_BOOT           O1AUD_CTL_CODE(0x802u)
#define IOCTL_O1AUD_ADSP_PING           O1AUD_CTL_CODE(0x803u)
#define IOCTL_O1AUD_MUTE_ALL            O1AUD_CTL_CODE(0x804u)
#define IOCTL_O1AUD_GET_LOG             O1AUD_CTL_CODE(0x805u)
#define IOCTL_O1AUD_PLAY_TONE           O1AUD_CTL_CODE(0x806u)

#define O1AUD_VIOLIN_AMP_COUNT          6u

typedef struct {
    int32_t  rc;                  /* 0 = tone completed cleanly */
    uint32_t ring_pa;             /* Allocated DDR PCM ring physical address */
    uint32_t startup_ack;         /* 1 if acore_stream_startup doorbell ACKed */
    uint32_t start_ack;           /* 1 if acore_stream_start doorbell ACKed */
    uint32_t stop_ack;            /* 1 if acore_stream_stop/shutdown ACKed */
    uint32_t rx_count_before;
    uint32_t rx_count_after;
    uint32_t periods_pushed;      /* Number of 20ms periods pushed */
    uint32_t amps_enabled;        /* Count of amps configured & unmuted */
    uint32_t fault_abort;         /* Non-zero if any amp reported IRQ fault */
    uint32_t hdr_words[8];        /* Snapshot of 32-byte shared DDR ring header after play */
    uint32_t rx_last_words[4];    /* First 4 words of latest ADSP RX message */
    uint32_t amp_irq_after[O1AUD_VIOLIN_AMP_COUNT];
} O1AudToneResult;

typedef struct {
    uint8_t  bus;          /* 0 = I2C0 (TDM7), 1 = I2C1 (TDM8) */
    uint8_t  addr7;        /* 0x40, 0x41, 0x42 */
    uint8_t  slot;         /* 0 or 1 */
    uint8_t  ok;           /* 1 if I2C read succeeded */
    uint32_t devid;        /* reg 0x00000000 */
    uint32_t revid4;       /* reg 0x00000004 */
    uint32_t revid8;       /* reg 0x00000008 */
    uint32_t irq_status;   /* reg 0x00010000 */
    char     name[8];      /* BRL, BLL, BLH, TRL, TLH, TLL */
} O1AudAmpProbeInfo;

typedef struct {
    uint32_t adsp_img_words[8];   /* First 32 bytes at 0x41680000 */
    uint32_t adsp_img_nonzero;    /* Non-zero u32 count in first 4 KiB */
    uint32_t lpis_actrl_a0;       /* LPIS_ACTRL + 0xA0 (ADSP boot status) */
    uint32_t lpis_actrl_b0;       /* LPIS_ACTRL + 0xB0 (AP audio vote) */
    uint32_t mldo8_regs;          /* SPMI USID 0xF regs 0x0A1C..0x0A1F packed LE */
    int32_t  mldo8_rc;            /* 0 = OK */
    uint32_t i2c0_clk_ok;
    uint32_t i2c1_clk_ok;
    uint32_t i2c0_comp_type;      /* Expected 0x44570140 */
    uint32_t i2c1_comp_type;      /* Expected 0x44570140 */
    uint32_t amps_found;          /* Count of amps with valid I2C response */
    uint32_t reserved;
    O1AudAmpProbeInfo amps[O1AUD_VIOLIN_AMP_COUNT];
} O1AudProbeResult;

typedef struct {
    int32_t  rc;                  /* 0 = ADSP booted */
    uint32_t pre_status_a0;       /* LPIS_ACTRL + 0xA0 before boot */
    uint32_t post_status_a0;      /* LPIS_ACTRL + 0xA0 after boot (expect 1 or 2) */
    uint32_t vote_ack_word;       /* VoteMng M1 +0x40 ack word (expect 0) */
    uint32_t poll_ms;             /* Elapsed ms until A0 in {1, 2} */
    uint32_t img_first_word;      /* First u32 of 0x41680000 */
    uint32_t run_first_word;      /* First u32 of 0x47D80000 after copy */
    uint32_t ipc_tx_wr_idx;       /* 0x49280000 + 0x0C */
    uint32_t ipc_rx_wr_idx;       /* 0x49280C20 + 0x0C */
    uint32_t ipc_rx_count;        /* 0x49280C20 + 0x08 */
    uint32_t ipcm_mis;            /* PERI_IPC1_NS MIS(src_chn=2) */
    uint32_t ipcm_ris;            /* PERI_IPC1_NS RIS(src_chn=2) */
} O1AudBootResult;

typedef struct {
    int32_t  rc;                  /* 0 = doorbell ACKed */
    uint32_t tx_ack_ok;           /* 1 if PERI_IPC1_NS tx_mbox=5 acked */
    uint32_t rx_seen;             /* 1 if RX ring count incremented or IPCM RX fired */
    uint32_t tx_count;
    uint32_t rx_count_before;
    uint32_t rx_count_after;
    uint32_t ipcm_rx_words[6];    /* First 6 words from RX mailbox / ring */
    uint32_t lpis_actrl_a0;
} O1AudPingResult;

#endif /* O1AUDIO_VIOLIN_IOCTL_H */
