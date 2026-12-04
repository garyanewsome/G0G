// Headless engine tests for G0G. Build and run:
//   cmake --build cmake-build --target G0GTests
//   cmake-build/G0GTests_artefacts/Release/G0GTests
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <cmath>
#include <iostream>
#include <memory>
#include <vector>

#include "PluginProcessor.h"
#include "Presets.h"
#include "GlideUnit.h"
#include "PluginEditor.h"

namespace {

int failures = 0;

void check(bool ok, const juce::String& what) {
    std::cout << (ok ? "  PASS  " : "  FAIL  ") << what << std::endl;
    if (!ok) ++failures;
}

void setParam(G0GAudioProcessor& p, const char* id, float realValue) {
    auto* prm = p.apvts.getParameter(id);
    jassert(prm != nullptr);
    prm->setValueNotifyingHost(prm->convertTo0to1(realValue));
}

// Renders `totalSamples` of audio in blocks of `blockSize`, delivering the
// given {samplePosition, message} events at their absolute positions.
struct Event { int pos; juce::MidiMessage msg; };

std::vector<float> render(G0GAudioProcessor& p, int totalSamples, int blockSize,
                          const std::vector<Event>& events) {
    std::vector<float> out;
    out.reserve(static_cast<size_t>(totalSamples));
    juce::AudioBuffer<float> buf(2, blockSize);
    for (int start = 0; start < totalSamples; start += blockSize) {
        const int n = std::min(blockSize, totalSamples - start);
        juce::MidiBuffer midi;
        for (const auto& e : events)
            if (e.pos >= start && e.pos < start + n)
                midi.addEvent(e.msg, e.pos - start);
        buf.setSize(2, n, false, false, true);
        p.processBlock(buf, midi);
        for (int i = 0; i < n; ++i) out.push_back(buf.getSample(0, i));
    }
    return out;
}

std::unique_ptr<G0GAudioProcessor> makeProcessor(int blockSize, double sr = 48000.0) {
    auto p = std::make_unique<G0GAudioProcessor>();
    p->setPlayConfigDetails(0, 2, sr, blockSize);
    p->prepareToPlay(sr, blockSize);
    return p;
}

// A deterministic, bright test patch: square-ish sub, no click, no drive.
void brightPatch(G0GAudioProcessor& p) {
    setParam(p, "osc_morph", 2.0f);       // square
    setParam(p, "pitch_depth", 0.0f);
    setParam(p, "click_type", 0.0f);
    setParam(p, "drive_mode", 0.0f);
    setParam(p, "glide_time", 0.0f);
    setParam(p, "ahd_hold", 500.0f);
    setParam(p, "ahd_decay", 2000.0f);
    setParam(p, "master_volume", 0.0f);
}

double highFreqEnergy(const std::vector<float>& x, int from, int to) {
    double e = 0.0;
    for (int i = from + 1; i < to; ++i) {
        const double d = x[(size_t) i] - x[(size_t) (i - 1)];
        e += d * d;
    }
    return e / std::max(1, to - from);
}

int zeroCrossings(const std::vector<float>& x, int from, int to) {
    int n = 0;
    for (int i = from + 1; i < to; ++i)
        if ((x[(size_t) i - 1] < 0.0f) != (x[(size_t) i] < 0.0f)) ++n;
    return n;
}


// Fraction of spectral energy that is NOT at a harmonic of f0 (i.e. aliasing
// and other inharmonic junk), in dB. Hann window, 32768-point FFT.
double inharmonicDb(const std::vector<float>& x, int from, double f0, double sampleRate) {
    constexpr int order = 15, N = 1 << order;
    juce::dsp::FFT fft(order);
    std::vector<float> buf((size_t) N * 2, 0.0f);
    for (int i = 0; i < N; ++i) {
        const float w = 0.5f - 0.5f * std::cos(2.0f * juce::MathConstants<float>::pi * (float) i / (float) (N - 1));
        buf[(size_t) i] = x[(size_t) (from + i)] * w;
    }
    fft.performFrequencyOnlyForwardTransform(buf.data());
    const double binHz = sampleRate / N;
    double total = 0.0, harmonic = 0.0;
    for (int k = 2; k < N / 2; ++k) {
        const double p = (double) buf[(size_t) k] * buf[(size_t) k];
        total += p;
        const double h = (k * binHz) / f0;
        if (std::abs(h - std::round(h)) * f0 / binHz <= 4.0 && std::round(h) >= 1.0)
            harmonic += p;
    }
    return 10.0 * std::log10(std::max(1e-18, (total - harmonic) / std::max(1e-18, total)));
}
// --- save-dialog helpers: drive the real editor without a person at the keyboard
// Modal callbacks are asynchronous and the first window is slow to open, so be generous.
void pump() { juce::MessageManager::getInstance()->runDispatchLoopUntil(300); }

juce::AlertWindow* openDialog() {
    return dynamic_cast<juce::AlertWindow*>(juce::ModalComponentManager::getInstance()->getModalComponent(0));
}

void pressSave(juce::Component& editor) {
    for (auto* child : editor.getChildren())
        if (auto* b = dynamic_cast<juce::TextButton*>(child))
            if (b->getButtonText() == "SAVE") b->onClick();
}

juce::ComboBox* presetBoxOf(juce::Component& editor) {
    for (auto* child : editor.getChildren())
        if (auto* box = dynamic_cast<juce::ComboBox*>(child))
            if (box->getTextWhenNothingSelected() == "- PRESET -") return box;
    return nullptr;
}

juce::String typedName() { auto* d = openDialog(); return d ? d->getTextEditorContents("name") : juce::String("<no dialog>"); }

// 1 = Save / Overwrite, 0 = Cancel; optionally type a name first.
void answer(int result, const char* type = nullptr) {
    if (auto* d = openDialog()) {
        if (type != nullptr) d->getTextEditor("name")->setText(type);
        d->exitModalState(result);
    }
    pump();
}

} // namespace

int main(int argc, char** argv) {
    juce::ScopedJuceInitialiser_GUI juceInit;
    constexpr double sr = 48000.0;

    // UI snapshot tool: G0GTests --snapshot out.png [scale]
    // Renders the editor offscreen, so the layout can be checked without
    // launching the app or finding its window.
    if (argc >= 3 && juce::String(argv[1]) == "--snapshot") {
        G0GAudioProcessor proc;
        proc.setPlayConfigDetails(0, 2, sr, 512);
        proc.prepareToPlay(sr, 512);
        std::unique_ptr<juce::AudioProcessorEditor> editor(proc.createEditor());
        const float scale = argc >= 4 ? juce::String(argv[3]).getFloatValue() : 1.0f;
        editor->setVisible(true);
        auto image = editor->createComponentSnapshot(editor->getLocalBounds(), true, scale);
        juce::File out(argv[2]);
        out.deleteFile();
        juce::FileOutputStream stream(out);
        juce::PNGImageFormat png;
        const bool ok = stream.openedOk() && png.writeImageToStream(image, stream);
        std::cout << (ok ? "wrote " : "FAILED ") << out.getFullPathName() << " ("
                  << editor->getWidth() << "x" << editor->getHeight() << ")\n";
        return ok ? 0 : 1;
    }

    std::cout << "G0G engine tests\n";

    {
        std::cout << "[1] Output is finite and non-silent\n";
        auto p = makeProcessor(512);
        brightPatch(*p);
        auto out = render(*p, (int) sr, 512, { { 0, juce::MidiMessage::noteOn(1, 36, 1.0f) } });
        bool finite = true; float peak = 0.0f;
        for (float v : out) { finite &= std::isfinite(v); peak = std::max(peak, std::abs(v)); }
        check(finite, "all samples finite");
        check(peak > 0.05f && peak <= 1.0f, "audible and within full scale (peak " + juce::String(peak, 3) + ")");
    }

    {
        std::cout << "[2] MIDI is sample-accurate inside a block\n";
        auto p = makeProcessor(512);
        brightPatch(*p);
        auto out = render(*p, 512, 512, { { 300, juce::MidiMessage::noteOn(1, 40, 1.0f) } });
        double before = 0.0, after = 0.0;
        for (int i = 0; i < 300; ++i) before = std::max(before, (double) std::abs(out[(size_t) i]));
        for (int i = 330; i < 512; ++i) after = std::max(after, (double) std::abs(out[(size_t) i]));
        check(before == 0.0, "silent before the note position (max " + juce::String(before, 6) + ")");
        check(after > 0.05, "sound after it (max " + juce::String(after, 3) + ")");
    }

    {
        std::cout << "[3] Filter envelope follows its stated decay time\n";
        // Low cutoff, big envelope, 100 ms decay. At 10 ms the filter is wide
        // open; by 400 ms it must have closed again to the base cutoff.
        auto p = makeProcessor(512);
        brightPatch(*p);
        setParam(*p, "cutoff", 120.0f);
        setParam(*p, "filter_env_depth", 5000.0f);
        setParam(*p, "filter_env_decay", 100.0f);
        auto out = render(*p, (int) sr, 512, { { 0, juce::MidiMessage::noteOn(1, 45, 1.0f) } });
        const int a = (int) (0.005 * sr), b = (int) (0.025 * sr);
        const int c = (int) (0.40 * sr), d = (int) (0.42 * sr);
        const double early = highFreqEnergy(out, a, b);
        const double late = highFreqEnergy(out, c, d);
        check(early > late * 5.0,
              "bright early / dark late (ratio " + juce::String(early / std::max(late, 1e-12), 1) + ")");
    }

    {
        std::cout << "[4] Block size does not change the sound\n";
        std::vector<Event> ev = { { 100, juce::MidiMessage::noteOn(1, 36, 0.9f) },
                                  { 9000, juce::MidiMessage::noteOn(1, 43, 0.8f) },
                                  { 20000, juce::MidiMessage::noteOff(1, 43) } };
        auto make = [&](int block) {
            auto p = makeProcessor(block);
            setParam(*p, "drive_mode", 2.0f);
            setParam(*p, "drive_gain", 4.0f);
            setParam(*p, "click_type", 1.0f);
            setParam(*p, "glide_time", 120.0f);
            return render(*p, 30000, block, ev);
        };
        auto a = make(64), b = make(480), c = make(2048);
        // The click uses a random generator; compare with a loose tolerance
        // on the structure (envelope) rather than bit-exact noise.
        auto rms = [](const std::vector<float>& x, int from, int to) {
            double s = 0; for (int i = from; i < to; ++i) s += (double) x[(size_t) i] * x[(size_t) i];
            return std::sqrt(s / (to - from));
        };
        const double ra = rms(a, 2000, 8000), rb = rms(b, 2000, 8000), rc = rms(c, 2000, 8000);
        check(std::abs(ra - rb) < 0.03 * ra && std::abs(ra - rc) < 0.03 * ra,
              "level matches across 64/480/2048 (" + juce::String(ra, 4) + ", " + juce::String(rb, 4)
                  + ", " + juce::String(rc, 4) + ")");
    }

    {
        std::cout << "[5] Pitch wheel bends pitch\n";
        auto base = makeProcessor(512);
        brightPatch(*base);
        setParam(*base, "osc_morph", 0.0f); // clean sine for counting crossings
        auto ref = render(*base, (int) sr, 512, { { 0, juce::MidiMessage::noteOn(1, 48, 1.0f) } });

        auto bent = makeProcessor(512);
        brightPatch(*bent);
        setParam(*bent, "osc_morph", 0.0f);
        auto out = render(*bent, (int) sr, 512,
                          { { 0, juce::MidiMessage::pitchWheel(1, 16383) },
                            { 0, juce::MidiMessage::noteOn(1, 48, 1.0f) } });
        const int from = (int) (0.4 * sr), to = (int) (0.9 * sr);
        const double ratio = (double) zeroCrossings(out, from, to) / std::max(1, zeroCrossings(ref, from, to));
        check(std::abs(ratio - 1.1225) < 0.03, "+2 semitones => x1.122 frequency (got x" + juce::String(ratio, 3) + ")");
    }

    {
        std::cout << "[6] Mod wheel opens the filter\n";
        auto run = [&](bool wheel) {
            auto p = makeProcessor(512);
            brightPatch(*p);
            setParam(*p, "cutoff", 150.0f);
            setParam(*p, "filter_env_depth", 0.0f);
            std::vector<Event> ev = { { 0, juce::MidiMessage::noteOn(1, 45, 1.0f) } };
            if (wheel) ev.insert(ev.begin(), { 0, juce::MidiMessage::controllerEvent(1, 1, 127) });
            return render(*p, (int) sr, 512, ev);
        };
        auto closed = run(false), open = run(true);
        const int from = (int) (0.3 * sr), to = (int) (0.6 * sr);
        check(highFreqEnergy(open, from, to) > highFreqEnergy(closed, from, to) * 3.0,
              "wheel up is brighter than wheel down");
    }

    {
        std::cout << "[7] Presets load and produce sound\n";
        auto p = makeProcessor(512);
        bool all = true;
        for (int i = 0; i < p->getNumPrograms(); ++i) {
            p->setCurrentProgram(i);
            auto out = render(*p, 24000, 512, { { 0, juce::MidiMessage::noteOn(1, 36, 1.0f) },
                                               { 12000, juce::MidiMessage::noteOff(1, 36) } });
            float peak = 0.0f; bool fin = true;
            for (float v : out) { fin &= std::isfinite(v); peak = std::max(peak, std::abs(v)); }
            const bool ok = fin && peak > 0.02f && peak <= 1.0f;
            all &= ok;
            std::cout << "        " << p->getProgramName(i) << ": peak " << peak << (ok ? "" : "  <-- BAD") << "\n";
            p->processBlock(*std::make_unique<juce::AudioBuffer<float>>(2, 64), *std::make_unique<juce::MidiBuffer>());
        }
        check(all, "every factory preset is finite, audible and never above full scale");
    }

    {
        std::cout << "[9] Glide moves evenly in pitch, not in Hz\n";
        GlideUnit g;
        g.prepare(sr);
        g.setGlideTime(200.0f);
        g.setGlideCurve(0.0f);           // linear
        g.noteOn(36, 1.0f);              // 65.41 Hz
        g.getNextFrequency();
        g.noteOn(48, 1.0f);              // 130.81 Hz, one octave up
        float f = 0.0f, prev = 0.0f; bool monotonic = true;
        const int half = (int) (0.1 * sr);
        for (int i = 0; i < half; ++i) { f = g.getNextFrequency(); monotonic &= (f >= prev - 1e-3f); prev = f; }
        const double semitones = 12.0 * std::log2(f / 65.406);
        check(std::abs(semitones - 6.0) < 0.15,
              "halfway through a 1-octave slide is +6.0 semitones (got +" + juce::String(semitones, 2)
                  + "; a Hz-linear slide would be +6.9)");
        check(monotonic, "slide rises monotonically");
        float last = f;
        for (int i = 0; i < (int) (0.15 * sr); ++i) last = g.getNextFrequency();
        check(std::abs(last - 130.813f) < 0.01f, "lands exactly on the target (" + juce::String(last, 3) + " Hz)");

        // Exponential curve must also land exactly (it used to stop 0.7% short).
        GlideUnit e;
        e.prepare(sr); e.setGlideTime(100.0f); e.setGlideCurve(1.0f);
        e.noteOn(40, 1.0f); e.getNextFrequency(); e.noteOn(28, 1.0f);
        float el = 0.0f;
        for (int i = 0; i < (int) (0.2 * sr); ++i) el = e.getNextFrequency();
        check(std::abs(el - 41.203f) < 0.01f, "exponential curve lands exactly (" + juce::String(el, 3) + " Hz)");
    }

    {
        std::cout << "[10] 808 behaviour: gate, DC, attack, tail, legato, tune\n";
        auto rmsOf = [](const std::vector<float>& x, int a, int b) {
            double e = 0; for (int i = a; i < b; ++i) e += (double) x[(size_t) i] * x[(size_t) i];
            return std::sqrt(e / std::max(1, b - a));
        };
        auto cleanSine = [&](G0GAudioProcessor& p) {
            setParam(p, "osc_morph", 0.0f); setParam(p, "pitch_depth", 0.0f); setParam(p, "click_type", 0.0f);
            setParam(p, "drive_mode", 0.0f); setParam(p, "cutoff", 8000.0f); setParam(p, "master_volume", 0.0f);
            setParam(p, "filter_env_depth", 0.0f);
        };

        // Gate: note length decides the tail.
        {
            auto run = [&](float gate) {
                auto p = makeProcessor(512);
                cleanSine(*p);
                setParam(*p, "ahd_hold", 20.0f); setParam(*p, "ahd_decay", 3000.0f);
                setParam(*p, "gate_mode", gate); setParam(*p, "release", 80.0f);
                return render(*p, (int) (1.5 * sr), 512, { { 0, juce::MidiMessage::noteOn(1, 36, 1.0f) },
                                                           { (int) (0.2 * sr), juce::MidiMessage::noteOff(1, 36) } });
            };
            auto gated = run(1.0f), oneShot = run(0.0f);
            const double ref = rmsOf(gated, 4800, 5280);
            check(rmsOf(gated, 19200, 19680) < ref * 0.01, "gate: silent 100 ms after a short note ends");
            check(rmsOf(oneShot, 19200, 19680) > ref * 0.3, "one-shot: tail still rings after note-off");
        }

        // DC offset from the asymmetric tube drive is removed.
        {
            auto p = makeProcessor(512);
            cleanSine(*p);
            setParam(*p, "drive_mode", 1.0f); setParam(*p, "drive_gain", 6.0f);
            setParam(*p, "ahd_hold", 900.0f); setParam(*p, "ahd_decay", 2000.0f);
            auto out = render(*p, (int) sr, 512, { { 0, juce::MidiMessage::noteOn(1, 36, 1.0f) } });
            double mean = 0; for (int i = 9600; i < 40000; ++i) mean += out[(size_t) i];
            mean /= (40000 - 9600);
            check(std::abs(mean) < 0.01, "tube drive has no DC offset (mean " + juce::String(mean, 4) + ")");
        }

        // Every hit has the same attack (phase reset on trigger).
        {
            auto p = makeProcessor(512);
            cleanSine(*p);
            setParam(*p, "legato", 0.0f);
            setParam(*p, "ahd_hold", 20.0f); setParam(*p, "ahd_decay", 100.0f);
            auto out = render(*p, (int) sr, 512, { { 0, juce::MidiMessage::noteOn(1, 40, 1.0f) },
                                                    { 12000, juce::MidiMessage::noteOff(1, 40) },
                                                    { 24000 + 137, juce::MidiMessage::noteOn(1, 40, 1.0f) } });
            const float a = out[20], b = out[(size_t) (24000 + 137 + 20)];
            check(std::abs(a - b) < 0.02f && a > 0.0f && b > 0.0f,
                  "retrigger starts at the same phase (" + juce::String(a, 3) + " vs " + juce::String(b, 3) + ")");
        }

        // Tail ends with no step.
        {
            auto p = makeProcessor(512);
            cleanSine(*p);
            setParam(*p, "ahd_hold", 5.0f); setParam(*p, "ahd_decay", 300.0f);
            setParam(*p, "gate_mode", 0.0f);
            auto out = render(*p, (int) (0.6 * sr), 512, { { 0, juce::MidiMessage::noteOn(1, 60, 1.0f) } });
            float maxStepLate = 0;
            for (int i = (int) (0.28 * sr); i < (int) (0.40 * sr); ++i)
                maxStepLate = std::max(maxStepLate, std::abs(out[(size_t) i] - out[(size_t) i - 1]));
            check(maxStepLate < 0.01f, "no click at the end of the tail (max step " + juce::String(maxStepLate, 5) + ")");
        }

        // Legato: an overlapping note does not retrigger the envelope.
        {
            auto run = [&](float legato) {
                auto p = makeProcessor(512);
                cleanSine(*p);
                setParam(*p, "legato", legato);
                setParam(*p, "ahd_hold", 10.0f); setParam(*p, "ahd_decay", 2000.0f);
                setParam(*p, "glide_time", 50.0f);
                return render(*p, (int) sr, 512, { { 0, juce::MidiMessage::noteOn(1, 36, 1.0f) },
                                                    { 24000, juce::MidiMessage::noteOn(1, 43, 1.0f) } });
            };
            auto legato = run(1.0f), retrig = run(0.0f);
            const double before = rmsOf(legato, 23000, 23900);
            const double afterLegato = rmsOf(legato, 28000, 28900);
            const double afterRetrig = rmsOf(retrig, 28000, 28900);
            check(afterLegato < before * 1.05, "legato: slide keeps the decaying level (" + juce::String(afterLegato / before, 2) + "x)");
            check(afterRetrig > before * 1.5, "retrigger: second note punches again (" + juce::String(afterRetrig / before, 2) + "x)");
        }

        // Tune and fine tune.
        {
            auto crossings = [&](float tune, float fine) {
                auto p = makeProcessor(512);
                cleanSine(*p);
                setParam(*p, "tune", tune); setParam(*p, "fine_tune", fine);
                setParam(*p, "ahd_hold", 900.0f); setParam(*p, "ahd_decay", 2000.0f);
                auto out = render(*p, (int) sr, 512, { { 0, juce::MidiMessage::noteOn(1, 48, 1.0f) } });
                return (double) zeroCrossings(out, 12000, 36000);
            };
            const double base = crossings(0.0f, 0.0f);
            check(std::abs(crossings(12.0f, 0.0f) / base - 2.0) < 0.03, "+12 semitones doubles the frequency");
            check(std::abs(crossings(0.0f, 100.0f) / base - 1.0595) < 0.02, "+100 cents = +1 semitone");
        }
    }

    {
        std::cout << "[11] Aliasing and quality (inharmonic energy, lower is cleaner)\n";
        const double f0 = 987.77; // B5
        auto squareDb = [&]() {
            auto p = makeProcessor(512);
            setParam(*p, "osc_morph", 2.0f); setParam(*p, "pitch_depth", 0.0f); setParam(*p, "click_type", 0.0f);
            setParam(*p, "drive_mode", 0.0f); setParam(*p, "cutoff", 8000.0f); setParam(*p, "filter_env_depth", 0.0f);
            setParam(*p, "ahd_hold", 1500.0f); setParam(*p, "ahd_decay", 2000.0f); setParam(*p, "master_volume", -12.0f);
            auto out = render(*p, 60000, 512, { { 0, juce::MidiMessage::noteOn(1, 83, 1.0f) } });
            return inharmonicDb(out, 12000, f0, 48000.0);
        };
        const double sq = squareDb();
        check(sq < -35.0, "square sub is band-limited (" + juce::String(sq, 1) + " dB, was -22.8 dB unfiltered: " + juce::String(-22.8 - sq, 1) + " dB cleaner)");

        auto foldDb = [&](float quality) {
            auto p = makeProcessor(512);
            setParam(*p, "osc_morph", 0.0f); setParam(*p, "pitch_depth", 0.0f); setParam(*p, "click_type", 0.0f);
            setParam(*p, "drive_mode", 3.0f); setParam(*p, "drive_gain", 10.0f); setParam(*p, "quality", quality);
            setParam(*p, "cutoff", 8000.0f); setParam(*p, "filter_env_depth", 0.0f);
            setParam(*p, "ahd_hold", 1500.0f); setParam(*p, "ahd_decay", 2000.0f); setParam(*p, "master_volume", -12.0f);
            setParam(*p, "tune", 12.0f);
            auto out = render(*p, 60000, 512, { { 0, juce::MidiMessage::noteOn(1, 72, 1.0f) } });
            return inharmonicDb(out, 12000, 523.25 * 2.0, 48000.0);
        };
        const double f2 = foldDb(0.0f), f4 = foldDb(1.0f);
        std::cout << "        foldback at drive 10: 2x " << f2 << " dB, 4x " << f4 << " dB\n";
        check(f4 < f2 - 2.0, "4x quality is cleaner than 2x (by " + juce::String(f2 - f4, 1) + " dB; modest, foldback is very broadband)");
    }

    {
        std::cout << "[12] Velocity sensitivity\n";
        auto level = [&](float sens, float vel) {
            auto p = makeProcessor(512);
            setParam(*p, "osc_morph", 0.0f); setParam(*p, "pitch_depth", 0.0f); setParam(*p, "click_type", 0.0f);
            setParam(*p, "drive_mode", 0.0f); setParam(*p, "vel_sens", sens);
            setParam(*p, "ahd_hold", 500.0f); setParam(*p, "ahd_decay", 2000.0f); setParam(*p, "cutoff", 8000.0f);
            auto out = render(*p, 24000, 512, { { 0, juce::MidiMessage::noteOn(1, 45, vel) } });
            double e = 0; for (int i = 6000; i < 12000; ++i) e += (double) out[(size_t) i] * out[(size_t) i];
            return std::sqrt(e / 6000.0);
        };
        check(std::abs(level(0.0f, 0.3f) - level(0.0f, 1.0f)) < 0.01 * level(0.0f, 1.0f),
              "0% sensitivity: soft and hard hits are the same level");
        const double ratio = level(1.0f, 0.5f) / level(1.0f, 1.0f);
        check(std::abs(ratio - 0.5) < 0.03, "100% sensitivity: half velocity is half level (" + juce::String(ratio, 2) + ")");
    }


    {
        std::cout << "[13] The selected preset name survives saving and restoring plugin state\n";
        G0GAudioProcessor a;
        a.setPlayConfigDetails(0, 2, 48000.0, 512);
        a.prepareToPlay(48000.0, 512);
        a.setCurrentProgram(2);                         // host program change remembers the name
        const juce::String expected = a.getProgramName(2);
        check(a.apvts.state.getProperty("presetName").toString() == expected, "program change records the name (" + expected + ")");
        juce::MemoryBlock blob;
        a.getStateInformation(blob);
        G0GAudioProcessor b;
        b.setPlayConfigDetails(0, 2, 48000.0, 512);
        b.prepareToPlay(48000.0, 512);
        b.setStateInformation(blob.getData(), (int) blob.getSize());
        check(b.apvts.state.getProperty("presetName").toString() == expected, "name is restored with the state");
    }

    {
        std::cout << "[14] Fuzz: random and extreme parameter combinations never crash or go non-finite\n";
        juce::Random rng(12345);
        bool allFinite = true;
        for (int round = 0; round < 60; ++round) {
            auto p = makeProcessor(round % 3 == 0 ? 64 : (round % 3 == 1 ? 512 : 1024));
            for (auto* prm : p->getParameters()) {
                if (auto* r = dynamic_cast<juce::RangedAudioParameter*>(prm)) {
                    const int mode = rng.nextInt(3);
                    r->setValueNotifyingHost(mode == 0 ? 0.0f : (mode == 1 ? 1.0f : rng.nextFloat()));
                }
            }
            std::vector<Event> ev;
            for (int t = 0; t < 48000; t += 7000 + rng.nextInt(5000))
                ev.push_back({ t, juce::MidiMessage::noteOn(1, 24 + rng.nextInt(60), 0.2f + 0.8f * rng.nextFloat()) });
            ev.push_back({ 20000, juce::MidiMessage::pitchWheel(1, rng.nextInt(16384)) });
            ev.push_back({ 30000, juce::MidiMessage::controllerEvent(1, 1, rng.nextInt(128)) });
            auto out = render(*p, 48000, p->getBlockSize(), ev);
            for (float v : out) allFinite &= std::isfinite(v) && std::abs(v) <= 1.0001f;
        }
        check(allFinite, "60 random parameter sets x notes + wheels: finite and within full scale");
    }

    {
        std::cout << "[15] Host-style lifecycle: restore state before prepare, process, open and close the editor\n";
        bool ok = true;
        for (int round = 0; round < 6; ++round) {
            G0GAudioProcessor a;
            a.setPlayConfigDetails(0, 2, 48000.0, 512);
            a.prepareToPlay(48000.0, 512);
            for (auto* prm : a.getParameters())
                if (auto* r = dynamic_cast<juce::RangedAudioParameter*>(prm))
                    r->setValueNotifyingHost(r->getDefaultValue() < 0.5f ? 1.0f : 0.0f);
            juce::AudioBuffer<float> buf(2, 512);
            juce::MidiBuffer midi;
            midi.addEvent(juce::MidiMessage::noteOn(1, 36, 1.0f), 0);
            for (int i = 0; i < 6; ++i) { a.processBlock(buf, midi); midi.clear(); }
            juce::MemoryBlock blob;
            a.getStateInformation(blob);

            G0GAudioProcessor b;                                   // new session: restore first, prepare later
            b.setPlayConfigDetails(0, 2, 48000.0, 512);
            b.setStateInformation(blob.getData(), (int) blob.getSize());
            b.prepareToPlay(48000.0, 512);
            for (int i = 0; i < 6; ++i) { juce::MidiBuffer m; b.processBlock(buf, m); }

            std::unique_ptr<juce::AudioProcessorEditor> ed(b.createEditor());   // the window opens
            ok &= ed != nullptr;
            ed.reset();                                                          // ...and is hidden
            std::unique_ptr<juce::AudioProcessorEditor> ed2(b.createEditor());  // ...and reopened
            ok &= ed2 != nullptr;
        }
        check(ok, "lifecycle completes with no memory errors (run under AddressSanitizer)");
    }

    {
        std::cout << "[8] CPU cost (informational, one core, this machine)\n";
        auto measure = [&](float mode, float gain, const char* label) {
            auto p = makeProcessor(256);
            brightPatch(*p);
            setParam(*p, "drive_mode", mode);
            setParam(*p, "drive_gain", gain);
            setParam(*p, "click_type", 1.0f);
            const int secs = 20, total = (int) sr * secs;
            std::vector<Event> ev;
            for (int t = 0; t < total; t += 12000)
                ev.push_back({ t, juce::MidiMessage::noteOn(1, 36 + (t / 12000) % 12, 1.0f) });
            const auto t0 = juce::Time::getHighResolutionTicks();
            render(*p, total, 256, ev);
            const double sec = juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - t0);
            const double pct = 100.0 * sec / secs;
            std::cout << "        " << label << ": " << juce::String(pct, 2) << " % of real time\n";
            return pct;
        };
        const double off = measure(0.0f, 1.0f, "drive bypassed       ");
        const double on = measure(3.0f, 8.0f, "foldback, 2x oversampled");
        check(on < 25.0, "drive stays cheap (" + juce::String(on, 2) + " % vs " + juce::String(off, 2) + " % bypassed)");
    }

    {
        std::cout << "[16] SAVE prefills the current preset and asks before overwriting\n";
        // A scratch folder: the real user presets are never read or written here.
        const auto dir = juce::File::getSpecialLocation(juce::File::tempDirectory)
                             .getChildFile("g0g-test-" + juce::Uuid().toString());
        Presets::userDirectoryOverride() = dir;

        G0GAudioProcessor proc;
        auto editor = std::make_unique<G0GAudioProcessorEditor>(proc);
        auto current = [&] { return proc.apvts.state.getProperty("presetName").toString(); };
        auto savedDrive = [&](const char* file) {
            auto xml = juce::XmlDocument::parse(dir.getChildFile(file));
            if (xml != nullptr)
                for (auto* e : xml->getChildWithTagNameIterator("PARAM"))
                    if (e->getStringAttribute("id") == "drive_gain") return e->getDoubleAttribute("value");
            return -1.0;
        };
        auto fileCount = [&] { return Presets::userPresetFiles().size(); };

        pressSave(*editor);
        check(typedName() == "My 808", "no preset: default name (" + typedName() + ")");
        setParam(proc, "drive_gain", 2.0f);
        answer(1, "Mine");
        check(openDialog() == nullptr && fileCount() == 1 && current() == "Mine", "a new name saves straight away");

        setParam(proc, "drive_gain", 3.0f);        // tweak, then resave
        pressSave(*editor);
        check(typedName() == "Mine", "user preset: name is prefilled (" + typedName() + ")");
        answer(1);
        check(openDialog() != nullptr && openDialog()->getName() == "Overwrite preset?", "saving it asks to overwrite");
        answer(0);
        check(typedName() == "Mine" && std::abs(savedDrive("Mine.g0gpreset") - 2.0) < 0.05,
              "cancelling the overwrite returns to the name, file untouched");
        answer(0);
        check(openDialog() == nullptr && fileCount() == 1, "cancel closes without saving");

        pressSave(*editor);
        answer(1, "mine");                                // different case, same file on macOS
        answer(1);
        check(fileCount() == 1 && current() == "Mine" && std::abs(savedDrive("Mine.g0gpreset") - 3.0) < 0.05,
              "confirming overwrites the one file and keeps its name");

        editor.reset();
        editor = std::make_unique<G0GAudioProcessorEditor>(proc);
        check(presetBoxOf(*editor)->getText() == "Mine", "reopened window still shows the preset");

        proc.setCurrentProgram(1);
        const juce::String factoryName = proc.getProgramName(1);
        pressSave(*editor);
        check(typedName() == factoryName + " (copy)", "factory preset: offered as a copy (" + typedName() + ")");
        answer(1, factoryName.toRawUTF8());
        check(openDialog() != nullptr && fileCount() == 1 && typedName() == factoryName, "a factory name is refused");
        answer(1, "///");
        check(openDialog() != nullptr && fileCount() == 1, "a name with nothing usable in it is refused");
        answer(0);
        check(current() == factoryName, "cancel leaves the current preset alone");

        pressSave(*editor);
        answer(1, "A/B: test");
        check(current() == juce::File::createLegalFileName("A/B: test") && presetBoxOf(*editor)->getText() == current(),
              "illegal characters: remembered name matches the file (" + current() + ")");

        // A user preset that already shares a factory name (possible before this change).
        Presets::saveUser(proc, factoryName);
        proc.apvts.state.setProperty("presetName", factoryName, nullptr);
        proc.apvts.state.setProperty("presetIsUser", true, nullptr);
        juce::MemoryBlock blob;
        proc.getStateInformation(blob);
        G0GAudioProcessor restored;
        restored.setStateInformation(blob.getData(), (int) blob.getSize());
        auto restoredEditor = std::make_unique<G0GAudioProcessorEditor>(restored);
        auto* box = presetBoxOf(*restoredEditor);
        check(box->getText() == factoryName && box->getSelectedId() > 1000, "after reload the user one is selected, not the factory one");
        pressSave(*restoredEditor);
        check(typedName() == factoryName, "and its name is prefilled as is");

        restoredEditor.reset();                           // window closed with the dialog open
        pump();
        check(openDialog() == nullptr, "closing the editor takes the dialog with it, no crash");

        editor.reset();
        Presets::userDirectoryOverride() = juce::File();
        dir.deleteRecursively();
    }

    std::cout << (failures == 0 ? "\nALL PASSED\n" : "\nFAILURES: " + std::to_string(failures) + "\n");
    return failures == 0 ? 0 : 1;
}
