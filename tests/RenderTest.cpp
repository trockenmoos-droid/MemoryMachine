// Offline render test for Memory Machine.
// Build with -DMM_BUILD_TESTS=ON, run: MemoryMachineRender <outdir>
//
// Checks: block-size independence, transparency when everything is off,
// mix=0 is dry, drift really moves pitch, fragment really recalls the past,
// every preset stays finite and bounded. Also writes demo WAVs.
// Tests 13-17 cover the v0.3.1 fixes and fail on v0.3.0: click-free filter
// and rumination changes, fragment density, per-instance dice, the reported
// tail, NaN/Inf at the input.

#include "../Source/PluginProcessor.h"
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <cmath>
#include <functional>
#include <limits>
#include <cstdio>

using namespace juce;

static constexpr double kSR = 48000.0;
static int failures = 0;

static void check (bool ok, const String& what)
{
    std::printf ("[%s] %s\n", ok ? " ok " : "FAIL", what.toRawUTF8());
    if (! ok) ++failures;
}

// A 120 BPM loop: kick, hats, a pad chord and plucks — something with
// rhythm and harmony for the memory to chew on.
static AudioBuffer<float> makeLoop (double seconds)
{
    const int len = (int) (kSR * seconds);
    AudioBuffer<float> b (2, len);
    b.clear();
    Random rng (7);
    const double beat = 0.5; // seconds
    const double twoPi = MathConstants<double>::twoPi;
    const double chords[4][3] = { { 220.0, 261.63, 329.63 }, { 174.61, 220.0, 261.63 },
                                  { 196.0, 246.94, 293.66 }, { 164.81, 196.0, 246.94 } };
    const double pluck[8] = { 659.25, 587.33, 523.25, 493.88, 523.25, 659.25, 783.99, 587.33 };

    for (int i = 0; i < len; ++i)
    {
        const double t = i / kSR;
        const double tb = std::fmod (t, beat);
        const int bar = (int) (t / (4 * beat)) % 4;

        double kick = std::sin (twoPi * (45.0 * tb + 60.0 * (1.0 - std::exp (-tb * 30.0)) / 30.0))
                    * std::exp (-tb * 9.0) * 0.8;
        const double th = std::fmod (t + beat * 0.5, beat);
        double hat = (rng.nextDouble() * 2.0 - 1.0) * std::exp (-th * 60.0) * 0.18;

        double pad = 0.0;
        for (double f : chords[bar])
            for (int h = 1; h <= 4; ++h)
                pad += std::sin (twoPi * f * h * t + h) / (h * h);
        pad *= 0.06 * (0.8 + 0.2 * std::sin (t * 0.7));

        const double e8 = std::fmod (t, beat * 0.5);
        const int step = (int) (t / (beat * 0.5)) % 8;
        double pl = std::sin (twoPi * pluck[step] * t) * std::exp (-e8 * 12.0) * 0.12;

        const double l = kick + hat + pad + pl * 0.7;
        const double r = kick + hat * 0.7 + pad + pl;
        b.setSample (0, i, (float) l);
        b.setSample (1, i, (float) r);
    }
    return b;
}

static void setP (MemoryMachineProcessor& p, const char* id, float v)
{
    auto* prm = p.apvts.getParameter (id);
    prm->setValueNotifyingHost (prm->convertTo0to1 (v));
}

static void cleanSettings (MemoryMachineProcessor& p)
{
    setP (p, "blur", 0); setP (p, "bits", 24); setP (p, "downsample", 1); setP (p, "fragment", 0);
    setP (p, "driftDepth", 0); setP (p, "forget", 0); setP (p, "jumpProb", 0);
    setP (p, "mix", 1); setP (p, "outDB", 0); setP (p, "stutSync", 0);
    setP (p, "filterType", 0); setP (p, "reverse", 0); setP (p, "warp", 0); setP (p, "rumination", 0);
}

// Fixes the random seed where the processor offers it (v0.3.1+). v0.3.0 had one
// hard-coded seed for every instance, so there the call is simply skipped and
// this file still compiles against the old code.
template <typename P> static auto trySeed (P& p, uint32 seed, int) -> decltype (p.setRandomSeed (seed), void())
{
    p.setRandomSeed (seed);
}
template <typename P> static void trySeed (P&, uint32, long) {}

static constexpr uint32 kTestSeed = 0x5eedu;

static AudioBuffer<float> render (MemoryMachineProcessor& p, const AudioBuffer<float>& in, int block,
                                  bool seeded = true)
{
    AudioBuffer<float> out (in);
    if (seeded) trySeed (p, kTestSeed, 0);
    p.prepareToPlay (kSR, block);
    MidiBuffer midi;
    for (int pos = 0; pos < out.getNumSamples(); pos += block)
    {
        const int n = jmin (block, out.getNumSamples() - pos);
        AudioBuffer<float> view (out.getArrayOfWritePointers(), 2, pos, n);
        p.processBlock (view, midi);
    }
    return out;
}

static float maxDiff (const AudioBuffer<float>& a, const AudioBuffer<float>& b, int from = 0)
{
    float m = 0.0f;
    for (int ch = 0; ch < 2; ++ch)
        for (int i = from; i < a.getNumSamples(); ++i)
            m = jmax (m, std::abs (a.getSample (ch, i) - b.getSample (ch, i)));
    return m;
}

static void writeWav (const File& f, const AudioBuffer<float>& b)
{
    f.deleteFile();
    WavAudioFormat fmt;
    std::unique_ptr<FileOutputStream> os (f.createOutputStream());
    std::unique_ptr<AudioFormatWriter> w (fmt.createWriterFor (os.get(), kSR, 2, 24, {}, 0));
    if (w != nullptr) { os.release(); w->writeFromAudioSampleBuffer (b, 0, b.getNumSamples()); }
}

int main (int argc, char** argv)
{
    ScopedJuceInitialiser_GUI init;
    const File outDir (argc > 1 ? File::getCurrentWorkingDirectory().getChildFile (argv[1])
                                : File::getCurrentWorkingDirectory());
    outDir.createDirectory();

    const auto loop = makeLoop (16.0);

    // 1. block-size independence (the old prototype decided everything per block)
    {
        MemoryMachineProcessor a, b;
        // Backwards Dream + rumination + an envelope... everything moving at once
        for (auto* q : { &a, &b })
        {
            q->setCurrentProgram (10);
            setP (*q, "rumination", 0.7f); setP (*q, "forget", 0.2f);
        }
        const auto ra = render (a, loop, 32);
        const auto rb = render (b, loop, 512);
        check (maxDiff (ra, rb) < 1e-4f, "same output at 32 and 512 sample buffers (diff "
                                         + String (maxDiff (ra, rb), 7) + ")");
    }

    // 2. transparent when every stage is off
    {
        MemoryMachineProcessor p; cleanSettings (p);
        const auto r = render (p, loop, 256);
        check (maxDiff (r, loop, 4800) < 1e-5f, "all stages off -> output equals input");
    }

    // 3. mix = 0 -> dry * output gain
    {
        MemoryMachineProcessor p; p.setCurrentProgram (7);
        setP (p, "mix", 0); setP (p, "outDB", -6);
        const auto r = render (p, loop, 256);
        AudioBuffer<float> ref (loop); ref.applyGain ((float) Decibels::decibelsToGain (-6.0));
        check (maxDiff (r, ref, 9600) < 1e-4f, "mix 0 -> dry signal at output gain");
    }

    // 4. drift moves pitch by roughly the set amount
    {
        MemoryMachineProcessor p; cleanSettings (p);
        setP (p, "driftDepth", 30); setP (p, "driftRate", 0.5f);
        AudioBuffer<float> sine (2, (int) (kSR * 8));
        for (int i = 0; i < sine.getNumSamples(); ++i)
            for (int ch = 0; ch < 2; ++ch)
                sine.setSample (ch, i, (float) (0.5 * std::sin (MathConstants<double>::twoPi * 440.0 * i / kSR)));
        const auto r = render (p, sine, 256);

        // frequency per 50 ms window from zero crossings
        double lo = 1e9, hi = 0;
        const int win = (int) (kSR * 0.05);
        for (int s = (int) kSR * 2; s + win < r.getNumSamples(); s += win)
        {
            int zc = 0; double first = -1, last = -1;
            for (int i = s + 1; i < s + win; ++i)
                if (r.getSample (0, i - 1) < 0.0f && r.getSample (0, i) >= 0.0f)
                {
                    const double a = r.getSample (0, i - 1), b = r.getSample (0, i);
                    const double t = (i - 1) + (-a) / (b - a);
                    if (first < 0) first = t; last = t; ++zc;
                }
            if (zc > 2) { const double f = (zc - 1) * kSR / (last - first); lo = jmin (lo, f); hi = jmax (hi, f); }
        }
        const double spanCents = 1200.0 * std::log2 (hi / lo);
        check (spanCents > 25.0 && spanCents < 90.0,
               "drift 30 ct -> pitch swings " + String (spanCents, 1) + " ct peak-to-peak");
    }

    // 5. fragment recalls the past (output departs from the present)
    {
        MemoryMachineProcessor p; cleanSettings (p);
        setP (p, "fragment", 1.0f); setP (p, "stutterMs", 125);
        const auto r = render (p, loop, 256);
        int differ = 0, total = 0;
        for (int i = 4800; i < r.getNumSamples(); ++i, ++total)
            if (std::abs (r.getSample (0, i) - loop.getSample (0, i)) > 1e-3f) ++differ;
        const double frac = (double) differ / total;
        check (frac > 0.2 && frac < 0.95, "fragment 1 -> recalled audio " + String (frac * 100.0, 0) + "% of the time");
    }

    // 6. tempo-synced slices land on the grid (host playhead)
    {
        struct Head : AudioPlayHead
        {
            int64_t pos = 0;
            Optional<PositionInfo> getPosition() const override
            {
                PositionInfo i; i.setBpm (120.0); i.setIsPlaying (true);
                i.setPpqPosition ((double) pos / kSR * 2.0); i.setTimeInSamples (pos);
                return i;
            }
        } head;
        MemoryMachineProcessor p; cleanSettings (p);
        setP (p, "fragment", 1.0f); setP (p, "stutSync", 1); setP (p, "stutNote", 10); // 1/16
        p.setPlayHead (&head);
        p.prepareToPlay (kSR, 300);
        AudioBuffer<float> out (loop);
        MidiBuffer midi;
        for (int pos = 0; pos < out.getNumSamples(); pos += 300)
        {
            head.pos = pos;
            const int n = jmin (300, out.getNumSamples() - pos);
            AudioBuffer<float> view (out.getArrayOfWritePointers(), 2, pos, n);
            p.processBlock (view, midi);
        }

        // every recall onset (output leaves the dry signal after >= 10 ms of
        // being identical) must sit on a 1/16 line
        const int sixteenth = (int) (kSR * 0.125);
        int onsets = 0, offGrid = 0, same = 0;
        for (int i = (int) kSR; i < out.getNumSamples(); ++i)
        {
            const bool differs = std::abs (out.getSample (0, i) - loop.getSample (0, i)) > 1e-4f;
            if (differs && same >= 480)
            {
                ++onsets;
                const int d = i % sixteenth;
                if (d > 48 && sixteenth - d > 4) ++offGrid; // fade-in makes detection lag a few samples
            }
            same = differs ? 0 : same + 1;
        }
        check (onsets > 10 && offGrid == 0,
               "synced recalls start on the 1/16 grid (" + String (onsets) + " onsets, " + String (offGrid) + " off-grid)");
    }

    // 7. moving filter really moves (windowed level of filtered noise swings)
    {
        AudioBuffer<float> noise (2, (int) (kSR * 8));
        Random rn (3);
        for (int ch = 0; ch < 2; ++ch)
            for (int i = 0; i < noise.getNumSamples(); ++i)
                noise.setSample (ch, i, rn.nextFloat() * 0.6f - 0.3f);

        auto swing = [&] (float depth)
        {
            MemoryMachineProcessor p; cleanSettings (p);
            setP (p, "filterType", 1); setP (p, "filterHz", 600); setP (p, "filterReso", 0.3f);
            setP (p, "sweepDepth", depth); setP (p, "sweepRate", 0.5f); setP (p, "sweepShape", 0);
            const auto r = render (p, noise, 256);
            float lo = 1e9f, hi = 0.0f;
            const int win = (int) (kSR * 0.05);
            for (int s0 = (int) kSR; s0 + win < r.getNumSamples(); s0 += win)
            {
                const float rms = r.getRMSLevel (0, s0, win);
                lo = jmin (lo, rms); hi = jmax (hi, rms);
            }
            return hi / jmax (lo, 1e-6f);
        };
        const float still = swing (0.0f), moving = swing (1.0f);
        check (still < 1.6f && moving > 3.0f,
               "filter sweep: level swing " + String (still, 2) + "x static vs " + String (moving, 2) + "x moving");
    }

    // 8. rumination: memories of memories outlive the input; stable at maximum
    {
        AudioBuffer<float> burst (loop);
        const int stop = (int) (kSR * 6);
        for (int ch = 0; ch < 2; ++ch) burst.clear (ch, stop, burst.getNumSamples() - stop);

        auto tail = [&] (float fbAmt, float& peak)
        {
            MemoryMachineProcessor p; cleanSettings (p);
            setP (p, "fragment", 1.0f); setP (p, "stutterMs", 150); setP (p, "rumination", fbAmt);
            setP (p, "blur", 0.3f);
            const auto r = render (p, burst, 256);
            peak = r.getMagnitude (0, r.getNumSamples());
            return r.getRMSLevel (0, stop + (int) (kSR * 1.0), (int) (kSR * 2.0));
        };
        float pk0 = 0, pk1 = 0;
        const float t0 = tail (0.0f, pk0), t1 = tail (0.95f, pk1);
        check (t1 > 5.0f * t0 + 1e-4f, "rumination keeps recalling after the input stopped (tail "
                                         + String (t0, 4) + " -> " + String (t1, 4) + ")");
        check (std::isfinite (pk1) && pk1 < 1.5f, "rumination at maximum stays bounded (peak " + String (pk1, 2) + ")");
    }

    // 9. backwards / warp change what comes back, stay finite
    {
        MemoryMachineProcessor a, b; cleanSettings (a); cleanSettings (b);
        for (auto* q : { &a, &b }) { setP (*q, "fragment", 1.0f); setP (*q, "stutterMs", 200); }
        setP (b, "reverse", 1.0f); setP (b, "warp", 1.0f);
        const auto ra = render (a, loop, 256), rb = render (b, loop, 256);
        const float pk = rb.getMagnitude (0, rb.getNumSamples());
        check (maxDiff (ra, rb) > 0.05f && std::isfinite (pk) && pk < 1.5f,
               "backwards + warp recalls differ from plain ones, peak " + String (pk, 2));
    }

    // 10. user presets: save, list, load, delete; old sessions get defaults
    {
        auto dir = File::getSpecialLocation (File::tempDirectory).getChildFile ("mm-preset-test");
        dir.deleteRecursively();
        MemoryMachineProcessor p; p.setPresetFolder (dir);
        p.setCurrentProgram (10);
        setP (p, "filterHz", 2345.0f); setP (p, "rumination", 0.42f);
        const bool saved = p.saveUserPreset ("My: Memory?");    // illegal chars get cleaned
        const auto names = p.getUserPresetNames();

        std::vector<float> before;
        for (auto* prm : p.getParameters()) before.push_back (prm->getValue());
        p.setCurrentProgram (0);
        const bool loaded = names.size() == 1 && p.loadUserPreset (names[0]);
        bool same = true; size_t i = 0;
        for (auto* prm : p.getParameters()) same = same && std::abs (prm->getValue() - before[i++]) < 1e-6f;
        check (saved && loaded && same && p.isUserPreset() && p.getPresetName() == names[0],
               "user preset round trip (\"" + names.joinIntoString (",") + "\")");

        check (p.deleteUserPreset (names[0]) && p.getUserPresetNames().isEmpty(), "user preset delete");

        // a v0.2 session has none of the new parameters -> they must come back as defaults
        MemoryBlock mb; p.getStateInformation (mb);
        auto xml = AudioProcessor::getXmlFromBinary (mb.getData(), (int) mb.getSize());
        for (auto* e = xml->getFirstChildElement(); e != nullptr;)
        {
            auto* next = e->getNextElement();
            const auto id = e->getStringAttribute ("id");
            if (id == "filterType" || id == "filterHz" || id == "rumination") xml->removeChildElement (e, true);
            e = next;
        }
        MemoryBlock old; AudioProcessor::copyXmlToBinary (*xml, old);
        MemoryMachineProcessor q;
        setP (q, "rumination", 0.9f);
        q.setStateInformation (old.getData(), (int) old.getSize());
        auto* rum = q.apvts.getParameter ("rumination");
        check (std::abs (rum->getValue() - rum->getDefaultValue()) < 1e-6f
               && std::abs (q.apvts.getRawParameterValue ("blur")->load() - p.apvts.getRawParameterValue ("blur")->load()) < 1e-5f,
               "old session: kept values load, missing parameters fall back to defaults");
        dir.deleteRecursively();
    }

    // 10b. recalls join smoothly, including back to back
    // A chirp is analytically smooth, so any curvature in the output beyond its
    // own comes from an edit. Before the outgoing recall was crossfaded out, a
    // new recall starting at the same boundary jumped the read position while
    // the gain envelope was still wide open: a full polarity flip in one sample,
    // about 620x the input's own curvature.
    {
        const int len = (int) (kSR * 6.0);
        AudioBuffer<float> chirp (2, len);
        double ph = 0.0;
        for (int i = 0; i < len; ++i)
        {
            const double t = (double) i / kSR;
            ph += MathConstants<double>::twoPi * (180.0 + 40.0 * t) / kSR;
            const float v = (float) (0.5 * std::sin (ph));
            chirp.setSample (0, i, v); chirp.setSample (1, i, v);
        }
        auto worst = [] (const AudioBuffer<float>& b2, int from)
        {
            double m = 0.0;
            for (int ch = 0; ch < 2; ++ch)
                for (int i = from + 1; i < b2.getNumSamples() - 1; ++i)
                    m = jmax (m, std::abs ((double) b2.getSample (ch, i + 1)
                                           - 2.0 * b2.getSample (ch, i) + b2.getSample (ch, i - 1)));
            return m;
        };
        const double ref = worst (chirp, 0);
        double worstRatio = 0.0;
        for (float frag : { 0.5f, 1.0f })
        {
            MemoryMachineProcessor p; cleanSettings (p);
            setP (p, "fragment", frag); setP (p, "stutterMs", 60); setP (p, "jumpProb", 0.8f);
            const auto r = render (p, chirp, 256);
            worstRatio = jmax (worstRatio, worst (r, (int) kSR) / ref);
        }
        check (worstRatio < 20.0, "recall boundaries stay smooth (worst curvature "
                                  + String (worstRatio, 1) + "x the input's, was 620x)");
    }

    // ======================================================================
    // v0.3.1 regression tests. Each of these fails on v0.3.0.
    // ======================================================================

    auto sineBuf = [] (double seconds, double hz, float amp)
    {
        AudioBuffer<float> b ((int) 2, (int) (kSR * seconds));
        for (int i = 0; i < b.getNumSamples(); ++i)
        {
            const float v = amp * (float) std::sin (MathConstants<double>::twoPi * hz * i / kSR);
            b.setSample (0, i, v); b.setSample (1, i, v);
        }
        return b;
    };
    // largest |second difference| of channel 0 in [from, to): an edit shows up
    // as a spike far above a smooth signal's own curvature
    auto curvature = [] (const AudioBuffer<float>& b, int from, int to)
    {
        double m = 0.0;
        from = jmax (from, 1); to = jmin (to, b.getNumSamples() - 1);
        for (int i = from; i < to; ++i)
            m = jmax (m, std::abs ((double) b.getSample (0, i + 1) - 2.0 * b.getSample (0, i) + b.getSample (0, i - 1)));
        return m;
    };
    // render in 256-sample blocks; events change parameters at block starts
    struct Event { double t; std::function<void()> fn; };
    auto renderEvents = [] (MemoryMachineProcessor& p, const AudioBuffer<float>& in, std::vector<Event> evs)
    {
        AudioBuffer<float> out (in);
        trySeed (p, kTestSeed, 0);
        p.prepareToPlay (kSR, 256);
        MidiBuffer midi;
        size_t next = 0;
        for (int pos = 0; pos < out.getNumSamples(); pos += 256)
        {
            while (next < evs.size() && evs[next].t * kSR <= pos) evs[next++].fn();
            const int n = jmin (256, out.getNumSamples() - pos);
            AudioBuffer<float> view (out.getArrayOfWritePointers(), 2, pos, n);
            p.processBlock (view, midi);
        }
        return out;
    };

    // 13. (fix 1) switching filter type or rumination settings does not click
    {
        const auto sine = sineBuf (6.0, 220.0, 0.5f);
        const double own = curvature (sine, 1, sine.getNumSamples());
        auto win = [&] (const AudioBuffer<float>& r, double t) { return curvature (r, (int) (t * kSR), (int) ((t + 0.25) * kSR)); };
        auto before = [&] (const AudioBuffer<float>& r, double t) { return curvature (r, (int) ((t - 0.3) * kSR), (int) ((t - 0.02) * kSR)); };

        {   // filter: LP -> Off -> LP -> HP
            MemoryMachineProcessor p; cleanSettings (p);
            setP (p, "filterType", 1); setP (p, "sweepDepth", 0.0f);
            const auto r = renderEvents (p, sine, { { 1.0, [&] { setP (p, "filterType", 0); } },
                                                    { 2.0, [&] { setP (p, "filterType", 1); } },
                                                    { 3.0, [&] { setP (p, "filterType", 3); } } });
            const double lpOff = win (r, 1.0), offLp = win (r, 2.0), lpHp = win (r, 3.0);
            std::printf ("       curvature: input %.4f | LP->Off %.4f | Off->LP %.4f | LP->HP %.4f\n", own, lpOff, offLp, lpHp);
            check (lpOff < 3.0 * own && offLp < 3.0 * own && lpHp < 3.0 * own,
                   "filter type changes are crossfaded (worst " + String (jmax (lpOff, offLp, lpHp) / own, 1) + "x the input's curvature)");
        }
        {   // rumination: slice 180 -> 183 ms, then 80 % -> 0
            MemoryMachineProcessor p; cleanSettings (p);
            setP (p, "rumination", 0.8f); setP (p, "stutterMs", 180.0f);
            const auto r = renderEvents (p, sine, { { 2.0, [&] { setP (p, "stutterMs", 183.0f); } },
                                                    { 4.0, [&] { setP (p, "rumination", 0.0f); } } });
            const double b1 = before (r, 2.0), s1 = win (r, 2.0), b2 = before (r, 4.0), s2 = win (r, 4.0);
            std::printf ("       rumination: slice change %.4f -> %.4f | 80%%->0 %.4f -> %.4f\n", b1, s1, b2, s2);
            check (s1 < 2.0 * b1 && s2 < 2.0 * b2, "rumination slice / amount changes are smooth ("
                   + String (s1 / b1, 2) + "x, " + String (s2 / b2, 2) + "x the steady curvature)");
        }
        {   // fast changes: filter type every block, slice every block
            MemoryMachineProcessor p; cleanSettings (p);
            setP (p, "rumination", 0.6f); setP (p, "filterType", 1); setP (p, "sweepDepth", 0.0f);
            std::vector<Event> evs;
            Random rr (9);
            for (double t = 1.0; t < 3.0; t += 256.0 / kSR)
                evs.push_back ({ t, [&p, &rr] { setP (p, "filterType", (float) rr.nextInt (4));
                                                setP (p, "stutterMs", 150.0f + rr.nextFloat() * 60.0f); } });
            const auto r = renderEvents (p, sine, evs);
            const double steady = before (r, 1.0), busy = curvature (r, (int) kSR, (int) (3.2 * kSR));
            bool finite = true;
            for (int i = 0; i < r.getNumSamples(); ++i) finite = finite && std::isfinite (r.getSample (0, i));
            std::printf ("       fast changes: steady %.4f, during %.4f\n", steady, busy);
            check (finite && busy < 4.0 * jmax (steady, own), "rapid filter-type and slice changes stay smooth ("
                   + String (busy / jmax (steady, own), 2) + "x)");
        }
    }

    // 14. (fix 2) fragment density does not depend on the slice length's fraction
    {
        // Measured per sample (1-sample blocks) through the editor's recall flag.
        struct Head : AudioPlayHead
        {
            int64_t pos = 0; double bpm = 120.0;
            Optional<PositionInfo> getPosition() const override
            {
                PositionInfo i; i.setBpm (bpm); i.setIsPlaying (true);
                i.setPpqPosition ((double) pos / kSR * bpm / 60.0); i.setTimeInSamples (pos);
                return i;
            }
        };
        auto density = [&] (bool sync, float ms, double bpm, double& sliceOut)
        {
            Head head; head.bpm = bpm;
            MemoryMachineProcessor p; cleanSettings (p);
            setP (p, "fragment", 1.0f); setP (p, "stutterMs", ms);
            setP (p, "stutSync", sync ? 1.0f : 0.0f); setP (p, "stutNote", 10); // 1/16
            sliceOut = sync ? 0.25 * 60.0 / bpm * kSR : p.apvts.getRawParameterValue ("stutterMs")->load() * 0.001 * kSR;
            if (sync) p.setPlayHead (&head);
            trySeed (p, kTestSeed, 0);
            p.prepareToPlay (kSR, 1);
            AudioBuffer<float> one (2, 1);
            MidiBuffer midi;
            const int64_t total = (int64_t) (kSR * 90.0);
            int64_t on = 0;
            for (int64_t i = 0; i < total; ++i)
            {
                head.pos = i;
                one.setSample (0, 0, 0.1f); one.setSample (1, 0, 0.1f);
                p.processBlock (one, midi);
                on += p.recalling.load() ? 1 : 0;
            }
            p.setPlayHead (nullptr);
            return 100.0 * (double) on / (double) total;
        };
        struct Case { const char* name; bool sync; float ms; double bpm; };
        const Case cases[] = { { "free, integer slice",   false, 120.0f,       120.0 },
                               { "free, fractional slice", false, 120.008333f, 120.0 },
                               { "sync 1/16 @ 120 BPM",    true,  120.0f,      120.0 },
                               { "sync 1/16 @ 121 BPM",    true,  120.0f,      121.0 },
                               { "sync 1/16 @ 133 BPM",    true,  120.0f,      133.0 } };
        double lo = 100.0, hi = 0.0;
        for (const auto& c : cases)
        {
            double slice = 0.0;
            const double d = density (c.sync, c.ms, c.bpm, slice);
            std::printf ("       %-24s slice %8.2f samples: %.1f %% recalling\n", c.name, slice, d);
            lo = jmin (lo, d); hi = jmax (hi, d);
        }
        // expected 0.45*2.5 / (0.45*2.5 + 0.55) = 67.2 %
        check (lo > 63.0 && hi < 71.5, "fragment density ~67 % at every slice length and tempo ("
               + String (lo, 1) + "-" + String (hi, 1) + " %)");
    }

    // 15. (fix 3) every instance rolls its own dice, and a copied state does not copy them
    {
        MemoryMachineProcessor a, b;
        const auto ra = render (a, loop, 256, false), rb = render (b, loop, 256, false);
        MemoryBlock st; a.getStateInformation (st);
        MemoryMachineProcessor c; c.setStateInformation (st.getData(), (int) st.getSize());
        const auto rc = render (c, loop, 256, false);
        const auto rA = render (a, loop, 256, false); // same instance again (fresh prepare)
        std::printf ("       difference a/b %.3f, a/copy %.3f\n", maxDiff (ra, rb), maxDiff (rA, rc));
        check (maxDiff (ra, rb) > 0.01f && maxDiff (rA, rc) > 0.01f,
               "two instances (and a duplicated track) recall at different moments");
    }

    // 16. (fix 4) the reported tail covers what actually rings on
    {
        AudioBuffer<float> burst (2, (int) (kSR * 40.0));
        burst.clear();
        for (int ch = 0; ch < 2; ++ch) burst.copyFrom (ch, 0, loop, ch, 0, (int) (kSR * 4.0));
        const int inputEnd = (int) (kSR * 4.0);

        // several dice per preset: how long a tail rings depends on the recalls
        bool ok = true;
        for (int prog : { 0, 3, 4, 6, 11 }) // Default, Childhood, Deja-vu, Fading Away, Rumination
        {
            double worst = 0.0, rep = 0.0;
            for (uint32 sd = 1; sd <= 4; ++sd)
            {
                MemoryMachineProcessor p; p.setCurrentProgram (prog);
                const auto r = [&] { trySeed (p, 1000u + sd, 0); return 0; } ();
                ignoreUnused (r);
                AudioBuffer<float> out (burst);
                p.prepareToPlay (kSR, 256);
                MidiBuffer midi;
                for (int pos = 0; pos < out.getNumSamples(); pos += 256)
                {
                    AudioBuffer<float> view (out.getArrayOfWritePointers(), 2, pos, jmin (256, out.getNumSamples() - pos));
                    p.processBlock (view, midi);
                }
                int last = inputEnd;
                for (int ch = 0; ch < 2; ++ch)
                    for (int i = inputEnd; i < out.getNumSamples(); ++i)
                        if (std::abs (out.getSample (ch, i)) > 0.001f) last = jmax (last, i); // -60 dBFS
                worst = jmax (worst, (last - inputEnd) / kSR);
                rep = p.getTailLengthSeconds();
            }
            std::printf ("       %-12s rings up to %.2f s to -60 dBFS (4 seeds), reports %.2f s\n",
                         MemoryMachineProcessor().getProgramName (prog).toRawUTF8(), worst, rep);
            ok = ok && rep >= worst && rep <= 30.0;
        }
        MemoryMachineProcessor clean; cleanSettings (clean);
        const double cleanTail = clean.getTailLengthSeconds();
        check (ok && cleanTail < 0.05, "tail length matches the settings (clean: " + String (cleanTail, 3) + " s)");
    }

    // 17. (fix 6) a NaN or Inf at the input does not kill a channel
    {
        auto in = sineBuf (5.0, 220.0, 0.5f);
        in.setSample (0, (int) kSR, std::numeric_limits<float>::quiet_NaN());
        in.setSample (1, (int) kSR + 1, std::numeric_limits<float>::infinity());
        in.setSample (0, (int) (1.5 * kSR), -std::numeric_limits<float>::infinity());
        MemoryMachineProcessor p; p.setCurrentProgram (10); // Backwards Dream: filter, recalls, drift
        setP (p, "rumination", 0.5f); setP (p, "mix", 0.6f);
        const auto r = render (p, in, 256);
        int bad = 0;
        for (int ch = 0; ch < 2; ++ch)
            for (int i = 0; i < r.getNumSamples(); ++i) bad += std::isfinite (r.getSample (ch, i)) ? 0 : 1;
        const float l = bad ? 0.0f : r.getRMSLevel (0, (int) (4 * kSR), (int) kSR);
        const float rr = bad ? 0.0f : r.getRMSLevel (1, (int) (4 * kSR), (int) kSR);
        std::printf ("       non-finite output samples: %d, RMS in the last second L %.3f R %.3f\n", bad, l, rr);
        check (bad == 0 && l > 0.05f && rr > 0.05f, "NaN/Inf input is replaced by silence, both channels keep working");
    }

    // 11. every preset finite, bounded; write demos
    MemoryMachineProcessor probe;
    writeWav (outDir.getChildFile ("00_dry.wav"), loop);
    for (int i = 0; i < probe.getNumPrograms(); ++i)
    {
        MemoryMachineProcessor p; p.setCurrentProgram (i);
        const auto r = render (p, loop, 441);
        float peak = 0; bool finite = true;
        for (int ch = 0; ch < 2; ++ch)
            for (int s = 0; s < r.getNumSamples(); ++s)
            {
                const float v = r.getSample (ch, s);
                if (! std::isfinite (v)) finite = false;
                peak = jmax (peak, std::abs (v));
            }
        const auto name = p.getProgramName (i);
        check (finite && peak < 1.5f, "preset '" + name + "' finite, peak " + String (peak, 2));
        writeWav (outDir.getChildFile (String (i + 1).paddedLeft ('0', 2) + "_" + name.replaceCharacter (' ', '_') + ".wav"), r);
    }

    // 12. editor builds and paints (snapshot for the README)
    {
        MemoryMachineProcessor p;
        std::unique_ptr<AudioProcessorEditor> ed (p.createEditor());
        check (ed != nullptr && ed->getWidth() > 0, "editor opens");
        if (ed != nullptr)
        {
            auto img = ed->createComponentSnapshot (ed->getLocalBounds(), true, 2.0f);
            auto f = outDir.getChildFile ("screenshot.png"); f.deleteFile();
            FileOutputStream os (f); PNGImageFormat png; png.writeImageToStream (img, os);
        }
    }

    std::printf ("\n%s (%d failure%s)\n", failures == 0 ? "ALL PASSED" : "FAILED", failures, failures == 1 ? "" : "s");
    return failures == 0 ? 0 : 1;
}
