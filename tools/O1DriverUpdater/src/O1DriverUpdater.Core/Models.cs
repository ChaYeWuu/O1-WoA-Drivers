using System.Text.Json.Serialization;

namespace O1DriverUpdater.Core;

public static class AppConstants
{
    public const string AppName = "O1 驱动更新工具";
    public const string AppVersion = "1.2.1";
    public const string DefaultOwner = "ayyy7128";
    public const string DefaultRepo = "O1-WoA-Drivers";
    public const string DriverPackSchema = "o1_woa_driverpack_v1";

    public static readonly string[] DefaultMirrors =
    [
        "https://gh-proxy.com/",
        "https://ghfast.top/",
        "https://ghproxy.net/"
    ];

    public static readonly string[] SupportedDevices = ["jinghu", "dijun", "violin"];

    public static string DeviceDisplayName(string code) => code.ToLowerInvariant() switch
    {
        "jinghu" => "小米平板 7 Ultra (jinghu)",
        "dijun" => "小米 15S Pro (dijun)",
        "violin" => "小米平板 7S Pro (violin)",
        _ => string.IsNullOrWhiteSpace(code) ? "未识别机型" : $"未知机型 ({code})"
    };

    public static readonly string[] AudioHaloFirmwareFiles =
    [
        "cs35l43-dsp1-spk-prot.wmfw",
        "cs35l45-dsp1-spk-prot.wmfw",
        "WUL-cs35l43-dsp1-spk-prot.bin",
        "WUR-cs35l43-dsp1-spk-prot.bin",
        "WDL-cs35l43-dsp1-spk-prot.bin",
        "WDR-cs35l43-dsp1-spk-prot.bin",
        "TUL-cs35l45-dsp1-spk-prot.bin",
        "TUR-cs35l45-dsp1-spk-prot.bin",
        "TDL-cs35l45-dsp1-spk-prot.bin",
        "TDR-cs35l45-dsp1-spk-prot.bin",
        "TUL-cs35l45-delta-music-spk-prot.bin",
        "TUR-cs35l45-delta-music-spk-prot.bin",
        "TDL-cs35l45-delta-music-spk-prot.bin",
        "TDR-cs35l45-delta-music-spk-prot.bin",
        "crus_calr.bin"
    ];

    /// <summary>
    /// 向下兼容兜底：当旧版驱动包 manifest.json 未声明 device_firmware 字段时，自动按机型提供默认固件声明清单。
    /// </summary>
    public static List<ManifestDeviceFirmwareEntry> GetDefaultDeviceFirmware(string device)
    {
        var dev = (device ?? "").Trim().ToLowerInvariant();
        var list = new List<ManifestDeviceFirmwareEntry>
        {
            new() { Id = "mt6639_patch", AndroidSrc = "/vendor/firmware/WIFI_MT6639_PATCH_MCU_x12_dx3_1_hdr.bin", WinDest = "Windows/System32/drivers/mt6639_patch.bin", RequiredBy = ["o1wifi"], Note = "MT6639 Wi-Fi 7 MCU 补丁" },
            new() { Id = "mt6639_ram", AndroidSrc = "/vendor/firmware/WIFI_RAM_CODE_MT6639_x12_dx3_1.bin", WinDest = "Windows/System32/drivers/mt6639_ram.bin", RequiredBy = ["o1wifi"], Note = "MT6639 Wi-Fi 7 RAM 固件" },
            new() { Id = "mt6639_nvram", AndroidSrc = "/mnt/vendor/nvdata/APCFG/APRDEB/WIFI", WinDest = "Windows/System32/drivers/mt6639_nvram.bin", RequiredBy = ["o1wifi"], Note = "本机出厂 Wi-Fi NVRAM 校准" },
            new() { Id = "mt6639_bt", AndroidSrc = "/vendor/firmware/BT_RAM_CODE_MT6639_x12_dx3_1_hdr.bin", WinDest = "Windows/System32/drivers/BT_RAM_CODE_MT6639_x12_dx3_1_hdr.bin", RequiredBy = ["o1bt"], Note = "MT6639 蓝牙 5.4 固件" },
            new() { Id = "mali_csffw", AndroidSrc = "/vendor/firmware/mali_csffw.bin", WinDest = "Windows/System32/drivers/mali_csffw.bin", RequiredBy = ["o1gpu"], Note = "Mali Immortalis-G925 CSF 固件" },
        };
        if (dev == "violin")
        {
            list.Add(new() { Id = "o1touch_violin_fw", AndroidSrc = "/odm/firmware/novatek_nt36536_violin_fw_tm00.bin", AndroidGlobs = ["/odm/firmware/novatek_nt36536*.bin", "/vendor/firmware/novatek_nt36536*.bin"], WinDest = "Windows/System32/drivers/o1touch_fw.bin", RequiredBy = ["o1touch"], Note = "Pad 7S Pro Novatek 触控固件" });
        }
        if (dev is "jinghu" or "violin")
        {
            list.Add(new() { Id = "o1pogo_fw", AndroidSrc = "/odm/firmware/MCU_Upgrade.bin", AndroidGlobs = ["/odm/firmware/*8030*.bin", "/vendor/firmware/*8030*.bin", "/odm/firmware/*nanosic*.bin"], WinDest = "Windows/System32/drivers/o1pogo_fw.bin", RequiredBy = ["o1pogo"], Optional = true, Note = "Pogo 键盘 MCU 固件" });
        }
        if (dev == "jinghu")
        {
            foreach (var f in AudioHaloFirmwareFiles)
            {
                string src = f == "crus_calr.bin" ? "/mnt/vendor/persist/audio/crus_calr.bin" : $"/odm/firmware/{f}";
                list.Add(new()
                {
                    Id = Path.GetFileNameWithoutExtension(f).Replace('.', '_'),
                    AndroidSrc = src,
                    WinDest = $"Windows/O1Drivers/o1audio/fw/{f}",
                    RequiredBy = ["o1audio"],
                    Note = f == "crus_calr.bin" ? "本机 8 扬声器 ReDC 校准" : "Cirrus Halo DSP 音频固件"
                });
            }
        }
        if (dev == "dijun")
        {
            foreach (var (file, opt, note) in new (string, bool, string)[]
            {
                ("cs35l43-dsp1-spk-prot.wmfw", false, "Cirrus CS35L43 Halo DSP 固件"),
                ("B-cs35l43-dsp1-spk-prot.bin", false, "dijun 底部扬声器 CS35L43 调音"),
                ("T-cs35l43-dsp1-spk-prot.bin", false, "dijun 顶部扬声器 CS35L43 调音"),
                ("B-cs35l43-delta-music-spk-prot.bin", true, "dijun 底部扬声器音乐增量调音"),
                ("T-cs35l43-delta-music-spk-prot.bin", true, "dijun 顶部扬声器音乐增量调音"),
                ("crus_calr.bin", true, "本机出厂扬声器 ReDC 校准"),
            })
            {
                string src = file == "crus_calr.bin" ? "/mnt/vendor/persist/audio/crus_calr.bin" : $"/odm/firmware/{file}";
                list.Add(new()
                {
                    Id = Path.GetFileNameWithoutExtension(file).Replace('.', '_'),
                    AndroidSrc = src,
                    WinDest = $"Windows/O1Drivers/o1audio/fw/{file}",
                    RequiredBy = ["o1audio"],
                    Optional = opt,
                    Note = note
                });
            }
        }
        return list;
    }
}

public sealed class SafetyViolationException : Exception
{
    public SafetyViolationException(string message) : base(message) { }
}

public sealed class PackageValidationException : Exception
{
    public PackageValidationException(string message, Exception? inner = null) : base(message, inner) { }
}

public sealed class GitHubUnreachableException : Exception
{
    public GitHubUnreachableException(string message, Exception? inner = null) : base(message, inner) { }
}

// ---------------------------------------------------------------- Manifest JSON DTOs
public sealed class DriverPackManifest
{
    [JsonPropertyName("schema")] public string Schema { get; set; } = "";
    [JsonPropertyName("device")] public string Device { get; set; } = "";
    [JsonPropertyName("devices")] public List<string>? Devices { get; set; }
    [JsonPropertyName("version")] public string Version { get; set; } = "";
    [JsonPropertyName("windows_build_min")] public string? WindowsBuildMin { get; set; }
    [JsonPropertyName("drivers")] public List<ManifestDriverEntry> Drivers { get; set; } = [];
    [JsonPropertyName("files")] public List<ManifestFileEntry>? Files { get; set; }
    [JsonPropertyName("registry")] public List<ManifestRegistryEntry>? Registry { get; set; }
    [JsonPropertyName("certificates")] public List<string>? Certificates { get; set; }
    [JsonPropertyName("device_firmware")] public List<ManifestDeviceFirmwareEntry>? DeviceFirmware { get; set; }
    [JsonPropertyName("bcd")] public Dictionary<string, object>? Bcd { get; set; }
    [JsonPropertyName("storufs")] public ManifestStorufsInfo? Storufs { get; set; }
}

public sealed class ManifestDeviceFirmwareEntry
{
    [JsonPropertyName("id")] public string? Id { get; set; }
    [JsonPropertyName("android_src")] public string? AndroidSrc { get; set; }
    [JsonPropertyName("android_globs")] public List<string>? AndroidGlobs { get; set; }
    [JsonPropertyName("win_dest")] public string WinDest { get; set; } = "";
    [JsonPropertyName("devices")] public List<string>? Devices { get; set; }
    [JsonPropertyName("required_by")] public List<string>? RequiredBy { get; set; }
    [JsonPropertyName("optional")] public bool Optional { get; set; }
    [JsonPropertyName("note")] public string? Note { get; set; }
}

public sealed class ManifestDriverEntry
{
    [JsonPropertyName("inf")] public string Inf { get; set; } = "";
    [JsonPropertyName("class")] public string Class { get; set; } = "";
    [JsonPropertyName("name")] public string? Name { get; set; }
    [JsonPropertyName("devices")] public List<string>? Devices { get; set; }
}

public sealed class ManifestFileEntry
{
    [JsonPropertyName("src")] public string Src { get; set; } = "";
    [JsonPropertyName("dest")] public string Dest { get; set; } = "";
    [JsonPropertyName("class")] public string? Class { get; set; }
    [JsonPropertyName("name")] public string? Name { get; set; }
    [JsonPropertyName("devices")] public List<string>? Devices { get; set; }
}

public sealed class ManifestRegistryEntry
{
    [JsonPropertyName("file")] public string File { get; set; } = "";
    [JsonPropertyName("hive")] public string Hive { get; set; } = "";
    [JsonPropertyName("devices")] public List<string>? Devices { get; set; }
}

public sealed class ManifestStorufsInfo
{
    [JsonPropertyName("patcher_variant")] public string? PatcherVariant { get; set; }
}

// ---------------------------------------------------------------- Runtime / UI Models
public sealed class InstalledDriverRecord
{
    public string OemInfName { get; set; } = "";
    public string FullPath { get; set; } = "";
    public string Version { get; set; } = "";
    public string Date { get; set; } = "";
    public string Provider { get; set; } = "";
    public List<string> HardwareIds { get; set; } = [];
}

public sealed class HostEnvironmentInfo
{
    public string DetectedDevice { get; set; } = "";
    public string DetectionSource { get; set; } = "";
    public string SmbiosProduct { get; set; } = "";
    public string SmbiosSku { get; set; } = "";
    public string SmbiosBoard { get; set; } = "";
    public string OsArchitecture { get; set; } = "";
    public string OsVersion { get; set; } = "";
    public bool IsArm64 { get; set; }
    public bool IsAdmin { get; set; }
    public bool? TestSigningEnabled { get; set; }
    public UpdaterState? LastState { get; set; }
    public List<InstalledDriverRecord> InstalledO1Drivers { get; set; } = [];
}

public sealed class DriverComponentPlan
{
    public string Key { get; set; } = "";
    public string DisplayName { get; set; } = "";
    public string DriverClass { get; set; } = "";
    public string InfRelativePath { get; set; } = "";
    public string PackageVersion { get; set; } = "";
    public string InstalledVersion { get; set; } = "";
    public List<string> InstalledOemInfs { get; set; } = [];
    public List<string> HardwareIds { get; set; } = [];
    public List<string> MissingFirmwareHints { get; set; } = [];
    public string StatusBadge { get; set; } = "";
    public bool IsSelected { get; set; } = true;
    public bool IsDowngrade { get; set; }
}

public sealed class LoadedDriverPack
{
    public string ZipPath { get; set; } = "";
    public string ZipSha256 { get; set; } = "";
    public string ZipPrefix { get; set; } = "";
    public string TargetDevice { get; set; } = "";
    public bool IsUniversalPack { get; set; }
    public DriverPackManifest Manifest { get; set; } = new();
    public Dictionary<string, string> FileSha256Map { get; set; } = new(StringComparer.Ordinal);
    public List<DriverComponentPlan> Drivers { get; set; } = [];
    public List<ManifestFileEntry> Files { get; set; } = [];
    public List<ManifestRegistryEntry> RegistryEntries { get; set; } = [];
    public List<string> Certificates { get; set; } = [];
    public List<ManifestDeviceFirmwareEntry> DeviceFirmware { get; set; } = [];
    public bool HasDeclaredDeviceFirmware { get; set; }
    public bool HasGpuRuntime { get; set; }
    public bool HasO1Dpu { get; set; }
    public bool HasO1BtnSlide { get; set; }
}

public sealed class ReleaseAssetInfo
{
    public string Name { get; set; } = "";
    public string DownloadUrl { get; set; } = "";
    public long Size { get; set; }
    public string? ExpectedSha256 { get; set; }
}

public sealed class ReleaseInfo
{
    public string TagName { get; set; } = "";
    public string Name { get; set; } = "";
    public string Body { get; set; } = "";
    public DateTimeOffset PublishedAt { get; set; }
    public bool IsPrerelease { get; set; }
    public string HtmlUrl { get; set; } = "";
    public List<ReleaseAssetInfo> DriverPackAssets { get; set; } = [];
    public ReleaseAssetInfo? Sha256SumsAsset { get; set; }

    public string DisplayTitle =>
        $"{TagName}{(IsPrerelease ? " [预发布]" : " [正式版]")}  ·  {PublishedAt.ToLocalTime():yyyy-MM-dd}";
}

public sealed class DownloadProgressInfo
{
    public long BytesReceived { get; set; }
    public long TotalBytes { get; set; }
    public double BytesPerSecond { get; set; }
    public double Fraction => TotalBytes > 0 ? Math.Clamp((double)BytesReceived / TotalBytes, 0, 1) : 0;
}

public sealed class InstallOptions
{
    public HashSet<string> SelectedDriverKeys { get; set; } = new(StringComparer.OrdinalIgnoreCase);
    public bool UpdateCoreFiles { get; set; } = true;
    public bool UpdateGpuRuntime { get; set; } = true;
    public bool ApplySafeRegistry { get; set; } = true;
    public bool ForceCleanReinstall { get; set; } = false;
    public bool SyncToO1DriversPack { get; set; } = true;
    public string? ReleaseTag { get; set; }
}

public sealed class ComponentInstallOutcome
{
    public string Name { get; set; } = "";
    public string Category { get; set; } = "";
    public string Status { get; set; } = ""; // OK | REBOOT | WARN | SKIP | FAIL
    public string Detail { get; set; } = "";
}

public sealed class InstallSummary
{
    public bool Success { get; set; }
    public bool RebootRequired { get; set; }
    public int PassedCount { get; set; }
    public int WarnCount { get; set; }
    public int FailedCount { get; set; }
    public string LogFilePath { get; set; } = "";
    public List<ComponentInstallOutcome> Outcomes { get; set; } = [];
    public List<string> Warnings { get; set; } = [];
    public int AbsorbedEspFirmwareCount { get; set; }
    public List<ManifestDeviceFirmwareEntry> MissingDeclaredFirmware { get; set; } = [];
    public bool FirmwareRequestWrittenToEsp { get; set; }
}

public sealed class UpdaterState
{
    public string Version { get; set; } = "";
    public string? ReleaseTag { get; set; }
    public string Device { get; set; } = "";
    public string ZipSha256 { get; set; } = "";
    public string InstalledAt { get; set; } = "";
    public List<string> InstalledDrivers { get; set; } = [];
}
