using Avalonia;
using Avalonia.Controls;
using Avalonia.Headless;
using Avalonia.Headless.XUnit;
using Avalonia.LogicalTree;
using Avalonia.Threading;
using MaimaiTouchTool.Localization;
using System.Text.Json.Nodes;
using MaimaiTouchTool.Mcp;
using MaimaiTouchTool.Protocol;
using MaimaiTouchTool.Transport;
using MaimaiTouchTool.ViewModels;
using Xunit;

[assembly: AvaloniaTestApplication(typeof(MaimaiTouchTool.Tests.UiTestApp))]

namespace MaimaiTouchTool.Tests;

public static class UiTestApp
{
    public static AppBuilder BuildAvaloniaApp() => AppBuilder.Configure<App>()
        .UseHeadless(new AvaloniaHeadlessPlatformOptions());
}

public sealed class StreamingUiTests
{
    // One application lifetime: Localizer owns a process-wide ResourceDictionary.
    // Keep these dispatcher tests in their own process, separate from model-only tests.
    [AvaloniaFact(Timeout = 20000)]
    public async Task DebugAndGuidedStreamingUseTheRealUiDispatcherWithoutFreezing()
    {
        await UiCommandCanStartStopRestartSwitchTabsAndDisconnectWhileStreaming();
        await GuidedCaptureAndDiagnosticsRemainResponsiveAndCollapsedByDefault();
        await UiThemeSwitchingUpdatesWindowVisualsWithoutExceptions();
        await McpConnectCannotChangePortDuringGuiConnect();
        await CanceledMcpCallHoldsGateUntilGuiCleanupFinishes();
        await GameDisconnectKeepsBusyUntilCloseAndHandlesUnplug();
    }

    private sealed class BlockingOpenStream : IByteStream
    {
        private readonly FakeSerialEndpoint inner = new();
        public TaskCompletionSource Entered { get; } = new(TaskCreationOptions.RunContinuationsAsynchronously);
        public TaskCompletionSource ReleaseOpen { get; } = new(TaskCreationOptions.RunContinuationsAsynchronously);
        public TaskCompletionSource CleaningUp { get; } = new(TaskCreationOptions.RunContinuationsAsynchronously);
        public TaskCompletionSource ReleaseCleanup { get; } = new(TaskCreationOptions.RunContinuationsAsynchronously);

        public async Task OpenAsync(CancellationToken cancellationToken)
        {
            Entered.TrySetResult();
            try { await ReleaseOpen.Task.WaitAsync(cancellationToken); }
            catch (OperationCanceledException)
            {
                CleaningUp.TrySetResult();
                await ReleaseCleanup.Task;
                throw;
            }
            await inner.OpenAsync(cancellationToken);
        }

        public Task CloseAsync(CancellationToken cancellationToken) => inner.CloseAsync(cancellationToken);
        public ValueTask WriteAsync(ReadOnlyMemory<byte> bytes, CancellationToken cancellationToken) => inner.WriteAsync(bytes, cancellationToken);
        public ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken cancellationToken) => inner.ReadAsync(buffer, cancellationToken);
        public void Abort() => inner.Abort();
        public ValueTask DisposeAsync() => inner.DisposeAsync();
    }

    private sealed class BlockingCloseStream : IByteStream
    {
        public FakeSerialEndpoint Inner { get; } = new();
        public TaskCompletionSource Closing { get; } = new(TaskCreationOptions.RunContinuationsAsynchronously);
        public TaskCompletionSource Release { get; } = new(TaskCreationOptions.RunContinuationsAsynchronously);
        public Task OpenAsync(CancellationToken cancellationToken) => Inner.OpenAsync(cancellationToken);
        public async Task CloseAsync(CancellationToken cancellationToken)
        {
            Closing.TrySetResult();
            await Release.Task;
            await Inner.CloseAsync(cancellationToken);
        }
        public ValueTask WriteAsync(ReadOnlyMemory<byte> bytes, CancellationToken cancellationToken) => Inner.WriteAsync(bytes, cancellationToken);
        public ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken cancellationToken) => Inner.ReadAsync(buffer, cancellationToken);
        public void Abort() => Inner.Abort();
        public ValueTask DisposeAsync() => Inner.DisposeAsync();
    }

    private static async Task GameDisconnectKeepsBusyUntilCloseAndHandlesUnplug()
    {
        var stream = new BlockingCloseStream();
        await using var vm = new MainViewModel(_ => { var transport = new SerialTransport(stream); return (transport, transport); });
        vm.SelectedPort = "COM_GAME_LOCK_TEST";
        await vm.RunConnectForTestAsync();
        var game = vm.RunGameModeForTestAsync();
        await Until(() => vm.IsGameMode && !vm.IsBusy);
        var disconnect = vm.RunDisconnectForTestAsync();
        try
        {
            await stream.Closing.Task.WaitAsync(TimeSpan.FromSeconds(3));
            Assert.True(vm.IsBusy);
            Assert.False(vm.ConnectCommand.CanExecute(null));
        }
        finally { stream.Release.TrySetResult(); }
        await disconnect.WaitAsync(TimeSpan.FromSeconds(3));
        await game.WaitAsync(TimeSpan.FromSeconds(3));

        var endpoint = new FakeSerialEndpoint();
        await using var unplugVm = new MainViewModel(_ => { var transport = new SerialTransport(endpoint); return (transport, transport); });
        unplugVm.SelectedPort = "COM_GAME_UNPLUG_TEST";
        await unplugVm.RunConnectForTestAsync();
        var unplugGame = unplugVm.RunGameModeForTestAsync();
        await Until(() => unplugVm.IsGameMode && !unplugVm.IsBusy);
        endpoint.Disconnect();
        await unplugGame.WaitAsync(TimeSpan.FromSeconds(3));
        Assert.False(unplugVm.IsConnected);
    }

    private static async Task McpConnectCannotChangePortDuringGuiConnect()
    {
        var stream = new BlockingOpenStream();
        string? openedPort = null;
        await using var vm = new MainViewModel(port =>
        {
            openedPort = port;
            var transport = new SerialTransport(stream);
            return (transport, transport);
        });
        vm.SelectedPort = "COM_FIRST";
        var first = vm.RunConnectForTestAsync();
        try
        {
            await stream.Entered.Task.WaitAsync(TimeSpan.FromSeconds(2));
            var session = new GuiSession(vm);
            var error = await Assert.ThrowsAsync<InvalidOperationException>(() => session.ConnectAsync("COM_SECOND", CancellationToken.None));
            Assert.Contains("busy", error.Message);
            Assert.Equal("COM_FIRST", vm.SelectedPort);
            Assert.Equal("COM_FIRST", openedPort);
            vm.SelectedPort = "COM_NEXT";
            Assert.False(vm.CanSelectPort);
            Assert.False(vm.RefreshPortsCommand.CanExecute(null));
            stream.ReleaseOpen.TrySetResult();
            await first.WaitAsync(TimeSpan.FromSeconds(5));
            Assert.True(vm.IsConnected, vm.StatusMessage);
            Assert.Equal("COM_FIRST", session.PortName);
            Assert.Equal("COM_NEXT", vm.SelectedPort);
            Assert.False(vm.CanSelectPort);
        }
        finally
        {
            stream.ReleaseOpen.TrySetResult();
            stream.ReleaseCleanup.TrySetResult();
            await first;
        }
    }

    private static async Task CanceledMcpCallHoldsGateUntilGuiCleanupFinishes()
    {
        var stream = new BlockingOpenStream();
        await using var vm = new MainViewModel(_ =>
        {
            var transport = new SerialTransport(stream);
            return (transport, transport);
        });
        var host = new McpToolHost(new GuiSession(vm));
        using var cancellation = new CancellationTokenSource();
        var first = Task.Run(() => host.CallAsync("connect", new JsonObject { ["port"] = "COM_CANCEL" }, cancellation.Token));
        Task<(string Text, bool IsError)>? second = null;
        try
        {
            await stream.Entered.Task.WaitAsync(TimeSpan.FromSeconds(2));
            cancellation.Cancel();
            await stream.CleaningUp.Task.WaitAsync(TimeSpan.FromSeconds(2));
            var submitted = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
            second = Task.Run(() =>
            {
                var call = host.CallAsync("save", new JsonObject(), CancellationToken.None);
                submitted.TrySetResult();
                return call;
            });
            await submitted.Task.WaitAsync(TimeSpan.FromSeconds(2));
            await Dispatcher.UIThread.InvokeAsync(() => { }, DispatcherPriority.Background);
            Assert.False(first.IsCompleted);
            Assert.False(second.IsCompleted);
        }
        finally
        {
            cancellation.Cancel();
            stream.ReleaseOpen.TrySetResult();
            stream.ReleaseCleanup.TrySetResult();
            try { await first.WaitAsync(TimeSpan.FromSeconds(5)); } catch (OperationCanceledException) { }
            if (second is not null) await second.WaitAsync(TimeSpan.FromSeconds(5));
        }
    }

    private static async Task UiThemeSwitchingUpdatesWindowVisualsWithoutExceptions()
    {
        await using var vm = new MainViewModel();
        var window = new MainWindow(vm);
        window.Show();
        try
        {
            Theming.ThemeManager.Instance.SetTheme("light", persist: false);
            Dispatcher.UIThread.RunJobs();
            Assert.True(Theming.ThemeManager.Instance.IsLight);

            Theming.ThemeManager.Instance.SetTheme("dark", persist: false);
            Dispatcher.UIThread.RunJobs();
            Assert.False(Theming.ThemeManager.Instance.IsLight);

            Theming.ThemeManager.Instance.SetTheme("system", persist: false);
            Dispatcher.UIThread.RunJobs();
            Assert.Equal("system", Theming.ThemeManager.Instance.Theme);
        }
        finally
        {
            Theming.ThemeManager.Instance.SetTheme("dark", persist: false);
            window.Close();
        }
    }

    private static async Task UiCommandCanStartStopRestartSwitchTabsAndDisconnectWhileStreaming()
    {
        var endpoints = new List<FakeSerialEndpoint>();
        await using var vm = new MainViewModel(_ =>
        {
            var endpoint = new FakeSerialEndpoint();
            endpoints.Add(endpoint);
            var t = new SerialTransport(endpoint);
            return (t, t);
        });
        var window = new MainWindow(vm);
        window.Show();
        try
        {
            vm.Ports.Add("COM_UI_STREAM_TEST");
            vm.SelectedPort = "COM_UI_STREAM_TEST";
            await vm.RunConnectForTestAsync();
            Assert.True(vm.IsConnected, vm.StatusMessage);
            var endpoint = endpoints[^1];
            var tabs = window.GetLogicalDescendants().OfType<TabControl>().First();
            // UI-bound notifications must never escape onto the serial reader thread.
            foreach (var model in new NotifyModel[] { vm.SignalChart, vm.Telemetry, vm.TouchKeys[0] })
                model.PropertyChanged += (_, _) => Assert.True(Dispatcher.UIThread.CheckAccess());

            for (var round = 0; round < 3; round++)
            {
                Assert.True(vm.StartStreamCommand.CanExecute(null));
                vm.StartStreamCommand.Execute(null); // Actual command path, not Task.Run or a direct callback.
                await Until(() => endpoint.IsStreaming);
                endpoint.InjectDebug(1, Frame(0, 1));
                await Until(() => vm.SignalChart.Count == 1);
                Assert.True(vm.TouchKeys[0].IsPressed);
                Assert.Equal((ushort)100, vm.Telemetry.AcceptedRateHz);
                tabs.SelectedItem = tabs.Items.OfType<TabItem>().Single(t => Equals(t.Header, Localizer.Instance["Chart.Tab"]));
                for (ushort i = 2; i <= 100; i++) endpoint.InjectDebug(i, Frame((uint)i * 10, 0));
                await Until(() => vm.SignalChart.Count == 100);
                // A dispatcher heartbeat must run while frames and chart updates are active.
                await Dispatcher.UIThread.InvokeAsync(() => Assert.True(vm.IsStreaming), DispatcherPriority.Input);
                tabs.SelectedItem = tabs.Items.OfType<TabItem>().Single(t => Equals(t.Header, Localizer.Instance["Tab.Calibration"]));
                vm.StopStreamCommand.Execute(null);
                await Until(() => vm.StartStreamCommand.CanExecute(null));
                Assert.False(endpoint.IsStreaming);
                Assert.Equal(TelemetryHealth.Idle, vm.Telemetry.Health);
                Assert.All(vm.TouchKeys, key => Assert.False(key.IsPressed));
                await vm.RunApplyForTestAsync();
                Assert.True(vm.IsConnected, vm.StatusMessage);
            }

            vm.StartStreamCommand.Execute(null);
            await Until(() => endpoint.IsStreaming);
            endpoint.InjectDebug(1, Frame(0, 1));
            await Until(() => vm.SignalChart.Count == 1);
            await vm.RunDisconnectForTestAsync().WaitAsync(TimeSpan.FromSeconds(3));
            Assert.False(vm.IsConnected);
            Assert.False(endpoint.IsStreaming);
            Assert.All(vm.TouchKeys, key => Assert.False(key.IsPressed));
            await vm.RunConnectForTestAsync();
            Assert.True(vm.IsConnected, vm.StatusMessage);
            vm.StartStreamCommand.Execute(null);
            await Until(() => endpoints[^1].IsStreaming);
            endpoints[^1].InjectDebug(1, Frame(0));
            await Until(() => vm.SignalChart.Count == 1);
            endpoints[^1].Disconnect(); // Unplug path, not just an explicit UI disconnect.
            await Until(() => !vm.IsConnected && !vm.IsStreaming);
            Assert.Equal(TelemetryHealth.Disconnected, vm.Telemetry.Health);
            Assert.True(vm.ConnectCommand.CanExecute(null));
            await vm.RunConnectForTestAsync();
            Assert.True(vm.IsConnected, vm.StatusMessage);
            await vm.RunDisconnectForTestAsync();
        }
        finally { window.Close(); }
    }

    private static async Task GuidedCaptureAndDiagnosticsRemainResponsiveAndCollapsedByDefault()
    {
        var endpoint = new FakeSerialEndpoint();
        await using var vm = new MainViewModel(_ => { var t = new SerialTransport(endpoint); return (t, t); });
        var window = new MainWindow(vm);
        window.Show();
        try
        {
            vm.Ports.Add("COM_UI_GUIDED_TEST");
            vm.SelectedPort = "COM_UI_GUIDED_TEST";
            await vm.RunConnectForTestAsync();
            var tabs = window.GetLogicalDescendants().OfType<TabControl>().First();
            tabs.SelectedItem = tabs.Items.OfType<TabItem>().Single(t => Equals(t.Header, Localizer.Instance["Tab.Calibration"]));
            Assert.False(window.FindControl<Expander>("CalibrationDiagnostics")!.IsExpanded);
            Assert.False(window.FindControl<Expander>("CalibrationAdvanced")!.IsExpanded);
            var autoCalibration = window.FindControl<Expander>("CalibrationBaseline")!;
            Assert.True(autoCalibration.IsExpanded);
            Assert.Same(autoCalibration, Assert.IsType<StackPanel>(autoCalibration.Parent).Children[1]);
            vm.StartGuidedCommand.Execute(null);
            await Until(() => endpoint.IsStreaming);
            for (ushort i = 1; i <= 10; i++) endpoint.InjectDebug(i, Frame((uint)i * 30));
            await Until(() => vm.SignalChart.Count == 10);
            window.FindControl<Expander>("CalibrationDiagnostics")!.IsExpanded = true;
            await Dispatcher.UIThread.InvokeAsync(() => Assert.True(vm.IsGuidedRunning), DispatcherPriority.Input);
            await vm.RunCancelGuidedForTestAsync().WaitAsync(TimeSpan.FromSeconds(3));
            Assert.False(vm.IsGuidedRunning);
            Assert.False(endpoint.IsStreaming);
            Assert.True(vm.StartStreamCommand.CanExecute(null));
        }
        finally { window.Close(); }
    }

    private static DebugFrame Frame(uint timestamp, ulong bits = 0) => new(timestamp, bits,
        Enumerable.Repeat((ushort)700, 48).ToArray(), Enumerable.Repeat((ushort)720, 48).ToArray(), [7, 7, 7, 7], 0);

    private static async Task Until(Func<bool> condition)
    {
        using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(3));
        while (!condition()) await Task.Delay(10, timeout.Token);
    }
}
