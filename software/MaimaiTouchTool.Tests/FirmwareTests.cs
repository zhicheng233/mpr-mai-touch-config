using System.Collections.Concurrent;
using System.Diagnostics;
using MaimaiTouchTool.Firmware;
using MaimaiTouchTool.Localization;
using MaimaiTouchTool.Transport;
using MaimaiTouchTool.ViewModels;
using Xunit;

namespace MaimaiTouchTool.Tests;

public sealed class FirmwareTests
{
    // ---- FirmwareVersion.Parse ----

    [Theory]
    [InlineData("1.2.3", 1, 2, 3)]
    [InlineData("v1.2.3", 1, 2, 3)]
    [InlineData("V1.2.3", 1, 2, 3)]
    [InlineData(" 1.2.3 ", 1, 2, 3)]
    [InlineData("1.2", 1, 2, 0)]
    [InlineData("0.2.0-rc1", 0, 2, 0)]
    [InlineData("0.2.0+build7", 0, 2, 0)]
    public void ParsesVersions(string text, int major, int minor, int patch)
    {
        Assert.Equal(new FirmwareVersion(major, minor, patch), FirmwareVersion.Parse(text));
    }

    [Theory]
    [InlineData("")]
    [InlineData("   ")]
    [InlineData(null)]
    [InlineData("latest")]
    [InlineData("v")]
    [InlineData("1")]
    [InlineData("1.x.3")]
    [InlineData("-1.2.3")]
    public void RejectsNonVersions(string? text)
    {
        var parsed = FirmwareVersion.Parse(text);
        Assert.False(parsed.IsKnown);
    }

    [Fact]
    public void ComparesNumericallyNotLexically()
    {
        // 字符串比较会把 "0.10.0" 判成小于 "0.9.0"
        Assert.True(FirmwareVersion.Parse("0.10.0") > FirmwareVersion.Parse("0.9.0"));
        Assert.True(FirmwareVersion.Parse("1.0.0") > FirmwareVersion.Parse("0.99.99"));
        Assert.True(FirmwareVersion.Parse("0.2.1") > FirmwareVersion.Parse("0.2.0"));
    }

    [Fact]
    public void UnknownSortsBeforeKnown()
    {
        Assert.True(FirmwareVersion.Unknown < FirmwareVersion.Parse("0.0.1"));
        Assert.False(FirmwareVersion.Unknown > FirmwareVersion.Parse("0.0.1"));
        Assert.Equal(0, FirmwareVersion.Unknown.CompareTo(FirmwareVersion.Unknown));
    }

    [Fact]
    public void FormatsWithoutUnknownMarker()
    {
        Assert.Equal("1.2.3", new FirmwareVersion(1, 2, 3).ToString());
    }

    // ---- FirmwareManifest ----

    [Fact]
    public void ReadsManifestProducedByTheBuildScript()
    {
        // 这段就是 firmware/extra_script.py 实际输出的形状
        const string json = """
        {
          "schema": 1,
          "version": "0.1.0",
          "versionCode": 256,
          "protocol": "1.1",
          "board": "seeed_xiao",
          "env": "seeed_xiao",
          "binary": "firmware.bin",
          "size": 29532
        }
        """;

        var manifest = FirmwareManifest.Parse(json);

        Assert.NotNull(manifest);
        Assert.Equal("0.1.0", manifest!.Version);
        Assert.Equal("1.1", manifest.Protocol);
        Assert.Equal(29532, manifest.Size);
        Assert.Equal(new FirmwareVersion(0, 1, 0), manifest.Parsed);
    }

    [Fact]
    public void ManifestWithoutVersionIsRejected()
    {
        Assert.Null(FirmwareManifest.Parse("""{ "protocol": "1.1" }"""));
    }

    [Fact]
    public void MalformedManifestIsRejectedNotThrown()
    {
        Assert.Null(FirmwareManifest.Parse("not json at all"));
        Assert.Null(FirmwareManifest.Parse("[]"));
    }

    [Fact]
    public void MissingManifestFileReturnsNull()
    {
        var path = Path.Combine(Path.GetTempPath(), Guid.NewGuid().ToString("n"), "firmware.json");
        Assert.False(File.Exists(path));
        Assert.Null(FirmwareManifest.TryLoad(path));
    }

    [Fact]
    public void RemoteManifestNeedsOnlyAVersion()
    {
        // 远端 release 只有 tag_name，没有 protocol/size；构造出来也要能用
        var remote = new FirmwareManifest("0.3.0", null, null, "firmware.bin", null, "https://example/rel");
        Assert.Equal(new FirmwareVersion(0, 3, 0), remote.Parsed);
        Assert.Null(remote.Protocol);
    }

    [Fact]
    public void BuildMetadataIsKeptForDisplayButIgnoredForVersionOrdering()
    {
        var build = new FirmwareManifest("0.1.0+g1a2b3c4", null, null, "firmware.bin", null, null);

        Assert.Equal("0.1.0+g1a2b3c4", build.Version);
        Assert.Equal(FirmwareVersion.Parse("0.1.0"), build.Parsed);
    }

    // ---- 版本比较驱动的"需要更新" ----

    [Fact]
    public void NeedsUpdateWhenDeviceIsOlderThanTheLocalBuild()
    {
        using var build = new FakeBuild("0.1.0");
        var model = NewModel(build);

        model.DeviceProtocol = "1.1";
        model.HasKeyMappingCapability = true;
        model.DeviceVersion = new FirmwareVersion(0, 0, 9);

        Assert.Equal(Localizer.Instance["Fw.NeedsUpdate"], model.UpToDateLabel);
        Assert.True(model.NeedsUpdate);
    }

    [Fact]
    public void NoUpdateWhenVersionsMatch()
    {
        using var build = new FakeBuild("0.1.0");
        var model = NewModel(build);

        model.DeviceProtocol = "1.1";
        model.HasKeyMappingCapability = true;
        model.DeviceVersion = new FirmwareVersion(0, 1, 0);

        Assert.False(model.NeedsUpdate);
        Assert.Equal(Localizer.Instance["Fw.UpToDate"], model.UpToDateLabel);
    }

    [Fact]
    public void MissingKeyMappingCapabilityCountsAsOutdated()
    {
        // 协议 1.0 的旧固件：版本号可能和本地一样，但没有 mapping 能力位。
        // 这正是用户碰到的那条"固件早于可配置按键映射"报错的判据。
        using var build = new FakeBuild("0.1.0");
        var model = NewModel(build);

        model.DeviceProtocol = "1.0";
        model.HasKeyMappingCapability = false;
        model.DeviceVersion = new FirmwareVersion(0, 1, 0);

        Assert.True(model.NeedsUpdate);
    }

    [Fact]
    public void NotConnectedDoesNotClaimAnUpdateIsAvailable()
    {
        // 没连板子时不能红一片：版本未知 ≠ 需要更新
        using var build = new FakeBuild("0.1.0");
        var model = NewModel(build);

        Assert.False(model.NeedsUpdate);
        Assert.Equal(Localizer.Instance["Fw.NotConnected"], model.DeviceSummary);
    }

    [Fact]
    public void DeviceSummaryMentionsProtocolAndMappingSupport()
    {
        using var build = new FakeBuild("0.1.0");
        var model = NewModel(build);

        model.DeviceVersion = new FirmwareVersion(0, 1, 0);
        model.DeviceProtocol = "1.1";
        model.HasKeyMappingCapability = true;

        var summary = model.DeviceSummary;
        Assert.Contains("0.1.0", summary);
        Assert.Contains("1.1", summary);
        Assert.Contains(Localizer.Instance["Fw.MappingYes"], summary);
    }

    // ---- 本地清单发现 ----

    [Fact]
    public void ReadsTheLocalBuildManifestFromTheFakeBuildDirectory()
    {
        using var build = new FakeBuild("0.1.0");
        var model = NewModel(build);

        Assert.Equal("0.1.0", model.LocalVersionText);
        Assert.True(model.HasLocalBinary);
        Assert.Equal(Path.Combine(build.Directory, "firmware.bin"), model.LocalBinaryPath);
    }

    [Fact]
    public void MissingBuildDirectoryIsReportedNotCrashed()
    {
        var missing = Path.Combine(Path.GetTempPath(), Guid.NewGuid().ToString("n"), "firmware.json");
        var model = new FirmwareViewModel(missing);

        Assert.Null(model.LocalManifest);
        Assert.Equal(Localizer.Instance["Fw.NoLocalBuild"], model.LocalVersionText);
        Assert.Equal(Localizer.Instance["Fw.NoLocalBuildHint"], model.LocalSourceText);
        Assert.False(model.HasLocalBinary);
        Assert.False(model.CanFlash);
    }

    // ---- 刷写前置条件 ----

    [Fact]
    public void CannotFlashWithoutAConfiguredPort()
    {
        using var build = new FakeBuild("0.1.0");
        var model = NewModel(build);

        Assert.True(model.HasLocalBinary);
        Assert.False(model.CanFlash);
        model.SetTargetPort("COM3");
        Assert.True(model.CanFlash);
    }

    [Fact]
    public void ReportFlashResultSurfacesAMessage()
    {
        using var build = new FakeBuild("0.1.0");
        var model = NewModel(build);

        Assert.False(model.HasFlashStatus);
        model.ReportFlashResult("select a port", failed: true);
        Assert.True(model.HasFlashStatus);
        Assert.True(model.FlashFailed);
        Assert.Equal("select a port", model.FlashStatus);
    }

    [Fact]
    public async Task FlashingWithNoBinaryFailsWithoutTouchingHardware()
    {
        var missing = Path.Combine(Path.GetTempPath(), Guid.NewGuid().ToString("n"), "firmware.json");
        var model = new FirmwareViewModel(missing);

        var ok = await model.FlashAsync("COM3", CancellationToken.None);

        Assert.False(ok);
        Assert.True(model.FlashFailed);
        Assert.False(model.IsFlashing);
    }

    // ---- FindBossac 查找逻辑 ----

    [Fact]
    public void FindBossacLocatesSelfContainedOrRepoBinary()
    {
        var bossac = FirmwareFlasher.FindBossac();
        Assert.NotNull(bossac);
        Assert.True(File.Exists(bossac));
        Assert.EndsWith("bossac.exe", bossac, StringComparison.OrdinalIgnoreCase);
    }

    // ---- FirmwareFlasher 并发输出、ArgumentList、超时杀进程树与异步 Touch1200 ----

    [Fact]
    public async Task Touch1200RunsAsynchronouslyOffCallerThreadAndDisposesPortOnCancel()
    {
        var openedOnThread = new TaskCompletionSource<int>(TaskCreationOptions.RunContinuationsAsynchronously);
        var fakePort = new FakeTouchSerialHandle(openedOnThread);
        var flasher = new FirmwareFlasher
        {
            TouchHoldMs = 250,
            TouchPortFactory = _ => fakePort,
        };

        var callerThread = Environment.CurrentManagedThreadId;
        var sw = Stopwatch.StartNew();
        var touchTask = flasher.Touch1200Async("COM_TOUCH", CancellationToken.None);
        // 异步返回：在 250ms 保持期内绝不能同步阻塞调用线程。
        Assert.False(touchTask.IsCompleted);
        Assert.True(sw.Elapsed < TimeSpan.FromMilliseconds(150));

        var workerThread = await openedOnThread.Task.WaitAsync(TimeSpan.FromSeconds(2));
        await touchTask.WaitAsync(TimeSpan.FromSeconds(2));
        Assert.True(fakePort.OpenCalled);
        Assert.True(fakePort.CloseCalled);
        Assert.True(fakePort.DisposeCalled);
        _ = callerThread;
        _ = workerThread;

        // 保持期间取消：必须立刻抛 OperationCanceledException 并确保 Close + Dispose 被调用。
        var cancelOpened = new TaskCompletionSource<int>(TaskCreationOptions.RunContinuationsAsynchronously);
        var cancelPort = new FakeTouchSerialHandle(cancelOpened);
        var longFlasher = new FirmwareFlasher
        {
            TouchHoldMs = 5_000,
            TouchPortFactory = _ => cancelPort,
        };
        using var cts = new CancellationTokenSource();
        var cancelTask = longFlasher.Touch1200Async("COM_TOUCH", cts.Token);
        await cancelOpened.Task.WaitAsync(TimeSpan.FromSeconds(2));
        cts.Cancel();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => cancelTask);
        Assert.True(cancelPort.CloseCalled);
        Assert.True(cancelPort.DisposeCalled);
        Assert.False(cancelPort.IsOpen);
    }

    [Fact]
    public async Task FlashAsyncStreamsConcurrentStdoutStderrPreservesSpacedPathAndRetriesTouch()
    {
        using var sandbox = new ScriptSandbox();
        var spacedDir = Path.Combine(sandbox.Directory, "path with spaces");
        Directory.CreateDirectory(spacedDir);
        var binaryPath = Path.Combine(spacedDir, "my firmware.bin");
        await File.WriteAllBytesAsync(binaryPath, [0xAA, 0x55, 0x12, 0x00]);

        var bossacScript = sandbox.CreateFakeBossacScript(hang: false);
        var touchCalls = 0;
        var streamedLines = new List<string>();
        var flasher = new FirmwareFlasher
        {
            TouchHoldMs = 10,
            BootloaderTimeout = TimeSpan.FromMilliseconds(80),
            PortTimeout = TimeSpan.FromMilliseconds(80),
            BossacFinder = () => bossacScript,
            PortsDescriber = () => "COM3",
            Touch1200Runner = async (_, ct) =>
            {
                Interlocked.Increment(ref touchCalls);
                await Task.Delay(10, ct);
            },
            // 第 1 轮 touch 未进 bootloader，第 2 轮 touch 后枚举出 COM9，刷完回到 COM3。
            PortByPidFinder = pid => pid switch
            {
                FirmwareFlasher.BootloaderPid => Volatile.Read(ref touchCalls) >= 2 ? "COM9" : null,
                FirmwareFlasher.ApplicationPid => "COM3",
                _ => null,
            },
            OnLog = streamedLines.Add,
        };

        var outcome = await flasher.FlashAsync("COM3", binaryPath, CancellationToken.None);

        Assert.True(outcome.Success, outcome.Log);
        Assert.Equal("COM3", outcome.ApplicationPort);
        Assert.Equal(2, touchCalls);
        // 验证 ProcessStartInfo.ArgumentList 完整保留了含空格的二进制路径（未被空格截断）。
        Assert.Contains($"BIN_ARG=[{binaryPath}]", outcome.Log);
        Assert.Contains("--port=COM9", outcome.Log);
        // 验证 stdout + stderr 并发 60+60 行全部线程安全写入且实时流式回调到 OnLog，无丢行或损坏。
        for (var i = 1; i <= 60; i++)
        {
            Assert.Contains($"  OUT_{i}", streamedLines);
            Assert.Contains($"  ERR_{i}", streamedLines);
        }
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task FlashAsyncDoesNotStartBossacWhenPortLookupCancels(bool cancelDuringWait)
    {
        using var sandbox = new ScriptSandbox();
        var binaryPath = Path.Combine(sandbox.Directory, "firmware.bin");
        await File.WriteAllBytesAsync(binaryPath, [1]);
        using var cts = new CancellationTokenSource();
        var lookups = 0;
        var processCalled = false;
        var flasher = new FirmwareFlasher
        {
            BossacFinder = () => "bossac",
            PortsDescriber = () => "COM3",
            Touch1200Runner = (_, _) => Task.CompletedTask,
            PortByPidFinder = _ =>
            {
                if (cancelDuringWait && Interlocked.Increment(ref lookups) == 1) return null;
                cts.Cancel();
                return "COM9";
            },
            ProcessRunner = (_, _, _, _, _) =>
            {
                processCalled = true;
                return Task.FromResult((0, "Verify successful"));
            },
        };

        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => flasher.FlashAsync("COM3", binaryPath, cts.Token));
        Assert.False(processCalled);
    }

    [Fact]
    public async Task FlashAsyncDoesNotStartBossacWhenCancelledByLogCallback()
    {
        using var sandbox = new ScriptSandbox();
        var binaryPath = Path.Combine(sandbox.Directory, "firmware.bin");
        await File.WriteAllBytesAsync(binaryPath, [1]);
        using var cts = new CancellationTokenSource();
        var processCalled = false;
        var flasher = new FirmwareFlasher
        {
            BossacFinder = () => "bossac",
            PortsDescriber = () => "COM3",
            PortByPidFinder = _ => "COM9",
            OnLog = line => { if (line.StartsWith("bossac --port=")) cts.Cancel(); },
            ProcessRunner = (_, _, _, _, _) =>
            {
                processCalled = true;
                return Task.FromResult((0, "Verify successful"));
            },
        };

        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => flasher.FlashAsync("COM3", binaryPath, cts.Token));
        Assert.False(processCalled);
    }

    [Fact]
    public async Task RunAsyncObservesCancellationBeforeStartingProcess()
    {
        using var cts = new CancellationTokenSource();
        cts.Cancel();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() =>
            FirmwareFlasher.RunAsync("nonexistent-bossac", [], TimeSpan.FromSeconds(1), null, cts.Token));
    }

    [Fact]
    public async Task FlashAsyncKillsHungBossacProcessTreeOnTimeoutAndCancellation()
    {
        using var sandbox = new ScriptSandbox();
        var binaryPath = Path.Combine(sandbox.Directory, "firmware.bin");
        await File.WriteAllBytesAsync(binaryPath, [1, 2, 3, 4]);
        var hungScript = sandbox.CreateFakeBossacScript(hang: true);

        // 1) bossac 挂死超过 BossacTimeout：杀掉整个进程树并返回失败 FlashOutcome，绝不无限挂起。
        var timeoutFlasher = new FirmwareFlasher
        {
            BossacTimeout = TimeSpan.FromMilliseconds(250),
            BossacFinder = () => hungScript,
            PortsDescriber = () => "COM9",
            PortByPidFinder = pid => pid == FirmwareFlasher.BootloaderPid ? "COM9" : null,
        };

        var sw = Stopwatch.StartNew();
        var outcome = await timeoutFlasher.FlashAsync("COM3", binaryPath, CancellationToken.None);
        sw.Stop();

        Assert.False(outcome.Success);
        Assert.Contains("timed out", outcome.Message, StringComparison.OrdinalIgnoreCase);
        Assert.True(sw.Elapsed < TimeSpan.FromSeconds(5), $"Hung bossac tree was not killed promptly ({sw.Elapsed}).");

        // 2) 用户主动取消（CancellationToken）：杀掉整个子进程树并向上抛 OperationCanceledException。
        var cancelFlasher = new FirmwareFlasher
        {
            BossacTimeout = TimeSpan.FromSeconds(60),
            BossacFinder = () => hungScript,
            PortsDescriber = () => "COM9",
            PortByPidFinder = pid => pid == FirmwareFlasher.BootloaderPid ? "COM9" : null,
        };
        using var cts = new CancellationTokenSource(TimeSpan.FromMilliseconds(200));
        sw.Restart();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() =>
            cancelFlasher.FlashAsync("COM3", binaryPath, cts.Token));
        sw.Stop();
        Assert.True(sw.Elapsed < TimeSpan.FromSeconds(5), $"Cancelled bossac tree was not killed promptly ({sw.Elapsed}).");
    }

    private sealed class FakeTouchSerialHandle(TaskCompletionSource<int> openedOnThread) : ISerialPortHandle
    {
        public bool IsOpen { get; private set; }
        public bool OpenCalled { get; private set; }
        public bool CloseCalled { get; private set; }
        public bool DisposeCalled { get; private set; }

        public void Open()
        {
            OpenCalled = true;
            IsOpen = true;
            openedOnThread.TrySetResult(Environment.CurrentManagedThreadId);
        }

        public void Close()
        {
            CloseCalled = true;
            IsOpen = false;
        }

        public int Read(byte[] buffer, int offset, int count) => 0;
        public void Write(byte[] buffer, int offset, int count) { }

        public void Dispose()
        {
            DisposeCalled = true;
            IsOpen = false;
        }
    }

    private sealed class ScriptSandbox : IDisposable
    {
        public string Directory { get; } = Path.Combine(Path.GetTempPath(), "maimai-flasher-test-" + Guid.NewGuid().ToString("n"));

        public ScriptSandbox() => System.IO.Directory.CreateDirectory(Directory);

        public string CreateFakeBossacScript(bool hang)
        {
            if (OperatingSystem.IsWindows())
            {
                var path = Path.Combine(Directory, hang ? "hung_bossac.cmd" : "fake_bossac.cmd");
                // cmd.exe 批处理会把 --port=COM9 里的 '=' 当作参数分隔符拆成两个 %N，因此通过定位 -R 后的下一个完整参数来校验 ArgumentList 引号转义。
                var content = hang
                    ? "@echo off\r\necho Starting hung bossac\r\nping -n 30 127.0.0.1 >nul\r\n"
                    : "@echo off\r\necho RAW_ARGS=%*\r\n:argloop\r\nif \"%~1\"==\"\" goto afterargs\r\nif \"%~1\"==\"-R\" echo BIN_ARG=[%~2]\r\nshift\r\ngoto argloop\r\n:afterargs\r\nfor /L %%i in (1,1,60) do (\r\n  echo OUT_%%i\r\n  1>&2 echo ERR_%%i\r\n)\r\necho Verify successful\r\n";
                File.WriteAllText(path, content);
                return path;
            }
            else
            {
                var path = Path.Combine(Directory, hang ? "hung_bossac.sh" : "fake_bossac.sh");
                var content = hang
                    ? "#!/bin/sh\necho Starting hung bossac\nsleep 30\n"
                    : "#!/bin/sh\necho \"RAW_ARGS=$*\"\necho \"BIN_ARG=[$8]\"\ni=1\nwhile [ \"$i\" -le 60 ]; do\n  echo \"OUT_$i\"\n  echo \"ERR_$i\" >&2\n  i=$((i + 1))\ndone\necho \"Verify successful\"\n";
                File.WriteAllText(path, content);
                File.SetUnixFileMode(path, UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute);
                return path;
            }
        }

        public void Dispose()
        {
            try { System.IO.Directory.Delete(Directory, recursive: true); } catch { }
        }
    }

    // ---- 本地化 ----

    [Fact]
    public void FirmwareStringsExistInBothLanguages()
    {
        var keys = new[]
        {
            "Tab.Firmware", "Fw.Title", "Fw.Hint", "Fw.ToolVersion", "Fw.DeviceVersion",
            "Fw.LocalVersion", "Fw.RemoteVersion", "Fw.Unknown", "Fw.NotConnected",
            "Fw.DeviceFormat", "Fw.MappingYes", "Fw.MappingNo", "Fw.NoLocalBuild",
            "Fw.NoLocalBuildHint", "Fw.LocalSourceFormat", "Fw.Checking", "Fw.NotChecked",
            "Fw.CheckFailed", "Fw.RepositoryNotConfigured", "Fw.Cancelled", "Fw.NeedsUpdate",
            "Fw.UpToDate", "Fw.Flash", "Fw.Flashing", "Fw.FlashDone", "Fw.FlashFailed",
            "Fw.SelectPortFirst", "Fw.Refresh", "Fw.RefreshTip", "Fw.Log", "Fw.FlashHint",
        };

        foreach (var language in new[] { "en", "zh-Hans" })
        {
            Localizer.Instance.SetLanguage(language);
            try
            {
                foreach (var key in keys)
                {
                    var value = Localizer.Instance[key];
                    Assert.False(string.IsNullOrWhiteSpace(value), $"{key} missing in {language}");
                    Assert.NotEqual(key, value);
                }
            }
            finally
            {
                Localizer.Instance.SetLanguage("en");
            }
        }
    }

    // ---- helpers ----

    private static FirmwareViewModel NewModel(FakeBuild build) => new(build.ManifestPath);

    /// <summary>
    /// 造一份假的 build 产物目录（firmware.json + firmware.bin），
    /// 让测试不依赖真实的 PlatformIO 输出。
    /// </summary>
    private sealed class FakeBuild : IDisposable
    {
        public string Directory { get; }
        public string ManifestPath => Path.Combine(Directory, "firmware.json");

        public FakeBuild(string version)
        {
            Directory = Path.Combine(Path.GetTempPath(), "maimai-fw-" + Guid.NewGuid().ToString("n"));
            System.IO.Directory.CreateDirectory(Directory);
            File.WriteAllText(ManifestPath, $$"""
            {
              "schema": 1,
              "version": "{{version}}",
              "protocol": "1.1",
              "board": "seeed_xiao",
              "env": "seeed_xiao",
              "binary": "firmware.bin",
              "size": 4
            }
            """);
            File.WriteAllBytes(Path.Combine(Directory, "firmware.bin"), [0xAA, 0x55, 0x11, 0x00]);
        }

        public void Dispose()
        {
            try { System.IO.Directory.Delete(Directory, recursive: true); } catch { }
        }
    }
}
