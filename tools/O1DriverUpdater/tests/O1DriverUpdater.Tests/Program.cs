using System.IO.Compression;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using O1DriverUpdater.Core;

int passed = 0;
int failed = 0;

void Assert(bool cond, string msg)
{
    if (!cond) throw new Exception("Assertion failed: " + msg);
}

void RunTest(string name, Action test)
{
    try
    {
        test();
        Console.WriteLine($"[PASS] {name}");
        passed++;
    }
    catch (Exception ex)
    {
        Console.WriteLine($"[FAIL] {name}: {ex}");
        failed++;
    }
}

async Task RunTestAsync(string name, Func<Task> test)
{
    try
    {
        await test();
        Console.WriteLine($"[PASS] {name}");
        passed++;
    }
    catch (Exception ex)
    {
        Console.WriteLine($"[FAIL] {name}: {ex}");
        failed++;
    }
}

string MakeTempDir(string prefix)
{
    var p = Path.Combine(Path.GetTempPath(), $"o1upd_test_{prefix}_{Guid.NewGuid():N}");
    Directory.CreateDirectory(p);
    return p;
}

string BuildSyntheticZip(string outZip, Dictionary<string, byte[]> files, bool corruptHash = false)
{
    var sums = new List<string>();
    using (var z = ZipFile.Open(outZip, ZipArchiveMode.Create))
    {
        foreach (var (rel, data) in files.OrderBy(kv => kv.Key, StringComparer.Ordinal))
        {
            var e = z.CreateEntry(rel);
            using var s = e.Open();
            s.Write(data, 0, data.Length);
            var h = Convert.ToHexString(SHA256.HashData(data)).ToLowerInvariant();
            if (corruptHash && rel == "manifest.json")
                h = new string('0', 64);
            sums.Add($"{h}  {rel}");
        }
        var sumEntry = z.CreateEntry("SHA256SUMS.txt");
        using var ss = sumEntry.Open();
        var sumBytes = Encoding.UTF8.GetBytes(string.Join("\n", sums) + "\n");
        ss.Write(sumBytes, 0, sumBytes.Length);
    }
    return outZip;
}

// ---------------------------------------------------------------- Test 1: Device auto-detection
RunTest("DeviceDetector_SMBIOS_And_ACPI", () =>
{
    Assert(DeviceDetector.MatchDeviceFromSmbios("Xiaomi Pad 7 Ultra 25032RP42C jinghu").Device == "jinghu", "jinghu smbios");
    Assert(DeviceDetector.MatchDeviceFromSmbios("Xiaomi 15S Pro 25042PN24C").Device == "dijun", "dijun smbios");
    Assert(DeviceDetector.MatchDeviceFromSmbios("O81A PAD 25053RP5CC").Device == "violin", "violin smbios");
    Assert(DeviceDetector.MatchDeviceFromAcpiSubkeys(["XRNG6639", "XRNG9916"]).Device == "jinghu", "jinghu acpi");
    Assert(DeviceDetector.MatchDeviceFromAcpiSubkeys(["XRNG3910"]).Device == "dijun", "dijun acpi");
    Assert(DeviceDetector.MatchDeviceFromAcpiSubkeys(["XRNG3653"]).Device == "violin", "violin acpi");
});

// ---------------------------------------------------------------- Test 2: Mirror URL helper
RunTest("GitHubReleaseClient_MirrorPrefix", () =>
{
    string url = "https://github.com/ayyy7128/O1-WoA-Drivers/releases/download/v0.2.0/O1-WoA-DriverPack-O1-v0.2.0.zip";
    Assert(GitHubReleaseClient.ApplyMirrorPrefix(url, "") == url, "direct");
    Assert(GitHubReleaseClient.ApplyMirrorPrefix(url, "https://gh-proxy.com") == "https://gh-proxy.com/" + url, "mirror slash");
});

// ---------------------------------------------------------------- Test 3: Redline 6 (storufs.sys forbidden)
RunTest("SafetyGuard_Blocks_Storufs_In_Pack", () =>
{
    var tmp = MakeTempDir("storufs");
    try
    {
        var man = new
        {
            schema = "o1_woa_driverpack_v1",
            device = "jinghu",
            version = "9.9.9",
            drivers = Array.Empty<object>(),
            files = new[] { new { src = "files/storufs.sys", dest = "Windows/System32/drivers/storufs.sys", @class = "boot_critical" } }
        };
        var zip = BuildSyntheticZip(Path.Combine(tmp, "bad.zip"), new()
        {
            ["manifest.json"] = Encoding.UTF8.GetBytes(JsonSerializer.Serialize(man)),
            ["files/storufs.sys"] = new byte[] { 1, 2, 3, 4 }
        });
        bool threw = false;
        try { DriverPackLoader.LoadAndVerify(zip, "jinghu"); }
        catch (SafetyViolationException ex) when (ex.Message.Contains("红线 6")) { threw = true; }
        Assert(threw, "Expected SafetyViolationException for storufs.sys");
    }
    finally { Directory.Delete(tmp, true); }
});

// ---------------------------------------------------------------- Test 4: Tampered SHA256SUMS rejected
RunTest("DriverPackLoader_Rejects_Corrupted_SHA256", () =>
{
    var tmp = MakeTempDir("sha");
    try
    {
        var man = new
        {
            schema = "o1_woa_driverpack_v1",
            device = "jinghu",
            version = "1.0.0",
            drivers = Array.Empty<object>(),
            files = new[] { new { src = "files/o1dpu.sys", dest = "Windows/System32/drivers/o1dpu.sys", @class = "boot_critical" } }
        };
        var zip = BuildSyntheticZip(Path.Combine(tmp, "tamper.zip"), new()
        {
            ["manifest.json"] = Encoding.UTF8.GetBytes(JsonSerializer.Serialize(man)),
            ["files/o1dpu.sys"] = new byte[] { 9, 8, 7 }
        }, corruptHash: true);
        bool threw = false;
        try { DriverPackLoader.LoadAndVerify(zip, "jinghu"); }
        catch (PackageValidationException ex) when (ex.Message.Contains("SHA-256")) { threw = true; }
        Assert(threw, "Expected PackageValidationException for corrupted SHA256");
    }
    finally { Directory.Delete(tmp, true); }
});

// ---------------------------------------------------------------- Test 5: Device mismatch blocked
RunTest("DriverPackLoader_Blocks_Device_Mismatch", () =>
{
    var tmp = MakeTempDir("devmis");
    try
    {
        var man = new
        {
            schema = "o1_woa_driverpack_v1",
            device = "dijun",
            version = "1.0.0",
            drivers = Array.Empty<object>(),
            files = new[] { new { src = "files/o1dpu.sys", dest = "Windows/System32/drivers/o1dpu.sys", @class = "boot_critical" } }
        };
        var zip = BuildSyntheticZip(Path.Combine(tmp, "dijun.zip"), new()
        {
            ["manifest.json"] = Encoding.UTF8.GetBytes(JsonSerializer.Serialize(man)),
            ["files/o1dpu.sys"] = new byte[] { 1, 2 }
        });
        bool threw = false;
        try { DriverPackLoader.LoadAndVerify(zip, "jinghu"); }
        catch (SafetyViolationException ex) when (ex.Message.Contains("不匹配")) { threw = true; }
        Assert(threw, "Expected SafetyViolationException for device mismatch");
    }
    finally { Directory.Delete(tmp, true); }
});

// ---------------------------------------------------------------- Test 6: INF parsing, versions & firmware staging
RunTest("InfParser_Version_HwId_And_Firmware_Staging", () =>
{
    var tmp = MakeTempDir("inf");
    try
    {
        var drvDir = Path.Combine(tmp, "o1pogo");
        var fwDir = Path.Combine(tmp, "sys32_drivers");
        Directory.CreateDirectory(drvDir);
        Directory.CreateDirectory(fwDir);

        string inf = """
            [Version]
            Signature="$WINDOWS NT$"
            Provider=%O1%
            DriverVer=12/26/2026,1.0.0.8

            [Models.NTARM64]
            %Dev%=Inst, ACPI\XRNG8030

            [SourceDisksFiles]
            o1pogo.sys=1
            o1pogo_fw.bin=1
            missing_opt.bin=1

            [Inst.CopyFiles]
            o1pogo.sys
            o1pogo_fw.bin
            missing_opt.bin

            [Strings]
            O1="XRING O1 Community"
            """;
        var infPath = Path.Combine(drvDir, "o1pogo.inf");
        File.WriteAllText(infPath, inf, new UnicodeEncoding(false, true));
        File.WriteAllBytes(Path.Combine(drvDir, "o1pogo.sys"), new byte[] { 1 });
        File.WriteAllBytes(Path.Combine(fwDir, "o1pogo_fw.bin"), new byte[] { 2, 3, 4 });

        var meta = InfParser.ParseText(inf);
        Assert(meta.DriverVersion == "1.0.0.8", "DriverVer parse");
        Assert(meta.Provider == "XRING O1 Community", "Provider resolve");
        Assert(meta.HardwareIds.Contains(@"ACPI\XRNG8030"), "HWID parse");
        Assert(InfParser.CompareVersions("1.0.3.9", "1.0.2.10") > 0, "ver >");
        Assert(InfParser.CompareVersions("1.0.0.8", "2.5.0.3") < 0, "ver <");

        var st = InfParser.StageExternalFirmware(infPath, [fwDir]);
        Assert(st.StagedFromLocal.Contains("o1pogo_fw.bin"), "copied existing local fw");
        Assert(File.Exists(Path.Combine(drvDir, "o1pogo_fw.bin")), "fw present beside inf");
        Assert(st.SkippedMissingBins.Contains("missing_opt.bin"), "missing bin flagged");
        var patchedInf = InfParser.ReadInfText(infPath).Text;
        Assert(patchedInf.Contains("; [o1updater skipped missing external fw] missing_opt.bin=1"), "missing bin commented in SDF");
        Assert(patchedInf.Contains("; [o1updater skipped missing external fw] missing_opt.bin"), "missing bin commented in CopyFiles");
        Assert(!patchedInf.Contains("skipped missing external fw] o1pogo_fw.bin"), "staged bin kept intact");
    }
    finally { Directory.Delete(tmp, true); }
});

// ---------------------------------------------------------------- Test 7: Safe online registry filter
RunTest("DriverInstaller_Filters_Unsafe_Offline_Registry_Sections", () =>
{
    string sysReg = """
        Windows Registry Editor Version 5.00

        [HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\o1dpu]
        "Start"=dword:00000000

        [HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\storufs]
        "Start"=dword:00000000

        [HKEY_LOCAL_MACHINE\SYSTEM\DriverDatabase\DriverPackages\storufs.inf_arm64_18a72f47f9ca6027]
        "StatusFlags"=dword:00001112

        [HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows\CurrentVersion\OOBE]
        "BypassNRO"=dword:00000001

        [HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows\CurrentVersion\Run]
        "O1BtnSlide"="C:\\Windows\\System32\\o1btnslide.exe"
        """;
    string filtered = DriverInstaller.FilterSafeOnlineRegContent(sysReg);
    Assert(filtered.Contains(@"Services\o1dpu"), "keeps o1dpu");
    Assert(filtered.Contains(@"CurrentVersion\Run"), "keeps Run\\O1BtnSlide");
    Assert(!filtered.Contains("storufs"), "strips storufs");
    Assert(!filtered.Contains("DriverDatabase"), "strips DriverDatabase");
    Assert(!filtered.Contains("OOBE"), "strips OOBE");
});

// ---------------------------------------------------------------- Test 8: Real v0.2.0 driver pack validation across all 3 devices
string RealV020Pack = Environment.GetEnvironmentVariable("O1_REAL_PACK_ZIP") ?? "";
if (!string.IsNullOrWhiteSpace(RealV020Pack) && File.Exists(RealV020Pack))
{
    RunTest("RealV020Pack_Validates_All_Three_Devices", () =>
    {
        var jh = DriverPackLoader.LoadAndVerify(RealV020Pack, "jinghu");
        Assert(jh.IsUniversalPack && jh.Manifest.Version == "0.2.0", "jinghu meta");
        Assert(jh.Drivers.Any(d => d.InfRelativePath.Contains("o1audio_jinghu")), "jinghu has o1audio");
        Assert(jh.Drivers.Any(d => d.InfRelativePath.Contains("o1disp_jinghu")), "jinghu has o1disp");
        Assert(jh.Drivers.Any(d => d.InfRelativePath.Contains("o1pogo_violin")), "jinghu has o1pogo");
        Assert(!jh.Drivers.Any(d => d.InfRelativePath.Contains("o1touch_dijun")), "jinghu excludes dijun touch");
        Assert(jh.HasO1Dpu && jh.HasGpuRuntime && jh.HasO1BtnSlide, "jinghu core flags");

        var dj = DriverPackLoader.LoadAndVerify(RealV020Pack, "dijun");
        Assert(dj.Drivers.Any(d => d.InfRelativePath.Contains("o1touch_dijun")), "dijun has touch");
        Assert(!dj.Drivers.Any(d => d.InfRelativePath.Contains("o1audio_jinghu")), "dijun excludes jinghu audio");
        Assert(!dj.Drivers.Any(d => d.InfRelativePath.Contains("o1pogo_violin")), "dijun excludes pogo");

        var vl = DriverPackLoader.LoadAndVerify(RealV020Pack, "violin");
        Assert(vl.Drivers.Any(d => d.InfRelativePath.Contains("o1touch_violin")), "violin has touch");
        Assert(vl.Drivers.Any(d => d.InfRelativePath.Contains("o1disp_violin")), "violin has disp");
        Assert(vl.Drivers.Any(d => d.InfRelativePath.Contains("o1pogo_violin")), "violin has pogo");
        Assert(!vl.HasO1BtnSlide, "violin has no o1btnslide");
    });

    // ---------------------------------------------------------------- Test 9: Full sandboxed install with real v0.2.0 pack
    await RunTestAsync("DriverInstaller_EndToEnd_Sandbox_With_Real_V020_Pack", async () =>
    {
        var tmp = MakeTempDir("e2e");
        try
        {
            var paths = new InstallerPaths
            {
                WindowsDir = Path.Combine(tmp, "Windows"),
                O1DriversPackDir = Path.Combine(tmp, "O1DriversPack"),
                ProgramDataDir = Path.Combine(tmp, "ProgramData"),
                EspOverrideRoot = Path.Combine(tmp, "ESP")
            };
            Directory.CreateDirectory(Path.Combine(paths.System32Dir, "drivers"));
            Directory.CreateDirectory(paths.SysWow64Dir);
            Directory.CreateDirectory(Path.Combine(paths.O1DriversPackDir, "o1audio_fw"));

            // 预置 15 个 Halo 音频固件在 O1DriversPack\o1audio_fw 测试自动同步
            foreach (var fw in AppConstants.AudioHaloFirmwareFiles)
                File.WriteAllBytes(Path.Combine(paths.O1DriversPackDir, "o1audio_fw", fw), new byte[] { 0xAA, 0xBB });

            // 模拟本机已装实验版 o1disp 2.5.0.3（应触发降级清理 oem12.inf）
            var mockInstalled = new List<InstalledDriverRecord>
            {
                new() { OemInfName = "oem12.inf", Version = "2.5.0.3", HardwareIds = [@"ACPI\XRNGD001"] },
                new() { OemInfName = "oem15.inf", Version = "1.0.2.4", HardwareIds = [@"ACPI\XRNG6639"] }
            };

            var pack = DriverPackLoader.LoadAndVerify(RealV020Pack, "jinghu", mockInstalled, paths.FirmwareSearchDirs);
            var dispPlan = pack.Drivers.First(d => d.InfRelativePath.Contains("o1disp_jinghu"));
            Assert(dispPlan.IsDowngrade && dispPlan.StatusBadge == "需清理降级", "o1disp downgrade detected");
            var wifiPlan = pack.Drivers.First(d => d.InfRelativePath.Contains("o1wifi"));
            Assert(wifiPlan.StatusBadge == "可升级", "o1wifi upgrade detected");

            var runner = new FakeCommandRunner();
            var installer = new DriverInstaller(runner, paths);
            var opts = new InstallOptions
            {
                SelectedDriverKeys = pack.Drivers.Select(d => d.Key).ToHashSet(StringComparer.OrdinalIgnoreCase),
                UpdateCoreFiles = true,
                UpdateGpuRuntime = true,
                ApplySafeRegistry = true,
                SyncToO1DriversPack = true,
                ReleaseTag = "v0.2.0"
            };

            var summary = await installer.InstallAsync(pack, opts);
            Assert(summary.Success, "install succeeded");
            Assert(summary.FailedCount == 0, "zero failures");
            Assert(File.Exists(Path.Combine(paths.System32Dir, "drivers", "o1dpu.sys")), "o1dpu deployed");
            Assert(!File.Exists(Path.Combine(paths.System32Dir, "drivers", "storufs.sys")), "storufs never touched");
            Assert(File.Exists(Path.Combine(paths.System32Dir, "o1btnslide.exe")), "o1btnslide deployed");
            Assert(File.Exists(Path.Combine(paths.System32Dir, "vulkan_panfrost.dll")), "gpu runtime sys32 deployed");
            Assert(File.Exists(Path.Combine(paths.SysWow64Dir, "vulkan_panfrost_x86.dll")), "gpu runtime wow64 deployed");
            Assert(File.Exists(Path.Combine(paths.WindowsDir, "O1Drivers", "o1audio", "fw", "crus_calr.bin")), "audio halo fw synced");
            Assert(File.Exists(Path.Combine(paths.O1DriversPackDir, "updater_state.json")), "state saved");
            Assert(File.Exists(summary.LogFilePath), "log saved");
            Assert(runner.Calls.Any(c => c.Contains("certutil") && c.Contains("ROOT")), "certutil ROOT called");
            Assert(runner.Calls.Any(c => c.Contains("/delete-driver oem12.inf /uninstall /force")), "o1disp old oem12 cleaned");
            Assert(runner.Calls.Any(c => c.Contains("panvk_icd.aarch64.json")), "Vulkan ICD registered");
            Assert(runner.Calls.Any(c => c.Contains("start wlansvc")), "wlansvc started");
            Assert(runner.StartedProcesses.Any(p => p.EndsWith("o1btnslide.exe", StringComparison.OrdinalIgnoreCase)), "o1btnslide restarted");
        }
        finally { Directory.Delete(tmp, true); }
    });
}
else
{
    Console.WriteLine($"[SKIP] RealV020Pack not found at {RealV020Pack}");
}

// ---------------------------------------------------------------- Test 10: Mirror fallback, HTML release parser, and local desktop pack auto-discovery
RunTest("GitHubReleaseClient_OfflineFallback_And_LocalDiscovery", () =>
{
    var routes = GitHubReleaseClient.BuildRouteCandidates(GitHubReleaseClient.RouteAuto);
    Assert(routes.Count >= 4 && routes[^1] == "", "auto route has mirrors + direct fallback");
    Assert(GitHubReleaseClient.BuildRouteCandidates(GitHubReleaseClient.RouteDirect).SequenceEqual([""]), "direct route");

    string fakeHtml = """
        <a href="/ayyy7128/O1-WoA-Drivers/releases/tag/v0.2.1">v0.2.1</a>
        <a href="/ayyy7128/O1-WoA-Drivers/releases/download/v0.2.1/O1-WoA-DriverPack-O1-v0.2.1.zip">zip</a>
        <a href="/ayyy7128/O1-WoA-Drivers/releases/download/v0.2.1/SHA256SUMS.txt">sums</a>
        """;
    string? tag = GitHubReleaseClient.ExtractLatestTagFromHtml(fakeHtml);
    Assert(tag == "v0.2.1", "extract tag from html");
    var rel = GitHubReleaseClient.ParseReleaseFromHtml("ayyy7128", "O1-WoA-Drivers", tag!, fakeHtml);
    Assert(rel is not null && rel.DriverPackAssets.Count == 1 && rel.Sha256SumsAsset is not null, "parse assets from html");
    Assert(rel!.DriverPackAssets[0].Name == "O1-WoA-DriverPack-O1-v0.2.1.zip", "parsed asset name");

    var tmp = MakeTempDir("discover");
    try
    {
        var p1 = Path.Combine(tmp, "O1-WoA-DriverPack-O1-v0.2.0.zip");
        var p2 = Path.Combine(tmp, "unrelated.zip");
        File.WriteAllBytes(p1, new byte[] { 1, 2 });
        File.WriteAllBytes(p2, new byte[] { 3, 4 });
        var found = GitHubReleaseClient.DiscoverLocalDriverPacks([tmp]);
        Assert(found.Count == 1 && found[0].EndsWith("O1-WoA-DriverPack-O1-v0.2.0.zip"), "discovers only driver pack zips");
    }
    finally { Directory.Delete(tmp, true); }
});

// ---------------------------------------------------------------- Test 11: Declarative device_firmware & ESP handoff roundtrip
RunTest("EspFirmwareBridge_Declarative_Request_And_Absorb_Roundtrip", () =>
{
    var tmp = MakeTempDir("espfw");
    try
    {
        var paths = new InstallerPaths
        {
            WindowsDir = Path.Combine(tmp, "Windows"),
            O1DriversPackDir = Path.Combine(tmp, "O1DriversPack"),
            ProgramDataDir = Path.Combine(tmp, "ProgramData"),
            EspOverrideRoot = Path.Combine(tmp, "ESP")
        };
        Directory.CreateDirectory(Path.Combine(paths.System32Dir, "drivers"));

        // 安全红线校验：非法来源 / storufs.sys 必须拦截
        bool caughtBadSrc = false;
        try
        {
            SafetyGuard.NormalizeAndValidateDeviceFirmware(
                new ManifestDeviceFirmwareEntry { AndroidSrc = "/etc/passwd", WinDest = "Windows/System32/drivers/x.bin" }, 0);
        }
        catch (SafetyViolationException) { caughtBadSrc = true; }
        Assert(caughtBadSrc, "blocks /etc/passwd android_src");

        bool caughtStorufs = false;
        try
        {
            SafetyGuard.NormalizeAndValidateDeviceFirmware(
                new ManifestDeviceFirmwareEntry { AndroidSrc = "/vendor/firmware/a.bin", WinDest = "Windows/System32/drivers/storufs.sys" }, 0);
        }
        catch (SafetyViolationException) { caughtStorufs = true; }
        Assert(caughtStorufs, "blocks storufs.sys win_dest");

        // 构造包含声明式固件的驱动包对象
        var fwItem = SafetyGuard.NormalizeAndValidateDeviceFirmware(new ManifestDeviceFirmwareEntry
        {
            Id = "violin_spk_dsp",
            AndroidSrc = "/odm/firmware/cs35l43-dsp1-spk-prot.wmfw",
            WinDest = "Windows/O1Drivers/o1audio/fw/cs35l43-dsp1-spk-prot.wmfw",
            RequiredBy = ["drivers/o1audio_violin/o1audio.inf"],
            Note = "violin 6-speaker DSP"
        }, 0);

        var pack = new LoadedDriverPack
        {
            TargetDevice = "violin",
            Manifest = new DriverPackManifest { Version = "0.3.0" },
            DeviceFirmware = [fwItem],
            HasDeclaredDeviceFirmware = true
        };

        var runner = new FakeCommandRunner();
        var missing = EspFirmwareBridge.FindMissingFirmware(pack, ["drivers/o1audio_violin/o1audio.inf"], paths);
        Assert(missing.Count == 1 && missing[0].Id == "violin_spk_dsp", "finds missing declared firmware");

        // 写入请求到 ESP:\O1Firmware\request.{json,list}
        EspFirmwareBridge.WriteFirmwareRequest("violin", "0.3.0", missing, paths, runner);
        string reqJson = Path.Combine(paths.EspOverrideRoot!, "O1Firmware", "request.json");
        string reqList = Path.Combine(paths.EspOverrideRoot!, "O1Firmware", "request.list");
        Assert(File.Exists(reqJson) && File.Exists(reqList), "wrote request.json and request.list");
        string listTxt = File.ReadAllText(reqList);
        Assert(!listTxt.Contains("\r\n"), "request.list uses pure LF");
        Assert(listTxt.Contains("violin_spk_dsp|/odm/firmware/cs35l43-dsp1-spk-prot.wmfw||Windows/O1Drivers/o1audio/fw/cs35l43-dsp1-spk-prot.wmfw|0"), "pipe-delimited format matches sync_firmware.sh");

        // 模拟 Android KSU 模块提取并写入 done.json（先测篡改哈希被拒）
        byte[] payload = [0x57, 0x4D, 0x46, 0x57, 0x01, 0x02, 0x03, 0x04];
        string goodSha = Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(payload)).ToLowerInvariant();
        string stagedPath = Path.Combine(paths.EspOverrideRoot!, "O1Firmware", "files", "Windows", "O1Drivers", "o1audio", "fw", "cs35l43-dsp1-spk-prot.wmfw");
        Directory.CreateDirectory(Path.GetDirectoryName(stagedPath)!);
        File.WriteAllBytes(stagedPath, payload);
        string donePath = Path.Combine(paths.EspOverrideRoot!, "O1Firmware", "done.json");
        File.WriteAllText(donePath, "{\"schema\":\"o1_firmware_done_v1\",\"ok_count\":1,\"items\":[{\"id\":\"violin_spk_dsp\",\"status\":\"OK\",\"win_dest\":\"Windows/O1Drivers/o1audio/fw/cs35l43-dsp1-spk-prot.wmfw\",\"bytes\":8,\"sha256\":\"0000000000000000000000000000000000000000000000000000000000000000\"}]}");
        var badRes = EspFirmwareBridge.AbsorbExtractedFirmware(paths, runner);
        Assert(badRes.AbsorbedCount == 0 && badRes.Warnings.Count > 0, "rejects mismatched SHA-256");

        // 正确 SHA-256：自动吸收到 Windows\O1Drivers\o1audio\fw\ 与 O1DriversPack 缓存，并彻底清理 ESP 中转文件与目录
        string doneListPath = Path.Combine(paths.EspOverrideRoot!, "O1Firmware", "done.list");
        File.WriteAllText(doneListPath, "# o1_firmware_done_v1\n");
        File.WriteAllText(donePath, $"{{\"schema\":\"o1_firmware_done_v1\",\"ok_count\":1,\"items\":[{{\"id\":\"violin_spk_dsp\",\"status\":\"OK\",\"win_dest\":\"Windows/O1Drivers/o1audio/fw/cs35l43-dsp1-spk-prot.wmfw\",\"bytes\":8,\"sha256\":\"{goodSha}\"}}]}}");
        var okRes = EspFirmwareBridge.AbsorbExtractedFirmware(paths, runner);
        Assert(okRes.AbsorbedCount == 1, "absorbs valid firmware");
        string finalWin = Path.Combine(paths.WindowsDir, "O1Drivers", "o1audio", "fw", "cs35l43-dsp1-spk-prot.wmfw");
        Assert(File.Exists(finalWin) && File.ReadAllBytes(finalWin).SequenceEqual(payload), "final windows firmware byte-identical");
        Assert(File.Exists(Path.Combine(paths.O1DriversPackDir, "o1audio_fw", "cs35l43-dsp1-spk-prot.wmfw")), "cached to O1DriversPack");
        Assert(!File.Exists(stagedPath), "ESP staged firmware file deleted after verified absorb");
        Assert(!File.Exists(donePath) && !File.Exists(doneListPath), "done.json and done.list deleted after absorb");
        Assert(!File.Exists(reqJson) && !File.Exists(reqList), "request cleaned after absorb");
        Assert(!Directory.Exists(Path.Combine(paths.EspOverrideRoot!, "O1Firmware")), "empty O1Firmware dir removed from ESP");
        Assert(EspFirmwareBridge.AbsorbExtractedFirmware(paths, runner).AbsorbedCount == 0, "second absorb is a clean no-op");
        Assert(EspFirmwareBridge.FindMissingFirmware(pack, ["drivers/o1audio_violin/o1audio.inf"], paths).Count == 0, "no longer missing");
    }
    finally { Directory.Delete(tmp, true); }
});

Console.WriteLine($"\nSummary: {passed} passed, {failed} failed.");
return failed == 0 ? 0 : 1;

sealed class FakeCommandRunner : ICommandRunner
{
    public List<string> Calls { get; } = [];
    public List<string> StartedProcesses { get; } = [];

    public CommandResult Run(string fileName, string arguments, int timeoutMs = 180_000)
    {
        Calls.Add($"{Path.GetFileName(fileName)} {arguments}");
        return new CommandResult(0, "OK");
    }

    public bool ScheduleMoveOnReboot(string sourcePath, string? destinationPath) => true;
    public void StopProcessByName(string processName) => Calls.Add($"STOP {processName}");
    public void StartDetachedProcess(string fileName) => StartedProcesses.Add(fileName);
}
