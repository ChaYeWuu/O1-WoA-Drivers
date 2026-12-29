using System.Net;
using System.Net.Http.Headers;
using System.Text.Json;
using System.Text.RegularExpressions;

namespace O1DriverUpdater.Core;

public sealed partial class GitHubReleaseClient : IDisposable
{
    private readonly HttpClient _http;
    private readonly bool _ownsClient;

    public const string RouteAuto = "auto";
    public const string RouteDirect = "direct";

    [GeneratedRegex(@"^([0-9a-fA-F]{64})\s+\*?(.+)$")]
    private static partial Regex ShaLineRegex();

    [GeneratedRegex(@"/releases/tag/([^""'\s<>/?#]+)", RegexOptions.IgnoreCase)]
    private static partial Regex ReleaseTagRegex();

    [GeneratedRegex(@"href=[""']([^""']*?/releases/download/([^""'/]+)/([^""'?#]+))[""']", RegexOptions.IgnoreCase)]
    private static partial Regex AssetHrefRegex();

    public GitHubReleaseClient(HttpClient? httpClient = null)
    {
        _ownsClient = httpClient is null;
        _http = httpClient ?? new HttpClient(new HttpClientHandler
        {
            AllowAutoRedirect = true,
            AutomaticDecompression = DecompressionMethods.GZip | DecompressionMethods.Deflate
        })
        {
            Timeout = TimeSpan.FromMinutes(15)
        };
        if (!_http.DefaultRequestHeaders.UserAgent.Any())
        {
            _http.DefaultRequestHeaders.UserAgent.Add(new ProductInfoHeaderValue("O1DriverUpdater", AppConstants.AppVersion));
        }
        if (!_http.DefaultRequestHeaders.Accept.Any())
        {
            _http.DefaultRequestHeaders.Accept.Add(new MediaTypeWithQualityHeaderValue("application/vnd.github+json"));
            _http.DefaultRequestHeaders.Accept.Add(new MediaTypeWithQualityHeaderValue("text/html"));
            _http.DefaultRequestHeaders.Accept.Add(new MediaTypeWithQualityHeaderValue("*/*"));
        }
    }

    public static string ApplyMirrorPrefix(string originalUrl, string? mirrorPrefix)
    {
        if (string.IsNullOrWhiteSpace(mirrorPrefix))
            return originalUrl;
        var p = mirrorPrefix.Trim();
        if (!p.EndsWith('/')) p += "/";
        return p + originalUrl;
    }

    public static List<string> BuildRouteCandidates(string? selectedRoute)
    {
        var r = (selectedRoute ?? RouteAuto).Trim();
        if (string.IsNullOrEmpty(r) || r.Equals(RouteAuto, StringComparison.OrdinalIgnoreCase))
        {
            var list = new List<string>(AppConstants.DefaultMirrors);
            list.Add(""); // 最后直连兜底
            return list;
        }
        if (r.Equals(RouteDirect, StringComparison.OrdinalIgnoreCase))
            return [""];
        return [r, ""];
    }

    /// <summary>
    /// 在本机桌面、公共桌面、程序目录等位置自动发现 O1 驱动包 ZIP（按修改时间倒序）。
    /// </summary>
    public static List<string> DiscoverLocalDriverPacks(IEnumerable<string> searchDirs)
    {
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var found = new List<(string Path, DateTime Mtime)>();
        foreach (var dir in searchDirs)
        {
            if (string.IsNullOrWhiteSpace(dir) || !Directory.Exists(dir))
                continue;
            try
            {
                foreach (var f in Directory.EnumerateFiles(dir, "*.zip", SearchOption.TopDirectoryOnly))
                {
                    var name = Path.GetFileName(f);
                    if (!name.Contains("DriverPack", StringComparison.OrdinalIgnoreCase) &&
                        !name.Contains("O1-WoA", StringComparison.OrdinalIgnoreCase))
                        continue;
                    var full = Path.GetFullPath(f);
                    if (seen.Add(full))
                        found.Add((full, File.GetLastWriteTimeUtc(full)));
                }
            }
            catch
            {
                // 忽略无权限目录
            }
        }
        return found.OrderByDescending(x => x.Mtime).Select(x => x.Path).ToList();
    }

    /// <summary>
    /// 从 GitHub Releases HTML / expanded_assets 页面解析出资产列表（用于无法访问 api.github.com 时经国内镜像兜底）。
    /// </summary>
    public static ReleaseInfo? ParseReleaseFromHtml(string owner, string repo, string tag, string html)
    {
        if (string.IsNullOrWhiteSpace(tag) || string.IsNullOrWhiteSpace(html))
            return null;

        var rel = new ReleaseInfo
        {
            TagName = tag,
            Name = tag,
            HtmlUrl = $"https://github.com/{owner}/{repo}/releases/tag/{tag}",
            PublishedAt = DateTimeOffset.UtcNow
        };
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

        foreach (Match m in AssetHrefRegex().Matches(html))
        {
            string matchedTag = Uri.UnescapeDataString(m.Groups[2].Value);
            string assetName = Uri.UnescapeDataString(m.Groups[3].Value);
            if (!string.Equals(matchedTag, tag, StringComparison.OrdinalIgnoreCase))
                continue;
            if (!seen.Add(assetName))
                continue;

            string dlUrl = $"https://github.com/{owner}/{repo}/releases/download/{tag}/{assetName}";
            var asset = new ReleaseAssetInfo
            {
                Name = assetName,
                DownloadUrl = dlUrl,
                Size = 0
            };
            if (assetName.Equals("SHA256SUMS.txt", StringComparison.OrdinalIgnoreCase))
                rel.Sha256SumsAsset = asset;
            else if (assetName.EndsWith(".zip", StringComparison.OrdinalIgnoreCase)
                     && assetName.Contains("DriverPack", StringComparison.OrdinalIgnoreCase))
                rel.DriverPackAssets.Add(asset);
        }

        return rel.DriverPackAssets.Count > 0 ? rel : null;
    }

    public static string? ExtractLatestTagFromHtml(string html, string? finalUri = null)
    {
        if (!string.IsNullOrWhiteSpace(finalUri))
        {
            var mu = ReleaseTagRegex().Match(finalUri);
            if (mu.Success) return Uri.UnescapeDataString(mu.Groups[1].Value);
        }
        if (!string.IsNullOrWhiteSpace(html))
        {
            var mh = ReleaseTagRegex().Match(html);
            if (mh.Success) return Uri.UnescapeDataString(mh.Groups[1].Value);
        }
        return null;
    }

    private async Task<string> GetStringShortTimeoutAsync(string url, int timeoutSeconds, CancellationToken ct)
    {
        using var linked = CancellationTokenSource.CreateLinkedTokenSource(ct);
        linked.CancelAfter(TimeSpan.FromSeconds(timeoutSeconds));
        using var resp = await _http.GetAsync(url, linked.Token);
        resp.EnsureSuccessStatusCode();
        return await resp.Content.ReadAsStringAsync(linked.Token);
    }

    private static ReleaseInfo? ParseSingleReleaseJson(JsonElement el)
    {
        if (el.TryGetProperty("draft", out var draftProp) && draftProp.GetBoolean())
            return null;
        bool pre = el.TryGetProperty("prerelease", out var preProp) && preProp.GetBoolean();
        var rel = new ReleaseInfo
        {
            TagName = el.GetProperty("tag_name").GetString() ?? "",
            Name = el.TryGetProperty("name", out var nm) ? (nm.GetString() ?? "") : "",
            Body = el.TryGetProperty("body", out var bd) ? (bd.GetString() ?? "") : "",
            HtmlUrl = el.TryGetProperty("html_url", out var hu) ? (hu.GetString() ?? "") : "",
            IsPrerelease = pre,
            PublishedAt = el.TryGetProperty("published_at", out var pub) && pub.ValueKind == JsonValueKind.String
                ? DateTimeOffset.Parse(pub.GetString()!)
                : DateTimeOffset.MinValue
        };

        if (el.TryGetProperty("assets", out var assetsEl))
        {
            foreach (var a in assetsEl.EnumerateArray())
            {
                string name = a.GetProperty("name").GetString() ?? "";
                string dl = a.GetProperty("browser_download_url").GetString() ?? "";
                long size = a.TryGetProperty("size", out var sz) ? sz.GetInt64() : 0;
                string? digest = null;
                if (a.TryGetProperty("digest", out var dg) && dg.ValueKind == JsonValueKind.String)
                {
                    var rawDg = dg.GetString() ?? "";
                    if (rawDg.StartsWith("sha256:", StringComparison.OrdinalIgnoreCase))
                        digest = rawDg[7..].Trim().ToLowerInvariant();
                }

                var assetInfo = new ReleaseAssetInfo
                {
                    Name = name,
                    DownloadUrl = dl,
                    Size = size,
                    ExpectedSha256 = digest
                };

                if (name.Equals("SHA256SUMS.txt", StringComparison.OrdinalIgnoreCase))
                    rel.Sha256SumsAsset = assetInfo;
                else if (name.EndsWith(".zip", StringComparison.OrdinalIgnoreCase)
                         && name.Contains("DriverPack", StringComparison.OrdinalIgnoreCase))
                    rel.DriverPackAssets.Add(assetInfo);
            }
        }
        return rel.DriverPackAssets.Count > 0 ? rel : null;
    }

    public async Task<List<ReleaseInfo>> FetchReleasesAsync(
        string owner = AppConstants.DefaultOwner,
        string repo = AppConstants.DefaultRepo,
        bool includePrereleases = false,
        CancellationToken ct = default)
    {
        string url = $"https://api.github.com/repos/{owner}/{repo}/releases?per_page=15";
        using var resp = await _http.GetAsync(url, ct);
        if (!resp.IsSuccessStatusCode)
        {
            var errBody = await resp.Content.ReadAsStringAsync(ct);
            throw new HttpRequestException($"GitHub API 请求失败 ({(int)resp.StatusCode})：{errBody[..Math.Min(200, errBody.Length)]}");
        }

        using var stream = await resp.Content.ReadAsStreamAsync(ct);
        using var doc = await JsonDocument.ParseAsync(stream, cancellationToken: ct);
        var list = new List<ReleaseInfo>();

        foreach (var el in doc.RootElement.EnumerateArray())
        {
            var rel = ParseSingleReleaseJson(el);
            if (rel is null) continue;
            if (rel.IsPrerelease && !includePrereleases) continue;
            list.Add(rel);
        }

        return list;
    }

    /// <summary>
    /// 获取最新正式版 Release：优先直连 API，无法访问 GitHub 时自动通过多条国内镜像解析 releases/latest 页面，
    /// 全部线路不可达时抛出友好的 GitHubUnreachableException。
    /// </summary>
    public async Task<(ReleaseInfo Release, string WorkingMirror)> FetchLatestReleaseWithFallbackAsync(
        string owner = AppConstants.DefaultOwner,
        string repo = AppConstants.DefaultRepo,
        string? selectedRoute = RouteAuto,
        Action<string>? log = null,
        CancellationToken ct = default)
    {
        var errors = new List<string>();
        var candidates = BuildRouteCandidates(selectedRoute);

        // 1. 若选择直连或自动模式，先快速尝试一次 GitHub API（8 秒超时）
        if (string.IsNullOrWhiteSpace(selectedRoute)
            || selectedRoute.Equals(RouteAuto, StringComparison.OrdinalIgnoreCase)
            || selectedRoute.Equals(RouteDirect, StringComparison.OrdinalIgnoreCase))
        {
            try
            {
                string apiUrl = $"https://api.github.com/repos/{owner}/{repo}/releases/latest";
                log?.Invoke("正在检查上游最新 Release (GitHub API)…");
                string json = await GetStringShortTimeoutAsync(apiUrl, 8, ct);
                using var doc = JsonDocument.Parse(json);
                var rel = ParseSingleReleaseJson(doc.RootElement);
                if (rel is not null)
                {
                    string prefMirror = selectedRoute?.Equals(RouteDirect, StringComparison.OrdinalIgnoreCase) == true
                        ? ""
                        : (candidates.FirstOrDefault() ?? "");
                    log?.Invoke($"✓ 获取最新 Release 成功：{rel.TagName}（共 {rel.DriverPackAssets.Count} 个驱动包）");
                    return (rel, prefMirror);
                }
            }
            catch (OperationCanceledException) when (ct.IsCancellationRequested)
            {
                throw;
            }
            catch (Exception ex)
            {
                errors.Add($"GitHub API 直连失败: {ex.Message}");
                log?.Invoke("⚠ 无法直连 GitHub API，正在切换国内镜像线路查询…");
            }
        }

        // 2. 通过镜像链（或直连网页）抓取 releases/latest + expanded_assets，彻底绕开 api.github.com 封锁/限流
        string latestPageUrl = $"https://github.com/{owner}/{repo}/releases/latest";
        foreach (var mirror in candidates)
        {
            ct.ThrowIfCancellationRequested();
            string label = string.IsNullOrEmpty(mirror) ? "GitHub 网页直连" : mirror;
            try
            {
                log?.Invoke($"尝试线路：{label}");
                string reqUrl = ApplyMirrorPrefix(latestPageUrl, mirror);
                using var linked = CancellationTokenSource.CreateLinkedTokenSource(ct);
                linked.CancelAfter(TimeSpan.FromSeconds(10));
                using var resp = await _http.GetAsync(reqUrl, linked.Token);
                if (!resp.IsSuccessStatusCode)
                {
                    errors.Add($"{label}: HTTP {(int)resp.StatusCode}");
                    continue;
                }
                string html = await resp.Content.ReadAsStringAsync(linked.Token);
                string? finalUri = resp.RequestMessage?.RequestUri?.ToString();
                string? tag = ExtractLatestTagFromHtml(html, finalUri);
                if (string.IsNullOrEmpty(tag))
                {
                    errors.Add($"{label}: 未解析到最新版本号");
                    continue;
                }

                // 尝试先直接从当前页面解析资产，否则再抓 expanded_assets/{tag}
                var rel = ParseReleaseFromHtml(owner, repo, tag, html);
                if (rel is null)
                {
                    string expUrl = ApplyMirrorPrefix($"https://github.com/{owner}/{repo}/releases/expanded_assets/{tag}", mirror);
                    string expHtml = await GetStringShortTimeoutAsync(expUrl, 10, ct);
                    rel = ParseReleaseFromHtml(owner, repo, tag, expHtml);
                }
                if (rel is not null)
                {
                    log?.Invoke($"✓ 通过 {label} 获取到最新 Release：{rel.TagName}");
                    return (rel, mirror);
                }
                errors.Add($"{label}: 版本 {tag} 未匹配到 DriverPack 附件");
            }
            catch (OperationCanceledException) when (ct.IsCancellationRequested)
            {
                throw;
            }
            catch (Exception ex)
            {
                errors.Add($"{label}: {ex.Message}");
            }
        }

        throw new GitHubUnreachableException(
            "当前无法连接 GitHub 及所有国内加速镜像（可能设备未联网或网络受限）。\n" +
            "请直接点击「导入本地驱动包 (.zip)」，或把桌面上的驱动包 ZIP 拖入窗口完成离线安装。\n" +
            $"（尝试记录：{string.Join("；", errors.Take(3))}）");
    }

    public static ReleaseAssetInfo? SelectBestAssetForDevice(ReleaseInfo release, string targetDevice)
    {
        if (release.DriverPackAssets.Count == 0)
            return null;
        var exact = release.DriverPackAssets.FirstOrDefault(a =>
            a.Name.Contains($"-{targetDevice}-", StringComparison.OrdinalIgnoreCase));
        var universal = release.DriverPackAssets.FirstOrDefault(a =>
            a.Name.Contains("-O1-", StringComparison.OrdinalIgnoreCase)
            || a.Name.Contains("-all-", StringComparison.OrdinalIgnoreCase));
        return universal ?? exact ?? release.DriverPackAssets[0];
    }

    public async Task<string> DownloadReleaseAssetWithFallbackAsync(
        ReleaseInfo release,
        ReleaseAssetInfo asset,
        string downloadDir,
        string? selectedRoute = RouteAuto,
        string? preferredMirror = null,
        IProgress<DownloadProgressInfo>? progress = null,
        Action<string>? log = null,
        CancellationToken ct = default)
    {
        var mirrors = new List<string>();
        if (!string.IsNullOrWhiteSpace(preferredMirror))
            mirrors.Add(preferredMirror.Trim());
        foreach (var c in BuildRouteCandidates(selectedRoute))
        {
            if (!mirrors.Contains(c, StringComparer.OrdinalIgnoreCase))
                mirrors.Add(c);
        }

        var errors = new List<string>();
        foreach (var m in mirrors)
        {
            ct.ThrowIfCancellationRequested();
            try
            {
                return await DownloadReleaseAssetAsync(release, asset, downloadDir, m, progress, log, ct);
            }
            catch (OperationCanceledException) when (ct.IsCancellationRequested)
            {
                throw;
            }
            catch (PackageValidationException)
            {
                throw;
            }
            catch (Exception ex)
            {
                string label = string.IsNullOrEmpty(m) ? "GitHub 直连" : m;
                errors.Add($"{label}: {ex.Message}");
                log?.Invoke($"⚠ 线路 {label} 下载失败，正在切换备用线路…");
            }
        }

        throw new GitHubUnreachableException(
            "所有下载线路均失败（无法访问 GitHub 及加速镜像）。请点击「导入本地驱动包 (.zip)」进行离线安装。\n" +
            $"（尝试记录：{string.Join("；", errors.Take(3))}）");
    }

    public async Task<string> DownloadReleaseAssetAsync(
        ReleaseInfo release,
        ReleaseAssetInfo asset,
        string downloadDir,
        string? mirrorPrefix = null,
        IProgress<DownloadProgressInfo>? progress = null,
        Action<string>? log = null,
        CancellationToken ct = default)
    {
        Directory.CreateDirectory(downloadDir);
        string finalPath = Path.Combine(downloadDir, $"{release.TagName}_{asset.Name}");
        string tempPath = finalPath + ".part";

        string? expectedSha = asset.ExpectedSha256;
        if (release.Sha256SumsAsset is not null)
        {
            try
            {
                var sumsUrl = ApplyMirrorPrefix(release.Sha256SumsAsset.DownloadUrl, mirrorPrefix);
                log?.Invoke($"获取校验清单：{release.Sha256SumsAsset.Name}");
                var sumsText = await GetStringShortTimeoutAsync(sumsUrl, 10, ct);
                foreach (var line in sumsText.Split('\n'))
                {
                    var m = ShaLineRegex().Match(line.Trim());
                    if (m.Success && Path.GetFileName(m.Groups[2].Value.Trim()).Equals(asset.Name, StringComparison.OrdinalIgnoreCase))
                    {
                        expectedSha = m.Groups[1].Value.ToLowerInvariant();
                        break;
                    }
                }
            }
            catch (Exception ex)
            {
                log?.Invoke($"⚠ 拉取 SHA256SUMS.txt 失败，将使用包内全量校验：{ex.Message}");
            }
        }

        if (File.Exists(finalPath) && !string.IsNullOrEmpty(expectedSha))
        {
            var cachedSha = DriverPackLoader.ComputeFileSha256(finalPath);
            if (string.Equals(cachedSha, expectedSha, StringComparison.OrdinalIgnoreCase))
            {
                log?.Invoke($"✓ 本地缓存已存在且 SHA-256 校验一致，免重复下载：{finalPath}");
                long sz = new FileInfo(finalPath).Length;
                progress?.Report(new DownloadProgressInfo { BytesReceived = sz, TotalBytes = sz });
                return finalPath;
            }
        }

        string url = ApplyMirrorPrefix(asset.DownloadUrl, mirrorPrefix);
        log?.Invoke($"开始下载：{url}");

        using var hdrCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
        hdrCts.CancelAfter(TimeSpan.FromSeconds(15));
        using var resp = await _http.GetAsync(url, HttpCompletionOption.ResponseHeadersRead, hdrCts.Token);
        resp.EnsureSuccessStatusCode();
        long totalBytes = resp.Content.Headers.ContentLength ?? asset.Size;

        await using (var netStream = await resp.Content.ReadAsStreamAsync(ct))
        await using (var fs = new FileStream(tempPath, FileMode.Create, FileAccess.Write, FileShare.None, 131072, useAsync: true))
        {
            var buffer = new byte[131072];
            long received = 0;
            var sw = System.Diagnostics.Stopwatch.StartNew();
            long lastReportMs = 0;

            int read;
            while ((read = await netStream.ReadAsync(buffer, ct)) > 0)
            {
                await fs.WriteAsync(buffer.AsMemory(0, read), ct);
                received += read;
                long nowMs = sw.ElapsedMilliseconds;
                if (nowMs - lastReportMs >= 120 || (totalBytes > 0 && received == totalBytes))
                {
                    lastReportMs = nowMs;
                    double speed = nowMs > 0 ? received / (nowMs / 1000.0) : 0;
                    progress?.Report(new DownloadProgressInfo
                    {
                        BytesReceived = received,
                        TotalBytes = totalBytes,
                        BytesPerSecond = speed
                    });
                }
            }
        }

        string actualSha = DriverPackLoader.ComputeFileSha256(tempPath);
        if (!string.IsNullOrEmpty(expectedSha) &&
            !string.Equals(actualSha, expectedSha, StringComparison.OrdinalIgnoreCase))
        {
            File.Delete(tempPath);
            throw new PackageValidationException(
                $"下载文件 SHA-256 校验失败（可能下载不完整）！期望={expectedSha[..16]}… 实际={actualSha[..16]}…");
        }

        File.Move(tempPath, finalPath, overwrite: true);
        log?.Invoke($"✓ 下载并校验完成：{Path.GetFileName(finalPath)}（SHA-256={actualSha[..16]}…）");
        return finalPath;
    }

    public void Dispose()
    {
        if (_ownsClient)
            _http.Dispose();
    }
}
