using System.Buffers.Binary;
using OwnVST3Host;

namespace OwnVST3Tests
{
    /// <summary>
    /// How the host treats a plugin, as told by HostProbe (OwnVST3Native/tests/HostProbe): it reports
    /// what reached the processor and throws the restart requests real plugins throw.
    /// </summary>
    [TestClass]
    public sealed class HostProbeTests
    {
        private const int Block = 256;
        private const int Params = 3000;

        // Same order as the P_ enum in HostProbe.cpp
        private const int Gain = 0, Latency = 1, Nan = 2, Rename = 3, Edit = 4, GoMono = 5, Target = 6, Program = 7, Cc1 = 8,
                          OutSilent = 9, OutPpq = 10, OutCont = 11, OutFlush = 12, OutAligned = 13,
                          OutActivated = 14, Echo = 15, FirstPlain = 16;

        private static OwnVst3Wrapper _probe(int subIndex = 0, int block = Block) =>
            TestEnv.Load("hostprobe", subIndex, 48000, block);

        private static float[][] _buffers(float left = 0f, float right = 0f, int frames = Block)
        {
            var _b = new[] { new float[frames], new float[frames] };
            Array.Fill(_b[0], left);
            Array.Fill(_b[1], right);
            return _b;
        }

        private static float[][] _run(OwnVst3Wrapper p, float left = 0f, float right = 0f)
        {
            var _out = _buffers();
            Assert.IsTrue(p.ProcessAudio(_buffers(left, right), _out, 2, Block), "ProcessAudio");
            return _out;
        }

        /// <summary>The values the processor holds, straight out of the component state.</summary>
        private static double[] _processorValues(OwnVst3Wrapper p)
        {
            byte[] _raw = StateBlob.Child(p.GetState()!, "IComponent")!;
            var _v = new double[_raw.Length / 8];
            for (int i = 0; i < _v.Length; i++) _v[i] = BinaryPrimitives.ReadDoubleLittleEndian(_raw.AsSpan(i * 8));
            return _v;
        }

        //Restart requests are served from the host's idle tick, so we keep the plugin running and wait
        private static bool _until(OwnVst3Wrapper p, Func<bool> done)
        {
            var _in = _buffers();
            var _out = _buffers();
            for (int i = 0; i < 400; i++)
            {
                p.ProcessAudio(_in, _out, 2, Block);
                p.ProcessIdle();
                if (done()) return true;
                Thread.Sleep(5);
            }
            return false;
        }

        [TestMethod]
        public void EveryParameterArrivesAfterAStoppedEngine()
        {
            using (var p = _probe())
            {
                for (int i = FirstPlain; i < Params; i++) p.SetParameter(i, 0.75);
                _run(p);

                var _got = _processorValues(p);
                int _lost = Enumerable.Range(FirstPlain, Params - FirstPlain).Count(i => _got[i] != 0.75);
                Assert.AreEqual(0, _lost, "parameters that never reached the processor");
            }
        }

        [TestMethod]
        public void StateHoldsWhatWasSetSinceTheLastBlock()
        {
            using (var p = _probe())
            {
                _run(p);
                p.SetParameter(FirstPlain, 0.5);
                Assert.AreEqual(0.5, _processorValues(p)[FirstPlain], "saved without a block in between");
            }
        }

        [TestMethod]
        public void RestoredStateIsNotOverwrittenByOlderChanges()
        {
            using (var p = _probe())
            {
                p.SetParameter(FirstPlain, 0.25);
                _run(p);
                byte[] _saved = p.GetState()!;

                p.SetParameter(FirstPlain, 0.9);
                Assert.IsTrue(p.SetState(_saved));
                _run(p);
                Assert.AreEqual(0.25, _processorValues(p)[FirstPlain]);
                Assert.AreEqual(0.25, p.GetParameter(FirstPlain));
            }
        }

        [TestMethod]
        public void LatencyChangeReactivatesThePlugin()
        {
            using (var p = _probe())
            {
                Assert.AreEqual(0, p.LatencySamples);
                p.SetParameter(Latency, 128 / 1024.0);
                Assert.IsTrue(_until(p, () => p.LatencySamples == 128), "latency is " + p.LatencySamples);

                _run(p);
                Assert.AreEqual(0.02, p.GetParameter(OutActivated), 1e-9, "one more setActive(true), not a storm of them");

                //The dry path has to move along with it
                p.SetBypass(true);
                for (int i = 0; i < 2; i++) _run(p);
                var _out = _run(p, 0.5f, 0.5f);
                Assert.AreEqual(0f, _out[0][127]);
                Assert.AreEqual(0.5f, _out[0][128]);
            }
        }

        /// <summary>
        /// The new latency shows after the next setActive only, so a second request looks just like the first one.
        /// 2.2.0 threw it away when it came within 300 ms.
        /// </summary>
        [TestMethod]
        public void LatencyChangesInQuickSuccessionAllArrive()
        {
            using (var p = _probe())
            {
                foreach (int _wanted in new[] { 128, 256, 64, 512 })
                {
                    p.SetParameter(Latency, _wanted / 1024.0);
                    Assert.IsTrue(_until(p, () => p.LatencySamples == _wanted), $"wanted {_wanted}, still at {p.LatencySamples}");
                }

                p.SetBypass(true);
                for (int i = 0; i < 4; i++) _run(p);
                var _out = _run(p, 0.5f, 0.5f);
                Assert.AreEqual(0f, _out[0][Block - 1]);
                _run(p);
                Assert.AreEqual(0.5f, _run(p)[0][0], "the dry path follows");
            }
        }

        [TestMethod]
        public void SubscriberHearsTheLastOfTwoLatencies()
        {
            using (var p = _probe())
            {
                var _events = new HostEvent[16];
                var _heard = new List<double>();
                p.PollEvents(Span<HostEvent>.Empty);

                p.SetParameter(Latency, 128 / 1024.0);
                Assert.IsTrue(_until(p, () => p.LatencySamples == 128));
                p.SetParameter(Latency, 256 / 1024.0);
                _until(p, () =>
                {
                    int n = p.PollEvents(_events);
                    for (int i = 0; i < n; i++) if (_events[i].Type == HostEventType.LatencyChanged) _heard.Add(_events[i].Value);
                    return _heard.Contains(256.0);
                });
                Assert.AreEqual(256.0, _heard.LastOrDefault());
            }
        }

        /// <summary>A plugin that answers every restart with the next request must not chop up the audio, and still gets its real changes.</summary>
        [TestMethod]
        [DataRow(0.5, 1, DisplayName = "from within setActive")]
        [DataRow(1.0, 4, DisplayName = "a while later")]
        public void RestartEchoDiesDown(double echo, int most)
        {
            using (var p = _probe())
            {
                p.SetParameter(Echo, echo);
                p.SetParameter(Latency, 128 / 1024.0);
                Assert.IsTrue(_until(p, () => p.LatencySamples == 128));

                var _clock = System.Diagnostics.Stopwatch.StartNew();
                _until(p, () => _clock.ElapsedMilliseconds > 1500);
                int _restarts = (int)Math.Round(p.GetParameter(OutActivated) * 100) - 1;
                Assert.IsTrue(_restarts <= most, $"{_restarts} restarts in 1.5 s");

                p.SetParameter(Latency, 256 / 1024.0);
                Assert.IsTrue(_until(p, () => p.LatencySamples == 256), "a real change after the echo");
            }
        }

        [TestMethod]
        public void RenamedParameterIsReadAgain()
        {
            using (var p = _probe())
            {
                Assert.AreEqual("P6", p.GetParameterAt(Target).Name);
                p.SetParameter(Rename, 1.0);
                Assert.IsTrue(_until(p, () => p.GetParameterAt(Target).Name == "Renamed"));
            }
        }

        [TestMethod]
        public void BusChangeIsPickedUp()
        {
            using (var p = _probe())
            {
                Assert.AreEqual(2, p.ActualOutputChannels);
                p.SetParameter(GoMono, 1.0);
                Assert.IsTrue(_until(p, () => p.ActualOutputChannels == 1), "still stereo");
                Assert.AreEqual(1, p.ActualInputChannels);

                var _out = _run(p, 0.2f, 0.6f);
                Assert.AreEqual(0.4f, _out[0][Block - 1], 1e-6f);
                Assert.AreEqual(0.4f, _out[1][Block - 1], 1e-6f);
            }
        }

        [TestMethod]
        public void MonoPluginOnAStereoTrackFeedsBothSides()
        {
            using (var p = _probe(1))
            {
                Assert.AreEqual(1, p.ActualInputChannels);
                p.SetParameter(Gain, 0.5);
                var _out = _run(p, 0.2f, 0.6f);
                foreach (var ch in _out) Assert.AreEqual(0.2f, ch[Block - 1], 1e-6f, "(L+R)/2 * gain on either side");

                p.SetBypass(true);
                _run(p, 0.2f, 0.6f);
                _out = _run(p, 0.2f, 0.6f);
                Assert.AreEqual(0.2f, _out[0][Block - 1], "bypass gives the stereo signal back");
                Assert.AreEqual(0.6f, _out[1][Block - 1]);
            }
        }

        [TestMethod]
        public void TempoChangeDoesNotJumpTheMusicalPosition()
        {
            using (var p = _probe())
            {
                p.SetTempo(120);
                p.SetTransportState(true);
                const int _blocks = 1000;
                for (int i = 0; i < _blocks; i++) _run(p);

                p.SetTempo(60);
                _run(p);
                Assert.AreEqual(_blocks * Block / 48000.0 * 2.0, p.GetParameter(OutPpq) * 1000, 1e-6, "position when the tempo changed");
                _run(p);
                Assert.AreEqual((_blocks * 2.0 + 1) * Block / 48000.0, p.GetParameter(OutPpq) * 1000, 1e-6);

                p.ResetTransportPosition();
                _run(p);
                Assert.AreEqual(0.0, p.GetParameter(OutPpq));
                Assert.AreEqual((_blocks + 2) * Block / 1e6, p.GetParameter(OutCont), 1e-9, "continuous time never rewinds");
            }
        }

        [TestMethod]
        public void FullMidiQueueSaysSo()
        {
            using (var p = _probe())
            {
                var _on = new MidiEvent[4096];
                Array.Fill(_on, new MidiEvent { Status = 0x90, Data1 = 60, Data2 = 100 });
                Assert.IsFalse(p.ProcessMidi(_on));
                _run(p);
                Assert.IsTrue(p.ProcessMidi(_on.AsSpan(0, 16)));
            }
        }

        [TestMethod]
        public void ReinitialiseWhileTheAudioThreadRuns()
        {
            using (var p = _probe())
            {
                p.SetParameter(Gain, 0.5);
                using (var _stop = new CancellationTokenSource())
                {
                    var _audio = Task.Run(() =>
                    {
                        var _in = _buffers(0.4f, 0.4f);
                        var _out = _buffers();
                        while (!_stop.IsCancellationRequested)
                        {
                            //Dry while the plugin is being set up, wet otherwise, never anything else
                            bool _wet = p.ProcessAudio(_in, _out, 2, Block);
                            float v = _out[1][Block - 1];
                            if (v != 0.4f && v != 0.2f) return $"wet {_wet}, sample {v}";
                        }
                        return "";
                    });

                    for (int i = 0; i < 150; i++) Assert.IsTrue(p.Initialize(48000, i % 2 == 0 ? 4096 : Block));
                    _stop.Cancel();
                    Assert.AreEqual("", _audio.GetAwaiter().GetResult());
                }
            }
        }

        [TestMethod]
        public async Task DisposeWhileTheAudioThreadRuns()
        {
            for (int round = 0; round < 15; round++)
            {
                var t = new ThreadedVst3Wrapper(TestEnv.NativeLib);
                Assert.IsTrue(await t.LoadPluginAsync(TestEnv.Plugin("hostprobe")));
                Assert.IsTrue(await t.InitializeAsync(48000, Block));

                using (var _up = new ManualResetEventSlim())
                {
                    bool _stop = false;
                    var _audio = Task.Run(() =>
                    {
                        var _in = _buffers(0.4f, 0.4f);
                        var _out = _buffers();
                        var _notes = new[] { new MidiEvent { Status = 0x90, Data1 = 60, Data2 = 90 } };
                        while (!Volatile.Read(ref _stop))
                        {
                            t.SetParameter(FirstPlain, 0.5);
                            t.ProcessMidi(_notes.AsSpan());
                            t.ProcessAudio(_in, _out, 2, Block);
                            _up.Set();
                        }
                    });

                    _up.Wait();
                    t.Dispose();
                    Assert.AreEqual(VstPluginState.NotLoaded, t.State);
                    Assert.IsFalse(t.ProcessAudio(_buffers(), _buffers(), 2, Block));
                    Volatile.Write(ref _stop, true);
                    await _audio;
                }
            }
        }

        [TestMethod]
        public void SilenceIsFlagged()
        {
            using (var p = _probe())
            {
                _run(p);
                Assert.AreEqual(1.0, p.GetParameter(OutSilent));
                _run(p, 0f, 0.1f);
                Assert.AreEqual(0.0, p.GetParameter(OutSilent));
            }
        }

        [TestMethod]
        public void BuffersAreAlignedAtAnyBlockSize()
        {
            using (var p = _probe(0, 441))
            {
                _run(p);
                Assert.AreEqual(1.0, p.GetParameter(OutAligned));
            }
        }

        [TestMethod]
        public void DenormalsAreFlushedInsideThePluginOnly()
        {
            using (var p = _probe())
            {
                _run(p);
                Assert.AreEqual(1.0, p.GetParameter(OutFlush));

                float _tiny = BitConverter.Int32BitsToSingle(0x00300000);
                Assert.AreNotEqual(0f, _tiny * 0.5f, "the caller's float mode comes back");
            }
        }

        [TestMethod]
        public void NanFromThePluginIsMuted()
        {
            using (var p = _probe())
            {
                p.SetParameter(Nan, 1.0);
                var _out = _run(p, 0.3f, 0.3f);
                Assert.IsTrue(_out.All(ch => ch.All(x => x == 0f)), "the block is silent");

                p.SetParameter(Nan, 0.0);
                Assert.AreEqual(0.3f, _run(p, 0.3f, 0.3f)[0][Block - 1], 1e-6f, "and sound is back right after");
            }
        }

        [TestMethod]
        public void EditInThePluginWindowIsReportedInOrder()
        {
            using (var p = _probe())
            {
                var _seen = new List<HostEvent>();
                var _buf = new HostEvent[16];
                bool _poll(HostEventType last)
                {
                    int n = p.PollEvents(_buf);
                    for (int i = 0; i < n; i++) _seen.Add(_buf[i]);
                    return _seen.Any(e => e.Type == last);
                }

                p.PollEvents(Span<HostEvent>.Empty);
                p.SetParameter(Edit, 0.75);
                Assert.IsTrue(_until(p, () => _poll(HostEventType.StateDirty)), "setDirty never came through");

                CollectionAssert.AreEqual(
                    new[] { HostEventType.GestureBegin, HostEventType.ParameterEdited, HostEventType.GestureEnd, HostEventType.StateDirty },
                    _seen.Select(e => e.Type).ToArray(), "a change made by the host is no edit");
                Assert.AreEqual(new HostEvent(HostEventType.ParameterEdited, Target, 0.75), _seen[1]);
                Assert.AreEqual(0.75, p.GetParameter(Target));
                Assert.AreEqual(0.75, _processorValues(p)[Target], "the processor has to hear about it too");
            }
        }

        [TestMethod]
        public async Task SubscriberHearsAboutLatency()
        {
            var t = new ThreadedVst3Wrapper(TestEnv.NativeLib);
            await using (t)
            {
                Assert.IsTrue(await t.LoadPluginAsync(TestEnv.Plugin("hostprobe")));
                Assert.IsTrue(await t.InitializeAsync(48000, Block));

                var _latency = new TaskCompletionSource<double>();
                t.PluginEvent += (_, e) => { if (e.Type == HostEventType.LatencyChanged) _latency.TrySetResult(e.Value); };
                t.SetParameter(Latency, 256 / 1024.0);

                //No UI loop in a test host on macOS, there we are the ones who keep the plugin's idle work going
                for (int i = 0; i < 200 && !_latency.Task.IsCompleted; i++)
                {
                    await t.RunOnPluginThreadAsync(t.ProcessIdle);
                    await Task.Delay(10);
                }
                Assert.AreEqual(256.0, await _latency.Task.WaitAsync(TimeSpan.FromSeconds(5)));
                Assert.AreEqual(256, t.LatencySamples);
            }
            Assert.IsFalse(t.SendMidiEvent(0x90, 60, 100), "quiet after dispose");
            Assert.AreEqual(0.0, t.LatencySamples);
        }

        [TestMethod]
        public void AutomationLandsOnItsSample()
        {
            using (var p = _probe())
            {
                //Out of order on purpose
                Assert.IsTrue(p.SetParameterAt(Gain, 0.5, 200));
                Assert.IsTrue(p.SetParameterAt(Gain, 0.25, 100));
                var _out = _run(p, 1f, 1f);
                Assert.AreEqual(1f, _out[0][99]);
                Assert.AreEqual(0.25f, _out[0][100]);
                Assert.AreEqual(0.25f, _out[0][199]);
                Assert.AreEqual(0.5f, _out[0][200]);
                Assert.AreEqual(0.5, p.GetParameter(Gain));

                Assert.IsFalse(p.SetParameterAt(Params, 0.5, 0));
                Assert.IsFalse(p.SetParameterAt(-1, 0.5, 0));
            }
        }

        [TestMethod]
        public void PluginNotesComeBackSorted()
        {
            using (var p = _probe())
            {
                p.ProcessMidi(new[]
                {
                    new MidiEvent { Status = 0x91, Data1 = 60, Data2 = 100, SampleOffset = 90 },
                    new MidiEvent { Status = 0x81, Data1 = 60, Data2 = 0, SampleOffset = 10 }
                });
                _run(p);

                var _got = new MidiEvent[8];
                Assert.AreEqual(2, p.ReadMidiOutput(_got));
                Assert.AreEqual(0x81, _got[0].Status);
                Assert.AreEqual(10, _got[0].SampleOffset);
                Assert.AreEqual(0x91, _got[1].Status);
                Assert.AreEqual(72, _got[1].Data1);
                Assert.AreEqual(100, _got[1].Data2);
                Assert.AreEqual(90, _got[1].SampleOffset);

                Assert.AreEqual(0, p.ReadMidiOutput(_got));
                _run(p);
                Assert.AreEqual(0, p.ReadMidiOutput(_got));
            }
        }

        [TestMethod]
        public void ProgramChangeAndControllerMoveTheirParameters()
        {
            using (var p = _probe())
            {
                p.SendMidiEvent(0xC0, 5, 0);
                p.SendMidiEvent(0xB0, 1, 127);
                _run(p);
                Assert.AreEqual(5 / 127.0, _processorValues(p)[Program], 1e-9);
                Assert.AreEqual(5 / 127.0, p.GetParameter(Program), 1e-9);
                Assert.AreEqual(1.0, p.GetParameter(Cc1));
            }
        }

        [TestMethod]
        public void AudioPathDoesNotAllocate()
        {
            using (var p = _probe())
            {
                var _in = _buffers(0.1f, 0.1f);
                var _out = _buffers();
                var _notes = new[] { new MidiEvent { Status = 0x90, Data1 = 60, Data2 = 90 } };
                var _back = new MidiEvent[8];
                void _blocks(int n)
                {
                    for (int i = 0; i < n; i++)
                    {
                        p.SetParameter(FirstPlain + i % 100, 0.5);
                        p.SetParameterAt(Gain, 0.5, 3);
                        p.ProcessMidi(_notes.AsSpan());
                        p.ProcessAudio(_in, _out, 2, Block);
                        p.ReadMidiOutput(_back);
                    }
                }

                _blocks(200);
                long _before = GC.GetAllocatedBytesForCurrentThread();
                _blocks(2000);
                Assert.AreEqual(0, GC.GetAllocatedBytesForCurrentThread() - _before);
            }
        }

        [TestMethod]
        public async Task QueuedCommandsGetAnAnswerWhenDisposed()
        {
            var t = new ThreadedVst3Wrapper(TestEnv.NativeLib);
            using (var _busy = new ManualResetEventSlim())
            {
                var _first = t.RunOnPluginThreadAsync(() => { _busy.Set(); Thread.Sleep(100); });
                var _late = t.GetNameAsync();
                _busy.Wait();
                t.Dispose();

                await _first;
                await Assert.ThrowsExactlyAsync<ObjectDisposedException>(async () => await _late.WaitAsync(TimeSpan.FromSeconds(5)));
            }
        }

        [TestMethod]
        public async Task DisposeOnThePluginThreadItself()
        {
            var t = new ThreadedVst3Wrapper(TestEnv.NativeLib);
            Assert.IsTrue(await t.LoadPluginAsync(TestEnv.Plugin("hostprobe")));
            await t.RunOnPluginThreadAsync(t.Dispose).WaitAsync(TimeSpan.FromSeconds(1.5));
            Assert.AreEqual(VstPluginState.NotLoaded, t.State);
        }
    }
}
