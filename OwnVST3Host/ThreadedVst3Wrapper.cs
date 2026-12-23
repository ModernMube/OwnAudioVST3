using System.Collections.Concurrent;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace OwnVST3Host;

#region Win32 helpers (plugin-thread message pump)

file static class Win32Pump
{
    [StructLayout(LayoutKind.Sequential)]
    internal struct MSG
    {
        public IntPtr hwnd;
        public uint   message;
        public IntPtr wParam;
        public IntPtr lParam;
        public uint   time;
        public int    ptX, ptY;
    }

    internal const uint QS_ALLINPUT = 0x04FF;
    internal const uint PM_REMOVE   = 0x0001;
    internal const uint WAIT_FAILED = 0xFFFFFFFF;

    [DllImport("user32.dll")]
    internal static extern uint MsgWaitForMultipleObjects(
        uint nCount, IntPtr[] pHandles, bool bWaitAll, uint dwMilliseconds, uint dwWakeMask);

    [DllImport("user32.dll")]
    internal static extern bool PeekMessage(out MSG lpMsg, IntPtr hWnd, uint wMsgFilterMin, uint wMsgFilterMax, uint wRemoveMsg);

    [DllImport("user32.dll")]
    internal static extern bool TranslateMessage(ref MSG lpMsg);

    [DllImport("user32.dll")]
    internal static extern IntPtr DispatchMessage(ref MSG lpmsg);

    // Clipboard, drag & drop, ActiveX: JUCE plugins need all of OLE, CoInitialize is not enough
    [DllImport("ole32.dll")]
    internal static extern int OleInitialize(IntPtr pvReserved);

    [DllImport("ole32.dll")]
    internal static extern void OleUninitialize();
}

#endregion

/// <summary>
/// Thread-safe async façade over OwnVst3Wrapper.
///
/// Threading model:
///   Plugin thread  – dedicated Thread that runs all native VST operations (load, init,
///                    parameter reads, etc.). UI code posts commands here via PostCommand.
///   Audio thread   – ProcessAudio() is called directly by the audio engine.
///   UI thread      – calls the async public methods; SetParameter/SetTempo/SetTransportState
///                    hand straight to the native host, which applies them on the next block.
///   Editor thread  – CreateEditor / CloseEditor MUST still be called on the caller (UI) thread
///                    as required by VST3 + macOS Cocoa. Use InnerWrapper for those via
///                    VstEditorController.
///
/// State machine (VstPluginState):
///   NotLoaded → Loaded    : LoadPluginAsync succeeds
///   NotLoaded → Error     : LoadPluginAsync fails
///   Loaded    → Ready     : InitializeAsync succeeds
///   Loaded    → Error     : InitializeAsync fails
///   Ready     ↔ Processing: ProcessAudio entry/exit (audio thread only)
///   Any       → NotLoaded : Dispose
///
/// After Dispose the audio, MIDI, parameter and transport calls do nothing and return false,
/// so an audio thread that has not heard of it yet is fine.
/// </summary>
public sealed class ThreadedVst3Wrapper : IDisposable, IAsyncDisposable
{
    private readonly OwnVst3Wrapper _inner;
    private readonly Thread _pluginThread;
    private readonly ConcurrentQueue<Action> _cmdQueue = new();
    private readonly AutoResetEvent _cmdReady = new(false);

    private volatile bool _disposed;
    private volatile bool _threadDone;
    private int _disposing;
    private int _handedOver;

    private int _state = (int)VstPluginState.NotLoaded;

    private readonly HostEvent[] _eventScratch = new HostEvent[64];
    private EventHandler<HostEvent>? _pluginEvent;

    #region Public state API – safe to read from any thread, zero allocation.

    public VstPluginState State => (VstPluginState)Volatile.Read(ref _state);
    public bool IsReady
    {
        get
        {
            var s = State;
            return s == VstPluginState.Ready || s == VstPluginState.Processing;
        }
    }

    /// <summary>
    /// Exposes the inner low-level wrapper. Required by VstEditorController because
    /// CreateEditor and CloseEditor must run on the caller (UI) thread.
    /// Do NOT call any blocking operations on this from the UI thread; use the async
    /// methods on ThreadedVst3Wrapper instead.
    /// </summary>
    public OwnVst3Wrapper InnerWrapper => _inner;

    /// <summary>
    /// Handle of the loaded native library. Exposed so that callers
    /// (e.g. ThreadedVst3Wrapper) can resolve additional exports from the same
    /// DLL via NativeLibrary.TryGetExport without loading the DLL a second time.
    /// </summary>
    public IntPtr LibraryHandle => _inner.LibraryHandle;

    /// <summary>
    /// Opaque native plugin instance handle. Exposed so a native audio host (for example the
    /// Rust effect chain in OwnAudioSharp) can forward audio directly to the plugin's
    /// <c>VST3Plugin_ProcessAudio</c> entry point. Valid until this wrapper is disposed.
    /// </summary>
    public IntPtr PluginHandle => _inner.PluginHandle;

    public ThreadedVst3Wrapper(string? dllPath = null)
    {
        _inner = dllPath != null ? new OwnVst3Wrapper(dllPath) : new OwnVst3Wrapper();
        _inner.QuietAfterDispose = true;

        _pluginThread = new Thread(PluginThreadProc)
        {
            Name = "VST Plugin Thread",
            IsBackground = true,
            Priority = ThreadPriority.Normal
        };
        if (OperatingSystem.IsWindows())
            _pluginThread.SetApartmentState(ApartmentState.STA);

        _pluginThread.Start();
    }

    #endregion

    #region Async plugin operations – all execute on the dedicated plugin thread.

    public Task<bool> LoadPluginAsync(string pluginPath) =>
        PostCommand(() =>
        {
            bool ok = _inner.LoadPlugin(pluginPath);
            _setState(ok ? VstPluginState.Loaded : VstPluginState.Error);
            return ok;
        });

    public Task<bool> LoadPluginAsync(PluginDescriptor plugin) =>
        LoadPluginAsync(plugin.Identifier);

    /// <summary>For bundles holding several plugins; subIndex 0 equals LoadPluginAsync.</summary>
    public Task<bool> LoadPluginAtAsync(string pluginPath, int subIndex) =>
        PostCommand(() =>
        {
            bool ok = _inner.LoadPluginAt(pluginPath, subIndex);
            _setState(ok ? VstPluginState.Loaded : VstPluginState.Error);
            return ok;
        });

    public Task<PluginFormat?> GetFormatAsync() =>
        PostCommand(() => _inner.Format);

    public Task<string?> GetIdentifierAsync() =>
        PostCommand(() => _inner.Identifier);

    public Task<bool> InitializeAsync(double sampleRate, int maxBlockSize) =>
        PostCommand(() =>
        {
            bool ok = _inner.Initialize(sampleRate, maxBlockSize);
            _setState(ok ? VstPluginState.Ready : VstPluginState.Error);
            return ok;
        });

    public Task<bool> HasEditorAsync() =>
        PostCommand(() => _inner.HasEditor);

    public Task<EditorSize?> GetEditorSizeAsync() =>
        PostCommand(() => _inner.GetEditorSize());

    public Task<int> GetParameterCountAsync() =>
        PostCommand(() => _inner.GetParameterCount());

    public Task<List<VST3Parameter>> GetAllParametersAsync() =>
        PostCommand(() => _inner.GetAllParameters());

    public Task<VST3Parameter> GetParameterAtAsync(int index) =>
        PostCommand(() => _inner.GetParameterAt(index));

    public Task<double> GetParameterAsync(int paramId) =>
        PostCommand(() => _inner.GetParameter(paramId));

    public Task<string> GetNameAsync() =>
        PostCommand(() => _inner.Name);

    public Task<string> GetVendorAsync() =>
        PostCommand(() => _inner.Vendor);

    public Task<string?> GetVersionAsync() =>
        PostCommand(() => _inner.Version);

    public Task<bool> GetIsInstrumentAsync() =>
        PostCommand(() => _inner.IsInstrument);

    public Task<bool> GetIsEffectAsync() =>
        PostCommand(() => _inner.IsEffect);

    public Task<bool> GetIsMidiOnlyAsync() =>
        PostCommand(() => _inner.IsMidiOnly);

    public Task<string> GetPluginInfoAsync() =>
        PostCommand(() => _inner.PluginInfo);

    #endregion

    /// <summary>
    /// Sets a parameter value, any thread. The plugin gets it with its next block, however many
    /// were set in the meantime; the last value wins.
    /// </summary>
    public void SetParameter(int paramId, double value) => _inner.SetParameter(paramId, value);

    /// <summary>
    /// Sets a parameter value synchronously on the dedicated plugin thread.
    /// Unlike SetParameter, this call executes on the same thread used for plugin initialization and GetAllParametersAsync,
    /// ensuring that the native controller state is updated immediately and is visible
    /// to subsequent GetParameterAt reads without requiring a processAudio cycle.
    /// Use this for non-realtime operations such as project state restoration.
    /// </summary>
    public Task<bool> SetParameterAsync(int paramId, double value) =>
        PostCommand(() => _inner.SetParameter(paramId, value));

    public Task<byte[]?> GetStateAsync() =>
        PostCommand(() => _inner.GetState());

    public Task<bool> SetStateAsync(byte[] data) =>
        PostCommand(() => _inner.SetState(data));

    /// <summary>
    /// Playback tempo in BPM. Native atomic, lands on the next block.
    /// </summary>
    public void SetTempo(double bpm) => _inner.SetTempo(bpm);

    /// <summary>
    /// Transport play/stop flag.
    /// </summary>
    public void SetTransportState(bool isPlaying) => _inner.SetTransportState(isPlaying);

    /// <summary>
    /// Rewinds the native transport sample counter.
    /// </summary>
    public void ResetTransportPosition() => _inner.ResetTransportPosition();

    /// <summary>
    /// Enables or disables plugin bypass — an atomic flag the audio thread reads.
    /// </summary>
    public void SetBypass(bool bypassed) => _inner.SetBypass(bypassed);

    #region Audio-thread direct calls (zero-overhead after first block).

    /// <summary>
    /// Processes audio. Call directly from the audio thread.
    ///
    /// Thread safety:
    ///   • Atomically transitions Ready → Processing before touching any native state,
    ///     and restores Ready on exit. Concurrent Dispose() is safe: the plugin is only
    ///     destroyed after the block that is under way.
    ///   • Returns false immediately if the plugin is not in Ready state (e.g. not
    ///     yet initialized, error, or already disposed).
    /// </summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public bool ProcessAudio(float[][] inputs, float[][] outputs, int numChannels, int numSamples)
    {
        if (Interlocked.CompareExchange(ref _state, (int)VstPluginState.Processing, (int)VstPluginState.Ready)
            != (int)VstPluginState.Ready)
            return false;

        try
        {
            return _inner.ProcessAudio(inputs, outputs, numChannels, numSamples);
        }
        finally
        {
            Interlocked.CompareExchange(ref _state, (int)VstPluginState.Ready, (int)VstPluginState.Processing);
        }
    }

    /// <summary>
    /// Sends a MIDI event from the audio thread.
    /// </summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public bool SendMidiEvent(byte status, byte data1, byte data2) =>
        _inner.SendMidiEvent(status, data1, data2);

    /// <summary>
    /// Processes MIDI events from the audio thread.
    /// </summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public bool ProcessMidi(MidiEvent[] events) => _inner.ProcessMidi(events);

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public bool ProcessMidi(ReadOnlySpan<MidiEvent> events) => _inner.ProcessMidi(events);

    /// <summary>Automation point inside the next block, see <see cref="OwnVst3Wrapper.SetParameterAt"/>.</summary>
    public bool SetParameterAt(int index, double value, int sampleOffset) =>
        _inner.SetParameterAt(index, value, sampleOffset);

    /// <summary>The plugin's own notes, right after ProcessAudio on the same thread.</summary>
    public int ReadMidiOutput(Span<MidiEvent> events) => _inner.ReadMidiOutput(events);

    /// <summary>
    /// Processing latency in samples right now. Changes at runtime with some plugins, PluginEvent tells when.
    /// </summary>
    public int LatencySamples => _inner.LatencySamples;

    #endregion

    #region Events from the plugin

    /// <summary>
    /// Edits in the plugin's own window, latency and parameter list changes, unsaved state, editor closed.
    /// Comes on a background thread, about 30 times a second at most, and costs nothing without a subscriber.
    /// </summary>
    public event EventHandler<HostEvent> PluginEvent
    {
        add
        {
            lock (_eventScratch)
            {
                bool _first = _pluginEvent == null;
                _pluginEvent += value;
                if (!_first || _disposed) return;

                _inner.PollEvents(Span<HostEvent>.Empty);
                HostEventPump.Add(this);
            }
        }
        remove
        {
            lock (_eventScratch)
            {
                if (_pluginEvent == null) return;
                _pluginEvent -= value;
                if (_pluginEvent == null) HostEventPump.Remove(this);
            }
        }
    }

    internal void PumpEvents()
    {
        int n;
        do
        {
            n = _inner.PollEvents(_eventScratch);
            for (int i = 0; i < n; i++)
            {
                try { _pluginEvent?.Invoke(this, _eventScratch[i]); }
                catch (Exception ex) { Console.WriteLine($"[ThreadedVst3Wrapper] PluginEvent handler: {ex.Message}"); }
            }
        } while (n == _eventScratch.Length);
    }

    #endregion

    #region Editor / idle these must stay on the caller thread (see VstEditorController).

    /// <summary>
    /// Not needed with a UI loop around, see <see cref="OwnVst3Wrapper.ProcessIdle"/>.
    /// A macOS console app sends it through RunOnPluginThreadAsync.
    /// </summary>
    public void ProcessIdle() => _inner.ProcessIdle();

    /// <summary>
    /// Returns true if the plugin editor is open
    /// </summary>
    public bool IsEditorOpen => _inner.IsEditorOpen;

    /// <summary>Editor inside an app-owned UIView / NSView, see <see cref="OwnVst3Wrapper.AttachEditorToView"/>. UI thread.</summary>
    public bool AttachEditorToView(IntPtr view) => _inner.AttachEditorToView(view);

    public void DetachEditor() => _inner.DetachEditor();

    #endregion

    #region Internal

    private void PluginThreadProc()
    {
        if (OperatingSystem.IsWindows())
            PluginThreadProcWindows();
        else
            PluginThreadProcGeneric();

        _finish();
    }

    // Dispose and the plugin thread both come by here, whoever is last takes the plugin down
    private void _finish()
    {
        if (Interlocked.Exchange(ref _handedOver, 1) == 0) return;

        _inner.Dispose();
        _cmdReady.Dispose();
        Interlocked.Exchange(ref _state, (int)VstPluginState.NotLoaded);
    }

    private void _setState(VstPluginState state)
    {
        if (!_disposed) Interlocked.Exchange(ref _state, (int)state);
        if (_disposed) Interlocked.Exchange(ref _state, (int)VstPluginState.NotLoaded);
    }

    private void PluginThreadProcWindows()
    {
        Win32Pump.OleInitialize(IntPtr.Zero);
        try
        {
            // Force Win32 to create a message queue for this thread before anything else.
            Win32Pump.PeekMessage(out Win32Pump.MSG _, IntPtr.Zero, 0, 0, 0);

            var handles = new IntPtr[] { _cmdReady.SafeWaitHandle.DangerousGetHandle() };

            while (!_disposed)
            {
                uint r = Win32Pump.MsgWaitForMultipleObjects(1, handles, false, uint.MaxValue, Win32Pump.QS_ALLINPUT);

                if (r == Win32Pump.WAIT_FAILED)
                    break;

                DrainCommandQueue();

                if (_disposed) break;

                while (Win32Pump.PeekMessage(out Win32Pump.MSG msg, IntPtr.Zero, 0, 0, Win32Pump.PM_REMOVE))
                {
                    Win32Pump.TranslateMessage(ref msg);
                    Win32Pump.DispatchMessage(ref msg);
                }
            }

            _threadDone = true;
            DrainCommandQueue();
        }
        finally
        {
            Win32Pump.OleUninitialize();
        }
    }

    private void PluginThreadProcGeneric()
    {
        while (!_disposed)
        {
            _cmdReady.WaitOne();
            DrainCommandQueue();
        }
        _threadDone = true;
        DrainCommandQueue();
    }

    private void DrainCommandQueue()
    {
        while (_cmdQueue.TryDequeue(out var cmd))
        {
            try { cmd(); }
            catch { }
        }
    }

    private Task<T> PostCommand<T>(Func<T> operation)
    {
        ObjectDisposedException.ThrowIf(_disposed, nameof(ThreadedVst3Wrapper));
        var tcs = new TaskCompletionSource<T>(TaskCreationOptions.RunContinuationsAsynchronously);
        _cmdQueue.Enqueue(() =>
        {
            try
            {
                ObjectDisposedException.ThrowIf(_disposed, nameof(ThreadedVst3Wrapper));
                tcs.SetResult(operation());
            }
            catch (Exception ex) { tcs.SetException(ex); }
        });

        //Nobody left to run it, but whoever awaits it still gets an answer
        if (_threadDone) DrainCommandQueue();
        else try { _cmdReady.Set(); } catch (ObjectDisposedException) { DrainCommandQueue(); }
        return tcs.Task;
    }

    /// <summary>
    /// Executes an arbitrary action synchronously on the dedicated plugin thread.
    /// This is used to ensure UI creation (CreateEditor) runs on the same thread as LoadPlugin.
    /// </summary>
    public Task RunOnPluginThreadAsync(Action action) =>
        PostCommand(() => { action(); return true; });

    #endregion

    /// <summary>
    /// Waits for the block and the command under way, then destroys the plugin. Commands still queued fail
    /// with ObjectDisposedException. A plugin that takes longer than 2 s is taken down by its own thread later on.
    /// </summary>
    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposing, 1) != 0) return;

        _disposed = true;
        lock (_eventScratch) { if (_pluginEvent != null) HostEventPump.Remove(this); }
        Interlocked.Exchange(ref _state, (int)VstPluginState.NotLoaded);

        _cmdReady.Set(); // wake the plugin thread so it can observe _disposed = true
        if (Thread.CurrentThread != _pluginThread) _pluginThread.Join(2000);

        _finish();
        GC.SuppressFinalize(this);
    }

    /// <summary>Dispose off the calling thread, so a UI thread stays free for the plugin's teardown.</summary>
    public ValueTask DisposeAsync() => new ValueTask(Task.Run(Dispose));
}
