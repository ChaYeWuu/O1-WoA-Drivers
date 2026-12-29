using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;

namespace O1DriverUpdater.Core;

public sealed record CommandResult(int ExitCode, string Output);

public interface ICommandRunner
{
    CommandResult Run(string fileName, string arguments, int timeoutMs = 180_000);
    bool ScheduleMoveOnReboot(string sourcePath, string? destinationPath);
    void StopProcessByName(string processName);
    void StartDetachedProcess(string fileName);
}

public sealed class WindowsCommandRunner : ICommandRunner
{
    private const uint MOVEFILE_REPLACE_EXISTING = 0x1;
    private const uint MOVEFILE_DELAY_UNTIL_REBOOT = 0x4;

    [DllImport("kernel32.dll", EntryPoint = "MoveFileExW", SetLastError = true, CharSet = CharSet.Unicode)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool MoveFileExNative(string lpExistingFileName, string? lpNewFileName, uint dwFlags);

    public CommandResult Run(string fileName, string arguments, int timeoutMs = 180_000)
    {
        var psi = new ProcessStartInfo
        {
            FileName = fileName,
            Arguments = arguments,
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            StandardOutputEncoding = Encoding.UTF8,
            StandardErrorEncoding = Encoding.UTF8
        };

        using var proc = new Process { StartInfo = psi };
        var sb = new StringBuilder();
        proc.OutputDataReceived += (_, e) => { if (e.Data is not null) lock (sb) sb.AppendLine(e.Data); };
        proc.ErrorDataReceived += (_, e) => { if (e.Data is not null) lock (sb) sb.AppendLine(e.Data); };

        proc.Start();
        proc.BeginOutputReadLine();
        proc.BeginErrorReadLine();

        if (!proc.WaitForExit(timeoutMs))
        {
            try { proc.Kill(entireProcessTree: true); } catch { }
            return new CommandResult(-1, $"命令执行超时 ({timeoutMs}ms)：{fileName} {arguments}");
        }
        proc.WaitForExit();
        return new CommandResult(proc.ExitCode, sb.ToString().Trim());
    }

    public bool ScheduleMoveOnReboot(string sourcePath, string? destinationPath)
    {
        uint flags = destinationPath is null
            ? MOVEFILE_DELAY_UNTIL_REBOOT
            : (MOVEFILE_DELAY_UNTIL_REBOOT | MOVEFILE_REPLACE_EXISTING);
        return MoveFileExNative(sourcePath, destinationPath, flags);
    }

    public void StopProcessByName(string processName)
    {
        foreach (var p in Process.GetProcessesByName(processName))
        {
            try
            {
                p.Kill(entireProcessTree: true);
                p.WaitForExit(5000);
            }
            catch { }
            finally { p.Dispose(); }
        }
    }

    public void StartDetachedProcess(string fileName)
    {
        if (!File.Exists(fileName)) return;
        try
        {
            Process.Start(new ProcessStartInfo
            {
                FileName = fileName,
                UseShellExecute = false,
                CreateNoWindow = true
            });
        }
        catch { }
    }
}
