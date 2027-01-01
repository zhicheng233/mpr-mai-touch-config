using System.Diagnostics;
using System.IO.Ports;
using System.Runtime.Versioning;
using System.Text;
using Avalonia;
using Avalonia.Threading;
using MaimaiTouchTool.Transport;
using Microsoft.Win32;

namespace MaimaiTouchTool.Firmware;

/// <summary>一次刷写的结果。<see cref="ApplicationPort"/> 是刷完后应用口（可能和刷写前不同）。</summary>
public sealed record FlashOutcome(bool Success, string Message, string Log, string? ApplicationPort = null);

/// <summary>
/// 用 bossac 把 firmware.bin 写进 SAMD21。
///
/// 为什么不用 <c>pio run -t upload</c>：它的 1200bps touch 自动复位成功率只有一半左右，
/// 失败时会卡在等端口上，用户看到的是"一直转圈"。这里把流程拆开、每步都能报告进度：
///
///   1. 以 1200 波特打开应用口并停留一会儿再关闭 → bootloader 复位
///   2. 按 USB PID 找到 bootloader 的 COM 口
///   3. 调 bossac 擦除 + 写入 + 校验 + 复位
///   4. 按 USB PID 找回应用口
///
/// 注意板子是 Arduino SAMD bootloader（bossac），不是 UF2，尽管 U 盘里有个 INFO_UF2.TXT。
///
/// 端口发现用注册表里的 VID/PID → PortName 映射，而不是"比较端口集合的差集"：
/// 差集在重试时会把已经进入 bootloader 的板子漏掉（它的口在上一次快照里已经存在）。
/// </summary>
public sealed class FirmwareFlasher
{
    private const string BossacRelativePath = @"packages\tool-bossac\bossac.exe";
    private const ushort SeeedVid = 0x2886;
    internal const ushort BootloaderPid = 0x002F;
    internal const ushort ApplicationPid = 0x802F;

    /// <summary>每行日志都会回调；界面把它塞进日志面板。</summary>
    public Action<string>? OnLog { get; init; }

    /// <summary>等应用口重新枚举的最长时间。</summary>
    public TimeSpan PortTimeout { get; init; } = TimeSpan.FromSeconds(20);

    /// <summary>单次 touch 之后等 bootloader 出现的时间。实测 bootloader 约 1 秒内枚举出来。</summary>
    public TimeSpan BootloaderTimeout { get; init; } = TimeSpan.FromSeconds(2);

    /// <summary>bossac 子进程最长允许运行时间；超时后杀掉整个进程树防止占死串口。</summary>
    public TimeSpan BossacTimeout { get; init; } = TimeSpan.FromSeconds(60);

    /// <summary>最多试几次 1200bps 复位。</summary>
    public int TouchAttempts { get; init; } = 4;

    /// <summary>
    /// 1200 波特打开后必须停留的时长。实测 500 ms 稳定，200/250 ms 经常静默失效 ——
    /// 太短的话固件根本看不到这次"魔法"波特率，表现就是"偶尔刷不动"。
    /// </summary>
    public int TouchHoldMs { get; init; } = 500;

    internal Func<string?>? BossacFinder { get; init; }
    internal Func<ushort, string?>? PortByPidFinder { get; init; }
    internal Func<string, CancellationToken, Task>? Touch1200Runner { get; init; }
    internal Func<string, ISerialPortHandle>? TouchPortFactory { get; init; }
    internal Func<string, IReadOnlyList<string>, TimeSpan, Action<string>?, CancellationToken, Task<(int ExitCode, string Output)>>? ProcessRunner { get; init; }
    internal Func<string>? PortsDescriber { get; init; }

    /// <summary>
    /// 找 bossac.exe：
    /// 1. 优先随程序分发的 Firmware/ 目录或应用根目录（自包含部署）；
    /// 2. 开发时从执行目录向上回溯寻找仓库根目录 tools/bossac/bossac.exe；
    /// 3. 回退 PlatformIO 本地包缓存目录（~/.platformio 或 PLATFORMIO_CORE_DIR）；
    /// 4. 回退系统 PATH。
    /// </summary>
    public static string? FindBossac()
    {
        // 1. 优先随程序分发的 Firmware/ 目录或同目录
        var shipped = Path.Combine(AppContext.BaseDirectory, "Firmware", "bossac.exe");
        if (File.Exists(shipped)) return shipped;

        var nextToApp = Path.Combine(AppContext.BaseDirectory, "bossac.exe");
        if (File.Exists(nextToApp)) return nextToApp;

        // 2. 从执行目录往上找仓库根的 tools/bossac/bossac.exe（支持单元测试与直接调试）
        var dir = new DirectoryInfo(AppContext.BaseDirectory);
        for (var i = 0; i < 8 && dir is not null; i++, dir = dir.Parent)
        {
            var candidateInRepo = Path.Combine(dir.FullName, "tools", "bossac", "bossac.exe");
            if (File.Exists(candidateInRepo)) return candidateInRepo;
        }

        // 3. 回退到 PlatformIO 的 packages 目录
        var home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
        var candidate = Path.Combine(home, ".platformio", BossacRelativePath);
        if (File.Exists(candidate)) return candidate;

        // 也接受 PLATFORMIO_CORE_DIR 被改过的情况
        var core = Environment.GetEnvironmentVariable("PLATFORMIO_CORE_DIR");
        if (!string.IsNullOrWhiteSpace(core))
        {
            var alt = Path.Combine(core, BossacRelativePath);
            if (File.Exists(alt)) return alt;
        }

        // 4. 回退到系统 PATH
        var pathCandidate = FindOnSystemPath("bossac.exe");
        if (pathCandidate is not null) return pathCandidate;

        return null;
    }

    private static string? FindOnSystemPath(string fileName)
    {
        var pathEnv = Environment.GetEnvironmentVariable("PATH");
        if (string.IsNullOrWhiteSpace(pathEnv)) return null;

        var entries = pathEnv.Split(Path.PathSeparator, StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries);
        foreach (var entry in entries)
        {
            try
            {
                var candidate = Path.Combine(entry, fileName);
                if (File.Exists(candidate)) return candidate;
            }
            catch
            {
                // 忽略非法的路径
            }
        }
        return null;
    }

    /// <summary>
    /// 刷写。<paramref name="applicationPort"/> 是设备当前的应用口（如 COM3），
    /// 用来做 1200bps 复位；bootloader 口由本方法自己找。
    /// </summary>
    public async Task<FlashOutcome> FlashAsync(string applicationPort, string binaryPath, CancellationToken cancellationToken)
    {
        var log = new StringBuilder();
        var logGate = new object();
        void Say(string line)
        {
            lock (logGate)
            {
                log.AppendLine(line);
            }
            if (OnLog is { } handler)
            {
                if (Application.Current is not null && !Dispatcher.UIThread.CheckAccess())
                    Dispatcher.UIThread.Post(() => handler(line));
                else
                    lock (logGate) handler(line);
            }
        }
        string SnapshotLog()
        {
            lock (logGate) return log.ToString();
        }

        if (!File.Exists(binaryPath))
            return new FlashOutcome(false, $"firmware binary not found: {binaryPath}", SnapshotLog());

        var bossac = (BossacFinder ?? FindBossac)();
        if (bossac is null)
            return new FlashOutcome(false, "bossac not found; please ensure Firmware/bossac.exe exists or install PlatformIO", SnapshotLog());

        var findPort = PortByPidFinder ?? FindPortByPidSafe;
        var touch1200 = Touch1200Runner ?? Touch1200Async;
        var runProcess = ProcessRunner ?? RunAsync;
        var describePorts = PortsDescriber ?? Describe;

        Say($"binary : {binaryPath} ({new FileInfo(binaryPath).Length} bytes)");
        Say($"bossac : {bossac}");
        Say($"ports now: {describePorts()}");

        // ---- 1+2. 1200bps touch，等 bootloader ----
        // Arduino SAMD 的自动复位本来就要撞运气（AGENTS.md 里也记着 pio upload 成功率约一半），
        // 实测第一轮常常不生效、第二轮必中，所以这里固定允许重试，不能只试一次。
        // 每轮都用 USB PID 重新查，不依赖"端口集合变化"。
        string? bootPort = null;
        for (var attempt = 1; attempt <= TouchAttempts && bootPort is null; attempt++)
        {
            cancellationToken.ThrowIfCancellationRequested();

            // 板子可能上一轮已经进去了，先看一眼省一次多余复位
            bootPort = await Task.Run(() => findPort(BootloaderPid), cancellationToken);
            cancellationToken.ThrowIfCancellationRequested();
            if (bootPort is not null)
            {
                Say($"bootloader already present on {bootPort}");
                break;
            }

            try
            {
                Say(attempt == 1
                    ? $"resetting {applicationPort} at 1200 baud (hold {TouchHoldMs} ms)..."
                    : $"no bootloader yet; resetting again (attempt {attempt}/{TouchAttempts})...");
                await touch1200(applicationPort, cancellationToken);
            }
            catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested)
            {
                throw;
            }
            catch (Exception ex)
            {
                // 端口可能已经不在（比如用户先拔了），继续找 bootloader
                Say($"1200bps touch failed ({ex.Message})");
            }

            bootPort = await WaitForPortAsync(BootloaderPid, BootloaderTimeout, findPort, cancellationToken);
        }
        if (bootPort is null)
        {
            Say("bootloader port did not appear");
            return new FlashOutcome(false,
                "board did not enter the bootloader. Double-click RST and try again.", SnapshotLog());
        }
        Say($"bootloader on {bootPort}");

        // ---- 3. bossac ----
        string[] bossacArgs = [$"--port={bootPort}", "-U", "true", "-e", "-w", "-v", "-R", binaryPath];
        Say($"bossac --port={bootPort} -U true -e -w -v -R \"{binaryPath}\"");

        (int ExitCode, string Output) result;
        try
        {
            cancellationToken.ThrowIfCancellationRequested();
            result = await runProcess(bossac, bossacArgs, BossacTimeout, line => Say("  " + line), cancellationToken);
        }
        catch (TimeoutException)
        {
            var message = $"bossac timed out after {BossacTimeout.TotalSeconds:0.#}s";
            Say(message);
            return new FlashOutcome(false, message, SnapshotLog());
        }

        if (result.ExitCode != 0)
            return new FlashOutcome(false, $"bossac failed with exit code {result.ExitCode}", SnapshotLog());

        // bossac 的 -v 校验失败时退出码仍可能是 0，所以还要看输出
        if (!result.Output.Contains("Verify successful", StringComparison.OrdinalIgnoreCase))
            return new FlashOutcome(false, "bossac did not report a successful verify", SnapshotLog());

        Say("verify ok, CPU reset");

        // ---- 4. 等应用口回来 ----
        // 用 PID 而不是端口号：刷完后很可能复用刷写前的同一个 COM 号。
        var appPort = await WaitForPortAsync(ApplicationPid, PortTimeout, findPort, cancellationToken);
        Say(appPort is null
            ? "application port did not come back yet (it may take a second)"
            : $"application port back on {appPort}");

        return new FlashOutcome(true,
            appPort is null ? "flashed and verified" : $"flashed and verified; device is on {appPort}",
            SnapshotLog(), appPort);
    }

    private static async Task<string?> WaitForPortAsync(ushort pid, TimeSpan timeout, Func<ushort, string?> findPort, CancellationToken cancellationToken)
    {
        var deadline = DateTime.UtcNow + timeout;
        while (DateTime.UtcNow < deadline)
        {
            cancellationToken.ThrowIfCancellationRequested();
            var port = await Task.Run(() => findPort(pid), cancellationToken).ConfigureAwait(false);
            cancellationToken.ThrowIfCancellationRequested();
            if (port is not null) return port;
            var remainingMs = (int)Math.Ceiling((deadline - DateTime.UtcNow).TotalMilliseconds);
            if (remainingMs <= 0) break;
            await Task.Delay(Math.Min(250, remainingMs), cancellationToken);
        }
        cancellationToken.ThrowIfCancellationRequested();
        return null;
    }

    private static string? FindPortByPidSafe(ushort pid) =>
        OperatingSystem.IsWindows() ? FindPortByPid(pid) : null;

    /// <summary>
    /// 查 Seeed VID 下某个 PID 对应的 COM 口。
    ///
    /// 读注册表 <c>HKLM\SYSTEM\CurrentControlSet\Enum\USB</c>：复合设备的 MI_00 子键下
    /// 有 <c>Device Parameters\PortName</c>，这个映射在设备枚举/去枚举时同步更新，
    /// 比 WMI 快，也不用为了它引入 System.Management 包。
    ///
    /// 关键：注册表会保留**已拔掉设备**的历史键（PortName 还写着当初分配的 COM 号），
    /// 所以必须和 <see cref="SerialPort.GetPortNames"/> 求交集，否则会对着一个
    /// 不存在的口跑 bossac（表现为 "exit code 1" 且看不出原因）。
    /// </summary>
    [SupportedOSPlatform("windows")]
    private static string? FindPortByPid(ushort pid)
    {
        var live = new HashSet<string>(SerialPort.GetPortNames(), StringComparer.OrdinalIgnoreCase);
        try
        {
            using var usb = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Enum\USB");
            if (usb is null) return null;

            var prefix = $"VID_{SeeedVid:X4}&PID_{pid:X4}";
            foreach (var keyName in usb.GetSubKeyNames())
            {
                if (!keyName.StartsWith(prefix, StringComparison.OrdinalIgnoreCase)) continue;
                using var instanceRoot = usb.OpenSubKey(keyName);
                if (instanceRoot is null) continue;

                foreach (var instance in instanceRoot.GetSubKeyNames())
                {
                    using var parameters = instanceRoot
                        .OpenSubKey(instance)?
                        .OpenSubKey("Device Parameters");
                    if (parameters?.GetValue("PortName") is string name &&
                        name.StartsWith("COM", StringComparison.Ordinal) &&
                        live.Contains(name))
                    {
                        return name;
                    }
                }
            }
        }
        catch (Exception)
        {
            // 注册表不可读时就当没找到；调用方会走 touch 重试而不是误判
        }
        return null;
    }

    private static string Describe()
    {
        var ports = SerialPort.GetPortNames();
        return ports.Length == 0 ? "(none)" : string.Join(", ", ports.OrderBy(p => p));
    }

    /// <summary>
    /// 以 1200 波特打开应用口再关掉 —— Arduino SAMD bootloader 靠这个波特率进入 bootloader。
    ///
    /// DTR 必须是**低**的。翻一下 Arduino SAMD 核心 <c>USB/CDC.cpp</c>：
    /// <code>
    /// if (_usbLineInfo.dwDTERate == 1200 &amp;&amp; (_usbLineInfo.lineState &amp; CDC_LINESTATE_DTR) == 0)
    ///     initiateReset(250);
    /// else
    ///     cancelReset();
    /// </code>
    /// 也就是说 DTR 拉高会**取消**已经排上的复位。之前把 DtrEnable 设成 true，
    /// 表现就是"偶尔刷得动、多数时候刷不动"——实际上由 DTR 的最终状态决定。
    /// 串口开关与 500 ms 保持均放到线程池异步等待，避免阻塞 UI 线程。
    /// </summary>
    internal async Task Touch1200Async(string port, CancellationToken cancellationToken)
    {
        var factory = TouchPortFactory;
        await Task.Run(async () =>
        {
            if (factory is not null)
            {
                using var handle = factory(port);
                handle.Open();
                try
                {
                    await Task.Delay(TouchHoldMs, cancellationToken).ConfigureAwait(false);
                }
                finally
                {
                    try { handle.Close(); } catch { }
                }
                return;
            }

            using var touch = new SerialPort(port, 1200)
            {
                DtrEnable = false,
                RtsEnable = false,
                ReadTimeout = 500,
                WriteTimeout = 1000,
            };
            touch.Open();
            try
            {
                await Task.Delay(TouchHoldMs, cancellationToken).ConfigureAwait(false);
            }
            finally
            {
                try { touch.Close(); } catch { }
            }
        }, cancellationToken).ConfigureAwait(false);
    }

    internal static async Task<(int ExitCode, string Output)> RunAsync(
        string exe,
        IReadOnlyList<string> argumentList,
        TimeSpan timeout,
        Action<string>? onOutputLine,
        CancellationToken cancellationToken)
    {
        var info = new ProcessStartInfo(exe)
        {
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            UseShellExecute = false,
            CreateNoWindow = true,
        };
        foreach (var arg in argumentList)
            info.ArgumentList.Add(arg);

        using var process = new Process { StartInfo = info };
        var output = new StringBuilder();
        var outputGate = new object();

        void AppendOutput(string? data)
        {
            if (data is null) return;
            var line = data.TrimEnd('\r');
            lock (outputGate)
            {
                output.AppendLine(line);
            }
            if (line.Length > 0)
                onOutputLine?.Invoke(line);
        }

        process.OutputDataReceived += (_, e) => AppendOutput(e.Data);
        process.ErrorDataReceived += (_, e) => AppendOutput(e.Data);

        cancellationToken.ThrowIfCancellationRequested();
        process.Start();
        process.BeginOutputReadLine();
        process.BeginErrorReadLine();

        using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        timeoutCts.CancelAfter(timeout);
        try
        {
            await process.WaitForExitAsync(timeoutCts.Token).ConfigureAwait(false);
            // WaitForExitAsync 可能在两个异步读取器排空之前就返回，
            // 不等一下会漏掉最后几行（比如 "Verify successful"）。
            process.WaitForExit();
        }
        catch (OperationCanceledException)
        {
            TryKillProcessTree(process);
            try
            {
                using var drainCts = new CancellationTokenSource(TimeSpan.FromSeconds(2));
                await process.WaitForExitAsync(drainCts.Token).ConfigureAwait(false);
            }
            catch { }

            if (cancellationToken.IsCancellationRequested)
                throw new OperationCanceledException(cancellationToken);

            throw new TimeoutException($"Process timed out after {timeout.TotalSeconds:0.#}s.");
        }

        string captured;
        lock (outputGate)
        {
            captured = output.ToString();
        }
        return (process.ExitCode, captured);
    }

    private static void TryKillProcessTree(Process process)
    {
        try
        {
            if (!process.HasExited)
                process.Kill(entireProcessTree: true);
        }
        catch
        {
            // 进程可能恰好在判断后退出。
        }
    }
}
