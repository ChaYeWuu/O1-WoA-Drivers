using System.Text.RegularExpressions;

namespace O1DriverUpdater.Core;

/// <summary>
/// 代码级不可绕过的安全红线校验（严格对齐 docs/RELEASE_SPEC.md 与 o1deployer/packages/manifest.py）。
/// </summary>
public static class SafetyGuard
{
    public static readonly HashSet<string> UniversalPackDevices = new(StringComparer.OrdinalIgnoreCase)
    {
        "all", "o1", "xring_o1"
    };

    public static readonly HashSet<string> AllowedDriverClasses = new(StringComparer.Ordinal)
    {
        "boot_critical", "optional", "desktop_bundle"
    };

    public static readonly string[] AllowedFileDestPrefixes =
    [
        "Windows/System32/drivers/",
        "Windows/Panther/",
        "Windows/O1Drivers/",
        "Windows/O1Test/",
        "Windows/System32/",
        "O1DriversPack/"
    ];

    public static readonly string[] AllowedAndroidFirmwarePrefixes =
    [
        "/vendor/firmware/",
        "/odm/firmware/",
        "/mnt/vendor/nvdata/",
        "/mnt/vendor/persist/",
        "/system/vendor/firmware/"
    ];

    public static readonly string[] AllowedDeviceFirmwareWinDestPrefixes =
    [
        "Windows/System32/drivers/",
        "Windows/O1Drivers/"
    ];

    private static readonly Regex SafeAndroidPathRegex = new(@"^/[A-Za-z0-9/._-]+$", RegexOptions.Compiled);
    private static readonly Regex SafeAndroidGlobRegex = new(@"^/[A-Za-z0-9/._*?-]+$", RegexOptions.Compiled);
    private static readonly Regex SafeFwIdRegex = new(@"^[A-Za-z0-9._-]+$", RegexOptions.Compiled);

    public static readonly HashSet<string> AllowedRegistryHives = new(StringComparer.OrdinalIgnoreCase)
    {
        "SYSTEM", "SOFTWARE", "DEFAULT"
    };

    /// <summary>
    /// 在线更新时必须跳过的离线装机专用文件（绝不覆盖/污染已运行的 Windows 系统）。
    /// </summary>
    public static bool IsOfflineOnlyFileDest(string normalizedDest)
    {
        var lower = normalizedDest.ToLowerInvariant();
        return lower.StartsWith("windows/panther/", StringComparison.Ordinal)
            || lower.EndsWith("/o1_driver_report.cmd", StringComparison.Ordinal);
    }

    public static string NormalizeRelativePath(string raw, string context)
    {
        var norm = raw.Replace('\\', '/').Trim();
        if (string.IsNullOrEmpty(norm) || norm.StartsWith('/') || norm.EndsWith('/'))
            throw new PackageValidationException($"{context} 路径非法：{raw}");
        if (norm.Contains(':'))
            throw new PackageValidationException($"{context} 不允许盘符或绝对路径：{raw}");
        var parts = norm.Split('/', StringSplitOptions.RemoveEmptyEntries);
        if (parts.Any(p => p is "." or ".."))
            throw new PackageValidationException($"{context} 禁止路径穿越（..）：{raw}");
        return string.Join('/', parts);
    }

    /// <summary>
    /// 红线 6：严禁驱动包内包含或覆写任何 storufs.sys。
    /// </summary>
    public static void AssertNotStorufs(string path, string context)
    {
        var fileName = Path.GetFileName(path.Replace('\\', '/'));
        if (string.Equals(fileName, "storufs.sys", StringComparison.OrdinalIgnoreCase))
            throw new SafetyViolationException($"红线 6 拦截（{context}）：禁止携带或覆盖 storufs.sys，系统必须保留本机动态补丁版！");
    }

    public static string NormalizeAndValidateFileDest(string dest)
    {
        var d = dest.Replace('\\', '/').TrimStart('/');
        if (string.IsNullOrEmpty(d) || d.EndsWith('/') || d.Contains(':'))
            throw new PackageValidationException($"files.dest 路径非法：{dest}");
        var parts = d.Split('/', StringSplitOptions.RemoveEmptyEntries);
        if (parts.Any(p => p is "." or ".."))
            throw new PackageValidationException($"files.dest 禁止路径穿越：{dest}");
        var normalized = string.Join('/', parts);
        AssertNotStorufs(normalized, "files.dest");
        if (!AllowedFileDestPrefixes.Any(p => normalized.StartsWith(p, StringComparison.Ordinal)))
            throw new PackageValidationException($"files.dest 不在允许白名单内：{dest}");
        return normalized;
    }

    public static string NormalizeAndValidateDeviceFirmwareWinDest(string dest)
    {
        var d = (dest ?? "").Replace('\\', '/').TrimStart('/');
        if (string.IsNullOrEmpty(d) || d.EndsWith('/') || d.Contains(':'))
            throw new PackageValidationException($"device_firmware.win_dest 路径非法：{dest}");
        var parts = d.Split('/', StringSplitOptions.RemoveEmptyEntries);
        if (parts.Any(p => p is "." or ".."))
            throw new PackageValidationException($"device_firmware.win_dest 禁止路径穿越：{dest}");
        var normalized = string.Join('/', parts);
        AssertNotStorufs(normalized, "device_firmware.win_dest");
        if (!AllowedDeviceFirmwareWinDestPrefixes.Any(p => normalized.StartsWith(p, StringComparison.Ordinal)))
            throw new PackageValidationException($"device_firmware.win_dest 不在允许白名单内：{dest}");
        return normalized;
    }

    public static ManifestDeviceFirmwareEntry NormalizeAndValidateDeviceFirmware(ManifestDeviceFirmwareEntry item, int index)
    {
        string ctx = $"device_firmware[{index}]";
        string winDest = NormalizeAndValidateDeviceFirmwareWinDest(item.WinDest);
        string src = (item.AndroidSrc ?? "").Trim();
        var globs = (item.AndroidGlobs ?? [])
            .Select(g => (g ?? "").Trim())
            .Where(g => !string.IsNullOrEmpty(g))
            .ToList();

        if (string.IsNullOrEmpty(src) && globs.Count == 0)
            throw new PackageValidationException($"{ctx} 至少需要提供 android_src 或 android_globs");

        if (!string.IsNullOrEmpty(src))
        {
            if (src.Contains("..", StringComparison.Ordinal)
                || !AllowedAndroidFirmwarePrefixes.Any(p => src.StartsWith(p, StringComparison.Ordinal))
                || !SafeAndroidPathRegex.IsMatch(src))
                throw new SafetyViolationException($"{ctx}.android_src 不在允许只读目录白名单内：{src}");
        }

        foreach (var g in globs)
        {
            if (g.Contains("..", StringComparison.Ordinal)
                || !AllowedAndroidFirmwarePrefixes.Any(p => g.StartsWith(p, StringComparison.Ordinal))
                || !SafeAndroidGlobRegex.IsMatch(g))
                throw new SafetyViolationException($"{ctx}.android_globs 不在允许只读目录白名单内：{g}");
        }

        string id = string.IsNullOrWhiteSpace(item.Id) ? Path.GetFileName(winDest) : item.Id!.Trim();
        if (!SafeFwIdRegex.IsMatch(id))
            throw new PackageValidationException($"{ctx}.id 格式非法：{id}");

        return new ManifestDeviceFirmwareEntry
        {
            Id = id,
            AndroidSrc = src,
            AndroidGlobs = globs,
            WinDest = winDest,
            Devices = item.Devices,
            RequiredBy = item.RequiredBy,
            Optional = item.Optional,
            Note = item.Note
        };
    }

    public static bool ItemMatchesDevice(List<string>? itemDevices, string targetDevice)
    {
        if (itemDevices is null)
            return true;
        return itemDevices.Any(d => string.Equals(d, targetDevice, StringComparison.OrdinalIgnoreCase));
    }

    public static bool IsSafeOnlineRegistrySection(string sectionHeader)
    {
        // 只允许 HKLM\SYSTEM / HKLM\SOFTWARE，且严格跳过离线专用的 storufs / DriverDatabase / Setup / OOBE / CrashControl
        var m = Regex.Match(sectionHeader.Trim(), @"^\[(-?)(HKEY_LOCAL_MACHINE|HKLM)\\(SYSTEM|SOFTWARE)(\\[^\]]*)?\]$", RegexOptions.IgnoreCase);
        if (!m.Success)
            return false;
        var rest = (m.Groups[4].Value ?? "").ToLowerInvariant();
        if (rest.Contains("\\services\\storufs")
            || rest.Contains("\\driverdatabase\\")
            || rest.Contains("\\control\\storport")
            || rest.Contains("\\services\\partmgr")
            || rest.Contains("\\services\\mountmgr")
            || rest.Contains("\\setup\\image based setup")
            || rest.Contains("\\currentversion\\oobe"))
        {
            return false;
        }
        return true;
    }
}
