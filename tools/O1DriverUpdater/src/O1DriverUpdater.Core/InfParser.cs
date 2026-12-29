using System.Text;
using System.Text.RegularExpressions;

namespace O1DriverUpdater.Core;

public sealed class ParsedInfMetadata
{
    public string DriverDate { get; set; } = "";
    public string DriverVersion { get; set; } = "";
    public string Provider { get; set; } = "";
    public List<string> HardwareIds { get; set; } = [];
    public List<string> SourceDiskFiles { get; set; } = [];
}

public sealed class FirmwareStageResult
{
    public List<string> StagedFromLocal { get; set; } = [];
    public List<string> SkippedMissingBins { get; set; } = [];
}

public static partial class InfParser
{
    [GeneratedRegex(@"^\s*DriverVer\s*=\s*([^,\s;]+)\s*,\s*([0-9]+(?:\.[0-9]+){1,3})", RegexOptions.IgnoreCase)]
    private static partial Regex DriverVerRegex();

    [GeneratedRegex(@"(ACPI\\[A-Za-z0-9_]+|HID\\[A-Za-z0-9_&]+|ROOT\\[A-Za-z0-9_]+)", RegexOptions.IgnoreCase)]
    private static partial Regex HardwareIdRegex();

    public static (string Text, Encoding Encoding) ReadInfText(string path)
    {
        var raw = File.ReadAllBytes(path);
        return DecodeInfBytes(raw);
    }

    public static (string Text, Encoding Encoding) DecodeInfBytes(byte[] raw)
    {
        if (raw.Length >= 2 && raw[0] == 0xFF && raw[1] == 0xFE)
            return (Encoding.Unicode.GetString(raw, 2, raw.Length - 2), new UnicodeEncoding(false, true));
        if (raw.Length >= 2 && raw[0] == 0xFE && raw[1] == 0xFF)
            return (Encoding.BigEndianUnicode.GetString(raw, 2, raw.Length - 2), new UnicodeEncoding(true, true));
        if (raw.Length >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF)
            return (Encoding.UTF8.GetString(raw, 3, raw.Length - 3), new UTF8Encoding(true));
        return (Encoding.UTF8.GetString(raw), new UTF8Encoding(false));
    }

    public static ParsedInfMetadata ParseText(string text)
    {
        var meta = new ParsedInfMetadata();
        var hwSet = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var sdfSet = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var stringsMap = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        string section = "";
        string rawProvider = "";

        foreach (var rawLine in text.Split('\n'))
        {
            var line = rawLine.TrimEnd('\r');
            var stripped = StripComment(line).Trim();
            if (string.IsNullOrEmpty(stripped))
                continue;

            if (stripped.StartsWith('[') && stripped.EndsWith(']'))
            {
                section = stripped[1..^1].Trim().ToLowerInvariant();
                continue;
            }

            if (section == "version")
            {
                var vm = DriverVerRegex().Match(stripped);
                if (vm.Success)
                {
                    meta.DriverDate = vm.Groups[1].Value.Trim();
                    meta.DriverVersion = vm.Groups[2].Value.Trim();
                }
                else if (stripped.StartsWith("Provider", StringComparison.OrdinalIgnoreCase) && stripped.Contains('='))
                {
                    rawProvider = stripped.Split('=', 2)[1].Trim().Trim('"');
                }
            }
            else if (section.StartsWith("sourcedisksfiles", StringComparison.Ordinal))
            {
                var eq = stripped.IndexOf('=');
                if (eq > 0)
                {
                    var fname = stripped[..eq].Trim().Trim('"');
                    if (!string.IsNullOrEmpty(fname) && sdfSet.Add(fname))
                        meta.SourceDiskFiles.Add(fname);
                }
            }
            else if (section == "strings")
            {
                var eq = stripped.IndexOf('=');
                if (eq > 0)
                {
                    var k = stripped[..eq].Trim();
                    var v = stripped[(eq + 1)..].Trim().Trim('"');
                    stringsMap[k] = v;
                }
            }

            foreach (Match hm in HardwareIdRegex().Matches(stripped))
            {
                var id = hm.Groups[1].Value.ToUpperInvariant();
                if (id.StartsWith("ACPI\\XRNG", StringComparison.Ordinal) ||
                    id.StartsWith("ACPI\\QCOM", StringComparison.Ordinal) ||
                    id.StartsWith("ROOT\\O1", StringComparison.Ordinal))
                {
                    if (hwSet.Add(id))
                        meta.HardwareIds.Add(id);
                }
            }
        }

        if (rawProvider.StartsWith('%') && rawProvider.EndsWith('%') && rawProvider.Length > 2)
        {
            var key = rawProvider[1..^1];
            meta.Provider = stringsMap.TryGetValue(key, out var resolved) ? resolved : rawProvider;
        }
        else
        {
            meta.Provider = rawProvider;
        }

        return meta;
    }

    public static int CompareVersions(string? a, string? b)
    {
        var va = ParseVersionTuple(a);
        var vb = ParseVersionTuple(b);
        for (int i = 0; i < 4; i++)
        {
            int cmp = va[i].CompareTo(vb[i]);
            if (cmp != 0) return cmp;
        }
        return 0;
    }

    private static int[] ParseVersionTuple(string? v)
    {
        var result = new int[4];
        if (string.IsNullOrWhiteSpace(v)) return result;
        var parts = v.Trim().Split('.');
        for (int i = 0; i < Math.Min(4, parts.Length); i++)
            _ = int.TryParse(parts[i], out result[i]);
        return result;
    }

    /// <summary>
    /// 与一键部署工具 stage_inf_external_firmware 完全对齐：
    /// 1) 若 INF 引用的外部文件在同目录缺失但在本机固件搜索目录中存在，自动复制到同目录（不破坏 INF 签名）；
    /// 2) 若仍缺失且为外部闭源固件（.bin），仅在临时副本 INF 中注释对应行，避免 pnputil 报 Error 2。
    /// </summary>
    public static FirmwareStageResult StageExternalFirmware(
        string infPath,
        IEnumerable<string> firmwareSearchDirs,
        Action<string>? log = null)
    {
        var res = new FirmwareStageResult();
        var (text, encoding) = ReadInfText(infPath);
        var parentDir = Path.GetDirectoryName(infPath)!;

        var existing = Directory.EnumerateFiles(parentDir)
            .Select(Path.GetFileName)
            .Where(n => n is not null)
            .ToHashSet(StringComparer.OrdinalIgnoreCase)!;

        var availableFw = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        foreach (var dir in firmwareSearchDirs)
        {
            if (string.IsNullOrWhiteSpace(dir) || !Directory.Exists(dir)) continue;
            foreach (var f in Directory.EnumerateFiles(dir))
            {
                var leaf = Path.GetFileName(f);
                if (!availableFw.ContainsKey(leaf))
                    availableFw[leaf] = f;
            }
        }

        var meta = ParseText(text);
        var missing = meta.SourceDiskFiles
            .Where(f => !existing.Contains(f))
            .ToList();

        if (missing.Count == 0)
            return res;

        var stillMissingBins = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var fname in missing)
        {
            if (availableFw.TryGetValue(fname, out var localSrc))
            {
                File.Copy(localSrc, Path.Combine(parentDir, fname), overwrite: true);
                res.StagedFromLocal.Add(fname);
                log?.Invoke($"  ✓ 已从本机自动补齐固件：{fname} -> {Path.GetFileName(parentDir)}");
            }
            else if (fname.EndsWith(".bin", StringComparison.OrdinalIgnoreCase))
            {
                stillMissingBins.Add(fname);
            }
        }

        if (stillMissingBins.Count > 0)
        {
            var newLines = new List<string>();
            string section = "";
            foreach (var rawLine in text.Split('\n'))
            {
                var line = rawLine.TrimEnd('\r');
                var stripped = StripComment(line).Trim();
                if (stripped.StartsWith('[') && stripped.EndsWith(']'))
                {
                    section = stripped.ToLowerInvariant();
                    newLines.Add(line);
                    continue;
                }

                bool drop = false;
                if (section.StartsWith("[sourcedisksfiles", StringComparison.Ordinal) && stripped.Contains('='))
                {
                    var tok = stripped.Split('=', 2)[0].Trim().Trim('"');
                    if (stillMissingBins.Contains(tok))
                        drop = true;
                }
                else if (section.Contains("copyfiles", StringComparison.Ordinal) && !string.IsNullOrEmpty(stripped))
                {
                    var tok = stripped.Split(',', 2)[0].Trim().Trim('"');
                    if (stillMissingBins.Contains(tok))
                        drop = true;
                }

                newLines.Add(drop ? $"; [o1updater skipped missing external fw] {line}" : line);
            }

            var updated = string.Join("\r\n", newLines) + "\r\n";
            File.WriteAllBytes(infPath, encoding.GetPreamble().Concat(encoding.GetBytes(updated)).ToArray());
            res.SkippedMissingBins.AddRange(stillMissingBins.OrderBy(s => s, StringComparer.OrdinalIgnoreCase));
            log?.Invoke($"  ⚠ {Path.GetFileName(parentDir)}/{Path.GetFileName(infPath)} 缺少外部固件 [{string.Join(", ", res.SkippedMissingBins)}]，已在临时 INF 跳过强制复制；如需该外设请确认固件已放入 C:\\Windows\\System32\\drivers\\");
        }

        return res;
    }

    private static string StripComment(string line)
    {
        bool inQuotes = false;
        for (int i = 0; i < line.Length; i++)
        {
            if (line[i] == '"') inQuotes = !inQuotes;
            else if (line[i] == ';' && !inQuotes) return line[..i];
        }
        return line;
    }
}
