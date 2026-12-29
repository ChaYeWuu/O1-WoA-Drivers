using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace O1DriverUpdater.Core;

public sealed class EspAbsorbResult
{
    public bool EspAccessible { get; set; }
    public int AbsorbedCount { get; set; }
    public List<string> AbsorbedFiles { get; set; } = [];
    public List<string> Warnings { get; set; } = [];
    public string? Error { get; set; }
}

public sealed class EspFirmwareDoneFile
{
    [JsonPropertyName("schema")] public string Schema { get; set; } = "";
    [JsonPropertyName("device")] public string Device { get; set; } = "";
    [JsonPropertyName("extracted_at")] public string ExtractedAt { get; set; } = "";
    [JsonPropertyName("ok_count")] public int OkCount { get; set; }
    [JsonPropertyName("missing_count")] public int MissingCount { get; set; }
    [JsonPropertyName("rejected_count")] public int RejectedCount { get; set; }
    [JsonPropertyName("items")] public List<EspFirmwareDoneItem> Items { get; set; } = [];
}

public sealed class EspFirmwareDoneItem
{
    [JsonPropertyName("id")] public string Id { get; set; } = "";
    [JsonPropertyName("status")] public string Status { get; set; } = "";
    [JsonPropertyName("android_src")] public string AndroidSrc { get; set; } = "";
    [JsonPropertyName("win_dest")] public string WinDest { get; set; } = "";
    [JsonPropertyName("bytes")] public long Bytes { get; set; }
    [JsonPropertyName("sha256")] public string Sha256 { get; set; } = "";
}

/// <summary>
/// Windows 端 ↔ Android KSU 模块之间的 ESP:\O1Firmware\ 固件中转桥接：
///   1. 临时通过 mountvol &lt;X&gt;: /S 挂载系统 ESP，操作完毕后在 finally 中 mountvol &lt;X&gt;: /D 卸载，不残留盘符；
///   2. 自动吸收 Android KSU 模块提取到 ESP:\O1Firmware\files\ 的固件（逐文件 SHA-256 校验）并归位到 C:\Windows\...；
///   3. 发现缺失本机固件时，将缺失清单写入 ESP:\O1Firmware\request.json 与 request.list（| 分隔，供 Android 纯 sh 读取）。
/// </summary>
public static class EspFirmwareBridge
{
    private static readonly JsonSerializerOptions JsonReadOpts = new()
    {
        PropertyNameCaseInsensitive = true,
        ReadCommentHandling = JsonCommentHandling.Skip,
        AllowTrailingCommas = true
    };

    private static readonly JsonSerializerOptions JsonWriteOpts = new()
    {
        WriteIndented = true
    };

    public static bool FirmwareAppliesToSelection(ManifestDeviceFirmwareEntry fw, IReadOnlyCollection<string> selectedDriverKeys)
    {
        if (fw.RequiredBy is null || fw.RequiredBy.Count == 0)
            return true;
        if (selectedDriverKeys.Count == 0)
            return true;
        foreach (var req in fw.RequiredBy)
        {
            var r = (req ?? "").Replace('\\', '/').Trim().ToLowerInvariant();
            if (string.IsNullOrEmpty(r)) continue;
            foreach (var key in selectedDriverKeys)
            {
                var k = (key ?? "").Replace('\\', '/').Trim().ToLowerInvariant();
                if (k == r || k.Contains(r, StringComparison.Ordinal))
                    return true;
            }
        }
        return false;
    }

    /// <summary>
    /// 检查所选驱动所需的声明式本机固件：若目标位置缺失但 C:\O1DriversPack 缓存中有，先自动归位；返回仍缺失的条目列表。
    /// </summary>
    public static List<ManifestDeviceFirmwareEntry> FindMissingFirmware(
        LoadedDriverPack pack,
        IReadOnlyCollection<string> selectedDriverKeys,
        InstallerPaths paths,
        Action<string>? log = null)
    {
        var missing = new List<ManifestDeviceFirmwareEntry>();
        foreach (var fw in pack.DeviceFirmware)
        {
            if (fw.Optional)
                continue;
            if (!FirmwareAppliesToSelection(fw, selectedDriverKeys))
                continue;
            string destPath = paths.MapPackDestToLocalPath(fw.WinDest);
            if (File.Exists(destPath) && new FileInfo(destPath).Length > 0)
                continue;

            // 先尝试从本机 C:\O1DriversPack 已有备份目录自动补齐
            string fileName = Path.GetFileName(destPath);
            string? cached = paths.FirmwareSearchDirs
                .Select(d => Path.Combine(d, fileName))
                .FirstOrDefault(p => !string.Equals(p, destPath, StringComparison.OrdinalIgnoreCase)
                                     && File.Exists(p) && new FileInfo(p).Length > 0);
            if (cached is not null)
            {
                try
                {
                    Directory.CreateDirectory(Path.GetDirectoryName(destPath)!);
                    File.Copy(cached, destPath, overwrite: false);
                    log?.Invoke($"  ✓ 已从本机缓存补齐固件：{fileName} -> {fw.WinDest}");
                    continue;
                }
                catch
                {
                    // 复制失败则继续视为缺失
                }
            }
            missing.Add(fw);
        }
        return missing;
    }

    /// <summary>
    /// 在临时挂载的系统 ESP 根目录上执行委托，保证结束后卸载临时盘符。
    /// </summary>
    public static T WithMountedEsp<T>(InstallerPaths paths, ICommandRunner runner, Func<string, T> action, Action<string>? log = null)
    {
        if (!string.IsNullOrWhiteSpace(paths.EspOverrideRoot))
        {
            Directory.CreateDirectory(paths.EspOverrideRoot);
            return action(paths.EspOverrideRoot);
        }

        var used = DriveInfo.GetDrives().Select(d => char.ToUpperInvariant(d.Name[0])).ToHashSet();
        char letter = '\0';
        for (char c = 'Z'; c >= 'Q'; c--)
        {
            if (!used.Contains(c))
            {
                letter = c;
                break;
            }
        }
        if (letter == '\0')
            throw new IOException("无可用空闲盘符用于临时挂载 ESP 分区");

        string mountvol = Path.Combine(paths.System32Dir, "mountvol.exe");
        var mRes = runner.Run(mountvol, $"{letter}: /S", timeoutMs: 20_000);
        if (mRes.ExitCode != 0)
            throw new IOException($"临时挂载 ESP 分区失败（mountvol {letter}: /S rc={mRes.ExitCode}）：{mRes.Output.Trim()}");

        try
        {
            string root = $"{letter}:\\";
            log?.Invoke($"  已临时挂载系统 ESP → {root}");
            return action(root);
        }
        finally
        {
            try { runner.Run(mountvol, $"{letter}: /D", timeoutMs: 15_000); } catch { }
        }
    }

    /// <summary>
    /// 自动扫描 ESP:\O1Firmware\done.json 与 files\，逐文件 SHA-256 校验后导入到 C:\Windows\... 及本地缓存。
    /// </summary>
    public static EspAbsorbResult AbsorbExtractedFirmware(InstallerPaths paths, ICommandRunner runner, Action<string>? log = null)
    {
        var result = new EspAbsorbResult();
        try
        {
            return WithMountedEsp(paths, runner, espRoot =>
            {
                result.EspAccessible = true;
                string fwRoot = Path.Combine(espRoot, "O1Firmware");
                string doneJsonPath = Path.Combine(fwRoot, "done.json");
                string filesRoot = Path.Combine(fwRoot, "files");
                if (!File.Exists(doneJsonPath))
                    return result;

                EspFirmwareDoneFile? done;
                try
                {
                    done = JsonSerializer.Deserialize<EspFirmwareDoneFile>(File.ReadAllText(doneJsonPath, Encoding.UTF8), JsonReadOpts);
                }
                catch (Exception ex)
                {
                    result.Warnings.Add($"ESP done.json 解析失败：{ex.Message}");
                    return result;
                }

                if (done is null || done.Items.Count == 0)
                    return result;

                bool anyPendingMissing = false;
                bool anyAbsorbFailure = false;
                foreach (var it in done.Items)
                {
                    if (!string.Equals(it.Status, "OK", StringComparison.OrdinalIgnoreCase))
                    {
                        if (string.Equals(it.Status, "MISSING", StringComparison.OrdinalIgnoreCase))
                            anyPendingMissing = true;
                        continue;
                    }

                    string winDest;
                    try
                    {
                        winDest = SafetyGuard.NormalizeAndValidateDeviceFirmwareWinDest(it.WinDest);
                    }
                    catch (Exception ex)
                    {
                        result.Warnings.Add($"跳过非法 ESP 固件目标 {it.WinDest}：{ex.Message}");
                        anyAbsorbFailure = true;
                        continue;
                    }

                    string srcPath = Path.Combine(filesRoot, winDest.Replace('/', Path.DirectorySeparatorChar));
                    if (!File.Exists(srcPath))
                    {
                        result.Warnings.Add($"ESP 暂存文件缺失：{winDest}");
                        anyPendingMissing = true;
                        continue;
                    }

                    string actualSha = ComputeSha256(srcPath);
                    if (!string.IsNullOrWhiteSpace(it.Sha256)
                        && !string.Equals(actualSha, it.Sha256.Trim(), StringComparison.OrdinalIgnoreCase))
                    {
                        result.Warnings.Add($"ESP 固件 SHA-256 校验失败，已拒绝导入：{winDest}");
                        anyAbsorbFailure = true;
                        continue;
                    }

                    string dstWin = paths.MapPackDestToLocalPath(winDest);
                    Directory.CreateDirectory(Path.GetDirectoryName(dstWin)!);
                    File.Copy(srcPath, dstWin, overwrite: true);
                    if (!string.Equals(ComputeSha256(dstWin), actualSha, StringComparison.OrdinalIgnoreCase))
                        throw new IOException($"导入固件写入后校验失败：{dstWin}");

                    // 同步一份到 C:\O1DriversPack 留底
                    string cacheDir = winDest.StartsWith("Windows/O1Drivers/o1audio/fw/", StringComparison.OrdinalIgnoreCase)
                        ? Path.Combine(paths.O1DriversPackDir, "o1audio_fw")
                        : Path.Combine(paths.O1DriversPackDir, "firmware");
                    try
                    {
                        Directory.CreateDirectory(cacheDir);
                        File.Copy(srcPath, Path.Combine(cacheDir, Path.GetFileName(dstWin)), overwrite: true);
                    }
                    catch { }

                    // 写入并回读校验通过后立即删除 ESP 上的暂存固件副本，避免长期占用 ESP 分区
                    try
                    {
                        File.Delete(srcPath);
                        PruneEmptyDirectories(Path.GetDirectoryName(srcPath), fwRoot);
                    }
                    catch { }

                    result.AbsorbedCount++;
                    result.AbsorbedFiles.Add(winDest);
                    log?.Invoke($"  ✓ 已从 ESP 自动吸收固件并清理暂存：{winDest}（SHA-256={actualSha[..16]}…）");
                }

                // 若本次所有提取条目均已校验吸收完毕，彻底清理 ESP:\O1Firmware 下的中转清单、完成标记与空目录
                if (result.AbsorbedCount > 0 && !anyPendingMissing && !anyAbsorbFailure)
                {
                    foreach (var metaFile in new[] { "request.json", "request.list", "done.json", "done.list" })
                    {
                        try
                        {
                            string p = Path.Combine(fwRoot, metaFile);
                            if (File.Exists(p)) File.Delete(p);
                        }
                        catch { }
                    }
                    try
                    {
                        if (Directory.Exists(filesRoot) && !Directory.EnumerateFileSystemEntries(filesRoot).Any())
                            Directory.Delete(filesRoot, recursive: false);
                        if (Directory.Exists(fwRoot) && !Directory.EnumerateFileSystemEntries(fwRoot).Any())
                            Directory.Delete(fwRoot, recursive: false);
                    }
                    catch { }
                    log?.Invoke("  ✓ 已清理 ESP:\\O1Firmware 临时中转文件与目录，不残留 ESP 占用");
                }

                return result;
            }, log);
        }
        catch (Exception ex)
        {
            result.Error = ex.Message;
            return result;
        }
    }

    /// <summary>
    /// 将缺失固件请求写入 ESP:\O1Firmware\request.json 与 request.list（| 分隔，供 Android KSU 模块 WebUI 提取）。
    /// </summary>
    public static void WriteFirmwareRequest(
        string device,
        string packVersion,
        IReadOnlyList<ManifestDeviceFirmwareEntry> missing,
        InstallerPaths paths,
        ICommandRunner runner,
        Action<string>? log = null)
    {
        if (missing.Count == 0)
            return;

        // 写前再次全量校验所有路径白名单与红线 6
        var safeItems = new List<ManifestDeviceFirmwareEntry>(missing.Count);
        for (int i = 0; i < missing.Count; i++)
            safeItems.Add(SafetyGuard.NormalizeAndValidateDeviceFirmware(missing[i], i));

        WithMountedEsp(paths, runner, espRoot =>
        {
            string fwRoot = Path.Combine(espRoot, "O1Firmware");
            Directory.CreateDirectory(fwRoot);

            string nowStr = DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss");
            var reqObj = new
            {
                schema = "o1_firmware_request_v1",
                device = device.Trim().ToLowerInvariant(),
                pack_version = packVersion,
                requested_at = nowStr,
                items = safeItems.Select(x => new
                {
                    id = x.Id ?? Path.GetFileName(x.WinDest),
                    android_src = x.AndroidSrc ?? "",
                    android_globs = x.AndroidGlobs ?? [],
                    win_dest = x.WinDest,
                    optional = x.Optional,
                    note = x.Note ?? ""
                }).ToList()
            };

            var utf8NoBom = new UTF8Encoding(encoderShouldEmitUTF8Identifier: false);
            string reqJsonPath = Path.Combine(fwRoot, "request.json");
            File.WriteAllText(reqJsonPath, JsonSerializer.Serialize(reqObj, JsonWriteOpts) + "\n", utf8NoBom);

            var sb = new StringBuilder();
            sb.Append("# o1_firmware_request_v1\n");
            foreach (var x in safeItems)
            {
                string id = (x.Id ?? Path.GetFileName(x.WinDest)).Replace("|", "_");
                string asrc = (x.AndroidSrc ?? "").Replace("|", "");
                string aglobs = string.Join(",", (x.AndroidGlobs ?? []).Select(g => g.Replace("|", "").Replace(",", "")));
                string wdest = x.WinDest.Replace("|", "");
                string opt = x.Optional ? "1" : "0";
                sb.Append($"{id}|{asrc}|{aglobs}|{wdest}|{opt}\n");
            }
            string reqListPath = Path.Combine(fwRoot, "request.list");
            File.WriteAllText(reqListPath, sb.ToString(), utf8NoBom);

            if (!File.Exists(reqJsonPath) || !File.Exists(reqListPath))
                throw new IOException("写入 ESP:\\O1Firmware\\request.{json,list} 校验失败");

            log?.Invoke($"✓ 已将 {safeItems.Count} 项缺失固件请求写入 ESP:\\O1Firmware\\request.json 与 request.list");
            return true;
        }, log);
    }

    private static void PruneEmptyDirectories(string? startDir, string stopAtDir)
    {
        if (string.IsNullOrWhiteSpace(startDir))
            return;
        string stopFull = Path.GetFullPath(stopAtDir).TrimEnd(Path.DirectorySeparatorChar);
        string? cur = Path.GetFullPath(startDir).TrimEnd(Path.DirectorySeparatorChar);
        while (!string.IsNullOrEmpty(cur)
               && !string.Equals(cur, stopFull, StringComparison.OrdinalIgnoreCase)
               && cur.StartsWith(stopFull + Path.DirectorySeparatorChar, StringComparison.OrdinalIgnoreCase))
        {
            if (!Directory.Exists(cur) || Directory.EnumerateFileSystemEntries(cur).Any())
                break;
            Directory.Delete(cur, recursive: false);
            cur = Path.GetDirectoryName(cur);
        }
    }

    private static string ComputeSha256(string path)
    {
        using var fs = File.OpenRead(path);
        return Convert.ToHexString(SHA256.HashData(fs)).ToLowerInvariant();
    }
}
