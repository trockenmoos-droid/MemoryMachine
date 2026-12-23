// MemoryEngine.h — the DSP core of Memory Machine.
//
// A degrader modelled on how memory fails: the sound blurs, loses
// resolution, drifts in pitch, drops out, and fragments of the recent past
// come back — sometimes from the wrong place ("déjà-vu"), backwards, at the
// wrong speed, or as memories of memories ("rumination").
//
// Everything is decided per sample, never per audio block, so the effect
// behaves identically at any host buffer size.

#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

namespace mm
{

enum FilterType  { filterOff = 0, filterLP, filterBP, filterHP };
enum SweepShape  { shapeSine = 0, shapeDrift, shapeSteps, shapeEnvelope };

struct Params
{
    float blur       = 0.35f;  // 0..1  lowpass amount
    float bits       = 12.0f;  // 4..24 (24 = off)
    float downsample = 4.0f;   // 1..16 sample-and-hold factor
    float fragment   = 0.25f;  // 0..1  how often memories repeat
    float stutterMs  = 120.0f; // free-running slice length
    bool  sync       = false;  // slice length from host tempo
    int   note       = 9;      // index into kNoteBeats
    float memorySec  = 3.0f;   // how far back recall can reach
    float driftCents = 8.0f;   // wow/flutter depth
    float driftHz    = 0.4f;   // wow rate (flutter runs 6x faster)
    float forget     = 0.1f;   // 0..1  dropout amount
    float jumpProb   = 0.2f;   // chance a recall comes from further back
    float jumpDepth  = 0.75f;  // how far back such a recall may reach
    float mix        = 0.5f;
    float outDB      = -3.0f;

    // moving filter (wet path)
    int   filterType = filterOff;
    float filterHz   = 1200.0f;
    float filterReso = 0.3f;   // 0..1
    float sweepDepth = 0.5f;   // 0..1 = ±0..4 octaves
    float sweepHz    = 0.25f;
    int   sweepShape = shapeSine;

    // weird
    float reverse    = 0.0f;   // chance a recall plays backwards
    float warp       = 0.0f;   // chance a recall plays at another speed
    float rumination = 0.0f;   // 0..0.95 output written back one slice later
};

struct HostTime
{
    double bpm     = 120.0;
    bool   playing = false;
    bool   hasPpq  = false;
    double ppq     = 0.0;      // at the first sample of the block
};

// 1/1, 1/2, 1/2., 1/2T, 1/4, 1/4., 1/4T, 1/8, 1/8., 1/8T, 1/16, 1/16., 1/16T, 1/32
static constexpr double kNoteBeats[] = { 4.0, 2.0, 3.0, 4.0 / 3.0, 1.0, 1.5, 2.0 / 3.0,
                                         0.5, 0.75, 1.0 / 3.0, 0.25, 0.375, 1.0 / 6.0, 0.125 };
static constexpr int kNumNotes = (int) (sizeof (kNoteBeats) / sizeof (kNoteBeats[0]));

class Engine
{
public:
    static constexpr double kMaxMemorySec = 8.0;
    static constexpr double kMaxSliceSec  = 4.0;
    static constexpr double kMaxSpeed     = 2.0;
    static constexpr double kMaxDriftSec  = 0.25;
    static constexpr double kMaxTailSec   = 30.0;

    void prepare (double sampleRate, int numChannels)
    {
        sr = sampleRate;
        channels = juce::jmax (1, numChannels);
        // memory window + a slice read at double speed + up to 2 slices of repeats
        bufLen = (int) std::ceil ((kMaxMemorySec + kMaxSpeed * kMaxSliceSec + 2.0 * kMaxSliceSec
                                   + kMaxDriftSec + 0.1) * sr);
        mem.assign ((size_t) channels, std::vector<float> ((size_t) bufLen, 0.0f));
        const auto zero = std::vector<float> ((size_t) channels, 0.0f);
        lp1 = lp2 = held = zero;
        ruLen = (int) std::ceil (kMaxSliceSec * sr) + 2;
        ruMem.assign ((size_t) channels, std::vector<float> ((size_t) ruLen, 0.0f));
        ic1.assign ((size_t) channels, 0.0); ic2.assign ((size_t) channels, 0.0);

        smoothK  = 1.0 - std::exp (-1.0 / (0.05 * sr));        // ~50 ms parameter smoothing
        fadeStep = 1.0f / (float) juce::jmax (1.0, 0.006 * sr); // 6 ms gate / stutter fades
        envAtt   = 1.0 - std::exp (-1.0 / (0.005 * sr));
        envRel   = 1.0 - std::exp (-1.0 / (0.15 * sr));
        reset();
    }

    void reset()
    {
        for (auto& c : mem) std::fill (c.begin(), c.end(), 0.0f);
        for (auto* v : { &lp1, &lp2, &held }) std::fill (v->begin(), v->end(), 0.0f);
        for (auto& c : ruMem) std::fill (c.begin(), c.end(), 0.0f);
        std::fill (ic1.begin(), ic1.end(), 0.0); std::fill (ic2.begin(), ic2.end(), 0.0);
        now = 0;
        wowPhase = flutterPhase = 0.0;
        sWowAmp = sFlutAmp = 0.0;
        sLpCoef = -1.0; sMix = -1.0; sGain = -1.0; sLogHz = -1.0; sReso = -1.0;
        holdCounter = 0;
        stut = {};
        prev = {};
        stutGain = 0.0f; prevGain = 0.0f;
        lastGridIndex = INT64_MIN;
        gate = 1.0f; gateClosedFor = 0; gateTick = 0;
        sweepPhase = 0.0; rndPrev = rndNext = 0.0f; env = 0.0;
        freePhase = 0.0;
        sFb = 0.0;
        ruDelay = -1; ruPrevDelay = 0; ruFade = 1.0f;
        filtCur = filterOff; filtPrev = filterOff; filtFade = 1.0f;
        rng.seed (seed);
    }

    /** Each instance should get its own seed, or identical tracks drop out and
        recall in lockstep. The seed is reapplied on every reset (prepare), so a
        fixed seed gives reproducible renders for tests. */
    void setSeed (uint32_t newSeed) { seed = newSeed; rng.seed (seed); }

    /** How long the output can keep sounding after the input stops, in seconds,
        for these settings (drift delay, recall reach, rumination down to -60 dB,
        filter ringing). Capped at kMaxTailSec. */
    static double tailSeconds (const Params& p, double bpm)
    {
        if (p.mix < 1.0e-3f) return 0.0;
        const double sliceBeats = kNoteBeats[juce::jlimit (0, kNumNotes - 1, p.note)];
        const double slice = juce::jlimit (16.0 / 48000.0, kMaxSliceSec,
                                           p.sync ? sliceBeats * 60.0 / juce::jlimit (20.0, 999.0, bpm)
                                                  : (double) p.stutterMs * 0.001);
        // drift: delay = A·(1 + sin) reaches twice the summed amplitudes
        const double r = std::pow (2.0, (double) p.driftCents / 1200.0) - 1.0;
        const double wowHz = juce::jlimit (0.01, 5.0, (double) p.driftHz);
        const double flutHz = juce::jlimit (0.1, 30.0, wowHz * 6.0);
        const double twoPi = juce::MathConstants<double>::twoPi;
        double t = 2.0 * juce::jmin (kMaxDriftSec, 0.7 * r / (twoPi * wowHz) + 0.3 * r / (twoPi * flutHz));

        // recalls: a recall can start up to one memory window after the input
        // ended and still find it, then repeats for up to 4 loops
        if (p.fragment > 0.001f)
        {
            const double mem = juce::jlimit (slice, kMaxMemorySec, (double) p.memorySec);
            const int loops = juce::jmin (4, 1 + (int) (1.0f + 3.0f * p.fragment));
            t += mem + loops * slice;
        }
        // rumination: each pass is at most fb loud and takes one slice. A
        // déjà-vu recall can fetch older, louder loop content from up to
        // jumpDepth·memory back and so set the decay back; that reach is added
        // to every pass as an upper bound (measured: 4-17 s for the Rumination
        // preset depending on the dice, this reports the 30 s cap).
        const float fb = juce::jlimit (0.0f, 0.95f, p.rumination);
        if (fb > 0.001f)
        {
            double perPass = slice;
            if (p.fragment > 0.001f)
                perPass += (double) p.jumpProb * (double) p.jumpDepth
                           * juce::jlimit (slice, kMaxMemorySec, (double) p.memorySec);
            t += std::log (1.0e-3) / std::log ((double) fb) * perPass;
        }

        // resonant filter ringing at its lowest swept frequency (-60 dB = 6.9 τ)
        if (p.filterType != filterOff)
        {
            const double k = 2.0 - 1.96 * juce::jlimit (0.0f, 1.0f, p.filterReso);
            const double fLow = juce::jmax (20.0, (double) p.filterHz * std::pow (2.0, -4.0 * juce::jlimit (0.0f, 1.0f, p.sweepDepth)));
            t += 6.9 * 2.0 / (k * twoPi * fLow);
        }
        return juce::jmin (t, kMaxTailSec);
    }

    void process (juce::AudioBuffer<float>& buffer, const Params& p, const HostTime& ht)
    {
        const int numCh = juce::jmin (channels, buffer.getNumChannels());
        const int numSamples = buffer.getNumSamples();
        if (numCh == 0 || numSamples == 0) return;

        const double twoPi = juce::MathConstants<double>::twoPi;

        // ---- per-block targets (smoothed per sample below) ----------------
        const double bpm = juce::jlimit (20.0, 999.0, ht.bpm > 0.0 ? ht.bpm : 120.0);
        const double sliceBeats = kNoteBeats[juce::jlimit (0, kNumNotes - 1, p.note)];
        double slice = p.sync ? sliceBeats * 60.0 / bpm * sr : (double) p.stutterMs * 0.001 * sr;
        slice = juce::jlimit (16.0, kMaxSliceSec * sr, slice);
        const double memSamps = juce::jlimit (slice, kMaxMemorySec * sr, (double) p.memorySec * sr);

        // Pitch drift: a sinusoidal delay modulation of amplitude A at rate f
        // gives a peak pitch ratio of 1 ± 2πfA, so A = r / (2πf).
        const double r        = std::pow (2.0, (double) p.driftCents / 1200.0) - 1.0;
        const double wowHz    = juce::jlimit (0.01, 5.0, (double) p.driftHz);
        const double flutHz   = juce::jlimit (0.1, 30.0, wowHz * 6.0);
        double wowAmp  = 0.7 * r / (twoPi * wowHz)  * sr;
        double flutAmp = 0.3 * r / (twoPi * flutHz) * sr;
        const double cap = kMaxDriftSec * sr;
        if (wowAmp + flutAmp > cap) { const double s = cap / (wowAmp + flutAmp); wowAmp *= s; flutAmp *= s; }

        // Blur: log-mapped 20 kHz → 500 Hz; exactly 0 means the filter is out.
        const double blurAmt = juce::jlimit (0.0, 1.0, (double) p.blur);
        const double cutoff = 20000.0 * std::pow (500.0 / 20000.0, blurAmt);
        const double lpCoef = blurAmt < 1.0e-3 ? 1.0
            : 1.0 - std::exp (-twoPi * juce::jmin (cutoff, 0.45 * sr) / sr);

        const int  holdN     = juce::jlimit (1, 16, (int) std::lround (p.downsample));
        const int  qBits     = juce::jlimit (4, 24, (int) std::lround (p.bits));
        const bool crush     = qBits < 24;
        const float qLevels  = (float) (1 << (qBits - 1));
        const double mixT    = juce::jlimit (0.0f, 1.0f, p.mix);
        const double gainT   = juce::Decibels::decibelsToGain ((double) p.outDB);

        // moving filter
        const int    fType   = juce::jlimit (0, 3, p.filterType);
        const double logHzT  = std::log2 (juce::jlimit (20.0, 20000.0, (double) p.filterHz));
        const double resoT   = juce::jlimit (0.0f, 1.0f, p.filterReso);
        const double octaves = 4.0 * juce::jlimit (0.0f, 1.0f, p.sweepDepth);
        const double sweepHz = juce::jlimit (0.01, 20.0, (double) p.sweepHz);
        const int    shape   = juce::jlimit (0, 3, p.sweepShape);
        const double fbT     = juce::jlimit (0.0f, 0.95f, p.rumination);
        const int    ruTarget = (int) std::llround (slice);
        const float  xfStep  = 1.0f / (float) juce::jmax (1.0, 0.01 * sr); // 10 ms crossfades

        if (sLpCoef < 0.0)
        {
            sLpCoef = lpCoef; sMix = mixT; sGain = gainT; sWowAmp = wowAmp; sFlutAmp = flutAmp;
            sLogHz = logHzT; sReso = resoT;
        }

        const bool   useGrid    = p.sync && ht.hasPpq && ht.playing;
        const double ppqPerSamp = bpm / (60.0 * sr);
        const int    gateTickLen = juce::jmax (1, (int) (0.04 * sr));

        for (int n = 0; n < numSamples; ++n)
        {
            // ---- smoothing ------------------------------------------------
            sWowAmp  += (wowAmp  - sWowAmp)  * smoothK;
            sFlutAmp += (flutAmp - sFlutAmp) * smoothK;
            sLpCoef  += (lpCoef  - sLpCoef)  * smoothK;
            sMix     += (mixT    - sMix)     * smoothK;
            sGain    += (gainT   - sGain)    * smoothK;
            sLogHz   += (logHzT  - sLogHz)   * smoothK;
            sReso    += (resoT   - sReso)    * smoothK;
            sFb      += (fbT     - sFb)      * smoothK;

            // ---- write the present into memory -----------------------------
            // rumination: what came out one slice ago is written back, so the
            // memory keeps circling, a little more worn on every pass.
            //
            // A new slice length moves the read point; jumping it would be an
            // edit that keeps circling in the loop, so the old and new read
            // points are crossfaded over 10 ms. Changes that arrive during a
            // fade are taken up when it ends.
            if (ruDelay < 0) ruDelay = ruTarget;
            if (ruFade >= 1.0f && ruTarget != ruDelay) { ruPrevDelay = ruDelay; ruDelay = ruTarget; ruFade = 0.0f; }
            const float ruW = ruFade >= 1.0f ? 1.0f : 0.5f - 0.5f * std::cos (juce::MathConstants<float>::pi * ruFade);
            const int w  = (int) (now % bufLen);
            const int wr = (int) (now % ruLen);
            const int rd  = (int) ((now - ruDelay + ruLen) % ruLen);
            const int rdP = (int) ((now - ruPrevDelay + ruLen) % ruLen);
            const float fb = (float) sFb;
            for (int ch = 0; ch < numCh; ++ch)
            {
                float in = buffer.getSample (ch, n);
                // A single NaN or Inf would live on in memory and filter state and
                // silence the channel for good: treat it as silence, dry path too.
                if (! isFinite (in)) { in = 0.0f; buffer.setSample (ch, n, 0.0f); }
                if (fb > 1.0e-6f)
                {
                    const auto& rm = ruMem[(size_t) ch];
                    float back = rm[(size_t) rd];
                    if (ruW < 1.0f) back = rm[(size_t) rdP] + (back - rm[(size_t) rdP]) * ruW;
                    in += std::tanh (fb * back);
                }
                mem[(size_t) ch][(size_t) w] = in;
            }
            if (ruFade < 1.0f) ruFade = juce::jmin (1.0f, ruFade + xfStep);

            // ---- drift ----------------------------------------------------
            wowPhase += wowHz / sr;   if (wowPhase >= 1.0) wowPhase -= 1.0;
            flutterPhase += flutHz / sr; if (flutterPhase >= 1.0) flutterPhase -= 1.0;
            // delay ≥ 0 always: offset by the amplitudes, so drift 0 means no delay at all
            const double delay = sWowAmp  * (1.0 + std::sin (twoPi * wowPhase))
                               + sFlutAmp * (1.0 + std::sin (twoPi * flutterPhase));

            // ---- fragment / recall scheduling ------------------------------
            bool boundary;
            if (useGrid)
            {
                const double ppqHere = ht.ppq + n * ppqPerSamp;
                const auto idx = (int64_t) std::floor (ppqHere / sliceBeats);
                boundary = (idx != lastGridIndex);
                lastGridIndex = idx;
            }
            else
            {
                // carries the fraction, so the average spacing is exactly one
                // slice (rounding each slice drifted against the recall loops)
                boundary = (freePhase <= 0.0);
                if (boundary) freePhase += slice;
                freePhase -= 1.0;
                lastGridIndex = INT64_MIN;
            }

            // With a fractional slice length the recall's last loop can end a
            // sample or two after the boundary. Treat such a recall as finished
            // here, otherwise it blocks the next one (the outgoing recall is
            // then crossfaded out in startRecall).
            if (boundary && stut.active && stut.loopsLeft <= 1 && stut.len - stut.pos <= 2.0)
                stut.active = false;

            if (boundary && ! stut.active && p.fragment > 0.001f
                && uni() < 0.45f * p.fragment)
                startRecall (slice, memSamps, p);

            // ---- forget: dropouts -----------------------------------------
            if (gateClosedFor > 0) --gateClosedFor;
            if (++gateTick >= gateTickLen)
            {
                gateTick = 0;
                if (gateClosedFor == 0 && p.forget > 0.001f && uni() < 0.3f * p.forget * p.forget + 0.05f * p.forget)
                    gateClosedFor = (int) ((0.03 + uni() * 0.25) * (0.5 + p.forget) * sr);
            }
            const float gateT = gateClosedFor > 0 ? 0.0f : 1.0f;
            gate += juce::jlimit (-fadeStep, fadeStep, gateT - gate);

            // ---- stutter envelope ------------------------------------------
            const float stutT = stut.active ? 1.0f : 0.0f;
            stutGain += juce::jlimit (-fadeStep, fadeStep, stutT - stutGain);

            // ---- filter modulation (shared by both channels) ----------------
            // The filter always runs, also when off, so its state follows the
            // signal and switching it in starts from a settled state. LP, BP and
            // HP are taps of the same state; a type change crossfades the taps.
            if (filtFade >= 1.0f && fType != filtCur) { filtPrev = filtCur; filtCur = fType; filtFade = 0.0f; }
            const float filtW = filtFade >= 1.0f ? 1.0f : 0.5f - 0.5f * std::cos (juce::MathConstants<float>::pi * filtFade);
            double svfG = 0.0, svfK = 2.0;
            {
                double inLevel = 0.0;
                for (int ch = 0; ch < numCh; ++ch) inLevel = juce::jmax (inLevel, (double) std::abs (buffer.getSample (ch, n)));
                env += (inLevel - env) * (inLevel > env ? envAtt : envRel);

                sweepPhase += sweepHz / sr;
                bool wrapped = false;
                if (sweepPhase >= 1.0) { sweepPhase -= 1.0; wrapped = true; }
                if (wrapped) { rndPrev = rndNext; rndNext = uni() * 2.0f - 1.0f; }

                double mod = 0.0;
                switch (shape)
                {
                    case shapeSine:  mod = std::sin (twoPi * sweepPhase); break;
                    case shapeDrift: mod = rndPrev + (rndNext - rndPrev) * 0.5 * (1.0 - std::cos (juce::MathConstants<double>::pi * sweepPhase)); break;
                    case shapeSteps: mod = rndNext; break;
                    default:         mod = juce::jlimit (0.0, 1.0, env * 3.0); break; // opens with the input
                }
                const double hz = juce::jlimit (20.0, 0.45 * sr, std::pow (2.0, sLogHz + octaves * mod));
                svfG = std::tan (juce::MathConstants<double>::pi * hz / sr);
                svfK = 2.0 - 1.96 * sReso;
            }

            // ---- per channel -----------------------------------------------
            const bool takeHold = (holdCounter == 0);
            for (int ch = 0; ch < numCh; ++ch)
            {
                const float x = buffer.getSample (ch, n);
                float y = read (ch, (double) now - delay);

                if (stutGain > 0.0f)
                {
                    float s = recallSample (stut, ch, delay);
                    if (prevGain > 0.0f)
                    {
                        const float ps = recallSample (prev, ch, delay);
                        s = ps + (s - ps) * (1.0f - prevGain);
                    }
                    y += (s - y) * stutGain;
                }

                // blur: two one-poles (12 dB/oct)
                const float c = (float) sLpCoef;
                lp1[(size_t) ch] += c * (y - lp1[(size_t) ch]);
                lp2[(size_t) ch] += c * (lp1[(size_t) ch] - lp2[(size_t) ch]);
                y = lp2[(size_t) ch];

                // resolution loss
                if (takeHold) held[(size_t) ch] = y;
                y = held[(size_t) ch];
                // rumination tap: the worn signal, before the moving filter.
                // Quantised towards zero (not rounded): rounding keeps a
                // 1-LSB value alive in the loop forever (0.8 LSB rounds back up
                // to 1 LSB), a limit cycle that never decays.
                ruMem[(size_t) ch][(size_t) wr] = (crush ? std::trunc (y * qLevels) / qLevels : y) * gate;
                if (crush) y = std::round (y * qLevels) / qLevels;

                const auto taps = svf (ch, y, svfG, svfK);
                const float yCur = tap (taps, y, filtCur);
                y = filtW < 1.0f ? tap (taps, y, filtPrev) + (yCur - tap (taps, y, filtPrev)) * filtW : yCur;

                y *= gate;

                const float m = (float) sMix;
                buffer.setSample (ch, n, ((1.0f - m) * x + m * y) * (float) sGain);
            }

            if (filtFade < 1.0f) filtFade = juce::jmin (1.0f, filtFade + xfStep);
            holdCounter = (holdCounter + 1) % holdN;
            advanceRecall();
            ++now;
        }
    }

    bool isRecalling() const { return stut.active; }

private:
    struct Recall
    {
        bool    active    = false;
        int64_t start     = 0;   // absolute sample index of the source span start
        double  len       = 0;   // playback length of one loop
        double  span      = 0;   // source length = len * speed
        double  speed     = 1.0;
        bool    reverse   = false;
        double  pos       = 0;   // playback position inside the loop
        int     loopsLeft = 0;
        int     xfade     = 0;
    };

    void startRecall (double slice, double memSamps, const Params& p)
    {
        stut.speed   = 1.0;
        stut.reverse = uni() < p.reverse;
        if (uni() < p.warp)
        {
            // misremembered tempo: octave down, octave up, or a fifth up
            const float w = uni();
            stut.speed = w < 0.45f ? 0.5 : (w < 0.8f ? 2.0 : 1.5);
        }
        stut.len  = slice;
        stut.span = slice * stut.speed;

        double back = stut.span; // default: the span that just happened
        if (uni() < p.jumpProb)
        {
            // déjà-vu: somewhere further back in the memory window
            const double room = juce::jmax (0.0, memSamps - stut.span);
            back = stut.span + uni() * p.jumpDepth * room;
        }
        // A recall can begin at the very boundary where the last one ended, with
        // the gain envelope still wide open. Jumping the read position straight
        // to another part of memory is a hard edit and clicks, so the outgoing
        // recall is kept alive for a few milliseconds and crossfaded out.
        if (stut.active || stutGain > 0.0f)
        {
            prev = stut;
            prev.active = false;   // runs on past its loop end, no further looping
            prevGain = 1.0f;
        }

        stut.active    = true;
        stut.start     = now - (int64_t) std::llround (back);
        stut.pos       = 0.0;
        // 1..4 repeats, but never so many that the source gets overwritten
        const int maxLoops = juce::jmax (1, (int) (2.0 * kMaxSliceSec * sr / slice));
        stut.loopsLeft = juce::jmin (maxLoops, 1 + (int) (uni() * (1.0f + 3.0f * p.fragment)));
        stut.xfade     = (int) juce::jmin (0.005 * sr, slice * 0.25);
    }

    float recallSample (const Recall& r, int ch, double delay) const
    {
        const double base = (double) r.start - delay;
        const bool plain = ! r.reverse && r.speed == 1.0;
        const double off = r.reverse ? r.span - r.pos * r.speed : r.pos * r.speed;
        float s = read (ch, base + off);

        if (plain)
        {
            // Fade the slice start in against the audio that originally
            // followed the slice end, so loop boundaries are seamless.
            if (r.pos < r.xfade)
            {
                const float t = (float) (r.pos / r.xfade);
                const float tail = read (ch, base + r.len + r.pos);
                s = tail + (s - tail) * t;
            }
        }
        else
        {
            // backwards or re-pitched loops have no natural continuation:
            // a short window at both ends keeps them click-free. Once the last
            // loop is done the gain envelope performs the fade, so the window
            // must not pull the signal to zero on top of it.
            const double toEnd = r.active ? r.len - r.pos : (double) r.xfade;
            const double edge = juce::jmin (r.pos, toEnd);
            if (edge < r.xfade) s *= (float) juce::jmax (0.0, edge / r.xfade);
        }
        return s;
    }

    void advanceRecall()
    {
        // The gain envelope keeps the recall audible for a few milliseconds after
        // the last loop ends. The read position has to keep moving through that
        // fade: frozen, it repeats one sample, and a held value decaying to zero
        // over 6 ms is a low-frequency thump rather than a clean fade. Past the
        // loop end a plain recall simply reads the audio that followed it.
        if (prevGain > 0.0f) { prev.pos += 1.0; prevGain = juce::jmax (0.0f, prevGain - fadeStep); }

        if (! stut.active)
        {
            if (stutGain > 0.0f) stut.pos += 1.0;
            return;
        }
        stut.pos += 1.0;
        if (stut.pos >= stut.len)
        {
            stut.pos -= stut.len;
            if (--stut.loopsLeft <= 0) stut.active = false; // envelope fades it out
        }
    }

    struct Taps { double lp, bp, hp; };

    // Topology-preserving state-variable filter (Zavalishin). All three
    // responses come from the same state.
    Taps svf (int ch, double v0, double g, double k)
    {
        auto& a = ic1[(size_t) ch];
        auto& b = ic2[(size_t) ch];
        const double a1 = 1.0 / (1.0 + g * (g + k));
        const double a2 = g * a1;
        const double a3 = g * a2;
        const double v3 = v0 - b;
        const double v1 = a1 * a + a2 * v3;
        const double v2 = b + a2 * a + a3 * v3;
        a = 2.0 * v1 - a;
        b = 2.0 * v2 - b;
        // Bandpass: level-compensated so narrow settings don't vanish
        // (energy of v1·√k stays roughly constant over resonance) + 6 dB.
        return { v2, 2.0 * v1 * std::sqrt (k), v0 - k * v1 - v2 };
    }

    static float tap (const Taps& t, float dry, int type)
    {
        switch (type)
        {
            case filterLP: return softLimit ((float) t.lp);
            case filterBP: return softLimit ((float) t.bp);
            case filterHP: return softLimit ((float) t.hp);
            default:       return dry;
        }
    }

    static bool isFinite (float x)
    {
        // bit test instead of std::isfinite, which fast-math builds may fold away
        uint32_t u; std::memcpy (&u, &x, sizeof (u));
        return (u & 0x7f800000u) != 0x7f800000u;
    }

    // Transparent below 0.7, smooth (C1) saturation towards ±1 above —
    // keeps self-oscillating resonance from blowing up the output.
    static float softLimit (float x)
    {
        const float ax = std::abs (x);
        if (ax <= 0.7f) return x;
        return std::copysign (0.7f + 0.3f * std::tanh ((ax - 0.7f) / 0.3f), x);
    }

    float read (int ch, double absPos) const
    {
        // never read the future or beyond the buffer
        absPos = juce::jlimit ((double) (now - bufLen + 2), (double) now, absPos);
        const double fl = std::floor (absPos);
        const auto i0 = (int64_t) fl;
        const float frac = (float) (absPos - fl);
        const auto& b = mem[(size_t) ch];
        const float a = b[(size_t) (((i0 % bufLen) + bufLen) % bufLen)];
        if (frac <= 0.0f) return a; // exact sample: skip the second read
        const float c = b[(size_t) ((((i0 + 1) % bufLen) + bufLen) % bufLen)];
        return a + (c - a) * frac;
    }

    float uni() { return dist (rng); }

    double sr = 44100.0;
    int channels = 2, bufLen = 1;
    std::vector<std::vector<float>> mem;
    std::vector<float> lp1, lp2, held;
    std::vector<std::vector<float>> ruMem;   // worn output, for rumination
    int ruLen = 1;
    std::vector<double> ic1, ic2;
    int64_t now = 0;

    double smoothK = 0.001, envAtt = 0.01, envRel = 0.001;
    float  fadeStep = 0.004f;
    double wowPhase = 0.0, flutterPhase = 0.0;
    double sWowAmp = 0, sFlutAmp = 0, sLpCoef = -1, sMix = -1, sGain = -1, sLogHz = -1, sReso = -1;
    int holdCounter = 0;

    Recall stut, prev;          // prev = the outgoing recall, crossfaded out
    float stutGain = 0.0f, prevGain = 0.0f;
    int64_t lastGridIndex = INT64_MIN;

    float gate = 1.0f;
    int gateClosedFor = 0, gateTick = 0;

    double sweepPhase = 0.0, env = 0.0;
    float rndPrev = 0.0f, rndNext = 0.0f;

    double freePhase = 0.0, sFb = 0.0;
    int ruDelay = -1, ruPrevDelay = 0;          // rumination read point (samples back)
    float ruFade = 1.0f;
    int filtCur = filterOff, filtPrev = filterOff;
    float filtFade = 1.0f;

    uint32_t seed = 0x7e0c0a5u;
    std::mt19937 rng { 0x7e0c0a5u };
    std::uniform_real_distribution<float> dist { 0.0f, 1.0f };
};

} // namespace mm
