using System.IO.Compression;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;

namespace O1DriverUpdater.Core;

/// <summary>
/// 严格按 o1_woa_driverpack_v1 规范解析、校验并过滤 Windows 驱动单包。
/// </summary>
public static partial class DriverPackLoader
{
    private static readonly JsonSerializerOptions JsonOpts = new()
    {
        PropertyNameCaseInsensitive = true,
        ReadCommentHandling = JsonCommentHandling.Skip,
        AllowTrailingCommas = true
    };

    [GeneratedRegex(@"^([0-9a-fA-F]{64})\s+\*?(.+)$")]
    private static partial Regex ShaLineRegex();

    public static string ComputeFileSha256(string path)
    {
        using var fs = File.OpenRead(path);
        return Convert.ToHexString(SHA256.HashData(fs)).ToLowerInvariant();
    }

    public static LoadedDriverPack LoadAndVerify(
        string zipPath,
        string targetDevice,
        IReadOnlyList<InstalledDriverRecord>? installedDrivers = null,
        IEnumerable<string>? localFirmwareDirs = null)
    {
        if (string.IsNullOrWhiteSpace(zipPath) || !File.Exists(zipPath))
            throw new PackageValidationException($"驱动包文件不存在：{zipPath}");
        if (string.IsNullOrWhiteSpace(targetDevice))
            throw new PackageValidationException("请先选择或识别目标机型（jinghu / dijun / violin）");

        targetDevice = targetDevice.Trim().ToLowerInvariant();
        string zipSha = ComputeFileSha256(zipPath);

        ZipArchive zip;
        try
        {
            zip = ZipFile.OpenRead(zipPath);
        }
        catch (InvalidDataException ex)
        {
            throw new PackageValidationException($"不是有效的 ZIP 压缩包：{Path.GetFileName(zipPath)}", ex);
        }

        using (zip)
        {
            var entryMap = new Dictionary<string, ZipArchiveEntry>(StringComparer.Ordinal);
            foreach (var e in zip.Entries)
            {
                var norm = e.FullName.Replace('\\', '/');
                if (norm.EndsWith('/')) continue;
                entryMap[norm] = e;
            }

            string prefix = DetectZipPrefix(entryMap.Keys);
            string manRaw = ReadUtf8Entry(entryMap[prefix + "manifest.json"]);
            DriverPackManifest manifest;
            try
            {
                manifest = JsonSerializer.Deserialize<DriverPackManifest>(manRaw, JsonOpts)
                    ?? throw new PackageValidationException("manifest.json 解析结果为空");
            }
            catch (JsonException ex)
            {
                throw new PackageValidationException($"manifest.json 格式无效：{ex.Message}", ex);
            }

            if (!string.Equals(manifest.Schema, AppConstants.DriverPackSchema, StringComparison.Ordinal))
                throw new PackageValidationException($"manifest.schema 必须为 {AppConstants.DriverPackSchema}（实际为 {manifest.Schema}）");
            if (string.IsNullOrWhiteSpace(manifest.Version))
                throw new PackageValidationException("manifest.version 缺失");
            if (string.IsNullOrWhiteSpace(manifest.Device))
                throw new PackageValidationException("manifest.device 缺失");

            bool isUniversal = SafetyGuard.UniversalPackDevices.Contains(manifest.Device);
            if (isUniversal)
            {
                if (manifest.Devices is { Count: > 0 } &&
                    !manifest.Devices.Any(d => string.Equals(d, targetDevice, StringComparison.OrdinalIgnoreCase)))
                {
                    throw new SafetyViolationException(
                        $"通用驱动包支持机型 [{string.Join(", ", manifest.Devices)}] 不包含目标机型 {targetDevice}");
                }
            }
            else if (!string.Equals(manifest.Device, targetDevice, StringComparison.OrdinalIgnoreCase))
            {
                throw new SafetyViolationException(
                    $"驱动包机型 {manifest.Device} 与目标机型 {targetDevice} 不匹配，拒绝安装");
            }

            // 1. 全量 SHA256SUMS.txt 严格校验
            var sums = VerifySha256Sums(entryMap, prefix);

            // 2. 红线 6：包内任何位置禁止 storufs.sys
            foreach (var rel in sums.Keys)
                SafetyGuard.AssertNotStorufs(rel, "包内文件");

            // 3. 校验 drivers / files / certificates / registry
            int matchedBootCrit = 0;
            var matchedDrivers = new List<DriverComponentPlan>();
            var localFwSet = BuildLocalFirmwareNameSet(localFirmwareDirs);

            for (int i = 0; i < manifest.Drivers.Count; i++)
            {
                var d = manifest.Drivers[i];
                var infRel = SafetyGuard.NormalizeRelativePath(d.Inf, $"drivers[{i}].inf");
                SafetyGuard.AssertNotStorufs(infRel, $"drivers[{i}].inf");
                if (!SafetyGuard.AllowedDriverClasses.Contains(d.Class))
                    throw new PackageValidationException($"drivers[{i}].class 非法：{d.Class}");
                if (!sums.ContainsKey(infRel))
                    throw new PackageValidationException($"drivers[{i}].inf 不存在于包内：{infRel}");

                if (!SafetyGuard.ItemMatchesDevice(d.Devices, targetDevice))
                    continue;
                if (d.Class == "boot_critical")
                    matchedBootCrit++;

                var infBytes = ReadBytesEntry(entryMap[prefix + infRel]);
                var (infText, _) = InfParser.DecodeInfBytes(infBytes);
                var infMeta = InfParser.ParseText(infText);

                // 检查 INF 同目录和本机是否缺少 .bin 固件
                string infDirPrefix = infRel.Contains('/') ? infRel[..(infRel.LastIndexOf('/') + 1)] : "";
                var packSiblingFiles = sums.Keys
                    .Where(k => k.StartsWith(infDirPrefix, StringComparison.OrdinalIgnoreCase) && !k[infDirPrefix.Length..].Contains('/'))
                    .Select(k => k[infDirPrefix.Length..])
                    .ToHashSet(StringComparer.OrdinalIgnoreCase);

                var missingBins = infMeta.SourceDiskFiles
                    .Where(f => f.EndsWith(".bin", StringComparison.OrdinalIgnoreCase)
                        && !packSiblingFiles.Contains(f)
                        && !localFwSet.Contains(f))
                    .ToList();

                // 匹配本机已安装版本
                var matchedInstalled = MatchInstalledDrivers(infMeta.HardwareIds, installedDrivers);
                string curVer = matchedInstalled
                    .OrderByDescending(x => x.Version, Comparer<string>.Create(InfParser.CompareVersions))
                    .Select(x => x.Version)
                    .FirstOrDefault() ?? "";

                string badge;
                bool isDowngrade = false;
                if (string.IsNullOrEmpty(curVer))
                {
                    badge = "未安装";
                }
                else if (string.IsNullOrEmpty(infMeta.DriverVersion))
                {
                    badge = "已安装";
                }
                else
                {
                    int cmp = InfParser.CompareVersions(infMeta.DriverVersion, curVer);
                    if (cmp > 0) badge = "可升级";
                    else if (cmp == 0) badge = "已是同版";
                    else { badge = "需清理降级"; isDowngrade = true; }
                }

                matchedDrivers.Add(new DriverComponentPlan
                {
                    Key = infRel,
                    DisplayName = string.IsNullOrWhiteSpace(d.Name) ? Path.GetFileNameWithoutExtension(infRel) : d.Name!,
                    DriverClass = d.Class,
                    InfRelativePath = infRel,
                    PackageVersion = infMeta.DriverVersion,
                    InstalledVersion = curVer,
                    InstalledOemInfs = matchedInstalled.Select(x => x.OemInfName).Distinct(StringComparer.OrdinalIgnoreCase).ToList(),
                    HardwareIds = infMeta.HardwareIds,
                    MissingFirmwareHints = missingBins,
                    StatusBadge = badge,
                    IsDowngrade = isDowngrade,
                    IsSelected = true
                });
            }

            var matchedFiles = new List<ManifestFileEntry>();
            if (manifest.Files is not null)
            {
                for (int i = 0; i < manifest.Files.Count; i++)
                {
                    var f = manifest.Files[i];
                    var srcRel = SafetyGuard.NormalizeRelativePath(f.Src, $"files[{i}].src");
                    var destNorm = SafetyGuard.NormalizeAndValidateFileDest(f.Dest);
                    var cls = string.IsNullOrWhiteSpace(f.Class) ? "optional" : f.Class!;
                    if (!SafetyGuard.AllowedDriverClasses.Contains(cls))
                        throw new PackageValidationException($"files[{i}].class 非法：{cls}");
                    if (!sums.ContainsKey(srcRel))
                        throw new PackageValidationException($"files[{i}].src 不存在于包内：{srcRel}");

                    if (!SafetyGuard.ItemMatchesDevice(f.Devices, targetDevice))
                        continue;
                    if (cls == "boot_critical")
                        matchedBootCrit++;

                    matchedFiles.Add(new ManifestFileEntry
                    {
                        Src = srcRel,
                        Dest = destNorm,
                        Class = cls,
                        Name = f.Name,
                        Devices = f.Devices
                    });
                }
            }

            if (matchedBootCrit == 0)
                throw new PackageValidationException($"驱动包对目标机型 {targetDevice} 缺少 boot_critical 核心驱动或文件");

            var certs = new List<string>();
            if (manifest.Certificates is not null)
            {
                foreach (var c in manifest.Certificates)
                {
                    var norm = SafetyGuard.NormalizeRelativePath(c, "certificates");
                    if (!sums.ContainsKey(norm) || !norm.EndsWith(".cer", StringComparison.OrdinalIgnoreCase))
                        throw new PackageValidationException($"certificates 条目无效：{c}");
                    certs.Add(norm);
                }
            }

            var regs = new List<ManifestRegistryEntry>();
            if (manifest.Registry is not null)
            {
                foreach (var r in manifest.Registry)
                {
                    var rf = SafetyGuard.NormalizeRelativePath(r.File, "registry.file");
                    if (!sums.ContainsKey(rf) || !rf.EndsWith(".reg", StringComparison.OrdinalIgnoreCase))
                        throw new PackageValidationException($"registry 文件无效：{r.File}");
                    if (!SafetyGuard.AllowedRegistryHives.Contains(r.Hive))
                        throw new PackageValidationException($"registry.hive 非法：{r.Hive}");
                    if (!SafetyGuard.ItemMatchesDevice(r.Devices, targetDevice))
                        continue;
                    regs.Add(new ManifestRegistryEntry { File = rf, Hive = r.Hive.ToUpperInvariant(), Devices = r.Devices });
                }
            }

            if (manifest.Storufs?.PatcherVariant is { Length: > 0 } pv && pv != "v37k")
                throw new PackageValidationException($"不支持的 storufs.patcher_variant：{pv}");

            bool hasDeclaredFw = manifest.DeviceFirmware is { Count: > 0 };
            var matchedDeviceFw = new List<ManifestDeviceFirmwareEntry>();
            if (hasDeclaredFw)
            {
                for (int i = 0; i < manifest.DeviceFirmware!.Count; i++)
                {
                    var normFw = SafetyGuard.NormalizeAndValidateDeviceFirmware(manifest.DeviceFirmware[i], i);
                    if (SafetyGuard.ItemMatchesDevice(normFw.Devices, targetDevice))
                        matchedDeviceFw.Add(normFw);
                }
            }
            else
            {
                matchedDeviceFw = AppConstants.GetDefaultDeviceFirmware(targetDevice);
            }

            // 将声明式缺失固件也同步标注到对应驱动项提示中（便于界面一目了然）
            foreach (var drv in matchedDrivers)
            {
                foreach (var fw in matchedDeviceFw)
                {
                    if (fw.Optional) continue;
                    if (!EspFirmwareBridge.FirmwareAppliesToSelection(fw, [drv.Key])) continue;
                    string leaf = Path.GetFileName(fw.WinDest);
                    if (!localFwSet.Contains(leaf)
                        && !drv.MissingFirmwareHints.Contains(leaf, StringComparer.OrdinalIgnoreCase))
                    {
                        drv.MissingFirmwareHints.Add(leaf);
                    }
                }
            }

            return new LoadedDriverPack
            {
                ZipPath = zipPath,
                ZipSha256 = zipSha,
                ZipPrefix = prefix,
                TargetDevice = targetDevice,
                IsUniversalPack = isUniversal,
                Manifest = manifest,
                FileSha256Map = sums,
                Drivers = matchedDrivers,
                Files = matchedFiles,
                RegistryEntries = regs,
                Certificates = certs,
                DeviceFirmware = matchedDeviceFw,
                HasDeclaredDeviceFirmware = hasDeclaredFw,
                HasGpuRuntime = matchedFiles.Any(f => f.Dest.StartsWith("O1DriversPack/gpu_runtime/", StringComparison.OrdinalIgnoreCase)),
                HasO1Dpu = matchedFiles.Any(f => f.Dest.Equals("Windows/System32/drivers/o1dpu.sys", StringComparison.OrdinalIgnoreCase)),
                HasO1BtnSlide = matchedFiles.Any(f => f.Dest.Equals("Windows/System32/o1btnslide.exe", StringComparison.OrdinalIgnoreCase))
            };
        }
    }

    private static List<InstalledDriverRecord> MatchInstalledDrivers(
        List<string> targetHwIds,
        IReadOnlyList<InstalledDriverRecord>? installed)
    {
        if (installed is null || installed.Count == 0 || targetHwIds.Count == 0)
            return [];
        var set = new HashSet<string>(targetHwIds, StringComparer.OrdinalIgnoreCase);
        return installed
            .Where(rec => rec.HardwareIds.Any(h => set.Contains(h)))
            .ToList();
    }

    private static HashSet<string> BuildLocalFirmwareNameSet(IEnumerable<string>? dirs)
    {
        var set = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        if (dirs is null) return set;
        foreach (var d in dirs)
        {
            if (string.IsNullOrWhiteSpace(d) || !Directory.Exists(d)) continue;
            foreach (var f in Directory.EnumerateFiles(d))
                set.Add(Path.GetFileName(f));
        }
        return set;
    }

    private static string DetectZipPrefix(IEnumerable<string> entryNames)
    {
        var list = entryNames.ToList();
        if (list.Contains("manifest.json", StringComparer.Ordinal))
            return "";
        var tops = list.Select(n => n.Split('/', 2)[0]).Distinct(StringComparer.Ordinal).ToList();
        if (tops.Count == 1)
        {
            string p = tops[0] + "/";
            if (list.Contains(p + "manifest.json", StringComparer.Ordinal))
                return p;
        }
        throw new PackageValidationException("驱动包根目录缺少 manifest.json");
    }

    private static Dictionary<string, string> VerifySha256Sums(Dictionary<string, ZipArchiveEntry> entryMap, string prefix)
    {
        string sumsKey = prefix + "SHA256SUMS.txt";
        if (!entryMap.TryGetValue(sumsKey, out var sumsEntry))
            throw new PackageValidationException("驱动包缺少 SHA256SUMS.txt");

        var sums = new Dictionary<string, string>(StringComparer.Ordinal);
        string sumsText = ReadUtf8Entry(sumsEntry);
        foreach (var rawLine in sumsText.Split('\n'))
        {
            var line = rawLine.Trim();
            if (string.IsNullOrEmpty(line) || line.StartsWith('#'))
                continue;
            var m = ShaLineRegex().Match(line);
            if (!m.Success)
                throw new PackageValidationException($"SHA256SUMS.txt 行格式错误：{line[..Math.Min(80, line.Length)]}");
            string rel = SafetyGuard.NormalizeRelativePath(m.Groups[2].Value, "SHA256SUMS.txt");
            sums[rel] = m.Groups[1].Value.ToLowerInvariant();
        }

        var actualFiles = entryMap.Keys
            .Where(k => k.StartsWith(prefix, StringComparison.Ordinal))
            .Select(k => k[prefix.Length..])
            .Where(k => !string.Equals(k, "SHA256SUMS.txt", StringComparison.Ordinal))
            .ToHashSet(StringComparer.Ordinal);

        if (!actualFiles.SetEquals(sums.Keys))
        {
            var extra = actualFiles.Except(sums.Keys).Take(5).ToList();
            var missing = sums.Keys.Except(actualFiles).Take(5).ToList();
            throw new PackageValidationException(
                $"SHA256SUMS.txt 与包内文件清单不一致：未登记=[{string.Join(", ", extra)}] 缺失=[{string.Join(", ", missing)}]");
        }

        foreach (var (rel, expectedHash) in sums)
        {
            using var stream = entryMap[prefix + rel].Open();
            string actual = Convert.ToHexString(SHA256.HashData(stream)).ToLowerInvariant();
            if (!string.Equals(actual, expectedHash, StringComparison.Ordinal))
                throw new PackageValidationException($"包内文件 SHA-256 校验失败：{rel}");
        }

        return sums;
    }

    private static string ReadUtf8Entry(ZipArchiveEntry entry)
    {
        using var s = entry.Open();
        using var sr = new StreamReader(s, Encoding.UTF8, detectEncodingFromByteOrderMarks: true);
        return sr.ReadToEnd();
    }

    private static byte[] ReadBytesEntry(ZipArchiveEntry entry)
    {
        using var s = entry.Open();
        using var ms = new MemoryStream();
        s.CopyTo(ms);
        return ms.ToArray();
    }
}
