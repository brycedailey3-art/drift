// Drift v3 — one-knob VST3 effect by j5002.
//
// One parameter, `Amount` (0.0 - 1.0, default 0.0).
// Left = dry signal. Turn right = more effect: vibrato + flutter +
// slight echo, all growing with the knob.
//
// v3 removes the v1/v2 per-note filter envelope. v3 adds per-module
// on/off switches (SEQ / VIB / FLU / ECHO), an advanced panel that stays
// hidden on open (PARAMS button shows/hides it) with one slider per
// module (vibrato rate, flutter rate, echo time) plus grid rate/steps
// and 10 vibrato presets (rate choices). Echo is slight only: fixed low
// mix and feedback, its slider sets the time.
//
// DSP chain (wet path, per sample):
//   dry -> modulated delay line (vibrato sine LFO + smoothed-random
//   flutter) -> amplitude flutter -> slight echo -> wet/dry mix by Amount.
// At Amount 0 the mix is exactly dry (hard bypass, bit-exact).
// Stereo shares one LFO phase (stable image).
// Honest latency: up to ~8 ms of delay line, reported via setLatencySamples.
// Echo tail: ~0.5 s, reported via getTailLengthSeconds.

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_dsp/juce_dsp.h>

#include <array>
#include <cmath>
#include <vector>

namespace
{
constexpr float kBaseDelayMs    = 6.0f;
constexpr float kVibratoDepthMs = 1.8f;   // at full Amount
constexpr float kFlutterDepthMs = 0.7f;   // at full Amount
constexpr float kVibratoRateHz  = 5.2f;   // default
constexpr float kFlutterRateHz  = 10.0f;  // default, smoothed-random lowpass corner
constexpr float kAmpFlutter     = 0.03f;  // +/-3% at full Amount
constexpr float kLatencyMs      = 8.0f;   // max delay line length, reported honestly
constexpr float kEchoMix        = 0.12f;  // slight only, fixed
constexpr float kEchoFeedback   = 0.25f;  // fixed
constexpr float kTwoPi          = 6.283185307179586f;
constexpr int   kNumSteps       = 16;
constexpr float kDefaultSteps[kNumSteps] =
    { 1.0f, 0.0f, 0.5f, 0.0f, 0.75f, 0.0f, 1.0f, 0.25f,
      0.5f, 0.0f, 0.75f, 0.0f, 1.0f, 0.5f, 0.0f, 0.25f };
constexpr float kVibPresets[10] =
    { 0.5f, 1.0f, 2.0f, 3.0f, 4.0f, 5.2f, 6.0f, 7.0f, 8.5f, 10.0f };
} // namespace

class DriftProcessor : public juce::AudioProcessor
{
public:
    DriftProcessor()
        : AudioProcessor (BusesProperties()
                              .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                              .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
          apvts (*this, nullptr, "STATE", createLayout())
    {
        amount = apvts.getRawParameterValue ("amount");
        seqOn  = apvts.getRawParameterValue ("seqon");
        stepValue = apvts.getRawParameterValue ("stepvalue");
        stepCount = apvts.getRawParameterValue ("stepcount");
        for (int i = 0; i < kNumSteps; ++i)
            steps[i] = apvts.getRawParameterValue ("step" + juce::String (i));
        vibOn   = apvts.getRawParameterValue ("vibon");
        fluOn   = apvts.getRawParameterValue ("fluon");
        echoOn  = apvts.getRawParameterValue ("echoon");
        vibRate = apvts.getRawParameterValue ("vibrate");
        fluRate = apvts.getRawParameterValue ("flurate");
        echoTime = apvts.getRawParameterValue ("echotime");
    }

    // --- Sequencer state for the editor (atomics: audio thread writes, UI reads).
    int   getCurrentStep()    const { return currentStep.load(); }
    float getEffectiveAmount() const { return effectiveAmount.load(); }
    bool  isSeqOn()           const { return seqOn != nullptr && seqOn->load() > 0.5f; }
    float getVibRate()        const { return vibRate != nullptr ? vibRate->load() : kVibratoRateHz; }
    // Step length in beats: 1/4 = 1 beat, 1/8 = 0.5, 1/16 = 0.25, 1/32 = 0.125.
    double getStepBeats() const
    {
        const int idx = stepValue != nullptr ? (int) std::round (stepValue->load()) : 2;
        const double denom = idx == 0 ? 4.0 : (idx == 1 ? 8.0 : (idx == 3 ? 32.0 : 16.0));
        return 4.0 / denom;
    }
    int getStepValueIndex() const
    {
        return stepValue != nullptr ? (int) std::round (stepValue->load()) : 2;
    }
    // Active step count: 8 or 16. Steps 8-15 stay stored but inactive at 8.
    int getStepCount() const
    {
        return (stepCount != nullptr && (int) std::round (stepCount->load()) == 0) ? 8 : 16;
    }
    int getStepCountIndex() const
    {
        return stepCount != nullptr ? (int) std::round (stepCount->load()) : 1;
    }
    float getStepValue (int i) const
    {
        return (i >= 0 && i < kNumSteps && steps[i] != nullptr) ? steps[i]->load() : 0.0f;
    }

    void prepareToPlay (double sampleRate, int samplesPerBlock) override
    {
        sr = (float) sampleRate;
        juce::ignoreUnused (samplesPerBlock);

        // Modulation delay line: base 6 ms + vibrato 1.8 ms + flutter 0.7 ms, plus margin.
        delaySize = (int) std::ceil (sampleRate * 0.02) + 4;
        for (auto& line : delayLines)
        {
            line.assign ((size_t) delaySize, 0.0f);
        }
        writePos = 0;

        // Echo line: max 400 ms time + margin.
        echoSize = (int) std::ceil (sampleRate * 0.5) + 4;
        for (auto& line : echoLines)
        {
            line.assign ((size_t) echoSize, 0.0f);
        }
        echoWritePos = 0;

        smoothedAmount.reset (sampleRate, 0.02);
        smoothedAmount.setCurrentAndTargetValue (getEffectiveAmountNow (0));

        lfoPhase = 0.0f;
        flutterState = 0.0f;
        random = juce::Random();

        fallbackBeats = 0.0;
        currentStep.store (0);
        effectiveAmount.store (0.0f);

        setLatencySamples ((int) std::ceil (sampleRate * kLatencyMs / 1000.0));
    }

    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& layouts) const override
    {
        auto out = layouts.getMainOutputChannelSet();
        return (out == juce::AudioChannelSet::mono() || out == juce::AudioChannelSet::stereo())
               && out == layouts.getMainInputChannelSet();
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;

        const int numChannels = getTotalNumOutputChannels();
        const int numSamples  = buffer.getNumSamples();

        for (auto i = getTotalNumInputChannels(); i < numChannels; ++i)
            buffer.clear (i, 0, numSamples);

        // --- Sequencer step: host playhead PPQ when the transport plays,
        // else advance by sample count at the last known BPM (default 120).
        const int step = updateStep (numSamples);
        currentStep.store (step);

        const float effective = getEffectiveAmountNow (step);
        effectiveAmount.store (effective);
        smoothedAmount.setTargetValue (effective);

        // --- Module switches + rates, read once per block.
        const bool vibOnNow  = vibOn  != nullptr && vibOn->load()  > 0.5f;
        const bool fluOnNow  = fluOn  != nullptr && fluOn->load()  > 0.5f;
        const bool echoOnNow = echoOn != nullptr && echoOn->load() > 0.5f;
        const float lfoStep = kTwoPi * (vibRate != nullptr ? vibRate->load() : kVibratoRateHz) / sr;
        const float flutterAlpha = 1.0f - std::exp (-kTwoPi
            * (fluRate != nullptr ? fluRate->load() : kFlutterRateHz) / sr);
        const float echoSamples = juce::jlimit (1.0f, (float) (echoSize - 2),
            (echoTime != nullptr ? echoTime->load() : 150.0f) * sr / 1000.0f);

        float* outL = buffer.getWritePointer (0);
        float* outR = numChannels > 1 ? buffer.getWritePointer (1) : nullptr;

        for (int i = 0; i < numSamples; ++i)
        {
            const float dryL = outL[i];
            const float dryR = outR != nullptr ? outR[i] : dryL;
            const float amt  = smoothedAmount.getNextValue();

            // --- Vibrato (regular sine LFO) + flutter (smoothed random noise).
            const float vibrato = vibOnNow ? std::sin (lfoPhase) * kVibratoDepthMs * amt : 0.0f;
            lfoPhase += lfoStep;
            if (lfoPhase >= kTwoPi)
                lfoPhase -= kTwoPi;

            float flutterMs = 0.0f;
            float ampFlutter = 1.0f;
            if (fluOnNow)
            {
                const float noiseTarget = random.nextFloat() * 2.0f - 1.0f;
                flutterState += flutterAlpha * (noiseTarget - flutterState);
                flutterMs = flutterState * kFlutterDepthMs * amt;
                ampFlutter = 1.0f + flutterState * kAmpFlutter * amt;
            }

            const float delayMs = kBaseDelayMs + vibrato + flutterMs;
            const float delaySamples = juce::jlimit (0.0f, (float) (delaySize - 2),
                                                     delayMs * sr / 1000.0f);

            // --- Per channel: modulated delay -> slight echo -> mix.
            // Channel 0
            {
                delayLines[0][(size_t) writePos] = dryL;
                const float wetMod = readLine (delayLines[0], delaySize, writePos, delaySamples)
                                     * ampFlutter;
                const float echoOut = readLine (echoLines[0], echoSize, echoWritePos, echoSamples);
                echoLines[0][(size_t) echoWritePos] = wetMod + kEchoFeedback * echoOut;
                const float wet = wetMod + (echoOnNow ? echoOut * kEchoMix : 0.0f);
                outL[i] = dryL * (1.0f - amt) + wet * amt;
            }

            // Channel 1 (same LFO phase, same flutter)
            if (outR != nullptr)
            {
                delayLines[1][(size_t) writePos] = dryR;
                const float wetMod = readLine (delayLines[1], delaySize, writePos, delaySamples)
                                     * ampFlutter;
                const float echoOut = readLine (echoLines[1], echoSize, echoWritePos, echoSamples);
                echoLines[1][(size_t) echoWritePos] = wetMod + kEchoFeedback * echoOut;
                const float wet = wetMod + (echoOnNow ? echoOut * kEchoMix : 0.0f);
                outR[i] = dryR * (1.0f - amt) + wet * amt;
            }

            if (++writePos >= delaySize)
                writePos = 0;
            if (++echoWritePos >= echoSize)
                echoWritePos = 0;
        }
    }

    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;

    const juce::String getName() const override { return "Drift v3"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.5; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& destData) override
    {
        if (auto xml = apvts.copyState().createXml())
            copyXmlToBinary (*xml, destData);
    }

    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size))
            if (xml->hasTagName (apvts.state.getType()))
                apvts.replaceState (juce::ValueTree::fromXml (*xml));
    }

    juce::AudioProcessorValueTreeState apvts;

private:
    static juce::AudioProcessorValueTreeState::ParameterLayout createLayout()
    {
        juce::AudioProcessorValueTreeState::ParameterLayout layout;
        layout.add (std::make_unique<juce::AudioParameterFloat> (
            juce::ParameterID { "amount", 1 }, "Amount",
            juce::NormalisableRange<float> (0.0f, 1.0f), 0.0f));
        layout.add (std::make_unique<juce::AudioParameterBool> (
            juce::ParameterID { "seqon", 1 }, "Seq", true));
        layout.add (std::make_unique<juce::AudioParameterChoice> (
            juce::ParameterID { "stepvalue", 1 }, "Rate",
            juce::StringArray { "1/4", "1/8", "1/16", "1/32" }, 2));
        layout.add (std::make_unique<juce::AudioParameterChoice> (
            juce::ParameterID { "stepcount", 1 }, "Steps",
            juce::StringArray { "8", "16" }, 1));
        for (int i = 0; i < kNumSteps; ++i)
        {
            layout.add (std::make_unique<juce::AudioParameterFloat> (
                juce::ParameterID { "step" + juce::String (i), 1 },
                "Step " + juce::String (i + 1),
                juce::NormalisableRange<float> (0.0f, 1.0f), kDefaultSteps[i]));
        }
        // v3 module switches (all on by default).
        layout.add (std::make_unique<juce::AudioParameterBool> (
            juce::ParameterID { "vibon", 1 }, "Vib", true));
        layout.add (std::make_unique<juce::AudioParameterBool> (
            juce::ParameterID { "fluon", 1 }, "Flu", true));
        layout.add (std::make_unique<juce::AudioParameterBool> (
            juce::ParameterID { "echoon", 1 }, "Echo", true));
        // v3 advanced sliders: one per module.
        layout.add (std::make_unique<juce::AudioParameterFloat> (
            juce::ParameterID { "vibrate", 1 }, "Vib Rate",
            juce::NormalisableRange<float> (0.5f, 10.0f, 0.1f), kVibratoRateHz));
        layout.add (std::make_unique<juce::AudioParameterFloat> (
            juce::ParameterID { "flurate", 1 }, "Flu Rate",
            juce::NormalisableRange<float> (2.0f, 20.0f, 0.1f), kFlutterRateHz));
        layout.add (std::make_unique<juce::AudioParameterFloat> (
            juce::ParameterID { "echotime", 1 }, "Echo Time",
            juce::NormalisableRange<float> (50.0f, 400.0f, 1.0f), 150.0f));
        return layout;
    }

    float getEffectiveAmountNow (int step) const
    {
        if (seqOn != nullptr && seqOn->load() > 0.5f)
            return (step >= 0 && step < kNumSteps && steps[step] != nullptr)
                       ? steps[step]->load() : 0.0f;
        return amount != nullptr ? amount->load() : 0.0f;
    }

    // Returns the step for this block (0-15). Never crashes on a null playhead.
    int updateStep (int numSamples)
    {
        double ppq = -1.0;
        bool playing = false;
        double bpm = 120.0;

        if (auto* playHead = getPlayHead())
        {
            if (auto pos = playHead->getPosition())
            {
                if (pos->getPpqPosition().hasValue())
                    ppq = *pos->getPpqPosition();
                playing = pos->getIsPlaying(); // plain bool in JUCE 8
                if (pos->getBpm().hasValue())
                    bpm = *pos->getBpm();
            }
        }
        if (bpm <= 0.0)
            bpm = 120.0;
        lastBpm = bpm;

        double beats = 0.0;
        if (ppq >= 0.0 && playing)
        {
            // Host transport plays: lock to the host grid, keep fallback in sync.
            beats = ppq;
            fallbackBeats = ppq;
        }
        else
        {
            // No playhead, or transport stopped: advance by sample count.
            fallbackBeats += (double) numSamples * bpm / (60.0 * (double) sr);
            beats = fallbackBeats;
        }

        int step = (int) std::floor (beats / getStepBeats()) % getStepCount();
        if (step < 0)
            step += kNumSteps;
        return step;
    }

    // Linear-interpolated read from one delay line, `delaySamples` behind writePos.
    static float readLine (const std::vector<float>& line, int size, int writePos, float delaySamples)
    {
        float readPos = (float) writePos - delaySamples;
        while (readPos < 0.0f)
            readPos += (float) size;

        const int i0 = (int) readPos;
        const int i1 = i0 + 1 < size ? i0 + 1 : 0;
        const float frac = readPos - (float) i0;
        return line[(size_t) i0] * (1.0f - frac) + line[(size_t) i1] * frac;
    }

    std::atomic<float>* amount = nullptr;
    std::atomic<float>* seqOn = nullptr;
    std::atomic<float>* stepValue = nullptr;
    std::atomic<float>* stepCount = nullptr;
    std::array<std::atomic<float>*, kNumSteps> steps {};
    std::atomic<float>* vibOn = nullptr;
    std::atomic<float>* fluOn = nullptr;
    std::atomic<float>* echoOn = nullptr;
    std::atomic<float>* vibRate = nullptr;
    std::atomic<float>* fluRate = nullptr;
    std::atomic<float>* echoTime = nullptr;
    std::atomic<int> currentStep { 0 };
    std::atomic<float> effectiveAmount { 0.0f };
    double lastBpm = 120.0;
    double fallbackBeats = 0.0;

    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> smoothedAmount;

    float sr = 44100.0f;
    std::array<std::vector<float>, 2> delayLines;
    int delaySize = 0;
    int writePos = 0;
    std::array<std::vector<float>, 2> echoLines;
    int echoSize = 0;
    int echoWritePos = 0;

    float lfoPhase = 0.0f;
    float flutterState = 0.0f;
    juce::Random random;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (DriftProcessor)
};

//==============================================================================
// Editor: one huge knob on top, 16-step grid below, SEQ / VIB / FLU / ECHO
// toggles + PARAMS button. The advanced panel (one slider per module,
// grid rate/steps, 10 vibrato presets) stays hidden on open; PARAMS
// shows/hides it and grows the window. Dark, 3 grays + 1 accent.
// Labels that earn their place only.
// setSize() is called LAST in the constructor (Boom808 no-UI lesson:
// setSize fires resized() at once, so every child must exist first).

class DriftLookAndFeel : public juce::LookAndFeel_V4
{
public:
    static constexpr juce::uint32 kAccent = 0xff4dd8ff; // the one accent colour

    void drawRotarySlider (juce::Graphics& g, int x, int y, int width, int height,
                           float sliderPos, float rotaryStartAngle, float rotaryEndAngle,
                           juce::Slider&) override
    {
        const float cx = x + width * 0.5f;
        const float cy = y + height * 0.5f;
        const float radius = juce::jmin (width, height) * 0.5f - 8.0f;

        // Knob body.
        g.setColour (juce::Colour (0xff2a2a2a));
        g.fillEllipse (cx - radius, cy - radius, radius * 2.0f, radius * 2.0f);
        g.setColour (juce::Colour (0xff555555));
        g.drawEllipse (cx - radius, cy - radius, radius * 2.0f, radius * 2.0f, 2.0f);

        // Track arc (grey) + value arc (accent). addCentredArc takes the
        // same rotary angles JUCE uses (0 = 12 o'clock, clockwise).
        juce::Path trackArc, valueArc;
        trackArc.addCentredArc (cx, cy, radius + 6.0f, radius + 6.0f, 0.0f,
                                rotaryStartAngle, rotaryEndAngle, true);
        g.setColour (juce::Colour (0xff3a3a3a));
        g.strokePath (trackArc, juce::PathStrokeType (6.0f));

        const float valueAngle = rotaryStartAngle + sliderPos * (rotaryEndAngle - rotaryStartAngle);
        valueArc.addCentredArc (cx, cy, radius + 6.0f, radius + 6.0f, 0.0f,
                                rotaryStartAngle, valueAngle, true);
        g.setColour (juce::Colour (kAccent));
        g.strokePath (valueArc, juce::PathStrokeType (6.0f));

        // Pointer line from centre to the value angle.
        const float px = cx + std::sin (valueAngle) * (radius - 14.0f);
        const float py = cy - std::cos (valueAngle) * (radius - 14.0f);
        g.setColour (juce::Colour (kAccent));
        g.drawLine (cx, cy, px, py, 5.0f);

        // Centre dot.
        g.setColour (juce::Colour (0xff161616));
        g.fillEllipse (cx - 10.0f, cy - 10.0f, 20.0f, 20.0f);
    }

    void drawButtonBackground (juce::Graphics& g, juce::Button& button,
                               const juce::Colour&, bool, bool) override
    {
        const bool on = button.getToggleState();
        g.setColour (on ? juce::Colour (kAccent) : juce::Colour (0xff2a2a2a));
        g.fillRoundedRectangle (button.getLocalBounds().toFloat(), 4.0f);
        g.setColour (juce::Colour (0xff555555));
        g.drawRoundedRectangle (button.getLocalBounds().toFloat(), 4.0f, 1.0f);
    }

    void drawButtonText (juce::Graphics& g, juce::TextButton& button,
                         bool, bool) override
    {
        g.setColour (button.getToggleState() ? juce::Colour (0xff161616)
                                            : juce::Colour (0xffe8e8e8));
        g.setFont (juce::Font (16.0f, juce::Font::bold));
        g.drawFittedText (button.getButtonText(), button.getLocalBounds(),
                          juce::Justification::centred, 1);
    }
};

// 16-column step grid: drag up/down in a column to set that step,
// drag across columns to draw several steps. Filled height is accent,
// empty part is dark grey, playing step highlights.
class StepGrid : public juce::Component
{
public:
    explicit StepGrid (DriftProcessor& p) : processor (p) {}

    void paint (juce::Graphics& g) override
    {
        const int w = getWidth();
        const int h = getHeight();
        const int numSteps = processor.getStepCount();
        const float colW = (float) w / (float) numSteps;
        const int current = processor.getCurrentStep();
        const bool seqOn = processor.isSeqOn();

        g.fillAll (juce::Colour (0xff161616));

        for (int i = 0; i < numSteps; ++i)
        {
            const float v = processor.getStepValue (i);
            const float x = (float) i * colW + 2.0f;
            const float bw = colW - 4.0f;
            const float filledH = v * (float) h;

            // Empty part.
            g.setColour (juce::Colour (0xff222222));
            g.fillRect (x, 0.0f, bw, (float) h - filledH);
            // Filled part (accent cyan).
            g.setColour (juce::Colour (DriftLookAndFeel::kAccent));
            g.fillRect (x, (float) h - filledH, bw, filledH);

            // Playing step: white top edge + brighter column.
            if (seqOn && i == current)
            {
                g.setColour (juce::Colour (0xffffffff));
                g.fillRect (x, juce::jmax (0.0f, (float) h - filledH - 3.0f), bw, 3.0f);
                g.setColour (juce::Colour (0x33ffffff));
                g.fillRect (x, 0.0f, bw, (float) h);
            }
        }
    }

    void mouseDown (const juce::MouseEvent& e) override { setStepFromMouse (e); }
    void mouseDrag (const juce::MouseEvent& e) override { setStepFromMouse (e); }

private:
    void setStepFromMouse (const juce::MouseEvent& e)
    {
        const int numSteps = processor.getStepCount();
        const int i = juce::jlimit (0, numSteps - 1, (int) (e.x / (getWidth() / (float) numSteps)));
        const float v = juce::jlimit (0.0f, 1.0f, 1.0f - (float) e.y / (float) juce::jmax (1, getHeight()));
        if (auto* param = processor.apvts.getParameter ("step" + juce::String (i)))
            param->setValueNotifyingHost (v);
        repaint();
    }

    DriftProcessor& processor;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (StepGrid)
};

class DriftEditor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit DriftEditor (DriftProcessor& p)
        : AudioProcessorEditor (p), processor (p), grid (p)
    {
        setLookAndFeel (&lookAndFeel);

        nameLabel.setText ("DRIFT", juce::dontSendNotification);
        nameLabel.setFont (juce::Font (28.0f, juce::Font::bold));
        nameLabel.setColour (juce::Label::textColourId, juce::Colour (0xffe8e8e8));
        nameLabel.setJustificationType (juce::Justification::centred);
        addAndMakeVisible (nameLabel);

        valueLabel.setFont (juce::Font (22.0f, juce::Font::bold));
        valueLabel.setColour (juce::Label::textColourId, juce::Colour (DriftLookAndFeel::kAccent));
        valueLabel.setJustificationType (juce::Justification::centred);
        addAndMakeVisible (valueLabel);

        knob = std::make_unique<juce::Slider>();
        knob->setSliderStyle (juce::Slider::RotaryVerticalDrag);
        knob->setRange (0.0, 1.0, 0.001);
        knob->setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
        knob->setLookAndFeel (&lookAndFeel);
        knob->setRotaryParameters (-2.356f, 2.356f, true); // -135deg .. +135deg
        addAndMakeVisible (knob.get());
        // No SliderAttachment: the knob shows the live effective Amount
        // (steps when SEQ is on) and writes are routed by hand below.
        knob->onValueChange = [this]
        {
            if (draggingKnob)
                return;
            draggingKnob = true;
            const float v = (float) knob->getValue();
            if (processor.isSeqOn())
            {
                // Flatten: all 16 steps take the knob value.
                for (int i = 0; i < 16; ++i)
                    if (auto* param = processor.apvts.getParameter ("step" + juce::String (i)))
                        param->setValueNotifyingHost (v);
                if (auto* amountParam = processor.apvts.getParameter ("amount"))
                    amountParam->setValueNotifyingHost (v);
            }
            else
            {
                if (auto* amountParam = processor.apvts.getParameter ("amount"))
                    amountParam->setValueNotifyingHost (v);
            }
            draggingKnob = false;
            updateValueLabel();
        };

        addAndMakeVisible (grid);

        // --- Face row: one on/off per module + PARAMS.
        seqButton.setButtonText ("SEQ");
        seqButton.setClickingTogglesState (true);
        seqButton.setLookAndFeel (&lookAndFeel);
        addAndMakeVisible (seqButton);
        seqAttachment = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (
            processor.apvts, "seqon", seqButton);

        vibButton.setButtonText ("VIB");
        vibButton.setClickingTogglesState (true);
        vibButton.setLookAndFeel (&lookAndFeel);
        addAndMakeVisible (vibButton);
        vibAttachment = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (
            processor.apvts, "vibon", vibButton);

        fluButton.setButtonText ("FLU");
        fluButton.setClickingTogglesState (true);
        fluButton.setLookAndFeel (&lookAndFeel);
        addAndMakeVisible (fluButton);
        fluAttachment = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (
            processor.apvts, "fluon", fluButton);

        echoButton.setButtonText ("ECHO");
        echoButton.setClickingTogglesState (true);
        echoButton.setLookAndFeel (&lookAndFeel);
        addAndMakeVisible (echoButton);
        echoAttachment = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (
            processor.apvts, "echoon", echoButton);

        paramsButton.setButtonText ("PARAMS");
        paramsButton.setClickingTogglesState (true);
        paramsButton.setLookAndFeel (&lookAndFeel);
        addAndMakeVisible (paramsButton);
        paramsButton.onClick = [this] { togglePanel(); };

        // --- Advanced panel: hidden on open (addChildComponent, no show).
        // One slider per module.
        setupPanelSlider (vibRateSlider, vibRateLabel, "VIB RATE", "vibrate", " Hz",
                          vibRateAttachment);
        setupPanelSlider (fluRateSlider, fluRateLabel, "FLU RATE", "flurate", " Hz",
                          fluRateAttachment);
        setupPanelSlider (echoTimeSlider, echoTimeLabel, "ECHO TIME", "echotime", " ms",
                          echoTimeAttachment);

        presetsLabel.setText ("VIBRATO PRESETS", juce::dontSendNotification);
        presetsLabel.setFont (juce::Font (16.0f, juce::Font::bold));
        presetsLabel.setColour (juce::Label::textColourId, juce::Colour (0xffe8e8e8));
        presetsLabel.setJustificationType (juce::Justification::left);
        addChildComponent (presetsLabel);

        for (int i = 0; i < 10; ++i)
        {
            presetButtons[i].setButtonText (juce::String (kVibPresets[i], 1));
            presetButtons[i].setLookAndFeel (&lookAndFeel);
            presetButtons[i].onClick = [this, i]
            {
                // A preset pick sets the vibrato rate and turns VIB on,
                // so the pick is audible at once.
                if (auto* param = processor.apvts.getParameter ("vibrate"))
                    param->setValueNotifyingHost ((kVibPresets[i] - 0.5f) / 9.5f);
                if (auto* on = processor.apvts.getParameter ("vibon"))
                    on->setValueNotifyingHost (1.0f);
            };
            addChildComponent (presetButtons[i]);
        }

        rateLabel.setText ("RATE", juce::dontSendNotification);
        rateLabel.setFont (juce::Font (16.0f, juce::Font::bold));
        rateLabel.setColour (juce::Label::textColourId, juce::Colour (0xffe8e8e8));
        rateLabel.setJustificationType (juce::Justification::centred);
        addChildComponent (rateLabel);

        static const char* rateNames[4] = { "1/4", "1/8", "1/16", "1/32" };
        for (int i = 0; i < 4; ++i)
        {
            rateButtons[i].setButtonText (rateNames[i]);
            rateButtons[i].setClickingTogglesState (false);
            rateButtons[i].setLookAndFeel (&lookAndFeel);
            rateButtons[i].onClick = [this, i]
            {
                // Choice params are normalised: index / (numChoices - 1).
                if (auto* param = processor.apvts.getParameter ("stepvalue"))
                    param->setValueNotifyingHost ((float) i / 3.0f);
            };
            addChildComponent (rateButtons[i]);
        }

        stepsLabel.setText ("STEPS", juce::dontSendNotification);
        stepsLabel.setFont (juce::Font (16.0f, juce::Font::bold));
        stepsLabel.setColour (juce::Label::textColourId, juce::Colour (0xffe8e8e8));
        stepsLabel.setJustificationType (juce::Justification::centred);
        addChildComponent (stepsLabel);

        for (int i = 0; i < 2; ++i)
        {
            stepsButtons[i].setButtonText (i == 0 ? "8" : "16");
            stepsButtons[i].setClickingTogglesState (false);
            stepsButtons[i].setLookAndFeel (&lookAndFeel);
            stepsButtons[i].onClick = [this, i]
            {
                if (auto* param = processor.apvts.getParameter ("stepcount"))
                    param->setValueNotifyingHost ((float) i);
            };
            addChildComponent (stepsButtons[i]);
        }

        updateValueLabel();
        startTimer (30);

        // LAST: setSize fires resized() at once.
        setSize (420, 700);
    }

    ~DriftEditor() override
    {
        stopTimer();
        if (knob != nullptr)
            knob->setLookAndFeel (nullptr);
        seqButton.setLookAndFeel (nullptr);
        vibButton.setLookAndFeel (nullptr);
        fluButton.setLookAndFeel (nullptr);
        echoButton.setLookAndFeel (nullptr);
        paramsButton.setLookAndFeel (nullptr);
        for (auto& b : rateButtons)
            b.setLookAndFeel (nullptr);
        for (auto& b : stepsButtons)
            b.setLookAndFeel (nullptr);
        for (auto& b : presetButtons)
            b.setLookAndFeel (nullptr);
        setLookAndFeel (nullptr);
    }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff161616));
    }

    void resized() override
    {
        nameLabel.setBounds (0, 16, getWidth(), 34);
        valueLabel.setBounds (0, 312, getWidth(), 30);
        if (knob != nullptr)
            knob->setBounds (90, 58, 240, 240);
        grid.setBounds (20, 352, getWidth() - 40, 220);
        seqButton.setBounds (20, 592, 64, 36);
        vibButton.setBounds (88, 592, 64, 36);
        fluButton.setBounds (156, 592, 64, 36);
        echoButton.setBounds (224, 592, 64, 36);
        paramsButton.setBounds (292, 592, 108, 36);

        // Advanced panel (invisible until PARAMS opens it).
        vibRateLabel.setBounds (20, 648, 90, 28);
        vibRateSlider.setBounds (118, 644, 282, 36);
        fluRateLabel.setBounds (20, 700, 90, 28);
        fluRateSlider.setBounds (118, 696, 282, 36);
        echoTimeLabel.setBounds (20, 752, 90, 28);
        echoTimeSlider.setBounds (118, 748, 282, 36);
        presetsLabel.setBounds (20, 792, 200, 20);
        for (int i = 0; i < 10; ++i)
        {
            const int row = i < 5 ? 0 : 1;
            const int col = i % 5;
            presetButtons[i].setBounds (20 + col * 76, 818 + row * 38, 72, 32);
        }
        rateLabel.setBounds (20, 896, 44, 36);
        for (int i = 0; i < 4; ++i)
            rateButtons[i].setBounds (68 + i * 42, 896, 40, 36);
        stepsLabel.setBounds (244, 896, 48, 36);
        for (int i = 0; i < 2; ++i)
            stepsButtons[i].setBounds (296 + i * 30, 896, 28, 36);
    }

private:
    void togglePanel()
    {
        paramsVisible = ! paramsVisible;
        vibRateLabel.setVisible (paramsVisible);
        vibRateSlider.setVisible (paramsVisible);
        fluRateLabel.setVisible (paramsVisible);
        fluRateSlider.setVisible (paramsVisible);
        echoTimeLabel.setVisible (paramsVisible);
        echoTimeSlider.setVisible (paramsVisible);
        presetsLabel.setVisible (paramsVisible);
        for (auto& b : presetButtons)
            b.setVisible (paramsVisible);
        rateLabel.setVisible (paramsVisible);
        for (auto& b : rateButtons)
            b.setVisible (paramsVisible);
        stepsLabel.setVisible (paramsVisible);
        for (auto& b : stepsButtons)
            b.setVisible (paramsVisible);
        setSize (420, paramsVisible ? 950 : 700);
    }

    void setupPanelSlider (juce::Slider& slider, juce::Label& label,
                           const char* labelText, const char* paramID, const char* suffix,
                           std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment>& attachment)
    {
        label.setText (labelText, juce::dontSendNotification);
        label.setFont (juce::Font (16.0f, juce::Font::bold));
        label.setColour (juce::Label::textColourId, juce::Colour (0xffe8e8e8));
        label.setJustificationType (juce::Justification::left);
        addChildComponent (label);

        slider.setSliderStyle (juce::Slider::LinearHorizontal);
        slider.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
        slider.setPopupDisplayEnabled (true, true, this);
        slider.setTextValueSuffix (suffix);
        slider.setColour (juce::Slider::trackColourId, juce::Colour (0xff3a3a3a));
        slider.setColour (juce::Slider::thumbColourId, juce::Colour (DriftLookAndFeel::kAccent));
        slider.setColour (juce::Slider::backgroundColourId, juce::Colour (0xff161616));
        addChildComponent (slider);
        attachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (
            processor.apvts, paramID, slider);
    }

    void timerCallback() override
    {
        // Live follow: knob + % follow the effective Amount; grid repaints
        // so the playing-step highlight moves. Skip the knob while the
        // user drags it, so the timer never fights a drag.
        if (knob != nullptr && ! knob->isMouseButtonDown())
            knob->setValue (processor.getEffectiveAmount(), juce::dontSendNotification);
        updateValueLabel();
        grid.repaint();
        // RATE / STEPS / PRESET segmented controls follow their parameters.
        const int rateIdx = processor.getStepValueIndex();
        for (int i = 0; i < 4; ++i)
            rateButtons[i].setToggleState (i == rateIdx, juce::dontSendNotification);
        const int stepsIdx = processor.getStepCountIndex();
        for (int i = 0; i < 2; ++i)
            stepsButtons[i].setToggleState (i == stepsIdx, juce::dontSendNotification);
        const float vibRateNow = processor.getVibRate();
        for (int i = 0; i < 10; ++i)
            presetButtons[i].setToggleState (std::fabs (vibRateNow - kVibPresets[i]) < 0.05f,
                                             juce::dontSendNotification);
    }

    void updateValueLabel()
    {
        const int pct = (int) std::round (processor.getEffectiveAmount() * 100.0);
        valueLabel.setText (juce::String (pct) + "%", juce::dontSendNotification);
    }

    DriftProcessor& processor;
    DriftLookAndFeel lookAndFeel; // declared first: destroyed last
    juce::Label nameLabel, valueLabel, rateLabel, stepsLabel;
    juce::Label vibRateLabel, fluRateLabel, echoTimeLabel, presetsLabel;
    std::unique_ptr<juce::Slider> knob;
    StepGrid grid;
    juce::TextButton seqButton, vibButton, fluButton, echoButton, paramsButton;
    std::array<juce::TextButton, 4> rateButtons;
    std::array<juce::TextButton, 2> stepsButtons;
    std::array<juce::TextButton, 10> presetButtons;
    juce::Slider vibRateSlider, fluRateSlider, echoTimeSlider;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> seqAttachment;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> vibAttachment;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> fluAttachment;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> echoAttachment;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> vibRateAttachment;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> fluRateAttachment;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> echoTimeAttachment;
    bool draggingKnob = false;
    bool paramsVisible = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (DriftEditor)
};

juce::AudioProcessorEditor* DriftProcessor::createEditor()
{
    return new DriftEditor (*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new DriftProcessor();
}
