using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using Microsoft.Win32;
using O1DriverUpdater.Core;

namespace O1DriverUpdater.App;

public sealed class DriverItemViewModel : INotifyPropertyChanged
{
    private bool _isSelected;
    public DriverComponentPlan Plan { get; }

    public DriverItemViewModel(DriverComponentPlan plan)
    {
        Plan = plan;
        _isSelected = plan.IsSelected;
    }

    public bool IsSelected
    {
        get => _isSelected;
        set
        {
            if (_isSelected == value) return;
            _isSelected = value;
            Plan.IsSelected = value;
            PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(IsSelected)));
        }
    }

    public string DisplayName => Plan.DisplayName;
    public string InstalledVersionDisplay => string.IsNullOrEmpty(Plan.InstalledVersion) ? "未安装" : Plan.InstalledVersion;
    public string PackageVersionDisplay => string.IsNullOrEmpty(Plan.PackageVersion) ? "见 INF" : Plan.PackageVersion;
    public string StatusBadge => Plan.StatusBadge;
    public bool HasFirmwareHint => Plan.MissingFirmwareHints.Count > 0;
    public string FirmwareHintText => Plan.MissingFirmwareHints.Count > 0
        ? $"⚠ 本机缺固件: {string.Join(", ", Plan.MissingFirmwareHints)}"
        : "";

    public Brush BadgeBackground => Plan.StatusBadge switch
    {
        "可升级" => new SolidColorBrush((Color)ColorConverter.ConvertFromString("#E8F3FF")),
        "未安装" => new SolidColorBrush((Color)ColorConverter.ConvertFromString("#E9F9EF")),
        "需清理降级" => new SolidColorBrush((Color)ColorConverter.ConvertFromString("#FEF3C7")),
        _ => new SolidColorBrush((Color)ColorConverter.ConvertFromString("#EEF1F6"))
    };

    public Brush BadgeForeground => Plan.StatusBadge switch
    {
        "可升级" => new SolidColorBrush((Color)ColorConverter.ConvertFromString("#0D84FF")),
        "未安装" => new SolidColorBrush((Color)ColorConverter.ConvertFromString("#15803D")),
        "需清理降级" => new SolidColorBrush((Color)ColorConverter.ConvertFromString("#B45309")),
        _ => new SolidColorBrush((Color)ColorConverter.ConvertFromString("#4B5563"))
    };

    public event PropertyChangedEventHandler? PropertyChanged;
}

public sealed record DeviceOption(string Code, string Label)
{
    public override string ToString() => Label;
}

public sealed record RouteOption(string Value, string Label)
{
    public override string ToString() => Label;
}

public partial class MainWindow : Window
{
    private readonly GitHubReleaseClient _ghClient = new();
    private readonly WindowsCommandRunner _cmdRunner = new();
    private readonly InstallerPaths _paths = new();
    private readonly ObservableCollection<DriverItemViewModel> _driverItems = [];

    private HostEnvironmentInfo _env = new();
    private LoadedDriverPack? _loadedPack;
    private string? _loadedReleaseTag;
    private CancellationTokenSource? _cts;
    private bool _busy;
    private bool _suppressDeviceEvent;

    public MainWindow()
    {
        InitializeComponent();
        TxtAppVer.Text = $"v{AppConstants.AppVersion}";
        LstDrivers.ItemsSource = _driverItems;

        _suppressDeviceEvent = true;
        CmbDevice.ItemsSource = AppConstants.SupportedDevices
            .Select(d => new DeviceOption(d, AppConstants.DeviceDisplayName(d)))
            .ToList();
        _suppressDeviceEvent = false;

        CmbRoute.ItemsSource = new List<RouteOption>
        {
            new(GitHubReleaseClient.RouteAuto, "自动加速（推荐）"),
            new("https://gh-proxy.com/", "gh-proxy.com 镜像"),
            new("https://ghfast.top/", "ghfast.top 镜像"),
            new("https://ghproxy.net/", "ghproxy.net 镜像"),
            new(GitHubReleaseClient.RouteDirect, "GitHub 直连")
        };
        CmbRoute.SelectedIndex = 0;

        Loaded += MainWindow_Loaded;
        Closed += (_, _) =>
        {
            _cts?.Cancel();
            _ghClient.Dispose();
        };
    }

    private void MainWindow_Loaded(object sender, RoutedEventArgs e)
    {
        RefreshHostEnvironment();
        AppendLog($"O1 驱动更新工具 v{AppConstants.AppVersion} 已启动（架构：{_env.OsArchitecture}，管理员：{_env.IsAdmin}）。");
        TryAbsorbEspFirmwareOnStartup();
        TryAutoLoadLocalPack();
    }

    private void TryAbsorbEspFirmwareOnStartup()
    {
        if (!_env.IsAdmin) return;
        var res = EspFirmwareBridge.AbsorbExtractedFirmware(_paths, _cmdRunner, AppendLog);
        if (res.AbsorbedCount > 0)
        {
            SetSourceHint($"✓ 已自动从 ESP 导入 {res.AbsorbedCount} 个本机原厂固件，可直接点击右下角「一键安装 / 更新驱动」！", isWarn: false);
            AppendLog($"✓ 启动自检：已从 ESP:\\O1Firmware\\ 导入 {res.AbsorbedCount} 个固件。");
        }
        foreach (var w in res.Warnings)
            AppendLog($"⚠ ESP 固件导入提示：{w}");
    }

    private string CurrentDeviceCode => (CmbDevice.SelectedItem as DeviceOption)?.Code ?? "jinghu";
    private string SelectedRoute => (CmbRoute.SelectedItem as RouteOption)?.Value ?? GitHubReleaseClient.RouteAuto;

    private void SetSourceHint(string text, bool isWarn = false)
    {
        TxtSourceHint.Text = text;
        if (isWarn)
        {
            BannerSource.Background = (Brush)FindResource("WarnSoftBrush");
            TxtSourceHint.Foreground = (Brush)FindResource("WarnBrush");
        }
        else
        {
            BannerSource.Background = (Brush)FindResource("SubCardBgBrush");
            TxtSourceHint.Foreground = (Brush)FindResource("TextSecondaryBrush");
        }
    }

    private void TryAutoLoadLocalPack()
    {
        var dirs = new List<string>
        {
            AppContext.BaseDirectory,
            Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory),
            Environment.GetFolderPath(Environment.SpecialFolder.CommonDesktopDirectory),
            @"C:\O1DriversPack"
        };
        var found = GitHubReleaseClient.DiscoverLocalDriverPacks(dirs);
        if (found.Count == 0)
            return;

        string newest = found[0];
        AppendLog($"自动发现本地驱动包：{newest}");
        if (LoadLocalZipIntoUi(newest, releaseTag: null, silentError: true))
        {
            SetSourceHint($"已自动加载桌面/同目录驱动包：{Path.GetFileName(newest)}。直接点击右下角「一键安装 / 更新驱动」即可，无需联网。");
        }
    }

    private void RefreshHostEnvironment()
    {
        _env = DeviceDetector.DetectHost(_cmdRunner);
        _suppressDeviceEvent = true;
        string pick = string.IsNullOrEmpty(_env.DetectedDevice) ? "jinghu" : _env.DetectedDevice;
        var opts = (List<DeviceOption>)CmbDevice.ItemsSource;
        CmbDevice.SelectedItem = opts.FirstOrDefault(o => o.Code == pick) ?? opts[0];
        _suppressDeviceEvent = false;

        if (!string.IsNullOrEmpty(_env.DetectedDevice))
        {
            TxtDetectSource.Text = _env.DetectionSource;
            BadgeDetect.Background = (Brush)FindResource("SuccessSoftBrush");
            TxtDetectSource.Foreground = (Brush)FindResource("SuccessBrush");
        }
        else
        {
            TxtDetectSource.Text = "手动选择";
            BadgeDetect.Background = (Brush)FindResource("WarnSoftBrush");
            TxtDetectSource.Foreground = (Brush)FindResource("WarnBrush");
        }

        TxtArch.Text = _env.IsArm64 ? "架构：ARM64 ✓" : $"架构：{_env.OsArchitecture}";
        TxtAdmin.Text = _env.IsAdmin ? "权限：管理员 ✓" : "权限：非管理员 ⚠";
        TxtTestSign.Text = _env.TestSigningEnabled switch
        {
            true => "测试签名：已开启 ✓",
            false => "测试签名：未开启 ⚠",
            null => "测试签名：未知"
        };

        if (_loadedPack is not null)
            LoadLocalZipIntoUi(_loadedPack.ZipPath, _loadedReleaseTag, silentError: false);
    }

    private void SetBusy(bool busy, string? statusText = null)
    {
        _busy = busy;
        BtnFetchLatest.IsEnabled = !busy;
        BtnImportLocal.IsEnabled = !busy;
        BtnRescan.IsEnabled = !busy;
        CmbDevice.IsEnabled = !busy;
        CmbRoute.IsEnabled = !busy;
        BtnInstall.IsEnabled = !busy && _loadedPack is not null;
        BtnSelectAll.IsEnabled = !busy && _loadedPack is not null;
        BtnSelectUpgradable.IsEnabled = !busy && _loadedPack is not null;
        BtnSelectNone.IsEnabled = !busy && _loadedPack is not null;
        BtnCancel.Visibility = busy ? Visibility.Visible : Visibility.Collapsed;
        if (statusText is not null)
            TxtProgress.Text = statusText;
    }

    private void AppendLog(string line)
    {
        Dispatcher.InvokeAsync(() =>
        {
            TxtLog.AppendText(line + Environment.NewLine);
            TxtLog.ScrollToEnd();
        });
    }

    // ---------------------------------------------------------------- 在线一键获取最新 Release（多源容错）
    private async void BtnFetchLatest_Click(object sender, RoutedEventArgs e)
    {
        if (_busy) return;
        _cts = new CancellationTokenSource();
        string route = SelectedRoute;
        SetBusy(true, "正在连接上游检查最新驱动包（自动切换加速镜像）…");
        PrgMain.IsIndeterminate = true;
        SetSourceHint("正在查询最新 Release，如无法直连 GitHub 将自动切换国内镜像线路…");

        try
        {
            var (rel, workingMirror) = await _ghClient.FetchLatestReleaseWithFallbackAsync(
                AppConstants.DefaultOwner, AppConstants.DefaultRepo, route, AppendLog, _cts.Token);

            var asset = GitHubReleaseClient.SelectBestAssetForDevice(rel, CurrentDeviceCode);
            if (asset is null)
            {
                SetSourceHint($"找到最新版本 {rel.TagName}，但未包含适配驱动包附件，请改用「导入本地驱动包」。", isWarn: true);
                return;
            }

            PrgMain.IsIndeterminate = false;
            PrgMain.Value = 0;
            TxtProgress.Text = $"正在下载 {rel.TagName} · {asset.Name}…";

            var prog = new Progress<DownloadProgressInfo>(p =>
            {
                if (p.TotalBytes > 0)
                    PrgMain.Value = p.Fraction * 100.0;
                double gotMb = p.BytesReceived / 1048576.0;
                double totMb = p.TotalBytes / 1048576.0;
                double spdMb = p.BytesPerSecond / 1048576.0;
                TxtProgress.Text = p.TotalBytes > 0
                    ? $"正在下载 {asset.Name}：{gotMb:F1} / {totMb:F1} MiB（{spdMb:F2} MB/s）"
                    : $"正在下载 {asset.Name}：{gotMb:F1} MiB（{spdMb:F2} MB/s）";
            });

            string downloadDir = Path.Combine(_paths.ProgramDataDir, "downloads");
            string zipPath = await _ghClient.DownloadReleaseAssetWithFallbackAsync(
                rel, asset, downloadDir, route, workingMirror, prog, AppendLog, _cts.Token);

            PrgMain.Value = 100;
            if (LoadLocalZipIntoUi(zipPath, rel.TagName, silentError: false))
            {
                SetSourceHint($"✓ 已从最新 Release ({rel.TagName}) 下载并校验驱动包，点击右下角「一键安装 / 更新驱动」即可。");
            }
        }
        catch (OperationCanceledException)
        {
            AppendLog("已取消在线获取。");
            SetSourceHint("已取消在线获取；你也可以随时点击「导入本地驱动包 (.zip)」进行离线安装。");
        }
        catch (GitHubUnreachableException ex)
        {
            AppendLog($"⚠ 在线获取不可用：{ex.Message}");
            SetSourceHint("⚠ 当前无法访问 GitHub 及加速镜像（可能未联网或网络受限）。请点击上方「导入本地驱动包 (.zip)」，或把桌面驱动包直接拖进本窗口进行离线安装。", isWarn: true);
        }
        catch (Exception ex)
        {
            AppendLog($"✗ 获取驱动包失败：{ex.Message}");
            SetSourceHint($"⚠ 在线获取失败：{ex.Message}。可切换下载线路重试，或点击「导入本地驱动包 (.zip)」离线安装。", isWarn: true);
        }
        finally
        {
            PrgMain.IsIndeterminate = false;
            SetBusy(false);
        }
    }

    // ---------------------------------------------------------------- 本地导入 & 拖放
    private void BtnImportLocal_Click(object sender, RoutedEventArgs e)
    {
        if (_busy) return;
        var dlg = new OpenFileDialog
        {
            Title = "选择 O1 Windows 驱动包 (.zip)",
            Filter = "O1 驱动包 (*.zip)|*.zip|所有文件 (*.*)|*.*"
        };
        string desk = Environment.GetFolderPath(Environment.SpecialFolder.CommonDesktopDirectory);
        if (Directory.Exists(desk))
            dlg.InitialDirectory = desk;
        if (dlg.ShowDialog(this) == true)
        {
            if (LoadLocalZipIntoUi(dlg.FileName, releaseTag: null, silentError: false))
                SetSourceHint($"✓ 已导入本地驱动包：{Path.GetFileName(dlg.FileName)}");
        }
    }

    private void Window_DragOver(object sender, DragEventArgs e)
    {
        e.Effects = e.Data.GetDataPresent(DataFormats.FileDrop) ? DragDropEffects.Copy : DragDropEffects.None;
        e.Handled = true;
    }

    private void Window_Drop(object sender, DragEventArgs e)
    {
        if (_busy || !e.Data.GetDataPresent(DataFormats.FileDrop)) return;
        if (e.Data.GetData(DataFormats.FileDrop) is string[] files && files.Length > 0)
        {
            var zip = files.FirstOrDefault(f => f.EndsWith(".zip", StringComparison.OrdinalIgnoreCase));
            if (zip is not null && LoadLocalZipIntoUi(zip, releaseTag: null, silentError: false))
                SetSourceHint($"✓ 已拖入本地驱动包：{Path.GetFileName(zip)}");
        }
    }

    private bool LoadLocalZipIntoUi(string zipPath, string? releaseTag, bool silentError)
    {
        try
        {
            string dev = CurrentDeviceCode;
            TxtProgress.Text = $"正在校验驱动包 {Path.GetFileName(zipPath)}（SHA256SUMS + 红线 6）…";
            var pack = DriverPackLoader.LoadAndVerify(zipPath, dev, _env.InstalledO1Drivers, _paths.FirmwareSearchDirs);
            _loadedPack = pack;
            _loadedReleaseTag = releaseTag;

            _driverItems.Clear();
            foreach (var d in pack.Drivers)
                _driverItems.Add(new DriverItemViewModel(d));

            string packTag = pack.IsUniversalPack ? $"通用包 → {dev}" : $"单机型包 ({dev})";
            TxtPackSummary.Text = $"驱动包 v{pack.Manifest.Version}  ·  {packTag}  ·  共 {pack.Drivers.Count} 项适配驱动";
            TxtPackSub.Text = $"文件：{Path.GetFileName(pack.ZipPath)}  |  SHA-256={pack.ZipSha256[..16]}…  |  全量校验通过 ✓";
            TxtProgress.Text = "驱动包校验通过，点击右下角「一键安装 / 更新驱动」开始。";

            BtnInstall.IsEnabled = !_busy;
            BtnSelectAll.IsEnabled = !_busy;
            BtnSelectUpgradable.IsEnabled = !_busy;
            BtnSelectNone.IsEnabled = !_busy;

            AppendLog($"✓ 已加载并校验驱动包：{Path.GetFileName(zipPath)}（v{pack.Manifest.Version}，{pack.Drivers.Count} 个驱动）。");
            return true;
        }
        catch (Exception ex)
        {
            AppendLog($"✗ 驱动包校验未通过：{ex.Message}");
            if (!silentError)
            {
                MessageBox.Show(this, $"驱动包校验未通过，已安全中止：\n\n{ex.Message}",
                    "安全校验拦截", MessageBoxButton.OK, MessageBoxImage.Error);
                TxtProgress.Text = "驱动包校验失败";
            }
            return false;
        }
    }

    // ---------------------------------------------------------------- 执行安装
    private async void BtnInstall_Click(object sender, RoutedEventArgs e)
    {
        if (_busy || _loadedPack is null) return;

        if (!_env.IsAdmin)
        {
            MessageBox.Show(this, "当前未以管理员身份运行，无法安装系统驱动。请右键本程序选择「以管理员身份运行」。",
                "需要管理员权限", MessageBoxButton.OK, MessageBoxImage.Warning);
            return;
        }

        if (!_env.IsArm64)
        {
            var r = MessageBox.Show(this,
                $"检测到当前系统架构为 {_env.OsArchitecture}（非 ARM64 玄戒 O1 设备）。\n确定仍要在本机执行安装吗？",
                "非 ARM64 设备确认", MessageBoxButton.YesNo, MessageBoxImage.Warning);
            if (r != MessageBoxResult.Yes) return;
        }

        if (!string.IsNullOrEmpty(_env.DetectedDevice) &&
            !string.Equals(_env.DetectedDevice, CurrentDeviceCode, StringComparison.OrdinalIgnoreCase))
        {
            var r = MessageBox.Show(this,
                $"本机自动识别为 {AppConstants.DeviceDisplayName(_env.DetectedDevice)}，但当前选中的是 {AppConstants.DeviceDisplayName(CurrentDeviceCode)}。\n跨机型混装可能导致显示/触控异常，确定继续吗？",
                "机型不一致警告", MessageBoxButton.YesNo, MessageBoxImage.Warning);
            if (r != MessageBoxResult.Yes) return;
        }

        var selectedKeys = _driverItems.Where(x => x.IsSelected).Select(x => x.Plan.Key).ToHashSet(StringComparer.OrdinalIgnoreCase);
        var opts = new InstallOptions
        {
            SelectedDriverKeys = selectedKeys,
            UpdateCoreFiles = true,
            UpdateGpuRuntime = _loadedPack.HasGpuRuntime,
            ApplySafeRegistry = _loadedPack.RegistryEntries.Count > 0,
            ForceCleanReinstall = ChkForceClean.IsChecked == true,
            SyncToO1DriversPack = true,
            ReleaseTag = _loadedReleaseTag
        };

        if (selectedKeys.Count == 0)
        {
            MessageBox.Show(this, "请至少勾选一项要安装的驱动。", "提示", MessageBoxButton.OK, MessageBoxImage.Information);
            return;
        }

        // 先尝试从 ESP 吸收刚从 Android 提取回来的固件，再检查所选驱动是否仍缺本机闭源固件
        var preAbsorb = EspFirmwareBridge.AbsorbExtractedFirmware(_paths, _cmdRunner, AppendLog);
        if (preAbsorb.AbsorbedCount > 0)
        {
            AppendLog($"✓ 安装前已从 ESP 自动吸收 {preAbsorb.AbsorbedCount} 个固件，刷新驱动状态…");
            LoadLocalZipIntoUi(_loadedPack.ZipPath, _loadedReleaseTag, silentError: true);
        }

        var missingFw = EspFirmwareBridge.FindMissingFirmware(_loadedPack, selectedKeys, _paths, AppendLog);
        if (missingFw.Count > 0)
        {
            bool wroteReq = false;
            string writeErr = "";
            try
            {
                EspFirmwareBridge.WriteFirmwareRequest(
                    _loadedPack.TargetDevice, _loadedPack.Manifest.Version, missingFw, _paths, _cmdRunner, AppendLog);
                wroteReq = true;
            }
            catch (Exception ex)
            {
                writeErr = ex.Message;
                AppendLog($"⚠ 写入 ESP 固件请求失败：{ex.Message}");
            }

            var preview = string.Join("\n", missingFw.Take(10).Select(f => $"  • {Path.GetFileName(f.WinDest)}  ←  {f.AndroidSrc}"));
            if (missingFw.Count > 10)
                preview += $"\n  … 等共 {missingFw.Count} 个文件";

            string statusLine = wroteReq
                ? "✓ 已自动将缺失固件清单写入 ESP:\\O1Firmware\\request.json！"
                : $"⚠ 写入 ESP 失败（{writeErr}）。";

            var choice = MessageBox.Show(
                this,
                $"检测到所选驱动缺少 {missingFw.Count} 个本机原厂固件：\n\n{preview}\n\n{statusLine}\n\n"
                + "请按以下步骤补齐固件（最安全，无需电脑）：\n"
                + "1. 重启手机/平板切回 Android；\n"
                + "2. 打开 KernelSU 管理器 → 模块 → 点击「O1 多系统助手」的 WebUI 按钮；\n"
                + "3. 点击「提取更新固件到 ESP」，完成后重启回 Windows；\n"
                + "4. 重新打开本工具，会自动从 ESP 导入全部固件并完成更新。\n\n"
                + "点击「是」：暂停本次安装并准备重启回 Android（推荐）；\n"
                + "点击「否」：先跳过缺失固件，强制安装其余驱动。",
                "需要从 Android 提取本机固件",
                MessageBoxButton.YesNo,
                MessageBoxImage.Warning);

            if (choice == MessageBoxResult.Yes)
            {
                BtnReboot.Visibility = Visibility.Visible;
                SetSourceHint($"已将 {missingFw.Count} 项固件请求写入 ESP：请重启回 Android → 打开 KernelSU「O1 多系统助手」WebUI 点击提取 → 重启回 Windows 即可自动完成。", isWarn: true);
                TxtProgress.Text = "等待重启回 Android 提取固件…";
                return;
            }
        }

        _cts = new CancellationTokenSource();
        ExpLog.IsExpanded = true;
        BtnReboot.Visibility = Visibility.Collapsed;
        SetBusy(true, "正在安装所选驱动…");
        PrgMain.Value = 0;

        try
        {
            var installer = new DriverInstaller(_cmdRunner, _paths);
            var summary = await installer.InstallAsync(
                _loadedPack,
                opts,
                log: AppendLog,
                progress: (frac, msg) => Dispatcher.InvokeAsync(() =>
                {
                    PrgMain.Value = Math.Clamp(frac * 100.0, 0, 100);
                    TxtProgress.Text = msg;
                }),
                ct: _cts.Token);

            RefreshHostEnvironment();
            if (summary.RebootRequired)
                BtnReboot.Visibility = Visibility.Visible;

            var warnText = summary.Warnings.Count > 0
                ? "\n\n注意事项：\n• " + string.Join("\n• ", summary.Warnings.Take(6))
                : "";
            var rebootHint = summary.RebootRequired
                ? "\n\n部分核心组件需要重启 Windows 后完全生效，建议点击「立即重启 Windows」。"
                : "\n\n建议重启一次 Windows 以确保全部驱动完整生效。";

            MessageBox.Show(this,
                $"驱动安装/更新完成！\n成功：{summary.PassedCount} 项   |   警告：{summary.WarnCount} 项   |   失败：{summary.FailedCount} 项\n完整日志：{summary.LogFilePath}{warnText}{rebootHint}",
                summary.Success ? "安装完成" : "安装完成（存在警告/错误）",
                MessageBoxButton.OK,
                summary.WarnCount == 0 && summary.FailedCount == 0 ? MessageBoxImage.Information : MessageBoxImage.Warning);
        }
        catch (OperationCanceledException)
        {
            AppendLog("安装操作已被用户取消。");
            TxtProgress.Text = "安装已取消";
        }
        catch (Exception ex)
        {
            AppendLog($"✗ 安装失败：{ex}");
            MessageBox.Show(this, $"驱动安装过程中发生错误：\n{ex.Message}", "安装失败", MessageBoxButton.OK, MessageBoxImage.Error);
        }
        finally
        {
            SetBusy(false);
        }
    }

    // ---------------------------------------------------------------- 辅助事件
    private void CmbDevice_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_suppressDeviceEvent) return;
        if (_loadedPack is not null)
            LoadLocalZipIntoUi(_loadedPack.ZipPath, _loadedReleaseTag, silentError: false);
    }

    private void BtnRescan_Click(object sender, RoutedEventArgs e)
    {
        RefreshHostEnvironment();
        AppendLog("已重新检测本机环境与已安装 O1 驱动。");
    }

    private void BtnSelectAll_Click(object sender, RoutedEventArgs e)
    {
        foreach (var item in _driverItems) item.IsSelected = true;
    }

    private void BtnSelectUpgradable_Click(object sender, RoutedEventArgs e)
    {
        foreach (var item in _driverItems)
            item.IsSelected = item.Plan.StatusBadge is "可升级" or "未安装" or "需清理降级";
    }

    private void BtnSelectNone_Click(object sender, RoutedEventArgs e)
    {
        foreach (var item in _driverItems) item.IsSelected = false;
    }

    private void BtnCancel_Click(object sender, RoutedEventArgs e) => _cts?.Cancel();

    private void BtnReboot_Click(object sender, RoutedEventArgs e)
    {
        var r = MessageBox.Show(this, "确定现在重启 Windows 吗？请先保存未保存的文档。",
            "重启确认", MessageBoxButton.YesNo, MessageBoxImage.Question);
        if (r == MessageBoxResult.Yes)
        {
            Process.Start(new ProcessStartInfo("shutdown.exe", "/r /t 3") { UseShellExecute = false, CreateNoWindow = true });
        }
    }

    private void BtnTheme_Click(object sender, RoutedEventArgs e)
    {
        var app = (App)Application.Current;
        bool nextDark = !app.IsDarkTheme;
        app.ApplyTheme(nextDark);
        BtnTheme.Content = nextDark ? "浅色主题" : "深色主题";
    }

    private void BtnSponsor_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new SponsorDialog { Owner = this };
        dlg.ShowDialog();
    }

    private void BtnCopyLog_Click(object sender, RoutedEventArgs e)
    {
        try { Clipboard.SetText(TxtLog.Text); } catch { }
    }

    private void BtnOpenLogDir_Click(object sender, RoutedEventArgs e)
    {
        string logDir = Path.Combine(_paths.ProgramDataDir, "logs");
        Directory.CreateDirectory(logDir);
        try { Process.Start(new ProcessStartInfo("explorer.exe", logDir) { UseShellExecute = true }); } catch { }
    }
}
