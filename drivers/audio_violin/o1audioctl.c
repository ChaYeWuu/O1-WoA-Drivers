/*
 * o1audioctl.c — Zero-CRT ARM64 CLI for Xiaomi Pad 7S Pro (violin) Audio Bringup
 * Usage: o1audioctl.exe [probe | boot | ping | mute | log]
 */

#include <stdint.h>
#include "o1audio_violin_ioctl.h"

typedef void    *HANDLE;
typedef uint32_t DWORD;
typedef int32_t  BOOL;
typedef uint16_t WCHAR;

#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define STD_OUTPUT_HANDLE    ((DWORD)-11)
#define GENERIC_READ         0x80000000u
#define GENERIC_WRITE        0x40000000u
#define FILE_SHARE_READ      0x00000001u
#define FILE_SHARE_WRITE     0x00000002u
#define OPEN_EXISTING        3u

__declspec(dllimport) HANDLE  GetStdHandle(DWORD);
__declspec(dllimport) BOOL    WriteFile(HANDLE, const void *, DWORD, DWORD *, void *);
__declspec(dllimport) HANDLE  CreateFileW(const WCHAR *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
__declspec(dllimport) BOOL    DeviceIoControl(HANDLE, DWORD, void *, DWORD, void *, DWORD, DWORD *, void *);
__declspec(dllimport) BOOL    CloseHandle(HANDLE);
__declspec(dllimport) DWORD   GetLastError(void);
__declspec(dllimport) WCHAR  *GetCommandLineW(void);
__declspec(dllimport) void    ExitProcess(DWORD);

static HANDLE g_out;

static void pstr(const char *s) {
    DWORD n = 0;
    while (s[n]) n++;
    if (n) { DWORD w = 0; WriteFile(g_out, s, n, &w, (void *)0); }
}

static void phex(uint32_t v) {
    static const char hx[] = "0123456789ABCDEF";
    char b[11];
    b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 8; ++i) b[2 + i] = hx[(v >> ((7 - i) * 4)) & 0xFu];
    b[10] = 0;
    pstr(b);
}

static void pdec(int32_t v) {
    char b[16];
    int p = 0;
    uint32_t u = (v < 0) ? (uint32_t)(-v) : (uint32_t)v;
    if (v < 0) pstr("-");
    if (u == 0u) { pstr("0"); return; }
    while (u) { b[p++] = (char)('0' + (u % 10u)); u /= 10u; }
    while (p > 0) { char c[2] = { b[--p], 0 }; pstr(c); }
}

static int w_contains(const WCHAR *hay, const char *needle) {
    for (int i = 0; hay[i]; ++i) {
        int j = 0;
        while (needle[j]) {
            WCHAR c = hay[i + j];
            if (c >= 'A' && c <= 'Z') c = (WCHAR)(c + 32);
            if (c != (WCHAR)needle[j]) break;
            j++;
        }
        if (!needle[j]) return 1;
    }
    return 0;
}

void mainCRTStartup(void) {
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    WCHAR *cmd = GetCommandLineW();

    HANDLE h = CreateFileW(O1AUD_DEVICE_PATH_W, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, (void *)0,
                           OPEN_EXISTING, 0u, (HANDLE)0);
    if (h == INVALID_HANDLE_VALUE) {
        pstr("ERROR: Cannot open \\\\.\\O1AudioViolin (err=");
        pdec((int32_t)GetLastError());
        pstr(")\r\n");
        ExitProcess(1u);
    }

    DWORD ret = 0;
    if (w_contains(cmd, "boot")) {
        O1AudBootResult r;
        if (!DeviceIoControl(h, IOCTL_O1AUD_ADSP_BOOT, (void *)0, 0, &r, sizeof(r), &ret, (void *)0)) {
            pstr("IOCTL_O1AUD_ADSP_BOOT failed err="); pdec((int32_t)GetLastError()); pstr("\r\n");
        } else {
            pstr("=== ADSP BOOT ===\r\n");
            pstr("rc="); pdec(r.rc);
            pstr(" pre_a0="); phex(r.pre_status_a0);
            pstr(" post_a0="); phex(r.post_status_a0);
            pstr(" vote_ack="); phex(r.vote_ack_word);
            pstr(" poll_ms="); pdec((int32_t)r.poll_ms); pstr("\r\n");
            pstr("img0="); phex(r.img_first_word);
            pstr(" run0="); phex(r.run_first_word);
            pstr(" tx_wr="); pdec((int32_t)r.ipc_tx_wr_idx);
            pstr(" rx_wr="); pdec((int32_t)r.ipc_rx_wr_idx);
            pstr(" rx_cnt="); pdec((int32_t)r.ipc_rx_count); pstr("\r\n");
            pstr("ipcm_mis="); phex(r.ipcm_mis);
            pstr(" ipcm_ris="); phex(r.ipcm_ris); pstr("\r\n");
        }
    } else if (w_contains(cmd, "ping")) {
        O1AudPingResult r;
        if (!DeviceIoControl(h, IOCTL_O1AUD_ADSP_PING, (void *)0, 0, &r, sizeof(r), &ret, (void *)0)) {
            pstr("IOCTL_O1AUD_ADSP_PING failed err="); pdec((int32_t)GetLastError()); pstr("\r\n");
        } else {
            pstr("=== ADSP PING ===\r\n");
            pstr("rc="); pdec(r.rc);
            pstr(" tx_ack="); pdec((int32_t)r.tx_ack_ok);
            pstr(" rx_seen="); pdec((int32_t)r.rx_seen);
            pstr(" tx_cnt="); pdec((int32_t)r.tx_count);
            pstr(" rx_cnt="); pdec((int32_t)r.rx_count_before); pstr("->"); pdec((int32_t)r.rx_count_after);
            pstr(" a0="); phex(r.lpis_actrl_a0); pstr("\r\n");
            pstr("rx_dat:");
            for (int i = 0; i < 6; ++i) { pstr(" "); phex(r.ipcm_rx_words[i]); }
            pstr("\r\n");
        }
    } else if (w_contains(cmd, "tone")) {
        O1AudToneResult r;
        pstr("Playing safe 440Hz tone (-18 dB, 1.5s) on 6x CS35L43...\r\n");
        if (!DeviceIoControl(h, IOCTL_O1AUD_PLAY_TONE, (void *)0, 0, &r, sizeof(r), &ret, (void *)0)) {
            pstr("IOCTL_O1AUD_PLAY_TONE failed err="); pdec((int32_t)GetLastError()); pstr("\r\n");
        } else {
            pstr("=== TONE RESULT ===\r\n");
            pstr("rc="); pdec(r.rc);
            pstr(" ring_pa="); phex(r.ring_pa);
            pstr(" ack(up/st/sp)="); pdec((int32_t)r.startup_ack); pstr("/");
            pdec((int32_t)r.start_ack); pstr("/"); pdec((int32_t)r.stop_ack); pstr("\r\n");
            pstr("amps_en="); pdec((int32_t)r.amps_enabled); pstr("/6");
            pstr(" periods="); pdec((int32_t)r.periods_pushed);
            pstr(" rx="); pdec((int32_t)r.rx_count_before); pstr("->"); pdec((int32_t)r.rx_count_after);
            pstr(" fault="); phex(r.fault_abort); pstr("\r\n");
            pstr("hdr:");
            for (int i = 0; i < 8; ++i) { pstr(" "); phex(r.hdr_words[i]); }
            pstr("\r\nrx_dat:");
            for (int i = 0; i < 4; ++i) { pstr(" "); phex(r.rx_last_words[i]); }
            pstr("\r\namp_irq:");
            for (uint32_t i = 0; i < O1AUD_VIOLIN_AMP_COUNT; ++i) { pstr(" "); phex(r.amp_irq_after[i]); }
            pstr("\r\n");
        }
    } else if (w_contains(cmd, "mute")) {
        DeviceIoControl(h, IOCTL_O1AUD_MUTE_ALL, (void *)0, 0, (void *)0, 0, &ret, (void *)0);
        pstr("All 6x CS35L43 muted.\r\n");
    } else if (w_contains(cmd, "log")) {
        static char buf[8192];
        if (DeviceIoControl(h, IOCTL_O1AUD_GET_LOG, (void *)0, 0, buf, sizeof(buf), &ret, (void *)0)) {
            pstr(buf);
        }
    } else {
        O1AudProbeResult r;
        if (!DeviceIoControl(h, IOCTL_O1AUD_PROBE, (void *)0, 0, &r, sizeof(r), &ret, (void *)0)) {
            pstr("IOCTL_O1AUD_PROBE failed err="); pdec((int32_t)GetLastError()); pstr("\r\n");
        } else {
            pstr("=== VIOLIN AUDIO PROBE ===\r\n");
            pstr("ADSP_IMG[0..3]: ");
            for (int i = 0; i < 4; ++i) { phex(r.adsp_img_words[i]); pstr(" "); }
            pstr("nz_4k="); pdec((int32_t)r.adsp_img_nonzero); pstr("\r\n");
            pstr("LPIS_ACTRL a0="); phex(r.lpis_actrl_a0);
            pstr(" b0="); phex(r.lpis_actrl_b0); pstr("\r\n");
            pstr("mldo8 rc="); pdec(r.mldo8_rc);
            pstr(" regs="); phex(r.mldo8_regs); pstr("\r\n");
            pstr("I2C0 clk="); pdec((int32_t)r.i2c0_clk_ok);
            pstr(" comp="); phex(r.i2c0_comp_type);
            pstr(" | I2C1 clk="); pdec((int32_t)r.i2c1_clk_ok);
            pstr(" comp="); phex(r.i2c1_comp_type); pstr("\r\n");
            pstr("Amps found: "); pdec((int32_t)r.amps_found); pstr("/6\r\n");
            for (uint32_t i = 0; i < O1AUD_VIOLIN_AMP_COUNT; ++i) {
                pstr("  "); pstr(r.amps[i].name);
                pstr(" (I2C"); pdec(r.amps[i].bus);
                pstr(" "); phex(r.amps[i].addr7);
                pstr("): ok="); pdec(r.amps[i].ok);
                pstr(" DEVID="); phex(r.amps[i].devid);
                pstr(" REV4="); phex(r.amps[i].revid4);
                pstr(" REV8="); phex(r.amps[i].revid8);
                pstr(" IRQ="); phex(r.amps[i].irq_status);
                pstr("\r\n");
            }
        }
    }

    CloseHandle(h);
    ExitProcess(0u);
}
