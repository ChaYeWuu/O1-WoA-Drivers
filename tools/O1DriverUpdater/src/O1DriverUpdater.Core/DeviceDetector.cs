using System.Runtime.InteropServices;
using System.Security.Principal;
using System.Text.Json;
using Microsoft.Win32;

namespace O1DriverUpdater.Core;

public static class DeviceDetector
{
    public const string StateFilePath = @"C:\O1DriversPack\updater_state.json";

    public static HostEnvironmentInfo DetectHost(ICommandRunner? runner = null)
    {
        var info = new HostEnvironmentInfo
        {
            OsArchitecture = RuntimeInformation.OSArchitecture.ToString(),
            OsVersion = Environment.OSVersion.VersionString,
            IsArm64 = RuntimeInformation.OSArchitecture == Architecture.Arm64,
            IsAdmin = IsAdministrator()
        };

        try
        {
            using var bios = Registry.LocalMachine.OpenSubKey(@"HARDWARE\DESCRIPTION\System\BIOS");
            if (bios is not null)
            {
                info.SmbiosProduct = Convert.ToString(bios.GetValue("SystemProductName")) ?? "";
                info.SmbiosSku = Convert.ToString(bios.GetValue("SystemSKU")) ?? "";
                info.SmbiosBoard = Convert.ToString(bios.GetValue("BaseBoardProduct")) ?? "";
                var sysVer = Convert.ToString(bios.GetValue("SystemVersion")) ?? "";
                var sysFam = Convert.ToString(bios.GetValue("SystemFamily")) ?? "";
                var combined = $"{info.SmbiosProduct} {info.SmbiosSku} {info.SmbiosBoard} {sysVer} {sysFam}";
                var (dev, src) = MatchDeviceFromSmbios(combined);
                if (!string.IsNullOrEmpty(dev))
                {
                    info.DetectedDevice = dev;
                    info.DetectionSource = src;
                }
            }
        }
        catch
        {
            // ignore registry read error on restricted hosts
        }

        if (string.IsNullOrEmpty(info.DetectedDevice))
        {
            try
            {
                using var acpi = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Enum\ACPI");
                if (acpi is not null)
                {
                    var names = acpi.GetSubKeyNames();
                    var (dev, src) = MatchDeviceFromAcpiSubkeys(names);
                    if (!string.IsNullOrEmpty(dev))
                    {
                        info.DetectedDevice = dev;
                        info.DetectionSource = src;
                    }
                }
            }
            catch
            {
                // ignore
            }
        }

        info.TestSigningEnabled = DetectTestSigning(runner);
        info.LastState = LoadState();
        info.InstalledO1Drivers = ScanInstalledO1OemInfs(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), "INF"));
        return info;
    }

    public static (string Device, string Source) MatchDeviceFromSmbios(string combined)
    {
        var s = combined.ToLowerInvariant();
        if (s.Contains("jinghu") || s.Contains("pad 7 ultra") || s.Contains("25032rp42c"))
            return ("jinghu", "SMBIOS 匹配");
        if (s.Contains("dijun") || s.Contains("15s pro") || s.Contains("25042pn24c"))
            return ("dijun", "SMBIOS 匹配");
        if (s.Contains("violin") || s.Contains("o81a") || s.Contains("pad 7s pro") || s.Contains("25053rp5cc"))
            return ("violin", "SMBIOS 匹配");
        return ("", "");
    }

    public static (string Device, string Source) MatchDeviceFromAcpiSubkeys(IEnumerable<string> subkeyNames)
    {
        var set = new HashSet<string>(subkeyNames, StringComparer.OrdinalIgnoreCase);
        if (set.Contains("XRNG9916"))
            return ("jinghu", "ACPI (XRNG9916)");
        if (set.Contains("XRNG3910"))
            return ("dijun", "ACPI (XRNG3910)");
        if (set.Contains("XRNG3653"))
            return ("violin", "ACPI (XRNG3653)");
        return ("", "");
    }

    public static List<InstalledDriverRecord> ScanInstalledO1OemInfs(string windowsInfDir)
    {
        var list = new List<InstalledDriverRecord>();
        if (!Directory.Exists(windowsInfDir))
            return list;

        foreach (var path in Directory.EnumerateFiles(windowsInfDir, "oem*.inf"))
        {
            try
            {
                var (text, _) = InfParser.ReadInfText(path);
                if (!text.Contains("XRNG", StringComparison.OrdinalIgnoreCase) &&
                    !text.Contains("o1", StringComparison.OrdinalIgnoreCase))
                {
                    continue;
                }
                var meta = InfParser.ParseText(text);
                if (meta.HardwareIds.Count == 0)
                    continue;
                list.Add(new InstalledDriverRecord
                {
                    OemInfName = Path.GetFileName(path),
                    FullPath = path,
                    Version = meta.DriverVersion,
                    Date = meta.DriverDate,
                    Provider = meta.Provider,
                    HardwareIds = meta.HardwareIds
                });
            }
            catch
            {
                // skip unreadable oem inf
            }
        }
        return list;
    }

    public static bool? DetectTestSigning(ICommandRunner? runner)
    {
        if (runner is null)
            return null;
        try
        {
            var bcd = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.System), "bcdedit.exe");
            if (!File.Exists(bcd)) return null;
            var res = runner.Run(bcd, "/enum {current}");
            if (res.ExitCode != 0) return null;
            foreach (var line in res.Output.Split('\n'))
            {
                var trimmed = line.Trim();
                if (trimmed.StartsWith("testsigning", StringComparison.OrdinalIgnoreCase))
                    return trimmed.Contains("Yes", StringComparison.OrdinalIgnoreCase) || trimmed.Contains("是");
            }
            return false;
        }
        catch
        {
            return null;
        }
    }

    public static bool IsAdministrator()
    {
        try
        {
            using var id = WindowsIdentity.GetCurrent();
            return new WindowsPrincipal(id).IsInRole(WindowsBuiltInRole.Administrator);
        }
        catch
        {
            return false;
        }
    }

    public static UpdaterState? LoadState(string path = StateFilePath)
    {
        try
        {
            if (!File.Exists(path)) return null;
            return JsonSerializer.Deserialize<UpdaterState>(File.ReadAllText(path));
        }
        catch
        {
            return null;
        }
    }

    public static void SaveState(UpdaterState state, string path = StateFilePath)
    {
        var dir = Path.GetDirectoryName(path);
        if (!string.IsNullOrEmpty(dir))
            Directory.CreateDirectory(dir);
        var json = JsonSerializer.Serialize(state, new JsonSerializerOptions { WriteIndented = true });
        File.WriteAllText(path, json);
    }
}
