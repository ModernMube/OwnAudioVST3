namespace OwnVST3Host
{
    /// <summary>What a <see cref="HostEvent"/> is about.</summary>
    public enum HostEventType
    {
        /// <summary>The user grabbed a control in the plugin's own window.</summary>
        GestureBegin = 1,
        ParameterEdited,
        GestureEnd,

        /// <summary>Value holds the new latency in samples.</summary>
        LatencyChanged,
        BusesChanged,

        /// <summary>Names, count or values: read the list again.</summary>
        ParametersChanged,

        /// <summary>Something worth saving changed that is no parameter.</summary>
        StateDirty,
        EditorClosed
    }

    /// <summary>
    /// Something the plugin wants the host to know. ParameterIndex is -1 for all but gestures and edits.
    /// </summary>
    public readonly record struct HostEvent(HostEventType Type, int ParameterIndex, double Value);

    /// <summary>
    /// The 2.2 extras: plugin events, sample accurate automation, MIDI output. With an older native
    /// library they all answer with nothing.
    /// </summary>
    public unsafe partial class OwnVst3Wrapper
    {
        private delegate* unmanaged[Cdecl]<IntPtr, HostEventC*, int, int> _pollEventsFunc;
        private delegate* unmanaged[Cdecl]<IntPtr, int, double, int, byte> _setParameterAtFunc;
        private delegate* unmanaged[Cdecl]<IntPtr, MidiEventC*, int, int> _readMidiOutputFunc;

        private void _initAutomationDelegates()
        {
            _pollEventsFunc = (delegate* unmanaged[Cdecl]<IntPtr, HostEventC*, int, int>)_tryExport("OwnPlugin_PollEvents");
            _setParameterAtFunc = (delegate* unmanaged[Cdecl]<IntPtr, int, double, int, byte>)_tryExport("OwnPlugin_SetParameterAt");
            _readMidiOutputFunc = (delegate* unmanaged[Cdecl]<IntPtr, MidiEventC*, int, int>)_tryExport("OwnPlugin_ReadMidiOutput");
        }

        /// <summary>
        /// Takes what happened since the last call, any thread. Edits and gestures are recorded from the
        /// first call on (an empty span will do), the rest is never lost.
        /// </summary>
        /// <returns>How many were written, call again when the span came back full.</returns>
        public int PollEvents(Span<HostEvent> events)
        {
            if (!_enter()) return _gone<int>();

            int _got = 0;
            if (_pollEventsFunc != null)
            {
                const int _chunk = 64;
                HostEventC* scratch = stackalloc HostEventC[_chunk];
                int n;
                do
                {
                    n = _pollEventsFunc(_pluginHandle, scratch, Math.Min(_chunk, events.Length - _got));
                    for (int i = 0; i < n; i++)
                        events[_got++] = new HostEvent((HostEventType)scratch[i].type, scratch[i].paramIndex, scratch[i].value);
                } while (n == _chunk);
            }

            _leave();
            return _got;
        }

        /// <summary>
        /// Automation point inside the next block, sampleOffset counts from its first sample. Points of a
        /// parameter make up a ramp for plugins that support it. False when 1024 are waiting already.
        /// </summary>
        public bool SetParameterAt(int index, double value, int sampleOffset)
        {
            if (!_enter()) return _gone<bool>();
            bool _ok = _setParameterAtFunc != null && _setParameterAtFunc(_pluginHandle, index, value, sampleOffset) != 0;
            _leave();
            return _ok;
        }

        /// <summary>
        /// What the plugin played during the last block (arpeggiators, chord tools, sequencers).
        /// Audio thread, right after ProcessAudio; the next block throws away what was not read.
        /// </summary>
        public int ReadMidiOutput(Span<MidiEvent> events)
        {
            if (!_enter()) return _gone<int>();

            const int _chunk = 128;
            MidiEventC* scratch = stackalloc MidiEventC[_chunk];
            int _total = 0;

            while (_readMidiOutputFunc != null && _total < events.Length)
            {
                int n = _readMidiOutputFunc(_pluginHandle, scratch, Math.Min(_chunk, events.Length - _total));
                if (n <= 0) break;

                for (int i = 0; i < n; i++)
                {
                    events[_total++] = new MidiEvent
                    {
                        Status = scratch[i].status,
                        Data1 = scratch[i].data1,
                        Data2 = scratch[i].data2,
                        SampleOffset = scratch[i].sampleOffset
                    };
                }
            }

            _leave();
            return _total;
        }

        // The editor controller asks after Dispose as well
        internal bool EditorIsUp
        {
            get
            {
                if (!_enter()) return false;
                bool _up = _isEditorOpenFunc == null || _isEditorOpenFunc(_pluginHandle) != 0;
                _leave();
                return _up;
            }
        }
    }

    /// <summary>
    /// One background timer that collects the events of every wrapper with a subscriber.
    /// Stands still while there are none.
    /// </summary>
    internal static class HostEventPump
    {
        private const int IntervalMs = 30;

        private static readonly object _lock = new object();
        private static readonly object _ticking = new object();
        private static ThreadedVst3Wrapper[] _wrappers = Array.Empty<ThreadedVst3Wrapper>();
        private static Timer? _timer;

        public static void Add(ThreadedVst3Wrapper w)
        {
            lock (_lock)
            {
                _wrappers = _wrappers.Append(w).ToArray();
                _timer ??= new Timer(_ => _tick(), null, IntervalMs, IntervalMs);
            }
        }

        public static void Remove(ThreadedVst3Wrapper w)
        {
            lock (_lock)
            {
                _wrappers = _wrappers.Where(x => x != w).ToArray();
                if (_wrappers.Length > 0) return;

                _timer?.Dispose();
                _timer = null;
            }
        }

        private static void _tick()
        {
            //A slow subscriber must not get its events from two threads at once
            if (!Monitor.TryEnter(_ticking)) return;
            try
            {
                foreach (var w in Volatile.Read(ref _wrappers)) w.PumpEvents();
            }
            finally { Monitor.Exit(_ticking); }
        }
    }
}
