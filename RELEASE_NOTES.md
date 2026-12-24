## OwnAudioVst 2.2.1

### Fixes
- **VST3: a second latency change shortly after the first is no longer lost.** When a plugin asked for another latency or bus change within about 300 ms of the previous one, 2.2.0 took it for an echo of the first and dropped it for good: `LatencySamples` and the bypass delay kept the old value and no `LatencyChanged` event came. Such a request now waits until the 300 ms are over and is then always served. A plugin that answers every restart with the same request again is served at growing intervals, so it cannot chop up the audio.
- **macOS, iOS: an unloaded AudioUnit is freed again.** Since 2.2.0 every classic (v2) AudioUnit stayed in memory after `Dispose`, with all its parameter listeners, so memory grew with each load and loading got slower and slower.
- **macOS, iOS: unloading an AudioUnit right after it was loaded no longer hangs the application.** Rare, and as old as 2.1: the system could still be reading the unit's parameters. A classic AudioUnit is now freed half a second after `Dispose`.
- **AudioUnits: a preset the plugin switches to by itself reaches the host.** Parameter values follow and `ParametersChanged` comes; before, only a preset or state set by the host did that.

## OwnAudioVst 2.2.0 – the host behaves like a DAW

The 52 existing native exports and the C# API are unchanged, everything new is additive.

### What's new
- **Plugin events**: `ThreadedVst3Wrapper.PluginEvent` (or `OwnVst3Wrapper.PollEvents`) tells about gestures and edits made in the plugin's own window, latency, bus and parameter list changes, unsaved state, and an editor the user closed. It costs nothing without a subscriber.
- **Sample accurate automation**: `SetParameterAt(index, value, sampleOffset)` puts a point inside the next block.
- **MIDI output**: `ReadMidiOutput(span)` after `ProcessAudio` returns what an arpeggiator, chord tool or sequencer played.
- **Program Change** reaches VST3 plugins that offer a program list parameter.
- `LatencySamples` on `ThreadedVst3Wrapper`, and `await using` works now (`IAsyncDisposable`).
- **Linux needs only glibc 2.35** (Ubuntu 22.04, Debian 12 and newer; it was 2.38 before) and no particular libstdc++. **Windows no longer needs the Visual C++ Redistributable.**

### Behaviour that changed
- **A mono plugin on a stereo track** gets (L+R)/2 and plays on both sides. It used to process the left channel and leave the right one dry.
- **MIDI-only plugins are really processed now**, so keep calling `ProcessAudio` for them.
- `VstEditorController.IsOpen` asks the native window and turns false when the user closes it.
- `ProcessMidi` returns false when the queue is full instead of dropping the rest silently.
- Commands still queued when a wrapper is disposed end with `ObjectDisposedException`; before, they never finished.
- On macOS a program **without a UI loop** (console app, service) has to call `ProcessIdle` on the plugin thread, see the developer guide.

### Fixes
- **Parameter changes are never lost.** More than 1024 between two blocks, such as a project loading with the engine stopped, used to be dropped. A saved state contains the changes made just before it, and older pending values no longer overwrite a state that was just loaded.
- **VST3 restart requests are honoured**: a latency or bus change deactivates and reactivates the plugin as the standard asks for, and MIDI mapping, parameter names and the bypass delay follow.
- **`Dispose` and a second `InitializeAsync` are safe next to running audio.** Both could free buffers or the plugin under the audio thread.
- **macOS: reopening the editor of some AudioUnits (Apple's AUDelay for one) crashed the application.** A closed AudioUnit window is now hidden and shown again.
- AudioUnit edits made in the plugin's window and latency changes reach the host.
- The musical position no longer jumps when the tempo changes; AudioUnits get the right distance to the next beat.
- MIDI from several threads is sorted by sample offset, and notes from before an `InitializeAsync` do not sound after it.
- A block with NaN or infinity in it is muted instead of reaching the mixer.
- Windows: a plugin that crashes on the UI thread no longer leaves the caller waiting forever, and plugins hear about a DPI change.
- Linux: an X11 error caused by a plugin no longer ends the whole application.

### Performance
Measured on an Apple Silicon Mac against 2.1.2:

| | 2.1.2 | 2.2.0 |
|---|---|---|
| Memory per instance, plugin with 3000 parameters | 6.6 MB | 3.7 MB |
| Block with 200 parameter changes | 11.9 µs | 6.3 µs |
| Plain block, plugin with 3000 parameters | 1.05 µs | 1.0 µs |
| Plain block, very small plugin | 0.61 µs | 0.72 µs |

- Denormals are flushed while a plugin runs, silent inputs are flagged so it can rest, and mono and stereo blocks reach it without a copy.
- One idle timer serves all plugins; each had its own.

### Other
- CI builds and tests Linux ARM64 on ARM64 hardware. A test plugin of our own (`HostProbe`) covers what the SDK samples do not, and a stress test runs audio, parameters, state, restarts and unloading at the same time.

## OwnAudioVst 2.1.2

### Fixes
- **macOS: an AudioUnit editor opens again after it was closed.** Some AudioUnits (an AUv2 behind Apple's bridge, e.g. Plogue sforzando) hand out their view controller only once and answer a second request with nil; the editor then came back as an empty 1-pixel window. The view controller is now kept for the life of the plugin and reused, for the editor window and the embedded view alike.
- **macOS: the AudioUnit editor no longer grows on every reopen.** The window gets its size before the plugin view goes in, so the autoresizing view is not stretched by the difference.

## OwnAudioVst 2.1.1

### What's new
- `ProcessMidi(ReadOnlySpan<MidiEvent>)` on `OwnVst3Wrapper` and `ThreadedVst3Wrapper`: a host can hand over the first n events of a buffer it keeps, instead of an array exactly as long as the batch. The array overload stays and calls the span one.

## OwnAudioVst 2.1.0 – iOS (AUv3) support

### What's new
- **iOS / iPadOS 15+**: AudioUnits – Apple's built-in units and third-party AUv3 extensions (running out of process, as iOS requires) – through the same API as on macOS. VST3 stays desktop-only.
- **`ownvst3.xcframework`** (device arm64, simulator arm64 + x86_64) is packed into the NuGet package. A `buildTransitive` targets file embeds it into any `net10.0-ios` app, so there is nothing to configure.
- **Plugin editor inside your own view**: new `AttachEditorToView(view)` / `DetachEditor()` on `OwnVst3Wrapper` and `ThreadedVst3Wrapper` (native exports `OwnPlugin_AttachEditorToView` / `OwnPlugin_DetachEditor`). It takes a `UIView` on iOS – for example the one behind an Avalonia `NativeControlHost` – and an `NSView` on macOS. AudioUnits only for now.
- The 50 existing exports and the C# API are unchanged; everything new is additive.

### Fixes
- The `OwnVst3Wrapper` type initializer no longer marshals a delegate at run time, so it works where code runs AOT-only (iOS).
- `PluginScanner.AudioUnitSupported` is `true` on iOS.
- Apple's built-in units report no editor on iOS, because they offer none there.

### Other
- The NuGet readme covers iOS, the embedded-editor API and the current native library search order.
- CI builds the xcframework, checks it is JUCE-free and runs a smoke test in the iOS simulator; the API tests cover the two new exports.
- Verified in the iPad simulator with Apple's AUDelay and a third-party AUv3 whose SwiftUI editor was embedded in an app view.
