# OwnVST3Host — Developer Guide

A thread-safe, cross-platform C# library for hosting VST3 plugins (Windows, macOS, Linux) — plus AudioUnits on macOS and iOS, AUv3 extensions included. Designed to integrate cleanly into audio applications where the UI thread, the audio thread, and the plugin's native runtime must never interfere with each other.

---

## Table of Contents

1. [Architecture Overview](#architecture-overview)
2. [Threading Model](#threading-model)
3. [Plugin State Machine](#plugin-state-machine)
4. [Quick Start](#quick-start)
5. [Loading and Initializing a Plugin](#loading-and-initializing-a-plugin)
6. [Audio Processing](#audio-processing)
7. [Parameter Control](#parameter-control)
8. [Transport and Tempo](#transport-and-tempo)
9. [MIDI](#midi)
10. [Plugin Events](#plugin-events)
11. [Plugin Editor UI](#plugin-editor-ui)
12. [Plugin Discovery](#plugin-discovery)
13. [Platform Support](#platform-support)
14. [API Reference](#api-reference)
15. [Best Practices](#best-practices)
16. [Common Pitfalls](#common-pitfalls)

---

## Architecture Overview

The library exposes two layers:

| Class | Role |
|---|---|
| `ThreadedVst3Wrapper` | **Primary API.** Thread-safe façade. All native VST3 operations run on a dedicated plugin thread. Audio callbacks run directly on the audio thread without marshalling. |
| `VstEditorController` | Manages the native OS window and the plugin's visual editor. Editor lifecycle (open/close) must stay on the UI thread. |
| `OwnVst3Wrapper` | Low-level native wrapper. Used internally. Exposes platform detection and plugin discovery as static helpers. Do not call from multiple threads directly. |

```
┌──────────────┐    async/await     ┌─────────────────────┐    native calls    ┌─────────────────┐
│   UI Thread  │ ────────────────▶  │ ThreadedVst3Wrapper │ ────────────────▶  │  Plugin Thread  │
│              │                    │                     │                    │ (LoadPlugin,    │
│ OpenEditor() │ ─── UI thread ───▶ │  VstEditorController│                    │  Initialize,    │
└──────────────┘                    └─────────────────────┘                    │  GetParameter…) │
                                             │                                 └─────────────────┘
┌──────────────┐   ProcessAudio()            │  lock-free
│ Audio Thread │ ──── direct ──────────────▶ │  (SetParameter,
│              │                             │   SetTempo…)
└──────────────┘                             ▼
                                    ┌─────────────────┐
                                    │   Audio Thread  │
                                    │  (ApplyChanges, │
                                    │   ProcessAudio) │
                                    └─────────────────┘
```

---

## Threading Model

This is the most important concept to understand before integrating the library.

### Four threads, four rules

| Thread | Responsibility | What you call here |
|---|---|---|
| **Plugin thread** | All native VST3 operations except audio | `LoadPluginAsync`, `InitializeAsync`, `GetNameAsync`, `GetParameterAsync`, … |
| **Audio thread** | Real-time audio and MIDI processing | `ProcessAudio`, `SendMidiEvent`, `ProcessMidi` |
| **UI thread** | Editor window lifecycle (VST3 + OS requirement) | `OpenEditorAsync`, `CloseEditor` |
| **Any thread** | Lock-free state changes and state queries | `SetParameter`, `SetTempo`, `SetTransportState`, `State`, `IsReady`, `LatencySamples` |

### Key rule

> **Never call `ProcessAudio` from the UI or plugin thread. Never call `LoadPluginAsync` or `InitializeAsync` from the audio thread.**

The library enforces this through the state machine — `ProcessAudio` only executes when the plugin is in the `Ready` state, and it atomically transitions to `Processing` for the duration of each callback.

---

## Plugin State Machine

`ThreadedVst3Wrapper.State` is safe to read from **any thread** at any time. It uses `Volatile.Read` / `Interlocked` internally — no locks required.

```
NotLoaded ──▶ Loaded ──▶ Ready ◀──▶ Processing
    │             │          │
    └─────────────┴──────────┴──▶ Error
    ▲
  Dispose()
```

| State | Meaning |
|---|---|
| `NotLoaded` | No plugin loaded. Initial state and state after `Dispose()`. |
| `Loaded` | `LoadPluginAsync` succeeded. Plugin factory created, not yet initialized for audio. |
| `Ready` | `InitializeAsync` succeeded. Plugin is ready to process audio. |
| `Processing` | `ProcessAudio` is currently executing on the audio thread. |
| `Error` | `LoadPluginAsync` or `InitializeAsync` returned `false`. Create a new instance to retry. |

```csharp
// Reading state from any thread — safe and allocation-free
VstPluginState state = plugin.State;

// Convenience shortcut: Ready || Processing
bool canProcess = plugin.IsReady;

// React to state changes in the UI
if (plugin.State == VstPluginState.Error)
{
    ShowError("Plugin failed to initialize.");
    return;
}
```

---

## Quick Start

```csharp
using OwnVST3Host;
using OwnVST3Host.NativeWindow;

// 1. Create the wrapper — starts the plugin thread immediately.
await using var plugin = new ThreadedVst3Wrapper();

// 2. Load and initialize — runs on the plugin thread, does not block the UI.
bool loaded = await plugin.LoadPluginAsync("/Library/Audio/Plug-Ins/VST3/MyPlugin.vst3");
if (!loaded) return;

bool initialized = await plugin.InitializeAsync(sampleRate: 44100, maxBlockSize: 512);
if (!initialized) return;

// 3. Query info — all async, all on plugin thread.
string name    = await plugin.GetNameAsync();
string vendor  = await plugin.GetVendorAsync();
bool isEffect  = await plugin.GetIsEffectAsync();

Console.WriteLine($"{name} by {vendor} — {(isEffect ? "Effect" : "Instrument")}");

// 4. Hand off to the audio engine. From here on, the audio thread calls ProcessAudio().
audioEngine.Start(plugin);
```

---

## Loading and Initializing a Plugin

### Basic load sequence

```csharp
var plugin = new ThreadedVst3Wrapper();

// LoadPlugin runs on the plugin thread. Await it — the UI thread is never blocked.
bool loaded = await plugin.LoadPluginAsync(pluginPath);

if (!loaded || plugin.State == VstPluginState.Error)
{
    Console.WriteLine("Failed to load plugin.");
    plugin.Dispose();
    return;
}

// State is now Loaded. Initialize the audio engine.
bool ready = await plugin.InitializeAsync(sampleRate: 48000, maxBlockSize: 256);

if (!ready || plugin.State != VstPluginState.Ready)
{
    Console.WriteLine("Failed to initialize plugin.");
    plugin.Dispose();
    return;
}

// Safe to hand off to the audio thread.
```

### Loading a specific native library

If you need to load from a custom path:

```csharp
string nativePath = "/opt/myapp/runtimes/osx-arm64/native/libownvst3.dylib";
var plugin = new ThreadedVst3Wrapper(nativePath);
```

### Re-loading a different plugin

`ThreadedVst3Wrapper` is single-use: one instance = one plugin. To load a different plugin, dispose and create a new instance.

```csharp
// Wrong — LoadPlugin on an already-loaded wrapper is not defined behavior.
// Correct:
await currentPlugin.DisposeAsync(); // or Dispose()
currentPlugin = new ThreadedVst3Wrapper();
await currentPlugin.LoadPluginAsync(newPluginPath);
```

---

## Audio Processing

`ProcessAudio` is the only method called directly from the **audio thread**. It neither allocates nor takes a lock.

### Calling from the audio thread

```csharp
// In your audio engine callback — this runs on the audio thread.
void AudioCallback(float[][] inputs, float[][] outputs, int numSamples)
{
    // Guard: plugin might not be ready yet (loading in background).
    if (!plugin.IsReady)
    {
        // Pass-through silence
        foreach (var ch in outputs) Array.Clear(ch, 0, numSamples);
        return;
    }

    // ProcessAudio:
    //   1. Atomically transitions Ready → Processing.
    //   2. Hands the plugin the parameters, tempo and MIDI set since the last block.
    //   3. Runs the plugin, with denormals flushed to zero.
    //   4. Transitions back to Ready.
    bool success = plugin.ProcessAudio(inputs, outputs, numChannels: 2, numSamples);

    if (!success)
    {
        // Plugin reported an error or was in wrong state.
        foreach (var ch in outputs) Array.Clear(ch, 0, numSamples);
    }
}
```

### What happens inside ProcessAudio

```
Audio thread enters ProcessAudio()
    │
    ├─ CAS: Ready → Processing     → return false if not Ready (or disposed)
    ├─ Enter the call gate         → Dispose / InitializeAsync wait for this block
    ├─ Collect parameters and MIDI → sorted by sample offset
    ├─ Native plugin call          → no allocation, no lock, denormals flushed
    ├─ Check the output            → a block with NaN or infinity is muted
    └─ CAS: Processing → Ready
```

One or two channels go to the plugin without a copy. A block that arrives while the plugin is being
re-initialised or restarted returns `false`; clear the output then, as above.

### Handling channel counts

The plugin declares its own channel layout after `Initialize`. The wrapper clamps the call to it and passes any extra channels through unchanged:

```csharp
// If your audio engine uses 8 channels but the plugin only handles stereo,
// channels 0-1 go through the plugin and channels 2-7 are passed through.
plugin.ProcessAudio(inputs, outputs, numChannels: 8, numSamples: 512);
```

A mono plugin on a stereo track gets (L+R)/2 and its output goes to both sides.

### Latency

`LatencySamples` can be read on any thread. Some plugins change it while running (a look-ahead switch, an oversampling menu), so subscribe to `PluginEvent` and realign your tracks on `HostEventType.LatencyChanged`. The restart the VST3 standard asks for costs a short gap in that plugin's output.

---

## Parameter Control

### Reading parameters (plugin thread)

Parameter reads must go through the plugin thread because they call native code:

```csharp
// Get the full parameter list once after loading.
List<VST3Parameter> parameters = await plugin.GetAllParametersAsync();

foreach (var p in parameters)
{
    Console.WriteLine($"[{p.Id}] {p.Name}: {p.CurrentValue:F3} (range {p.MinValue}–{p.MaxValue})");
}

// Read a single parameter value.
double gain = await plugin.GetParameterAsync(paramId: 0);
```

### Setting parameters (any thread, lock-free)

`SetParameter` leaves the value for the audio thread, which hands it to the plugin with the next block (~11 ms at 44100/512).

```csharp
// Safe to call from the UI thread, a timer callback, or anywhere else.
// Returns immediately — does not wait for the audio thread.
plugin.SetParameter(paramId: 0, value: 0.75);
plugin.SetParameter(paramId: 1, value: 0.5);
```

There is one slot per parameter, so nothing overflows: set thousands while the engine stands still and each arrives with its last value. `GetStateAsync` includes changes no block has picked up yet, and `SetStateAsync` discards them.

### Automating parameters sample-accurately

`SetParameterAt` places points inside the next block. The offset counts from its first sample; several points of one parameter make up a ramp for plugins that support it.

```csharp
void AudioCallback(float[][] inputs, float[][] outputs, int numSamples)
{
    foreach (var point in automation.PointsIn(position, numSamples))
        plugin.SetParameterAt(gainParamId, point.Value, point.SampleOffset);

    plugin.ProcessAudio(inputs, outputs, 2, numSamples);
}
```

It returns `false` when 1024 points are waiting already, or with a native library older than 2.2.

---

## Transport and Tempo

These are atomic values too: set them from any thread, the next block uses them. The musical position adds up block by block, so a tempo change does not make it jump.

```csharp
// Set BPM (forwarded to the plugin via ProcessContext on every block).
plugin.SetTempo(bpm: 120.0);

// Start / stop transport.
plugin.SetTransportState(isPlaying: true);
plugin.SetTransportState(isPlaying: false);

// Reset playhead to zero (e.g. on Stop).
plugin.ResetTransportPosition();
```

Typical transport integration with a play/stop UI:

```csharp
playButton.Click += (_, _) =>
{
    plugin.SetTransportState(true);
    plugin.SetTempo(currentBpm);
};

stopButton.Click += (_, _) =>
{
    plugin.SetTransportState(false);
    plugin.ResetTransportPosition();
};
```

---

## MIDI

Send MIDI from the audio thread right before `ProcessAudio`, and it sounds in that very block. Other threads may send too, for example a MIDI input callback: their events land in the next block, and events from all sources are sorted by `SampleOffset`.

```csharp
// In your audio callback:

// Note On — Middle C, velocity 100
plugin.SendMidiEvent(status: 0x90, data1: 60, data2: 100);

// Note Off
plugin.SendMidiEvent(status: 0x80, data1: 60, data2: 0);

// Control Change — Sustain pedal on
plugin.SendMidiEvent(status: 0xB0, data1: 64, data2: 127);

// Program Change — bank 0, patch 5
plugin.SendMidiEvent(status: 0xC0, data1: 5, data2: 0);
```

### Sending multiple events in one block

```csharp
var events = new MidiEvent[]
{
    new() { Status = 0x90, Data1 = 60, Data2 = 80, SampleOffset = 0   },
    new() { Status = 0x90, Data1 = 64, Data2 = 80, SampleOffset = 128 },
    new() { Status = 0x90, Data1 = 67, Data2 = 80, SampleOffset = 256 },
};

plugin.ProcessMidi(events);
```

`SampleOffset` places each event at a precise sample position within the current block, enabling sample-accurate MIDI scheduling.

`ProcessMidi` returns `false` when not every event fitted into the queue.

### MIDI output

`ReadMidiOutput` returns what the plugin itself played during the last block. Call it on the audio thread right after `ProcessAudio`; the next block discards what was not read.

```csharp
private readonly MidiEvent[] _played = new MidiEvent[256];

void AudioCallback(float[][] inputs, float[][] outputs, int numSamples)
{
    arpeggiator.ProcessAudio(inputs, outputs, 2, numSamples);

    int count = arpeggiator.ReadMidiOutput(_played);
    synth.ProcessMidi(_played.AsSpan(0, count));   // SampleOffset stays valid within the block
    synth.ProcessAudio(inputs, outputs, 2, numSamples);
}
```

### MIDI-only plugins

Some plugins (arpeggiators, chord generators, MIDI effects) accept MIDI but produce no audio output; `GetIsMidiOnlyAsync()` tells. They still work block by block, so keep calling `ProcessAudio` and read their notes with `ReadMidiOutput`. Your audio buffers pass through unchanged.

---

## Plugin Events

`PluginEvent` reports what happens on the plugin's side:

```csharp
plugin.PluginEvent += (_, e) =>
{
    switch (e.Type)
    {
        case HostEventType.GestureBegin:      automation.Touch(e.ParameterIndex); break;
        case HostEventType.ParameterEdited:   automation.Write(e.ParameterIndex, e.Value); break;
        case HostEventType.GestureEnd:        automation.Release(e.ParameterIndex); break;
        case HostEventType.LatencyChanged:    RealignTracks(plugin.LatencySamples); break;
        case HostEventType.ParametersChanged: ReloadParameterList(); break;
        case HostEventType.StateDirty:        project.MarkUnsaved(); break;
    }
};
```

| Type | Meaning |
|---|---|
| `GestureBegin`, `GestureEnd` | The user grabbed or released a control in the plugin's window. |
| `ParameterEdited` | The user moved it; `Value` is the new value. Values you set yourself are not reported. |
| `LatencyChanged` | `Value` is the new latency in samples. |
| `BusesChanged` | The channel layout may be different. |
| `ParametersChanged` | Names, count or values changed, read the list again. |
| `StateDirty` | Something worth saving changed that is not a parameter. |
| `EditorClosed` | The user closed the editor window. |

The handler runs on a background thread, at most about 30 times a second; go to your UI thread before touching controls. Without a subscriber nothing runs. If you prefer to poll, `OwnVst3Wrapper.PollEvents(Span<HostEvent>)` does the same without the timer.

---

## Plugin Editor UI

The editor must be opened and closed on the **UI thread**. This is a hard requirement imposed by VST3 and enforced by macOS (Cocoa) and Windows (STA COM).

### Opening the editor (async, preferred)

```csharp
// Runs entirely on the UI thread.
// GetEditorSize() is fetched asynchronously on the plugin thread;
// the native window is created and CreateEditor() is called on the UI thread.
var editorController = new VstEditorController(plugin);
await editorController.OpenEditorAsync("My Plugin");
```

### Opening the editor (synchronous, for non-async contexts)

```csharp
var editorController = new VstEditorController(plugin);
editorController.OpenEditor("My Plugin");
```

### Closing the editor

```csharp
if (editorController.IsOpen)
    editorController.CloseEditor();
```

### Full editor lifecycle example (Avalonia)

```csharp
private VstEditorController? _editor;

private async void OnOpenEditorClick(object? sender, RoutedEventArgs e)
{
    if (_editor?.IsOpen == true)
    {
        _editor.CloseEditor();
        openButton.Content = "Open Editor";
        return;
    }

    if (_editor == null)
        _editor = new VstEditorController(_plugin);

    string name = await _plugin.GetNameAsync();
    await _editor.OpenEditorAsync(name);

    openButton.Content = "Close Editor";
}

protected override void OnClosed(EventArgs e)
{
    _editor?.CloseEditor();
    _editor?.Dispose();
    _plugin?.Dispose();
    base.OnClosed(e);
}
```

### How the editor thread model works

```
Your UI Thread             Plugin Thread             Native UI thread (Win/Linux) / Main thread (macOS)
    │                           │                              │
    ├─ await GetEditorSizeAsync()─▶ GetEditorSize()            │
    │◀──────────────── size ────────┤                          │
    ├─ CreateEditor(IntPtr.Zero) ──────────────────────────────▶ createView → window → attached → show
    │                                                          │  (owns the window, the IPlugView and
    │                                                          │   the plugin's idle / run loop)
    └─ CloseEditor() ──────────────────────────────────────────▶ removed → window destroyed
```

The native library creates and owns the editor window on every platform. On Windows and Linux
that happens on a native thread with its own message / X11 event loop (STA, per-monitor DPI on
Windows; `Linux::IRunLoop` for the plugin on Linux); on macOS on the main thread, which is never
made to wait for another thread. Closing the window with its title-bar button is noticed by the
native side: `IsEditorOpen` and `VstEditorController.IsOpen` turn false on their own.

### Programs without a UI loop (macOS)

The native library has its own idle timer wherever a UI loop runs, and `ProcessIdle()` does nothing
there. A macOS console app or service has no main run loop, so restart requests and events wait until
you drive them, about 30 times a second on the plugin thread:

```csharp
await plugin.RunOnPluginThreadAsync(plugin.ProcessIdle);
```

### Embedding the editor in your own view (iOS, macOS)

iOS has no top-level editor windows, so `CreateEditor` / `OpenEditorAsync` return false there.
Hand the plugin a view you own instead — a `UIView` on iOS (for example the one behind an Avalonia
`NativeControlHost`), an `NSView` on macOS — on the UI thread:

```csharp
if (await plugin.HasEditorAsync())
    plugin.AttachEditorToView(myView.Handle);   // fills the view a moment later

// ...
plugin.DetachEditor();
```

The plugin hands its view over asynchronously: `AttachEditorToView` returns as soon as the request
is made, `IsEditorOpen` and `GetEditorSize()` follow once the view is in. AudioUnits only; for a
VST3 the call returns false. Apple's built-in units have no view on iOS, `HasEditor` is false for
them.

---

## Plugin Discovery

```csharp
// List all standard VST3 directories for the current OS.
string[] dirs = OwnVst3Wrapper.GetDefaultVst3Directories();

// Scan and return all found .vst3 bundles.
List<string> plugins = OwnVst3Wrapper.FindVst3Plugins();

// Scan specific directories only.
List<string> plugins = OwnVst3Wrapper.FindVst3Plugins(
    new[] { "/usr/lib/vst3", "~/.vst3" });

// Human-readable diagnostic output (useful for debugging).
Console.WriteLine(OwnVst3Wrapper.GetVst3DirectoriesInfo());
// Output:
//   Platform: osx-arm64
//   VST3 Plugin Directories:
//     [OK] /Library/Audio/Plug-Ins/VST3
//     [OK] /Users/yourname/Library/Audio/Plug-Ins/VST3
```

### Scanning every format (VST3 + AudioUnit)

`FindVst3Plugins()` above walks directories, which works for VST3 bundles but can never find an AudioUnit — AUs live in the AudioComponent registry (macOS, iOS) and are addressed by an identifier, not a path. `PluginScanner` goes through the native side instead and returns both formats.

```csharp
IReadOnlyList<PluginDescriptor> all = await PluginScanner.ScanAsync();

// Only AudioUnits, only instruments:
var synths = all.Where(p => p.Format == PluginFormat.AudioUnit && p.IsInstrument);

// Load one — Identifier is a bundle path for VST3, an "AudioUnit:..." token for AU.
await plugin.LoadPluginAsync(all[0]);
```

### Fast vs. full scans

`ScanMode.Fast` (the default) reads only metadata that costs nothing: the AudioComponent registry for AUs, and for VST3 the bundle's `moduleinfo.json` when it ships one (name, vendor, category, instrument flag — otherwise just the bundle name). No plugin is loaded, so a machine with hundreds of plugins scans in a fraction of a second. The price is that `InputChannels` and `OutputChannels` come back as `-1` — getting those means loading the plugin.

`ScanMode.Full` does load every plugin (on the UI thread, as VST3 requires), which is why DAW plugin scans take minutes. Use it only if you genuinely need channel counts for the entire list up front, and cache the result:

```csharp
var progress = new Progress<ScanProgress>(p =>
    Console.WriteLine($"{p.Fraction:P0} — {p.CurrentItem} ({p.FoundSoFar} found)"));

await PluginScanner.ScanAsync(PluginFormat.All, ScanMode.Full, progress);

File.WriteAllText(cacheFile, PluginScanner.GetCacheXml());

// Next launch — no scan needed:
if (PluginScanner.RestoreCache(File.ReadAllText(cacheFile)))
    var known = PluginScanner.GetResults();
```

Usually you want neither: fast-scan for the list, then resolve the one plugin the user picked.

```csharp
PluginDescriptor? resolved = await PluginScanner.ResolveAsync(chosen);
Console.WriteLine($"{resolved?.InputChannels} in / {resolved?.OutputChannels} out");
```

`ScanAsync` honours a `CancellationToken`; `PluginScanner.Cancel()` does the same thing imperatively. `PluginScanner.IsSupported` is `false` against a native library older than 1.7.0.

| Member | Description |
|---|---|
| `ScanAsync(formats, mode, progress, ct)` | Runs the scan on the native background thread, returns the list |
| `ResolveAsync(descriptor, ct)` | Loads one plugin to fill in what a fast scan left out |
| `GetResults()` | Current result list; safe to call mid-scan for partial results |
| `GetCacheXml()` / `RestoreCache(xml)` | Persist and reload the list to skip a rescan |
| `IsScanning`, `CurrentItem`, `Cancel()` | Progress polling and cancellation |
| `IsSupported`, `AudioUnitSupported` | Native library capability / macOS or iOS check |

`PluginDescriptor` carries `Name`, `Vendor`, `Version`, `Category`, `Identifier`, `Format`, `FilePath`, `IsInstrument`, `InputChannels`, `OutputChannels`, `UniqueId` and `IsResolved`. `FilePath` is empty for registry-only AudioUnits — always load by `Identifier`.

### Format-aware loading

```csharp
// Which format did we end up hosting?
PluginFormat? fmt = await plugin.GetFormatAsync();   // Vst3 | AudioUnit | null on old natives
string? id = await plugin.GetIdentifierAsync();      // round-trips back through LoadPluginAsync

// AU .component bundles often hold several plugins; pick one explicitly.
await plugin.LoadPluginAtAsync("/Library/Audio/Plug-Ins/Components/Suite.component", subIndex: 2);
```

`subIndex: 0` behaves exactly like `LoadPluginAsync(path)`.

> AUv2 plugins load in-process, so an Intel-only AudioUnit cannot be hosted by an ARM64 process. Under the hardened runtime the host needs `com.apple.security.cs.disable-library-validation`, the same entitlement third-party VST3 bundles require.

### Runtime / architecture detection

```csharp
string rid  = OwnVst3Wrapper.GetRuntimeIdentifier(); // "osx-arm64", "win-x64", "linux-x64", "ios-arm64", "iossimulator-arm64"
string lib  = OwnVst3Wrapper.GetNativeLibraryName();  // "libownvst3.dylib", "ownvst3.dll", "ownvst3.framework/ownvst3", …
string path = OwnVst3Wrapper.GetNativeLibraryPath();  // full path to the loaded native library
```

---

## Platform Support

| Platform | Architecture | Formats | Editor |
|---|---|---|---|
| Windows | x64, x86, ARM64 | VST3 | own window on a native STA thread, per-monitor DPI |
| macOS 11+ | x64, ARM64 (universal) | VST3, AudioUnit | own window on the main thread, or embedded in your `NSView` (AU) |
| Linux (glibc 2.35+) | x64, ARM64 | VST3 | own X11 window on a native event-loop thread; Wayland via XWayland |
| iOS / iPadOS 15+ | device ARM64, simulator ARM64 / x64 | AudioUnit (AUv3) | embedded in your `UIView` |

On iOS the package adds `ownvst3.xcframework` to the app through a `buildTransitive` targets file —
nothing to configure in a `net10.0-ios` project. Third-party AUv3 run out of process there.

### Native library search order

On the desktop these folders are tried in order — the assembly's directory, `AppContext.BaseDirectory`
(single-file builds), the `.app` bundle's `Frameworks` folder on macOS, then the current directory —
and in each of them `runtimes/{rid}/native/`, `runtimes/osx/native/` (macOS universal) and the folder
itself.

On iOS the framework sits in the app's `Frameworks/ownvst3.framework/`; failing that it is loaded
through the app's `@rpath`.

---

## API Reference

### `ThreadedVst3Wrapper`

#### State

| Member | Thread | Description |
|---|---|---|
| `State` | Any | Current `VstPluginState`. Volatile read, zero allocation. |
| `IsReady` | Any | `true` when `State` is `Ready` or `Processing`. |
| `IsEditorOpen` | Any | `true` when the plugin's editor view is attached. |
| `LatencySamples` | Any | Processing latency right now. |
| `PluginEvent` | Background | Edits, gestures, latency, unsaved state, see [Plugin Events](#plugin-events). |

#### Lifecycle (plugin thread)

| Method | Returns | Description |
|---|---|---|
| `LoadPluginAsync(path)` | `Task<bool>` | Load the plugin binary and create the factory. Sets state to `Loaded` or `Error`. Accepts a `.vst3` path (desktop), and on macOS / iOS an `AudioUnit:` identifier (macOS also a `.component` path). |
| `LoadPluginAsync(descriptor)` | `Task<bool>` | Same, from a `PluginDescriptor` returned by `PluginScanner`. |
| `LoadPluginAtAsync(path, subIndex)` | `Task<bool>` | Picks one plugin out of a multi-plugin bundle; `subIndex: 0` equals `LoadPluginAsync(path)`. |
| `InitializeAsync(sampleRate, maxBlockSize)` | `Task<bool>` | Start the audio engine. Sets state to `Ready` or `Error`. |
| `Dispose()` | — | Waits for the running block and command, then frees all native resources. Commands still queued end with `ObjectDisposedException`. |
| `DisposeAsync()` | `ValueTask` | The same without blocking the calling thread; preferred on a UI thread. |

#### Info queries (plugin thread)

| Method | Returns |
|---|---|
| `GetNameAsync()` | `Task<string>` |
| `GetVendorAsync()` | `Task<string>` |
| `GetVersionAsync()` | `Task<string?>` |
| `GetFormatAsync()` | `Task<PluginFormat?>` |
| `GetIdentifierAsync()` | `Task<string?>` |
| `GetIsInstrumentAsync()` | `Task<bool>` |
| `GetIsEffectAsync()` | `Task<bool>` |
| `GetIsMidiOnlyAsync()` | `Task<bool>` |
| `GetPluginInfoAsync()` | `Task<string>` |
| `GetParameterCountAsync()` | `Task<int>` |
| `GetAllParametersAsync()` | `Task<List<VST3Parameter>>` |
| `GetParameterAtAsync(index)` | `Task<VST3Parameter>` |
| `GetParameterAsync(paramId)` | `Task<double>` |
| `GetEditorSizeAsync()` | `Task<EditorSize?>` |

#### Lock-free state changes (any thread → audio thread)

| Method | Latency |
|---|---|
| `SetParameter(paramId, value)` | ~1 block (~11 ms at 44100/512); never dropped, the last value wins |
| `SetParameterAt(index, value, sampleOffset)` | the given sample of the next block; `false` with 1024 points waiting |
| `SetTempo(bpm)` | ~1 block |
| `SetTransportState(isPlaying)` | ~1 block |
| `ResetTransportPosition()` | ~1 block |
| `SetBypass(bypassed)` | next block; through the plugin's bypass parameter, or a latency-aligned dry path |

#### Audio thread direct calls

| Method | Returns | Notes |
|---|---|---|
| `ProcessAudio(inputs, outputs, numChannels, numSamples)` | `bool` | Only valid when `IsReady`. Transitions state Ready↔Processing. |
| `SendMidiEvent(status, data1, data2)` | `bool` | Sounds in the next `ProcessAudio`; `false` when the queue is full. |
| `ProcessMidi(MidiEvent[])`, `ProcessMidi(ReadOnlySpan<MidiEvent>)` | `bool` | The same with sample offsets. |
| `ReadMidiOutput(Span<MidiEvent>)` | `int` | What the plugin played in the last block. |

#### Editor in your own view (UI thread)

| Method | Returns | Notes |
|---|---|---|
| `HasEditorAsync()` | `Task<bool>` | Whether the plugin has a UI at all. |
| `AttachEditorToView(view)` | `bool` | `UIView` (iOS) / `NSView` (macOS) handle; AudioUnits only. False with no editor or an older native library. |
| `DetachEditor()` | — | Takes the plugin view back out; safe to repeat. |

---

### `VstEditorController`

| Member | Thread | Description |
|---|---|---|
| `OpenEditorAsync(title)` | UI | Preferred. Async size fetch + sync editor attach. |
| `OpenEditor(title)` | UI | Synchronous variant. |
| `CloseEditor()` | UI | Detach editor and close native window. |
| `IsOpen` | Any | `true` if the native window is open, `false` once the user closed it. |
| `Dispose()` | UI | Closes editor and releases all OS window resources. |

---

### `VstPluginState` enum

```csharp
public enum VstPluginState
{
    NotLoaded,   // Initial / after Dispose
    Loaded,      // LoadPlugin succeeded, not yet initialized
    Ready,       // Initialize succeeded, audio processing possible
    Processing,  // Inside ProcessAudio (set/cleared by audio thread)
    Error        // LoadPlugin or Initialize failed — replace the instance
}
```

---

## Best Practices

### 1. Always check state before processing

```csharp
// In your audio callback:
if (!plugin.IsReady) return;
plugin.ProcessAudio(inputs, outputs, channels, samples);
```

### 2. Stop audio before Dispose

`Dispose` is safe next to running audio: it waits for the block under way, and later calls return `false`. Stopping the engine first (or fading the track out) still avoids an audible cut:

```csharp
audioEngine.Stop();
plugin.Dispose();
```

### 3. One instance per plugin

`ThreadedVst3Wrapper` is not reusable. Create a new instance for each plugin, or when reloading the same plugin with different settings:

```csharp
plugin?.Dispose();
plugin = new ThreadedVst3Wrapper();
await plugin.LoadPluginAsync(newPath);
await plugin.InitializeAsync(sampleRate, blockSize);
```

### 4. Use `await using` for automatic cleanup

```csharp
await using var plugin = new ThreadedVst3Wrapper();
// ... plugin is disposed automatically when the scope exits
```

### 5. Check `Error` state after every async operation

```csharp
await plugin.LoadPluginAsync(path);
if (plugin.State == VstPluginState.Error) { /* handle */ return; }

await plugin.InitializeAsync(44100, 512);
if (plugin.State == VstPluginState.Error) { /* handle */ return; }
```

### 6. Match MIDI calls to the audio block

A note from the UI thread is safe and sounds at the start of the next block. For exact timing send MIDI **inside** the audio callback, right before `ProcessAudio`:

```csharp
// Fine for an on-screen keyboard:
button.Click += (_, _) => plugin.SendMidiEvent(0x90, 60, 100);

// For a sequencer — enqueue the note, send it in the audio callback:
button.Click += (_, _) => pendingNotes.Enqueue(new MidiEvent { Status = 0x90, Data1 = 60, Data2 = 100 });

void AudioCallback(...)
{
    while (pendingNotes.TryDequeue(out var evt))
        plugin.SendMidiEvent(evt.Status, evt.Data1, evt.Data2);
    plugin.ProcessAudio(...);
}
```

---

## Common Pitfalls

### Calling `ProcessAudio` before `InitializeAsync`

`ProcessAudio` returns `false` silently when the plugin is not in `Ready` state. Always await `InitializeAsync` before starting the audio engine.

### Calling plugin thread methods from the audio callback

```csharp
// WRONG — GetParameterAsync posts to the plugin thread and blocks!
void AudioCallback(...)
{
    double val = await plugin.GetParameterAsync(0); // ← blocks audio thread!
}

// CORRECT — read parameters asynchronously from the UI and cache the result.
double cachedGain = 1.0;
// On plugin thread (before audio starts):
cachedGain = await plugin.GetParameterAsync(0);
// In audio callback:
ApplyGain(outputs, cachedGain);
```

### Opening the editor from a background thread

```csharp
// WRONG — CreateEditor must run on the UI thread (VST3 + OS requirement).
Task.Run(() => editorController.OpenEditor("Plugin")); // ← undefined behavior

// CORRECT — dispatch to the UI thread.
Dispatcher.UIThread.InvokeAsync(() => editorController.OpenEditor("Plugin"));
```

### Expecting SetParameter changes to be instant

A `SetParameter` change takes effect with the **next audio block** (~11 ms at 44100/512). For UI feedback, maintain your own cached value:

```csharp
private double _gainValue;

void OnSliderChanged(double value)
{
    _gainValue = value;          // UI cache, instant
    plugin.SetParameter(0, value); // next block, ~11 ms
    gainLabel.Text = $"{value:F2}"; // update label from UI cache
}
```
