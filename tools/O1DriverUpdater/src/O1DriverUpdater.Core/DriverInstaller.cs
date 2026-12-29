using System.IO.Compression;
using System.Text;
using System.Text.RegularExpressions;

namespace O1DriverUpdater.Core;

public sealed class InstallerPaths
{
    public string WindowsDir { get; init; } = Environment.GetFolderPath(Environment.SpecialFolder.Windows);
    public string System32Dir => Path.Combine(WindowsDir, "System32");
    public string SysWow64Dir => Path.Combine(WindowsDir, "SysWOW64");
    public string InfDir => Path.Combine(WindowsDir, "INF");
    public string O1DriversPackDir { get; init; } = @"C:\O1DriversPack";
    public string ProgramDataDir { get; init; } = Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData), "O1DriverUpdater");
    public string? EspOverrideRoot { get; init; }

    public string[] FirmwareSearchDirs =>
    [
        Path.Combine(System32Dir, "drivers"),
        Path.Combine(O1DriversPackDir, "firmware"),
        Path.Combine(WindowsDir, "O1Drivers", "o1audio", "fw"),
        Path.Combine(O1DriversPackDir, "o1audio_fw")
    ];

    public string MapPackDestToLocalPath(string normalizedDest)
    {
        var rel = normalizedDest.Replace('/', '\\');
        if (rel.StartsWith(@"Windows\", StringComparison.OrdinalIgnoreCase))
            return Path.Combine(WindowsDir, rel[8..]);
        if (rel.StartsWith(@"O1DriversPack\", StringComparison.OrdinalIgnoreCase))
            return Path.Combine(O1DriversPackDir, rel[14..]);
        throw new SafetyViolationException($"未允许的目标路径映射：{normalizedDest}");
    }
}

public sealed class DriverInstaller
{
    private readonly ICommandRunner _runner;
    private readonly InstallerPaths _paths;

    public DriverInstaller(ICommandRunner? runner = null, InstallerPaths? paths = null)
    {
        _runner = runner ?? new WindowsCommandRunner();
        _paths = paths ?? new InstallerPaths();
    }

    public async Task<InstallSummary> InstallAsync(
        LoadedDriverPack pack,
        InstallOptions options,
        Action<string>? log = null,
        Action<double, string>? progress = null,
        CancellationToken ct = default)
    {
        return await Task.Run(() => InstallInternal(pack, options, log, progress, ct), ct);
    }

    private InstallSummary InstallInternal(
        LoadedDriverPack pack,
        InstallOptions options,
        Action<string>? log,
        Action<double, string>? progress,
        CancellationToken ct)
    {
        var summary = new InstallSummary();
        var logLines = new List<string>();
        void Log(string msg)
        {
            var line = $"[{DateTime.Now:HH:mm:ss}] {msg}";
            logLines.Add(line);
            log?.Invoke(line);
        }

        string ts = DateTime.Now.ToString("yyyyMMdd_HHmmss");
        string stagingRoot = Path.Combine(_paths.ProgramDataDir, "staging", $"pkg_{ts}");
        string backupRoot = Path.Combine(_paths.ProgramDataDir, "backup", $"bak_{ts}");
        string logDir = Path.Combine(_paths.ProgramDataDir, "logs");
        Directory.CreateDirectory(logDir);
        summary.LogFilePath = Path.Combine(logDir, $"update_{ts}.log");

        Log($"============================================================");
        Log($"开始更新驱动：v{pack.Manifest.Version}  目标机型：{AppConstants.DeviceDisplayName(pack.TargetDevice)}");
        Log($"驱动包：{pack.ZipPath}（SHA-256={pack.ZipSha256[..16]}…）");
        Log($"============================================================");

        try
        {
            // 0. 优先自动吸收 Android KSU 模块提取到 ESP:\O1Firmware\files\ 的本机固件
            progress?.Invoke(0.03, "检查 ESP 待导入固件…");
            var absorb = EspFirmwareBridge.AbsorbExtractedFirmware(_paths, _runner, Log);
            if (absorb.AbsorbedCount > 0)
            {
                summary.AbsorbedEspFirmwareCount = absorb.AbsorbedCount;
                Log($"✓ 已从 ESP 自动吸收 {absorb.AbsorbedCount} 个本机原厂固件");
            }
            foreach (var w in absorb.Warnings)
            {
                summary.Warnings.Add(w);
                Log($"⚠ {w}");
            }

            progress?.Invoke(0.06, "正在安全解压驱动包…");
            ExtractPackSafely(pack, stagingRoot);
            ct.ThrowIfCancellationRequested();

            // 1. 导入测试签名证书
            progress?.Invoke(0.12, "导入测试签名证书…");
            InstallCertificates(pack, stagingRoot, summary, Log);
            ct.ThrowIfCancellationRequested();

            // 2. 更新核心/配套文件（含 o1dpu.sys、o1btnslide.exe、GPU 运行时与 tools）
            progress?.Invoke(0.22, "更新核心组件与运行时文件…");
            bool restartedBtnSlide = false;
            if (options.UpdateCoreFiles || options.UpdateGpuRuntime)
            {
                restartedBtnSlide = InstallFilesAndRuntime(pack, options, stagingRoot, backupRoot, summary, Log);
            }
            ct.ThrowIfCancellationRequested();

            // 3. 逐个安装勾选的 INF 驱动
            var selectedDrivers = pack.Drivers
                .Where(d => options.SelectedDriverKeys.Count == 0 || options.SelectedDriverKeys.Contains(d.Key))
                .ToList();

            // 核查仍缺失的声明式固件，若有则记录并写入 ESP 请求（方便重启回 Android 提取）
            var missingFw = EspFirmwareBridge.FindMissingFirmware(
                pack,
                selectedDrivers.Select(d => d.Key).ToList(),
                _paths,
                Log);
            if (missingFw.Count > 0)
            {
                summary.MissingDeclaredFirmware = missingFw;
                try
                {
                    EspFirmwareBridge.WriteFirmwareRequest(
                        pack.TargetDevice, pack.Manifest.Version, missingFw, _paths, _runner, Log);
                    summary.FirmwareRequestWrittenToEsp = true;
                }
                catch (Exception ex)
                {
                    Log($"⚠ 写入 ESP 固件请求失败：{ex.Message}");
                    summary.Warnings.Add($"写入 ESP 固件提取请求失败：{ex.Message}");
                }
            }

            if (selectedDrivers.Count > 0)
            {
                for (int i = 0; i < selectedDrivers.Count; i++)
                {
                    ct.ThrowIfCancellationRequested();
                    var drv = selectedDrivers[i];
                    double frac = 0.35 + 0.50 * (i / (double)selectedDrivers.Count);
                    progress?.Invoke(frac, $"安装驱动 ({i + 1}/{selectedDrivers.Count})：{drv.DisplayName}");
                    InstallSingleInfDriver(pack, drv, options, stagingRoot, summary, Log);
                }
            }
            else
            {
                Log("未勾选任何 INF 驱动，跳过 pnputil 驱动安装步骤。");
            }

            // 4. 安全应用增量注册表（严格过滤 storufs / DriverDatabase / OOBE 等离线键）
            if (options.ApplySafeRegistry && pack.RegistryEntries.Count > 0)
            {
                progress?.Invoke(0.88, "应用安全增量注册表…");
                ApplySafeRegistryEntries(pack, stagingRoot, summary, Log);
            }

            // 5. 若曾停止 o1btnslide.exe，重新拉起
            if (restartedBtnSlide)
            {
                var btnSlidePath = Path.Combine(_paths.System32Dir, "o1btnslide.exe");
                if (File.Exists(btnSlidePath))
                {
                    _runner.StartDetachedProcess(btnSlidePath);
                    Log("✓ 已重新启动后台助手 o1btnslide.exe");
                }
            }

            // 6. 同步 C:\O1DriversPack 并持久化更新状态
            progress?.Invoke(0.94, "保存驱动更新记录…");
            if (options.SyncToO1DriversPack)
                SyncPackMetadata(pack, selectedDrivers, stagingRoot, Log);

            var state = new UpdaterState
            {
                Version = pack.Manifest.Version,
                ReleaseTag = options.ReleaseTag,
                Device = pack.TargetDevice,
                ZipSha256 = pack.ZipSha256,
                InstalledAt = DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss"),
                InstalledDrivers = selectedDrivers.Select(d => $"{d.DisplayName} ({d.PackageVersion})").ToList()
            };
            DeviceDetector.SaveState(state, Path.Combine(_paths.O1DriversPackDir, "updater_state.json"));

            // 7. 采集当前 O1 设备状态（只读诊断）
            Log("正在查询当前 ACPI\\XRNG* 设备状态…");
            var psRes = _runner.Run(
                "powershell.exe",
                "-NoProfile -ExecutionPolicy Bypass -Command \"Get-PnpDevice | Where-Object { $_.InstanceId -like 'ACPI\\XRNG*' -or $_.InstanceId -like 'ACPI\\QCOM*' } | Sort-Object InstanceId | Format-Table Status,Class,FriendlyName,InstanceId -AutoSize | Out-String -Width 220\"",
                timeoutMs: 30_000);
            if (!string.IsNullOrWhiteSpace(psRes.Output))
                Log("设备状态摘要：\n" + psRes.Output);

            summary.Success = summary.FailedCount == 0;
            progress?.Invoke(1.0, summary.RebootRequired ? "更新完成（建议重启生效）" : "更新完成");
            Log($"=== 更新结束：成功 {summary.PassedCount} 项，警告 {summary.WarnCount} 项，失败 {summary.FailedCount} 项，需重启={summary.RebootRequired} ===");
        }
        finally
        {
            try { File.WriteAllLines(summary.LogFilePath, logLines, Encoding.UTF8); } catch { }
            try { if (Directory.Exists(stagingRoot)) Directory.Delete(stagingRoot, recursive: true); } catch { }
        }

        return summary;
    }

    private static void ExtractPackSafely(LoadedDriverPack pack, string stagingRoot)
    {
        Directory.CreateDirectory(stagingRoot);
        string fullRoot = Path.GetFullPath(stagingRoot) + Path.DirectorySeparatorChar;
        using var zip = ZipFile.OpenRead(pack.ZipPath);
        foreach (var entry in zip.Entries)
        {
            var norm = entry.FullName.Replace('\\', '/');
            if (norm.EndsWith('/')) continue;
            if (!norm.StartsWith(pack.ZipPrefix, StringComparison.Ordinal)) continue;
            var rel = norm[pack.ZipPrefix.Length..];
            if (string.IsNullOrEmpty(rel)) continue;
            SafetyGuard.AssertNotStorufs(rel, "解压校验");
            var safeRel = SafetyGuard.NormalizeRelativePath(rel, "ZIP 解压");
            var dst = Path.GetFullPath(Path.Combine(stagingRoot, safeRel.Replace('/', Path.DirectorySeparatorChar)));
            if (!dst.StartsWith(fullRoot, StringComparison.OrdinalIgnoreCase))
                throw new SafetyViolationException($"检测到 ZIP 路径穿越：{rel}");
            Directory.CreateDirectory(Path.GetDirectoryName(dst)!);
            entry.ExtractToFile(dst, overwrite: true);
        }
    }

    private void InstallCertificates(LoadedDriverPack pack, string stagingRoot, InstallSummary summary, Action<string> log)
    {
        if (pack.Certificates.Count == 0) return;
        string certutil = Path.Combine(_paths.System32Dir, "certutil.exe");
        foreach (var rel in pack.Certificates)
        {
            string cerPath = Path.Combine(stagingRoot, rel.Replace('/', Path.DirectorySeparatorChar));
            if (!File.Exists(cerPath)) continue;
            var r1 = _runner.Run(certutil, $"-addstore -f ROOT \"{cerPath}\"");
            var r2 = _runner.Run(certutil, $"-addstore -f TrustedPublisher \"{cerPath}\"");
            if (r1.ExitCode == 0 && r2.ExitCode == 0)
            {
                summary.PassedCount++;
                summary.Outcomes.Add(new ComponentInstallOutcome
                {
                    Name = Path.GetFileName(cerPath),
                    Category = "签名证书",
                    Status = "OK",
                    Detail = "已导入 ROOT 与 TrustedPublisher"
                });
                log($"✓ 已导入测试证书：{Path.GetFileName(cerPath)}");
            }
            else
            {
                summary.WarnCount++;
                summary.Outcomes.Add(new ComponentInstallOutcome
                {
                    Name = Path.GetFileName(cerPath),
                    Category = "签名证书",
                    Status = "WARN",
                    Detail = $"certutil rc=({r1.ExitCode},{r2.ExitCode})"
                });
                log($"⚠ 证书导入返回非零：{Path.GetFileName(cerPath)} rc=({r1.ExitCode},{r2.ExitCode})");
            }
        }
    }

    private bool InstallFilesAndRuntime(
        LoadedDriverPack pack,
        InstallOptions options,
        string stagingRoot,
        string backupRoot,
        InstallSummary summary,
        Action<string> log)
    {
        bool btnSlideReplaced = false;
        bool gpuRuntimeUpdated = false;

        foreach (var f in pack.Files)
        {
            SafetyGuard.AssertNotStorufs(f.Dest, "文件部署");
            if (SafetyGuard.IsOfflineOnlyFileDest(f.Dest))
            {
                log($"  ↷ 跳过离线装机专用文件：{f.Dest}");
                continue;
            }

            bool isGpuRt = f.Dest.StartsWith("O1DriversPack/gpu_runtime/", StringComparison.OrdinalIgnoreCase);
            if (isGpuRt && !options.UpdateGpuRuntime) continue;
            if (!isGpuRt && !options.UpdateCoreFiles) continue;

            string src = Path.Combine(stagingRoot, f.Src.Replace('/', Path.DirectorySeparatorChar));
            string dst = _paths.MapPackDestToLocalPath(f.Dest);
            bool isO1Dpu = f.Dest.Equals("Windows/System32/drivers/o1dpu.sys", StringComparison.OrdinalIgnoreCase);
            bool isBtnSlide = f.Dest.Equals("Windows/System32/o1btnslide.exe", StringComparison.OrdinalIgnoreCase);

            if (isBtnSlide)
            {
                if (!FilesIdentical(src, dst))
                {
                    log("  正在停止正在运行的 o1btnslide.exe 以进行替换…");
                    _runner.StopProcessByName("o1btnslide");
                    btnSlideReplaced = true;
                }
            }

            var status = SafeReplaceFile(src, dst, backupRoot, isO1Dpu, log);
            if (isO1Dpu)
            {
                summary.Outcomes.Add(new ComponentInstallOutcome
                {
                    Name = f.Name ?? "o1dpu.sys",
                    Category = "核心文件",
                    Status = status switch { ReplaceStatus.RebootScheduled => "REBOOT", ReplaceStatus.SkippedSame => "SKIP", _ => "OK" },
                    Detail = status switch
                    {
                        ReplaceStatus.SkippedSame => "已是最新版本，无需替换",
                        ReplaceStatus.RebootScheduled => "已安排重启时原子替换（旧版已备份）",
                        _ => "已更新（旧版已备份）"
                    }
                });
                if (status == ReplaceStatus.RebootScheduled) summary.RebootRequired = true;
                if (status != ReplaceStatus.SkippedSame) summary.PassedCount++;
            }
            else if (isBtnSlide)
            {
                if (status == ReplaceStatus.RebootScheduled) summary.RebootRequired = true;
                if (status != ReplaceStatus.SkippedSame) summary.PassedCount++;
                summary.Outcomes.Add(new ComponentInstallOutcome
                {
                    Name = f.Name ?? "o1btnslide.exe",
                    Category = "辅助组件",
                    Status = status == ReplaceStatus.RebootScheduled ? "REBOOT" : (status == ReplaceStatus.SkippedSame ? "SKIP" : "OK"),
                    Detail = status == ReplaceStatus.SkippedSame ? "已是同版" : "已更新"
                });
            }

            // 如果是 GPU 运行时文件，同步部署到 System32 / SysWOW64
            if (isGpuRt)
            {
                string? sysDst = null;
                if (f.Dest.StartsWith("O1DriversPack/gpu_runtime/System32/", StringComparison.OrdinalIgnoreCase))
                    sysDst = Path.Combine(_paths.System32Dir, Path.GetFileName(dst));
                else if (f.Dest.StartsWith("O1DriversPack/gpu_runtime/SysWOW64/", StringComparison.OrdinalIgnoreCase))
                    sysDst = Path.Combine(_paths.SysWow64Dir, Path.GetFileName(dst));

                if (sysDst is not null)
                {
                    var rtStatus = SafeReplaceFile(src, sysDst, backupRoot, backupBeforeWrite: false, log);
                    if (rtStatus == ReplaceStatus.RebootScheduled) summary.RebootRequired = true;
                    gpuRuntimeUpdated = true;
                }
            }
        }

        if (gpuRuntimeUpdated)
        {
            RegisterGpuRuntimeIcdAndOpenGl(log);
            summary.PassedCount++;
            summary.Outcomes.Add(new ComponentInstallOutcome
            {
                Name = "Mesa PanVK / Zink GPU 运行时",
                Category = "图形运行时",
                Status = summary.RebootRequired ? "REBOOT" : "OK",
                Detail = "已部署 System32/SysWOW64 并刷新 Vulkan ICD 与 OpenGL 注册表"
            });
            log("✓ 已部署 Mesa PanVK Vulkan / Zink OpenGL 运行时并刷新 ICD 注册表");
        }

        return btnSlideReplaced;
    }

    private void RegisterGpuRuntimeIcdAndOpenGl(Action<string> log)
    {
        string reg = Path.Combine(_paths.System32Dir, "reg.exe");
        string[] commands =
        [
            "delete \"HKLM\\SOFTWARE\\Khronos\\Vulkan\\Drivers\" /v \"C:\\Windows\\System32\\o1gpu_vk_icd.json\" /f",
            "add \"HKLM\\SOFTWARE\\Khronos\\Vulkan\\Drivers\" /v \"C:\\Windows\\System32\\panvk_icd.aarch64.json\" /t REG_DWORD /d 0 /f",
            "add \"HKLM\\SOFTWARE\\Khronos\\Vulkan\\Drivers\" /v \"C:\\Windows\\System32\\panvk_icd.x86_64.json\" /t REG_DWORD /d 0 /f",
            "add \"HKLM\\SOFTWARE\\WOW6432Node\\Khronos\\Vulkan\\Drivers\" /v \"C:\\Windows\\SysWOW64\\panvk_icd.x86.json\" /t REG_DWORD /d 0 /f"
        ];
        foreach (var args in commands)
            _runner.Run(reg, args);

        foreach (var sub in new[] { "0000", "0001", "0002", "0003" })
        {
            string key = $"HKLM\\SYSTEM\\CurrentControlSet\\Control\\Class\\{{4d36e968-e325-11ce-bfc1-08002be10318}}\\{sub}";
            if (_runner.Run(reg, $"query \"{key}\"").ExitCode != 0)
                continue;
            _runner.Run(reg, $"add \"{key}\" /v OpenGLDriverName /t REG_MULTI_SZ /d \"C:\\Windows\\System32\\o1gl_zink_arm64.dll\" /f");
            _runner.Run(reg, $"add \"{key}\" /v OpenGLDriverNameWow /t REG_MULTI_SZ /d \"C:\\Windows\\SysWOW64\\o1gl_zink_x86.dll\" /f");
            _runner.Run(reg, $"add \"{key}\" /v OpenGLFlags /t REG_DWORD /d 3 /f");
            _runner.Run(reg, $"add \"{key}\" /v OpenGLFlagsWow /t REG_DWORD /d 3 /f");
            _runner.Run(reg, $"add \"{key}\" /v OpenGLVersion /t REG_DWORD /d 4096 /f");
            _runner.Run(reg, $"add \"{key}\" /v OpenGLVersionWow /t REG_DWORD /d 4096 /f");
        }
        log("  ✓ 已刷新 Khronos Vulkan ICD 与 OpenGL 注册表项");
    }

    private void InstallSingleInfDriver(
        LoadedDriverPack pack,
        DriverComponentPlan drv,
        InstallOptions options,
        string stagingRoot,
        InstallSummary summary,
        Action<string> log)
    {
        string infPath = Path.Combine(stagingRoot, drv.InfRelativePath.Replace('/', Path.DirectorySeparatorChar));
        string lowRel = drv.InfRelativePath.ToLowerInvariant();
        string pnputil = Path.Combine(_paths.System32Dir, "pnputil.exe");

        log($"--- 安装驱动：{drv.DisplayName}（包版本={drv.PackageVersion}，本机={(string.IsNullOrEmpty(drv.InstalledVersion) ? "未装" : drv.InstalledVersion)}）---");

        // 特殊：按目标机型补齐并核验 Halo DSP 音频固件（jinghu 8 扬 / dijun 2 扬；violin 无需外部 Halo 文件）
        if (lowRel.Contains("o1audio"))
            EnsureAudioHaloFirmware(pack, summary, log);

        // 补齐外部闭源 .bin 固件（从本机 System32\drivers / O1DriversPack\firmware 复制到临时 INF 目录）
        var fwStage = InfParser.StageExternalFirmware(infPath, _paths.FirmwareSearchDirs, log);
        if (fwStage.SkippedMissingBins.Count > 0)
        {
            string warnMsg = $"{drv.DisplayName} 缺少外部固件：{string.Join(", ", fwStage.SkippedMissingBins)}";
            summary.Warnings.Add(warnMsg);
        }

        // 决定是否需要预先清理旧 OEM INF（强制清理 / 降级 / o1disp / o1audio）
        bool isDisp = lowRel.Contains("o1disp");
        bool isAudio = lowRel.Contains("o1audio");
        bool isTouch = lowRel.Contains("o1touch");
        bool needCleanOldInf = options.ForceCleanReinstall || drv.IsDowngrade || isDisp || isAudio;

        if (needCleanOldInf && drv.InstalledOemInfs.Count > 0)
        {
            foreach (var oem in drv.InstalledOemInfs)
            {
                log($"  清理旧驱动包：{oem}");
                _runner.Run(pnputil, $"/delete-driver {oem} /uninstall /force");
            }
        }

        // 特定设备先移除旧绑定再扫设备（避免 WDI Wi-Fi / GPU / NPU / Disp / Audio 残留旧驱动实例）
        string? resetInstanceId = lowRel switch
        {
            _ when lowRel.Contains("o1wifi") => @"ACPI\XRNG6639\0",
            _ when lowRel.Contains("o1npu") => @"ACPI\XRNG0400\0",
            _ when lowRel.Contains("o1gpu") => @"ACPI\XRNG0925\0",
            _ when isDisp => @"ACPI\XRNGD001\0",
            _ when isAudio => @"ACPI\XRNG0A01\0",
            _ => null
        };

        if (resetInstanceId is not null && !isTouch)
        {
            _runner.Run(pnputil, $"/remove-device \"{resetInstanceId}\"");
            Thread.Sleep(500);
            _runner.Run(pnputil, "/scan-devices");
            Thread.Sleep(500);
        }

        var res = _runner.Run(pnputil, $"/add-driver \"{infPath}\" /install");
        log($"  pnputil 返回码：{res.ExitCode}");
        if (!string.IsNullOrWhiteSpace(res.Output))
            log("  " + res.Output.Replace("\r\n", "\n").Replace("\n", "\n  "));

        if (lowRel.Contains("o1wifi"))
        {
            var netExe = Path.Combine(_paths.System32Dir, "net.exe");
            _runner.Run(netExe, "start wlansvc");
        }

        if (res.ExitCode is 0 or 259)
        {
            summary.PassedCount++;
            summary.Outcomes.Add(new ComponentInstallOutcome
            {
                Name = drv.DisplayName,
                Category = "INF 驱动",
                Status = "OK",
                Detail = res.ExitCode == 259 ? $"已是最新 ({drv.PackageVersion})" : $"安装成功 ({drv.PackageVersion})"
            });
        }
        else if (res.ExitCode == 3010)
        {
            summary.PassedCount++;
            summary.RebootRequired = true;
            summary.Outcomes.Add(new ComponentInstallOutcome
            {
                Name = drv.DisplayName,
                Category = "INF 驱动",
                Status = "REBOOT",
                Detail = $"安装成功，需重启生效 ({drv.PackageVersion})"
            });
        }
        else
        {
            summary.WarnCount++;
            summary.Outcomes.Add(new ComponentInstallOutcome
            {
                Name = drv.DisplayName,
                Category = "INF 驱动",
                Status = "WARN",
                Detail = $"pnputil 返回码 {res.ExitCode}（详见日志）"
            });
            summary.Warnings.Add($"{drv.DisplayName} 返回非零退出码 {res.ExitCode}");
        }
    }

    private void EnsureAudioHaloFirmware(LoadedDriverPack pack, InstallSummary summary, Action<string> log)
    {
        var dev = (pack.TargetDevice ?? "").Trim().ToLowerInvariant();
        string dstDir = Path.Combine(_paths.WindowsDir, "O1Drivers", "o1audio", "fw");
        string backupFwDir = Path.Combine(_paths.O1DriversPackDir, "o1audio_fw");
        if (Directory.Exists(backupFwDir) && (dev is "jinghu" or "dijun"))
        {
            Directory.CreateDirectory(dstDir);
            foreach (var f in Directory.EnumerateFiles(backupFwDir))
            {
                var target = Path.Combine(dstDir, Path.GetFileName(f));
                if (!File.Exists(target))
                    File.Copy(f, target, overwrite: false);
            }
        }

        // 优先依据驱动包声明式 device_firmware 核对当前机型必需的 o1audio 固件，避免跨机型误报
        List<string> expectedNames;
        if (pack.HasDeclaredDeviceFirmware)
        {
            expectedNames = pack.DeviceFirmware
                .Where(fw => !fw.Optional
                             && fw.WinDest.StartsWith("Windows/O1Drivers/o1audio/fw/", StringComparison.OrdinalIgnoreCase)
                             && EspFirmwareBridge.FirmwareAppliesToSelection(fw, ["o1audio"]))
                .Select(fw => Path.GetFileName(fw.WinDest))
                .Distinct(StringComparer.OrdinalIgnoreCase)
                .ToList();
        }
        else if (dev == "jinghu")
        {
            expectedNames = [.. AppConstants.AudioHaloFirmwareFiles];
        }
        else if (dev == "dijun")
        {
            expectedNames =
            [
                "cs35l43-dsp1-spk-prot.wmfw",
                "B-cs35l43-dsp1-spk-prot.bin",
                "T-cs35l43-dsp1-spk-prot.bin"
            ];
        }
        else
        {
            return; // violin 等无需外部 Halo DSP 文件的机型不提示缺失
        }

        if (expectedNames.Count == 0)
            return;

        var missing = expectedNames
            .Where(name => !File.Exists(Path.Combine(dstDir, name)))
            .ToList();
        if (missing.Count > 0)
        {
            string msg = $"o1audio ({dev}) 检测到 {dstDir} 缺少 {missing.Count}/{expectedNames.Count} 个必需 Halo DSP 固件（如 {missing[0]}），音频需通过 Android KSU 模块提取补齐后才可发声";
            log($"  ⚠ {msg}");
            summary.Warnings.Add(msg);
        }
        else
        {
            log($"  ✓ 已检测到全部 {expectedNames.Count} 个 {dev} Halo DSP 必需音频固件");
        }
    }

    private void ApplySafeRegistryEntries(
        LoadedDriverPack pack,
        string stagingRoot,
        InstallSummary summary,
        Action<string> log)
    {
        string regExe = Path.Combine(_paths.System32Dir, "reg.exe");
        foreach (var entry in pack.RegistryEntries)
        {
            string srcPath = Path.Combine(stagingRoot, entry.File.Replace('/', Path.DirectorySeparatorChar));
            if (!File.Exists(srcPath)) continue;
            var (text, _) = InfParser.ReadInfText(srcPath);
            var filtered = FilterSafeOnlineRegContent(text);
            if (string.IsNullOrWhiteSpace(filtered))
            {
                log($"  ↷ 跳过纯离线装机注册表：{entry.File}（避免触碰 storufs / DriverDatabase / OOBE）");
                continue;
            }

            string tmpReg = Path.Combine(stagingRoot, "safe_" + Path.GetFileName(srcPath));
            File.WriteAllText(tmpReg, filtered, new UnicodeEncoding(false, true));
            var res = _runner.Run(regExe, $"import \"{tmpReg}\"");
            if (res.ExitCode == 0)
            {
                summary.PassedCount++;
                log($"✓ 已应用安全增量注册表：{entry.File}");
            }
            else
            {
                summary.WarnCount++;
                log($"⚠ 注册表导入失败：{entry.File} rc={res.ExitCode} {res.Output}");
            }
        }
    }

    public static string FilterSafeOnlineRegContent(string rawRegText)
    {
        var keptLines = new List<string>();
        bool keepCurrentSection = false;
        int sectionCount = 0;

        foreach (var raw in rawRegText.Split('\n'))
        {
            var line = raw.TrimEnd('\r');
            var trimmed = line.Trim();
            if (trimmed.StartsWith("Windows Registry Editor", StringComparison.OrdinalIgnoreCase))
                continue;

            if (trimmed.StartsWith('[') && trimmed.EndsWith(']'))
            {
                keepCurrentSection = SafetyGuard.IsSafeOnlineRegistrySection(trimmed);
                if (keepCurrentSection)
                {
                    sectionCount++;
                    keptLines.Add("");
                    keptLines.Add(trimmed);
                }
                continue;
            }

            if (keepCurrentSection && !string.IsNullOrEmpty(trimmed))
                keptLines.Add(line);
        }

        if (sectionCount == 0)
            return "";
        return "Windows Registry Editor Version 5.00\r\n" + string.Join("\r\n", keptLines) + "\r\n";
    }

    private void SyncPackMetadata(LoadedDriverPack pack, List<DriverComponentPlan> selectedDrivers, string stagingRoot, Action<string> log)
    {
        try
        {
            string drvRoot = Path.Combine(_paths.O1DriversPackDir, "drivers");
            string certRoot = Path.Combine(_paths.O1DriversPackDir, "certs");
            Directory.CreateDirectory(drvRoot);
            Directory.CreateDirectory(certRoot);

            foreach (var drv in selectedDrivers)
            {
                var srcInf = Path.Combine(stagingRoot, drv.InfRelativePath.Replace('/', Path.DirectorySeparatorChar));
                var srcDir = Path.GetDirectoryName(srcInf)!;
                var dstDir = Path.Combine(drvRoot, Path.GetFileName(srcDir));
                Directory.CreateDirectory(dstDir);
                foreach (var f in Directory.EnumerateFiles(srcDir))
                    File.Copy(f, Path.Combine(dstDir, Path.GetFileName(f)), overwrite: true);
            }

            foreach (var c in pack.Certificates)
            {
                var src = Path.Combine(stagingRoot, c.Replace('/', Path.DirectorySeparatorChar));
                if (File.Exists(src))
                    File.Copy(src, Path.Combine(certRoot, Path.GetFileName(src)), overwrite: true);
            }
            log($"✓ 已同步本地归档到 {_paths.O1DriversPackDir}");
        }
        catch (Exception ex)
        {
            log($"⚠ 同步归档目录时出现非致命警告：{ex.Message}");
        }
    }

    private enum ReplaceStatus { SkippedSame, ReplacedNow, RebootScheduled }

    private ReplaceStatus SafeReplaceFile(string src, string dst, string backupRoot, bool backupBeforeWrite, Action<string> log)
    {
        SafetyGuard.AssertNotStorufs(dst, "SafeReplaceFile");
        if (FilesIdentical(src, dst))
            return ReplaceStatus.SkippedSame;

        Directory.CreateDirectory(Path.GetDirectoryName(dst)!);
        if (backupBeforeWrite && File.Exists(dst))
        {
            Directory.CreateDirectory(backupRoot);
            File.Copy(dst, Path.Combine(backupRoot, Path.GetFileName(dst)), overwrite: true);
        }

        try
        {
            File.Copy(src, dst, overwrite: true);
            log($"  ✓ 已更新文件：{dst}");
            return ReplaceStatus.ReplacedNow;
        }
        catch (IOException)
        {
            // 文件正被系统/进程锁定：先尝试 rename 旧文件再写入
            string oldTmp = dst + ".o1old";
            try
            {
                if (File.Exists(oldTmp)) File.Delete(oldTmp);
                File.Move(dst, oldTmp);
                File.Copy(src, dst, overwrite: true);
                try { File.Delete(oldTmp); } catch { _runner.ScheduleMoveOnReboot(oldTmp, null!); }
                log($"  ✓ 已热替换占用文件：{dst}");
                return ReplaceStatus.ReplacedNow;
            }
            catch
            {
                // 内核映射锁定（如 o1dpu.sys 或活跃 DLL）：安全安排重启时原子替换
                string pendingPath = dst + ".o1new";
                File.Copy(src, pendingPath, overwrite: true);
                if (!_runner.ScheduleMoveOnReboot(pendingPath, dst))
                    throw new IOException($"无法替换或登记重启替换被占用文件：{dst}");
                log($"  ⏳ 文件被系统占用，已安排重启时原子替换：{dst}");
                return ReplaceStatus.RebootScheduled;
            }
        }
    }

    private static bool FilesIdentical(string src, string dst)
    {
        if (!File.Exists(dst)) return false;
        var fi1 = new FileInfo(src);
        var fi2 = new FileInfo(dst);
        if (fi1.Length != fi2.Length) return false;
        return string.Equals(DriverPackLoader.ComputeFileSha256(src), DriverPackLoader.ComputeFileSha256(dst), StringComparison.Ordinal);
    }
}
