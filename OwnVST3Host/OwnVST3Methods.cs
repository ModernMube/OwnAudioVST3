using System.Runtime.InteropServices;

namespace OwnVST3Host
{
    /// <summary>
    /// C# wrapper for the OwnVst3 native library
    /// </summary>
    public unsafe partial class OwnVst3Wrapper
    {
#nullable disable warnings
        #region Public API methods

        /// <summary>
        /// Loads a VST3 plugin from the specified path
        /// </summary>
        /// <param name="pluginPath">Path to the VST3 plugin</param>
        /// <returns>True if successful</returns>
        public bool LoadPlugin(string pluginPath)
        {
            CheckDisposed();

            byte* path = _toUtf8(pluginPath);
            try { return _loadPluginFunc(_pluginHandle, path) != 0; }
            finally { Marshal.FreeCoTaskMem((IntPtr)path); }
        }

        /// <summary>
        /// Creates an editor view for the plugin
        /// </summary>
        /// <param name="windowHandle">Window handle where the editor should appear</param>
        /// <returns>True if successful</returns>
        public bool CreateEditor(IntPtr windowHandle)
        {
            CheckDisposed();
            return _createEditorFunc(_pluginHandle, windowHandle) != 0;
        }

        /// <summary>
        /// Closes the plugin editor
        /// </summary>
        public void CloseEditor()
        {
            CheckDisposed();
            _closeEditorFunc(_pluginHandle);
        }

        /// <summary>
        /// Resizes the plugin editor
        /// </summary>
        /// <param name="width">Width</param>
        /// <param name="height">Height</param>
        public void ResizeEditor(int width, int height)
        {
            CheckDisposed();
            _resizeEditorFunc(_pluginHandle, width, height);
        }

        /// <summary>
        /// Gets the plugin editor's preferred size
        /// </summary>
        /// <param name="width">Output: editor width</param>
        /// <param name="height">Output: editor height</param>
        /// <returns>True if successful</returns>
        public bool GetEditorSize(out int width, out int height)
        {
            CheckDisposed();

            int w = 0, h = 0;
            bool ok = _getEditorSizeFunc(_pluginHandle, &w, &h) != 0;
            width = w;
            height = h;
            return ok;
        }

        /// <summary>
        /// Gets the plugin editor's preferred size as an EditorSize struct
        /// </summary>
        /// <returns>EditorSize struct with Width and Height, or null if failed</returns>
        public EditorSize? GetEditorSize()
        {
            if (GetEditorSize(out int width, out int height))
            {
                return new EditorSize(width, height);
            }
            return null;
        }

        /// <summary>
        /// Returns the number of parameters in the plugin
        /// </summary>
        /// <returns>Parameter count</returns>
        public int GetParameterCount()
        {
            CheckDisposed();
            return _getParameterCountFunc(_pluginHandle);
        }

        /// <summary>
        /// Gets a parameter at the specified index
        /// </summary>
        /// <param name="index">Parameter index</param>
        /// <returns>Parameter data</returns>
        public VST3Parameter GetParameterAt(int index)
        {
            CheckDisposed();

            VST3ParameterC paramC = new VST3ParameterC();
            bool success = _getParameterAtFunc(_pluginHandle, index, &paramC) != 0;

            if (!success)
                throw new ArgumentOutOfRangeException(nameof(index), "Invalid parameter index");

            return new VST3Parameter
            {
                Id = paramC.id,
                Name = Marshal.PtrToStringUTF8(paramC.name),
                MinValue = paramC.minValue,
                MaxValue = paramC.maxValue,
                DefaultValue = paramC.defaultValue,
                CurrentValue = paramC.currentValue
            };
        }

        /// <summary>
        /// Sets a parameter value
        /// </summary>
        /// <param name="paramId">Parameter ID</param>
        /// <param name="value">New value</param>
        /// <returns>True if successful</returns>
        public bool SetParameter(int paramId, double value)
        {
            if (!_enter()) return _gone<bool>();
            bool _ok = _setParameterFunc(_pluginHandle, paramId, value) != 0;
            _leave();
            return _ok;
        }

        /// <summary>
        /// Gets a parameter's current value
        /// </summary>
        /// <param name="paramId">Parameter ID</param>
        /// <returns>Parameter value</returns>
        public double GetParameter(int paramId)
        {
            if (!_enter()) return _gone<double>();
            double v = _getParameterFunc(_pluginHandle, paramId);
            _leave();
            return v;
        }

        /// <summary>
        /// Prepares the plugin for blocks of up to maxBlockSize. Safe to call again to grow the block,
        /// also while audio runs: the blocks in between come back dry.
        /// </summary>
        public bool Initialize(double sampleRate, int maxBlockSize)
        {
            CheckDisposed();
            return _initializeFunc(_pluginHandle, sampleRate, maxBlockSize) != 0;
        }

        /// <summary>
        /// Processes audio data through the plugin. No copy and no allocation, the plugin host works on the
        /// arrays themselves. False means dry: not initialized yet, or a block longer than Initialize() was told.
        /// </summary>
        /// <param name="inputs">Input audio data, an instrument gets by without any</param>
        /// <param name="outputs">Output audio data, may be the same arrays</param>
        /// <param name="numChannels">Number of channels</param>
        /// <param name="numSamples">Number of samples per channel</param>
        /// <returns>True if successful</returns>
        public bool ProcessAudio(float[][] inputs, float[][] outputs, int numChannels, int numSamples)
        {
            if (!_enter()) return _gone<bool>();
            try
            {
                int _count = Math.Min(numChannels, outputs.Length);
                if (_count <= 0) return false;

                float** _in = stackalloc float*[_count];
                float** _out = stackalloc float*[_count];
                if (_pinAndProcess(inputs, outputs, _in, _out, 0, _count, numSamples)) return true;

                for (int ch = 0; ch < _count; ch++)
                {
                    if (ch < inputs.Length) inputs[ch].AsSpan(0, numSamples).CopyTo(outputs[ch]);
                    else outputs[ch].AsSpan(0, numSamples).Clear();
                }
                return false;
            }
            finally { _leave(); }
        }

        // One stack frame per channel: a fixed local costs nothing, a GCHandle per channel and block did
        private bool _pinAndProcess(float[][] inputs, float[][] outputs, float** ins, float** outs, int ch, int count, int frames)
        {
            if (ch == count)
            {
                AudioBufferC buffer = new AudioBufferC
                {
                    inputs = (IntPtr)ins,
                    outputs = (IntPtr)outs,
                    numChannels = count,
                    numSamples = frames
                };
                return _processAudioFunc(_pluginHandle, &buffer) != 0;
            }

            fixed (float* _i = ch < inputs.Length ? inputs[ch].AsSpan(0, frames) : default)
            fixed (float* _o = outputs[ch].AsSpan(0, frames))
            {
                ins[ch] = _i;
                outs[ch] = _o;
                return _pinAndProcess(inputs, outputs, ins, outs, ch + 1, count, frames);
            }
        }

        /// <summary>
        /// Sends a single MIDI message to the plugin
        /// </summary>
        /// <param name="status">Status byte (e.g. 0x90 = Note On, 0x80 = Note Off)</param>
        /// <param name="data1">First data byte (e.g. note number)</param>
        /// <param name="data2">Second data byte (e.g. velocity)</param>
        /// <returns>True if successful</returns>
        public unsafe bool SendMidiEvent(byte status, byte data1, byte data2)
        {
            if (!_enter()) return _gone<bool>();

            MidiEventC ev = new MidiEventC { status = status, data1 = data1, data2 = data2 };
            bool _ok = _processMidiFunc(_pluginHandle, &ev, 1) != 0;
            _leave();
            return _ok;
        }

        /// <summary>
        /// Processes MIDI events. Marshalled through stack scratch in chunks — this runs on
        /// the audio thread and a per-call array was straight gen0 churn.
        /// </summary>
        public bool ProcessMidi(MidiEvent[] events) => ProcessMidi(events.AsSpan());

        /// <summary>
        /// Same, for the first n events of a buffer the caller keeps — no exact-length array needed.
        /// False when the plugin's queue is full and some of them were dropped.
        /// </summary>
        public unsafe bool ProcessMidi(ReadOnlySpan<MidiEvent> events)
        {
            if (events.IsEmpty) return false;
            if (!_enter()) return _gone<bool>();

            const int _chunk = 128;
            MidiEventC* scratch = stackalloc MidiEventC[_chunk];
            bool ok = true;

            for (int start = 0; start < events.Length; start += _chunk)
            {
                int n = Math.Min(_chunk, events.Length - start);

                for (int i = 0; i < n; i++)
                {
                    MidiEvent e = events[start + i];
                    scratch[i].status = e.Status;
                    scratch[i].data1 = e.Data1;
                    scratch[i].data2 = e.Data2;
                    scratch[i].sampleOffset = e.SampleOffset;
                }

                ok &= _processMidiFunc(_pluginHandle, scratch, n) != 0;
            }

            _leave();
            return ok;
        }

        /// <summary>
        /// Checks if the plugin accepts MIDI events but has no audio output (e.g. MIDI effect, arpeggiator).
        /// Returns false if the native library does not support this query (older DLL versions).
        /// </summary>
        public bool IsMidiOnly
        {
            get
            {
                CheckDisposed();
                return _isMidiOnlyFunc != null && _isMidiOnlyFunc(_pluginHandle) != 0;
            }
        }

        /// <summary>
        /// Checks if the plugin is an instrument (MIDI input + audio output)
        /// </summary>
        public bool IsInstrument
        {
            get
            {
                CheckDisposed();
                return _isInstrumentFunc(_pluginHandle) != 0;
            }
        }

        /// <summary>
        /// Checks if the plugin is an effect
        /// </summary>
        public bool IsEffect
        {
            get
            {
                CheckDisposed();
                return _isEffectFunc(_pluginHandle) != 0;
            }
        }

        /// <summary>
        /// Returns the plugin name
        /// </summary>
        public string Name
        {
            get
            {
                CheckDisposed();
                IntPtr namePtr = _getNameFunc(_pluginHandle);
                return Marshal.PtrToStringUTF8(namePtr);
            }
        }

        /// <summary>
        /// Returns the plugin vendor
        /// </summary>
        public string Vendor
        {
            get
            {
                CheckDisposed();
                IntPtr vendorPtr = _getVendorFunc(_pluginHandle);
                return Marshal.PtrToStringUTF8(vendorPtr);
            }
        }

        /// <summary>
        /// Returns the plugin version
        /// </summary>
        public string? Version
        {
            get
            {
                CheckDisposed();
                if (_getVersionFunc == null)
                    return null; // Function not available in this version of the native library
                IntPtr versionPtr = _getVersionFunc(_pluginHandle);
                return Marshal.PtrToStringUTF8(versionPtr);
            }
        }

        /// <summary>
        /// Returns the plugin information
        /// </summary>
        public string PluginInfo
        {
            get
            {
                CheckDisposed();
                IntPtr infoPtr = _getPluginInfoFunc(_pluginHandle);
                return Marshal.PtrToStringUTF8(infoPtr);
            }
        }

        /// <summary>
        /// Returns the actual input channel count accepted by the plugin after setBusArrangement
        /// </summary>
        public int ActualInputChannels
        {
            get
            {
                CheckDisposed();
                return _getActualInputChannelsFunc != null ? _getActualInputChannelsFunc(_pluginHandle) : 2;
            }
        }

        /// <summary>
        /// Returns the actual output channel count accepted by the plugin after setBusArrangement
        /// </summary>
        public int ActualOutputChannels
        {
            get
            {
                CheckDisposed();
                return _getActualOutputChannelsFunc != null ? _getActualOutputChannelsFunc(_pluginHandle) : 2;
            }
        }

        /// <summary>
        /// Returns the plugin's processing latency in samples (per channel), reported after
        /// Initialize(). Zero before initialization or for a zero-latency plugin. A native audio host
        /// uses this to delay-compensate other tracks so the plugin's output stays sample-accurate.
        /// </summary>
        public int LatencySamples
        {
            get
            {
                if (!_enter()) return _gone<int>();
                int n = _getLatencySamplesFunc != null ? _getLatencySamplesFunc(_pluginHandle) : 0;
                _leave();
                return n;
            }
        }

        /// <summary>
        /// Sets the playback tempo forwarded to the plugin via ProcessContext
        /// </summary>
        public void SetTempo(double bpm)
        {
            if (!_enter()) { _gone<bool>(); return; }
            if (_setTempoFunc != null) _setTempoFunc(_pluginHandle, bpm);
            _leave();
        }

        /// <summary>
        /// Sets the transport playing state forwarded to the plugin via ProcessContext
        /// </summary>
        public void SetTransportState(bool isPlaying)
        {
            if (!_enter()) { _gone<bool>(); return; }
            if (_setTransportStateFunc != null) _setTransportStateFunc(_pluginHandle, isPlaying ? (byte)1 : (byte)0);
            _leave();
        }

        /// <summary>
        /// Enables or disables plugin bypass. The plugin keeps running every block; its own bypass
        /// parameter is used when it has one, otherwise the input comes out delayed by the plugin's
        /// latency, so toggling never shifts the timing. Any thread, applied on the next block.
        /// </summary>
        public void SetBypass(bool bypassed)
        {
            if (!_enter()) { _gone<bool>(); return; }
            if (_setBypassFunc != null) _setBypassFunc(_pluginHandle, bypassed ? (byte)1 : (byte)0);
            _leave();
        }

        /// <summary>
        /// Resets the transport sample position counter (e.g. on Stop)
        /// </summary>
        public void ResetTransportPosition()
        {
            if (!_enter()) { _gone<bool>(); return; }
            if (_resetTransportPositionFunc != null) _resetTransportPositionFunc(_pluginHandle);
            _leave();
        }

        /// <summary>
        /// Returns the complete processor state as a byte array, or null on failure.
        /// </summary>
        public byte[]? GetState()
        {
            CheckDisposed();
            if (_getStateFunc == null || _freeStateDataFunc == null) return null;

            IntPtr ptr = IntPtr.Zero;
            int len = 0;
            if (_getStateFunc(_pluginHandle, &ptr, &len) == 0 || ptr == IntPtr.Zero || len <= 0)
                return null;
            try
            {
                byte[] result = new byte[len];
                Marshal.Copy(ptr, result, 0, len);
                return result;
            }
            finally
            {
                _freeStateDataFunc(ptr);
            }
        }

        /// <summary>
        /// Restores the processor state from a byte array and syncs the controller.
        /// </summary>
        public bool SetState(byte[] data)
        {
            CheckDisposed();
            if (_setStateFunc == null || data == null || data.Length == 0) return false;

            fixed (byte* p = data)
                return _setStateFunc(_pluginHandle, p, data.Length) != 0;
        }

        /// <summary>
        /// Clears the string cache
        /// </summary>
        public void ClearStringCache()
        {
            CheckDisposed();
            _clearStringCacheFunc();
        }

        /// <summary>
        /// Only for programs without a UI loop on macOS (console apps, services): call it about 30 times a
        /// second from the thread that loads the plugin. Restart requests, controller updates and events
        /// come from there. Everywhere else the library has its own timer and this does nothing.
        /// </summary>
        public void ProcessIdle()
        {
            if (!_enter()) { _gone<bool>(); return; }
            if (_processIdleFunc != null) _processIdleFunc(_pluginHandle);
            _leave();
        }

        /// <summary>
        /// Returns true if the plugin has an editor UI.
        /// Safe to call from any thread; does NOT create a temporary editor component.
        /// Falls back to checking GetEditorSize on older DLL versions.
        /// </summary>
        public bool HasEditor
        {
            get
            {
                CheckDisposed();
                if (_hasEditorFunc != null)
                    return _hasEditorFunc(_pluginHandle) != 0;
                // Fallback for DLLs that pre-date VST3Plugin_HasEditor
                return GetEditorSize(out _, out _);
            }
        }

        /// <summary>
        /// Check if the editor window is currently open
        /// </summary>
        public bool IsEditorOpen
        {
            get
            {
                if (!_enter()) return _gone<bool>();
                bool _open = _isEditorOpenFunc != null && _isEditorOpenFunc(_pluginHandle) != 0;
                _leave();
                return _open;
            }
        }

        /// <summary>
        /// Gets all parameters
        /// </summary>
        /// <returns>List of parameters</returns>
        public List<VST3Parameter> GetAllParameters()
        {
            CheckDisposed();

            int count = GetParameterCount();
            List<VST3Parameter> parameters = new List<VST3Parameter>(count);

            for (int i = 0; i < count; i++)
            {
                parameters.Add(GetParameterAt(i));
            }

            return parameters;
        }

        private void CheckDisposed()
        {
            if (_disposed)
                throw new ObjectDisposedException(nameof(OwnVst3Wrapper));
        }

        #endregion
#nullable restore warnings
    }
}
