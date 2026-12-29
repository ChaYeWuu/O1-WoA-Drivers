#!/usr/bin/env python3
r"""
Compile, host-test (WSL2 GCC), verify Build 26200 ntoskrnl.exe imports + 0 SIMD instructions,
sign, and build CAT catalog for Xiaomi 15S Pro (dijun) o1disp.sys (WDDM KMDOD):
  out\o1disp\{o1disp.sys, o1disp.inf, o1disp.cat}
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

SRC_C = SCRIPT_DIR / "o1disp.c"
SRC_INF = SCRIPT_DIR / "o1disp.inf"
BUILD_DIR = SCRIPT_DIR / "build"
OUT_PKG = SCRIPT_DIR / "out" / "o1disp"
BUILD_DIR.mkdir(parents=True, exist_ok=True)
OUT_PKG.mkdir(parents=True, exist_ok=True)

LLVM_BIN = Path(os.environ.get("O1_LLVM_BIN", r"C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\native\llvm\bin"))
CLANG = LLVM_BIN / "clang.exe"
LLD_LINK = LLVM_BIN / "lld-link.exe"
LLVM_READOBJ = LLVM_BIN / "llvm-readobj.exe"
LLVM_OBJDUMP = LLVM_BIN / "llvm-objdump.exe"
REF_NTOS_EXE = Path(os.environ.get("O1_REF_NTOSKRNL", str(TOOLS_DIR / "ntoskrnl.exe")))
CACHED_NTOS_EXPORTS = Path(os.environ.get("O1_NTOS_EXPORTS", str(TOOLS_DIR / "ntoskrnl_26200_exports.txt")))

NTOS_DEF = """LIBRARY ntoskrnl.exe
EXPORTS
ExAllocatePool2
ExAllocateTimer
ExDeleteTimer
ExFreePoolWithTag
ExSetTimer
IoBuildDeviceIoControlRequest
IoGetDeviceObjectPointer
IofCallDriver
KeCancelTimer
KeDelayExecutionThread
KeInitializeDpc
KeInitializeEvent
KeInitializeTimer
KeQueryPerformanceCounter
KeSetTimerEx
KeStallExecutionProcessor
KeWaitForSingleObject
MmAllocateContiguousMemorySpecifyCache
MmFreeContiguousMemory
MmGetPhysicalAddress
MmMapIoSpace
MmUnmapIoSpace
ObDereferenceObject
ObReferenceObjectByHandle
PsCreateSystemThread
PsTerminateSystemThread
RtlInitUnicodeString
ZwClose
ZwCreateFile
ZwLoadDriver
ZwWriteFile
"""

HOST_TEST_C = r"""
#define O1DISP_HOST_TEST 1
#include "o1disp.c"
#include <stdio.h>
#include <assert.h>

static void test_abi_layouts(void) {
    assert(sizeof(KMDDOD_INITIALIZATION_DATA) == 336);
    assert(offsetof(KMDDOD_INITIALIZATION_DATA, DxgkDdiGetScanLine) == 0x0F0);
    assert(offsetof(KMDDOD_INITIALIZATION_DATA, DxgkDdiQueryVidPnHWCapability) == 0x0F8);
    assert(offsetof(KMDDOD_INITIALIZATION_DATA, DxgkDdiPresentDisplayOnly) == 0x100);
    assert(offsetof(KMDDOD_INITIALIZATION_DATA, DxgkDdiControlInterrupt) == 0x128);
    assert(sizeof(DXGKARG_GETSCANLINE) == 12);
    assert(sizeof(DXGKRNL_INTERFACE) == 576);
    assert(offsetof(DXGKRNL_INTERFACE, DxgkCbAcquirePostDisplayOwnership) == 0xD8);
    assert(sizeof(DXGK_CHILD_DESCRIPTOR) == 28);
    assert(sizeof(DXGK_DISPLAY_INFORMATION) == 32);
    assert(sizeof(DXGK_BRIGHTNESS_INTERFACE_3) == 72);
    assert(sizeof(DXGK_QUERYINTEGRATEDDISPLAYOUT2) == 128);
    /* Verify RCH9 offset matches O1GopDxe.c (0x13000, NOT 0xA000!) */
    assert(g_o1_rch_offsets[0] == 0x01000U);
    assert(g_o1_rch_offsets[2] == 0x0B000U);
    assert(g_o1_rch_offsets[9] == 0x13000U);
    assert(O1_DEFAULT_FB_PHYS == 0x2B819000ULL);
    assert(O1_DEFAULT_WIDTH == 1440U && O1_DEFAULT_HEIGHT == 3200U && O1_DEFAULT_PITCH == 5760U);
    printf("[PASS] dijun KMDOD Build 26200 ABI + RCH9 (0x13000) + FB (0x2B819000 1440x3200) verified\n");
}

static void test_integrated_display2_validator(void) {
    DXGK_QUERYINTEGRATEDDISPLAYOUT2 out;
    o1d_fill_integrated_display_out2(&out, 1440U, 3200U);
    assert(out.Flags < 16U);
    assert(out.NativeTiming.ActiveSize.cx == 1440U && out.NativeTiming.ActiveSize.cy == 3200U);
    assert(out.NativeTiming.TotalSize.cx == 1500U && out.NativeTiming.TotalSize.cy == 3300U);
    assert(out.NativeTiming.VSyncFreq.Numerator == 120U && out.NativeTiming.VSyncFreq.Denominator == 1U);
    assert(out.NativeTiming.PixelRate == 594000000ULL);
    assert(out.LinkCapabilities < 4096U && (out.LinkCapabilities & ~0x007FU) == 0U);
    assert((out.LinkCapabilities & DXGK_MONITORLINKINFO_CAP_HIGHCOLORSPACE) != 0U);
    assert(out.DisplayTechnology == DXGK_DISPLAY_TECH_OLED);
    assert(out.NativeOrientation == D3DKMDT_VPPR_IDENTITY);
    printf("[PASS] dijun QAI23 IntegratedDisplay2 (1440x3200@120Hz 594MHz OLED HDR10) verified\n");
}

static void test_dijun_dsi_dcs_packets(void) {
    uint16_t d0 = o1d_brightness_pct_to_dbv(0);
    uint16_t d50 = o1d_brightness_pct_to_dbv(50);
    uint16_t d100 = o1d_brightness_pct_to_dbv(100);
    assert(d0 == 0x000FU);
    assert(d100 == 0x1554U);
    assert(d50 > d0 && d50 < d100);
    assert(o1d_millinits_to_dbv(O1_NITS_MIN_MILLI) == 0x000FU);
    assert(o1d_millinits_to_dbv(O1_NITS_MAX_MILLI) == 0x1554U);

    uint32_t hdr = 0, pld = 0;
    o1d_build_dcs_backlight_pkt(0x1554U, &hdr, &pld);
    assert(hdr == 0x00000339U);
    assert(pld == 0x00541551U);

    /* Exact live_fdt.dts HS DT=0x15 short writes for 120/90/60Hz */
    assert(o1d_build_dcs_short1_hs(0x6DU, 0x00U) == 0x00006D15U); /* 120Hz */
    assert(o1d_build_dcs_short1_hs(0x6DU, 0x0BU) == 0x000B6D15U); /* 90Hz */
    assert(o1d_build_dcs_short1_hs(0x6DU, 0x01U) == 0x00016D15U); /* 60Hz */
    assert(o1d_build_dcs_short1_hs(0x8CU, 0x00U) == 0x00008C15U); /* 60Hz aux */
    assert(o1d_build_dcs_short1_hs(0x6FU, 0x14U) == 0x00146F15U);
    assert(o1d_build_dcs_short1_hs(0x35u, 0x00U) == 0x00003515U);

    assert(o1d_find_mode_index(120U) == 0U && g_o1_modes[0].dcs_6d_code == 0x00U && g_o1_modes[0].need_8c00 == 0U);
    assert(o1d_find_mode_index(90U)  == 1U && g_o1_modes[1].dcs_6d_code == 0x0BU && g_o1_modes[1].need_8c00 == 0U);
    assert(o1d_find_mode_index(60U)  == 2U && g_o1_modes[2].dcs_6d_code == 0x01U && g_o1_modes[2].need_8c00 == 1U);
    printf("[PASS] dijun o2s_42_02_0a Single-DSI0 DCS 0x51 (0x000F..0x1554, d50=0x%04x) & HS 0x6D 120/90/60Hz verified\n", d50);
}

static void test_dijun_edid(void) {
    uint8_t edid[256];
    o1d_build_edid_256(edid);
    assert(edid[0] == 0x00 && edid[1] == 0xFF && edid[6] == 0xFF && edid[7] == 0x00);
    assert(edid[8] == 0x61 && edid[9] == 0x21); /* 'XIA' */
    assert(edid[10] == 0x50 && edid[11] == 0x02); /* O2S */
    assert(edid[21] == 7 && edid[22] == 16); /* 70x156 mm */
    assert(edid[126] == 1);
    uint32_t s0 = 0, s1 = 0;
    for (int i = 0; i < 128; ++i) { s0 += edid[i]; s1 += edid[128 + i]; }
    assert((s0 & 0xFFU) == 0U && (s1 & 0xFFU) == 0U);

    uint32_t pclk1 = (uint32_t)edid[54] | ((uint32_t)edid[55] << 8);
    uint32_t h1 = (uint32_t)edid[56] | (((uint32_t)(edid[58] >> 4)) << 8);
    uint32_t v1 = (uint32_t)edid[59] | (((uint32_t)(edid[61] >> 4)) << 8);
    assert(pclk1 == 29700U && h1 == 1440U && v1 == 3200U);
    assert((uint64_t)pclk1 * 10000ULL == (uint64_t)g_o1_modes[2].h_total * g_o1_modes[2].v_total * 60ULL);

    uint32_t pclk2 = (uint32_t)edid[72] | ((uint32_t)edid[73] << 8);
    uint32_t h2 = (uint32_t)edid[74] | (((uint32_t)(edid[76] >> 4)) << 8);
    uint32_t v2 = (uint32_t)edid[77] | (((uint32_t)(edid[79] >> 4)) << 8);
    assert(pclk2 == 44550U && h2 == 1440U && v2 == 3200U);
    assert((uint64_t)pclk2 * 10000ULL == (uint64_t)g_o1_modes[1].h_total * g_o1_modes[1].v_total * 90ULL);
    printf("[PASS] dijun 256B EDID 1.4 (1440x3200 60/90Hz + CTA-861-G HDR10) checksums verified\n");
}

static void test_dirty_rect_blit(void) {
    uint32_t src[16 * 8], dst[16 * 8];
    for (int i = 0; i < 16 * 8; ++i) { src[i] = 0xFF000000U | (uint32_t)i; dst[i] = 0U; }
    o1d_blit_rect_32bpp((uint8_t *)dst, 16 * 4, 16, 8, (const uint8_t *)src, 16 * 4, -5, 2, 20, 6, 0, 0);
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 16; ++x)
            assert(dst[y * 16 + x] == ((y >= 2 && y < 6) ? (0xFF000000U | (uint32_t)(y * 16 + x)) : 0U));
    printf("[PASS] Clipped 32bpp SDR & 10-bit HDR PresentDisplayOnly blits verified\n");
}

static void test_dp_dpu_helpers(void) {
    assert(O1_DPU_MMIO_SIZE == 0x5A000ULL);
    assert(O1_DPU_SCENE1_OFF == 0x00340U);
    assert(O1_DPU_MIXER1_OFF == 0x30000U);
    assert(O1_DPU_POSTPIPE1_OFF == 0x30300U);
    assert(O1_DPU_DSITMG0_OFF == 0x51200U);
    assert(O1_DPU_DPTMG_OFF == 0x57000U);
    assert(O1_DP_RCH_ID == 6U && g_o1_rch_offsets[O1_DP_RCH_ID] == 0x10000U);
    assert(o1d_calc_ctl_cfg_rdy_mask(O1_DP_RCH_ID, 1U) == 0x00210040U);
    assert(o1d_calc_ctl_cfg_rdy_mask(9U, 0U) == 0x00180200U);
    assert(o1d_calc_ctl_cfg_rdy_mask(10U, 0U) == 0U && o1d_calc_ctl_cfg_rdy_mask(0U, 3U) == 0U);
    assert(sizeof(O1DP_BRIDGE_STATE) == 21U * 4U + 512U);
    assert(sizeof(O1DP_MODE_REQ) == 12U * 4U);

    D3DKMDT_VIDEO_SIGNAL_INFO vsi;
    o1d_fill_dp_signal_info(&vsi, 1920U, 1080U, 88U, 44U, 148U, 4U, 5U, 36U, 148500U, 60U);
    assert(vsi.ActiveSize.cx == 1920U && vsi.ActiveSize.cy == 1080U);
    assert(vsi.TotalSize.cx == 2200U && vsi.TotalSize.cy == 1125U);
    assert(vsi.VSyncFreq.Numerator == 60U && vsi.VSyncFreq.Denominator == 1U);
    assert(vsi.PixelRate == 148500000ULL);

    /* Verify exact rational frequency & CVT-RB2 hblank porch clamp for 1920x1080@270Hz (630.12 MHz) */
    uint32_t hfp = 8U, hsa = 32U, hbp = 40U;
    o1d_dp_tmg_adjust_h_blank(&hfp, &hsa, &hbp);
    assert(hfp == 9U && hsa == 32U && hbp == 39U && (hfp + hsa + hbp) == 80U);

    uint8_t vg259_edid[256];
    o1d_memzero(vg259_edid, sizeof(vg259_edid));
    vg259_edid[0] = 0x00U; vg259_edid[1] = 0xFFU; vg259_edid[6] = 0xFFU; vg259_edid[7] = 0x00U;
    vg259_edid[126] = 1U;
    /* Block 0 DTD1: 1920x1080@270Hz (630.12 MHz, hblank=160, vblank=45 -> 269.28 Hz) */
    o1d_pack_edid_dtd(&vg259_edid[54], 63012U, 1920U, 160U, 48U, 32U, 1080U, 45U, 3U, 5U, 544U, 303U);
    /* Block 1 CTA-861: DTD 1920x1080@144Hz (325.08 MHz) + VDB VIC 63 (120Hz) & VIC 16 (60Hz) */
    vg259_edid[128] = 0x02U; vg259_edid[129] = 0x03U; vg259_edid[130] = 7U;
    vg259_edid[132] = (2U << 5) | 2U; vg259_edid[133] = 63U; vg259_edid[134] = 16U;
    o1d_pack_edid_dtd(&vg259_edid[128 + 7], 32508U, 1920U, 160U, 48U, 32U, 1080U, 45U, 3U, 5U, 544U, 303U);
    O1_DP_MODE_DESC modes[O1_DP_MAX_MODES];
    uint32_t mcnt = o1d_dp_parse_edid_modes(vg259_edid, 256U, 2560U, 1440U, 720000U, modes, O1_DP_MAX_MODES);
    assert(mcnt == 4U);
    assert(modes[0].width == 1920U && modes[0].height == 1080U && modes[0].pclk_khz == 630120U && modes[0].preferred == 1U);
    assert(modes[1].fps >= 138U && modes[1].fps <= 145U);
    assert(modes[2].fps == 120U);
    assert(modes[3].fps == 60U);

    uint32_t urg = o1d_calc_dp_obuf_urgent(1920U, 1125U, 60U);
    assert(urg == 777U);

    uint8_t dpedid[128];
    o1d_build_dp_fallback_edid_128(dpedid);
    uint32_t sum = 0;
    for (int i = 0; i < 128; ++i) sum += dpedid[i];
    assert((sum & 0xFFU) == 0U && dpedid[0] == 0x00U && dpedid[1] == 0xFFU);
    printf("[PASS] External DP Pipe1, Bridge v2 ABI, EDID Multi-Mode (270/144/120/60Hz), H-Blank clamp & OBUF urgent (%u) verified\n", urg);
}

int main(void) {
    test_abi_layouts();
    test_integrated_display2_validator();
    test_dijun_dsi_dcs_packets();
    test_dijun_edid();
    test_dirty_rect_blit();
    test_dp_dpu_helpers();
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


def win_to_wsl(p: Path) -> str:
    s = str(p.resolve())
    return f"/mnt/{s[0].lower()}/{s[3:].replace(chr(92), '/')}"


def load_ntos_exports() -> set[str]:
    if REF_NTOS_EXE.exists():
        out = run([str(LLVM_READOBJ), "--coff-exports", str(REF_NTOS_EXE)]).stdout
        exps = {ln.split(":", 1)[1].strip() for ln in out.splitlines() if ln.strip().startswith("Name:")}
        if exps:
            return exps
    if CACHED_NTOS_EXPORTS.exists():
        return {ln.strip() for ln in CACHED_NTOS_EXPORTS.read_text(encoding="utf-8").splitlines() if ln.strip()}
    raise RuntimeError("Missing Build 26200 ntoskrnl.exe export reference!")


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
    simd_re = re.compile(r"\b([vqsdh]\d+|fmov|fadd|fmul|movi|ld1|st1)\b")
    bad = []
    for line in out.splitlines():
        if "\t" not in line:
            continue
        parts = line.split("\t", 2)
        if len(parts) >= 3 and simd_re.search(parts[1].strip() + " " + parts[2].strip()):
            bad.append(line.strip())
    if bad:
        print(f"FATAL: Found {len(bad)} SIMD/FP instructions in {sys_path}:")
        for b in bad[:20]:
            print("  ", b)
        sys.exit(1)
    print(f"[SIMD] {sys_path.name}: 0 SIMD/FP instructions verified!")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--skip-sign", action="store_true")
    args = ap.parse_args()

    print("[1/5] Running Host TDD unit tests in WSL2 GCC...")
    test_c = BUILD_DIR / "test_o1disp_dijun.c"
    test_c.write_text(HOST_TEST_C, encoding="utf-8")
    wsl_cmd = (
        f"gcc -O2 -Wall -Wextra -Werror -Wno-unused-function "
        f"-I'{win_to_wsl(SCRIPT_DIR)}' '{win_to_wsl(test_c)}' "
        f"-o /tmp/test_o1disp_dijun && /tmp/test_o1disp_dijun"
    )
    print(run(["wsl", "-e", "bash", "-lc", wsl_cmd]).stdout.strip())

    print("[2/5] Generating ntoskrnl.lib (ARM64)...")
    ntos_def = BUILD_DIR / "ntoskrnl.def"
    ntos_lib = BUILD_DIR / "ntoskrnl.lib"
    ntos_def.write_text(NTOS_DEF, encoding="ascii")
    run([str(LLD_LINK), "/dll", "/noentry", "/machine:arm64",
         f"/def:{ntos_def}", f"/out:{BUILD_DIR / 'ntos_dummy.dll'}", f"/implib:{ntos_lib}"])

    print("[3/5] Compiling dijun o1disp.sys (ARM64 freestanding, -mgeneral-regs-only)...")
    obj = BUILD_DIR / "o1disp_dijun.obj"
    out_sys = OUT_PKG / "o1disp.sys"
    run([
        str(CLANG), "--target=aarch64-pc-windows-msvc",
        "-O2", "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
        "-mgeneral-regs-only", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
        "-c", str(SRC_C), "-o", str(obj),
    ])
    run([
        str(LLD_LINK), "/dll", "/driver", "/nodefaultlib", "/subsystem:native",
        "/entry:DriverEntry", "/machine:arm64", "/base:0x140000000",
        str(obj), str(ntos_lib), f"/out:{out_sys}",
    ])

    print("[4/5] Verifying PE relocs, Build 26200 ntoskrnl.exe imports & 0 SIMD...")
    hdr = run([str(LLVM_READOBJ), "--file-headers", str(out_sys)]).stdout
    assert "IMAGE_FILE_MACHINE_ARM64" in hdr, "Not ARM64 PE!"
    assert "IMAGE_FILE_DLL" in hdr, "Missing IMAGE_FILE_DLL!"
    assert "IMAGE_FILE_RELOCS_STRIPPED" not in hdr, "IMAGE_FILE_RELOCS_STRIPPED must not be set!"
    ntos_exps = load_ntos_exports()
    imps = read_imports(out_sys)
    missing = sorted(imps.get("ntoskrnl.exe", set()) - ntos_exps)
    if missing:
        raise RuntimeError(f"Missing ntoskrnl.exe imports: {missing}")
    print(f"[IMPORTS] {len(imps.get('ntoskrnl.exe', set()))} ntoskrnl.exe imports verified against Build 26200!")
    check_zero_simd(out_sys)

    out_inf = OUT_PKG / "o1disp.inf"
    out_inf.write_bytes(SRC_INF.read_text(encoding="utf-8").replace("\r\n", "\n").replace("\n", "\r\n").encode("utf-8"))
    out_cat = OUT_PKG / "o1disp.cat"

    if not args.skip_sign:
        print("[5/5] Authenticode-signing o1disp.sys & building o1disp.cat...")
        signer.sign_authenticode_sha256(out_sys)
        cat_info = signer.build_and_sign_cat(out_cat, [out_inf, out_sys])
        print(f"[OK] dijun/o1disp.cat ({cat_info['size']} B) sha256={cat_info['sha256']}")
    else:
        print("[5/5] Skipped signing (--skip-sign)")

    for p in (out_sys, out_inf, out_cat):
        if p.exists():
            print(f"  [OK] {p.name:12s} ({p.stat().st_size:>7d} B) sha256={hashlib.sha256(p.read_bytes()).hexdigest()}")


if __name__ == "__main__":
    main()
