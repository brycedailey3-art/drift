// Drift v2 — one-knob VST3 effect by j5002.
//
// One parameter, `Amount` (0.0 - 1.0, default 0.0).
// Left = dry signal. Turn right = more effect: per-note filter envelope
// + vibrato + flutter, all growing with the knob.
//
// v2 adds a tempo-synced 16-step sequencer (one bar, one 16th per step).
// When SEQ is on, the current step's value IS the knob: higher step =
// more effect. When SEQ is off, the manual knob drives the effect as in v1.
// Dragging the big knob while SEQ is on flattens all 16 steps to that value.
//
// DSP chain (wet path, per sample):
//   dry -> envelope-driven lowpass (StateVariableTPTFilter) -> modulated
//   delay line (vibrato sine LFO + smoothed-random flutter) -> amplitude
//   flutter -> wet/dry mix by Amount.
// At Amount 0 the mix is exactly dry (hard bypass, bit-exact).
// Stereo shares one envelope follower and one LFO phase (stable image).
// Honest latency: up to ~8 ms of delay line, reported via setLatencySamples.

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_dsp/juce_dsp.h>

#include <array>
#include <cmath>
#include <vector>

namespace
{
constexpr float kBaseCutoffHz   = 500.0f;
constexpr float kEnvelopeHz     = 7500.0f; // added at full Amount, full-scale input
constexpr float kBaseResonance  = 0.7f;
constexpr float kBaseDelayMs    = 6.0f;
constexpr float kVibratoDepthMs = 1.8f;   // at full Amount
constexpr float kFlutterDepthMs = 0.7f;   // at full Amount
constexpr float kVibratoRateHz  = 5.2f;
constexpr float kFlutterRateHz  = 10.0f;  // smoothed-random lowpass corner
constexpr float kAmpFlutter     = 0.03f;  // +/-3% at full Amount
constexpr float kLatencyMs      = 8.0f;   // max delay line length, reported honestly
constexpr float kTwoPi          = 6.283185307179586f;
constexpr int   kNumSteps       = 16;
constexpr float kDefaultSteps[kNumSteps] =
    { 1.0f, 0.0f, 0.5f, 0.0f, 0.75f, 0.0f, 1.0f, 0.25f,
      0.5f, 0.0f, 0.75f, 0.0f, 1.0f, 0.5f, 0.0f, 0.25f };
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
    }

    // --- Sequencer state for the editor (atomics: audio thread writes, UI reads).
    int   getCurrentStep()    const { return currentStep.load(); }
    float getEffectiveAmount() const { return effectiveAmount.load(); }
    bool  isSeqOn()           const { return seqOn != nullptr && seqOn->load() > 0.5f; }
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

        juce::dsp::ProcessSpec spec { sampleRate,
                                      (juce::uint32) samplesPerBlock,
                                      (juce::uint32) getTotalNumOutputChannels() };
        filter.prepare (spec);
        filter.setType (juce::dsp::StateVariableTPTFilterType::lowpass);
        filter.setCutoffFrequency (kBaseCutoffHz);
        filter.setResonance (kBaseResonance);

        // Delay line: base 6 ms + vibrato 1.8 ms + flutter 0.7 ms, plus margin.
        delaySize = (int) std::ceil (sampleRate * 0.02) + 4;
        for (auto& line : delayLines)
        {
            line.assign ((size_t) delaySize, 0.0f);
        }
        writePos = 0;

        smoothedAmount.reset (sampleRate, 0.02);
        smoothedAmount.setCurrentAndTargetValue (getEffectiveAmountNow (0));

        envelope = 0.0f;
        attackCoeff  = 1.0f - std::exp (-1.0f / (sr * 0.002f));
        releaseCoeff = 1.0f - std::exp (-1.0f / (sr * 0.180f));
        lfoPhase = 0.0f;
        lfoStep = kTwoPi * kVibratoRateHz / sr;
        flutterState = 0.0f;
        flutterAlpha = 1.0f - std::exp (-kTwoPi * kFlutterRateHz / sr);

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

        float* outL = buffer.getWritePointer (0);
        float* outR = numChannels > 1 ? buffer.getWritePointer (1) : nullptr;

        for (int i = 0; i < numSamples; ++i)
        {
            const float dryL = outL[i];
            const float dryR = outR != nullptr ? outR[i] : dryL;
            const float amt  = smoothedAmount.getNextValue();

            // --- Envelope follower: rectified mono sum, fast attack, slow release.
            const float rect = std::fabs ((dryL + dryR) * 0.5f);
            const float coeff = rect > envelope ? attackCoeff : releaseCoeff;
            envelope += coeff * (rect - envelope);

            // --- Filter cutoff/resonance follow the envelope and the knob.
            const float cutoff = juce::jlimit (100.0f, 20000.0f,
                                               kBaseCutoffHz + envelope * amt * kEnvelopeHz);
            filter.setCutoffFrequency (cutoff);
            filter.setResonance (kBaseResonance + amt * 0.5f);

            // --- Vibrato (regular sine LFO) + flutter (smoothed random noise).
            const float vibrato = std::sin (lfoPhase) * kVibratoDepthMs * amt;
            lfoPhase += lfoStep;
            if (lfoPhase >= kTwoPi)
                lfoPhase -= kTwoPi;

            const float noiseTarget = random.nextFloat() * 2.0f - 1.0f;
            flutterState += flutterAlpha * (noiseTarget - flutterState);
            const float flutterMs = flutterState * kFlutterDepthMs * amt;
            const float ampFlutter = 1.0f + flutterState * kAmpFlutter * amt;

            const float delayMs = kBaseDelayMs + vibrato + flutterMs;
            const float delaySamples = juce::jlimit (0.0f, (float) (delaySize - 2),
                                                     delayMs * sr / 1000.0f);

            // --- Per channel: filter -> delay line -> mix.
            // Channel 0
            {
                const float filtered = filter.processSample (0, dryL);
                delayLines[0][(size_t) writePos] = filtered;
                const float wet = readDelay (0, delaySamples) * ampFlutter;
                outL[i] = dryL * (1.0f - amt) + wet * amt;
            }

            // Channel 1 (same follower, same LFO phase, same flutter)
            if (outR != nullptr)
            {
                const float filtered = filter.processSample (1, dryR);
                delayLines[1][(size_t) writePos] = filtered;
                const float wet = readDelay (1, delaySamples) * ampFlutter;
                outR[i] = dryR * (1.0f - amt) + wet * amt;
            }

            if (++writePos >= delaySize)
                writePos = 0;
        }
    }

    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;

    const juce::String getName() const override { return "Drift v2"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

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
    float readDelay (int channel, float delaySamples) const
    {
        float readPos = (float) writePos - delaySamples;
        while (readPos < 0.0f)
            readPos += (float) delaySize;

        const int i0 = (int) readPos;
        const int i1 = i0 + 1 < delaySize ? i0 + 1 : 0;
        const float frac = readPos - (float) i0;
        const auto& line = delayLines[(size_t) channel];
        return line[(size_t) i0] * (1.0f - frac) + line[(size_t) i1] * frac;
    }

    std::atomic<float>* amount = nullptr;
    std::atomic<float>* seqOn = nullptr;
    std::atomic<float>* stepValue = nullptr;
    std::atomic<float>* stepCount = nullptr;
    std::array<std::atomic<float>*, kNumSteps> steps {};
    std::atomic<int> currentStep { 0 };
    std::atomic<float> effectiveAmount { 0.0f };
    double lastBpm = 120.0;
    double fallbackBeats = 0.0;

    juce::dsp::StateVariableTPTFilter<float> filter;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> smoothedAmount;

    float sr = 44100.0f;
    std::array<std::vector<float>, 2> delayLines;
    int delaySize = 0;
    int writePos = 0;

    float envelope = 0.0f;
    float attackCoeff = 0.0f;
    float releaseCoeff = 0.0f;
    float lfoPhase = 0.0f;
    float lfoStep = 0.0f;
    float flutterState = 0.0f;
    float flutterAlpha = 0.0f;
    juce::Random random;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (DriftProcessor)
};

//==============================================================================
// Editor: one huge knob on top, 16-step grid below, SEQ toggle + RATE + STEPS.
// Dark, 3 grays + 1 accent. Labels that earn their place only.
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

        seqButton.setButtonText ("SEQ");
        seqButton.setClickingTogglesState (true);
        seqButton.setLookAndFeel (&lookAndFeel);
        addAndMakeVisible (seqButton);
        seqAttachment = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (
            processor.apvts, "seqon", seqButton);

        rateLabel.setText ("RATE", juce::dontSendNotification);
        rateLabel.setFont (juce::Font (16.0f, juce::Font::bold));
        rateLabel.setColour (juce::Label::textColourId, juce::Colour (0xffe8e8e8));
        rateLabel.setJustificationType (juce::Justification::centred);
        addAndMakeVisible (rateLabel);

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
            addAndMakeVisible (rateButtons[i]);
        }

        stepsLabel.setText ("STEPS", juce::dontSendNotification);
        stepsLabel.setFont (juce::Font (16.0f, juce::Font::bold));
        stepsLabel.setColour (juce::Label::textColourId, juce::Colour (0xffe8e8e8));
        stepsLabel.setJustificationType (juce::Justification::centred);
        addAndMakeVisible (stepsLabel);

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
            addAndMakeVisible (stepsButtons[i]);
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
        for (auto& b : rateButtons)
            b.setLookAndFeel (nullptr);
        for (auto& b : stepsButtons)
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
        rateLabel.setBounds (88, 592, 44, 36);
        for (int i = 0; i < 4; ++i)
            rateButtons[i].setBounds (136 + i * 42, 592, 40, 36);
        stepsLabel.setBounds (306, 592, 48, 36);
        for (int i = 0; i < 2; ++i)
            stepsButtons[i].setBounds (356 + i * 30, 592, 28, 36);
    }

private:
    void timerCallback() override
    {
        // Live follow: knob + % follow the effective Amount; grid repaints
        // so the playing-step highlight moves. Skip the knob while the
        // user drags it, so the timer never fights a drag.
        if (knob != nullptr && ! knob->isMouseButtonDown())
            knob->setValue (processor.getEffectiveAmount(), juce::dontSendNotification);
        updateValueLabel();
        grid.repaint();
        // RATE / STEPS segmented controls follow their parameters.
        const int rateIdx = processor.getStepValueIndex();
        for (int i = 0; i < 4; ++i)
            rateButtons[i].setToggleState (i == rateIdx, juce::dontSendNotification);
        const int stepsIdx = processor.getStepCountIndex();
        for (int i = 0; i < 2; ++i)
            stepsButtons[i].setToggleState (i == stepsIdx, juce::dontSendNotification);
    }

    void updateValueLabel()
    {
        const int pct = (int) std::round (processor.getEffectiveAmount() * 100.0);
        valueLabel.setText (juce::String (pct) + "%", juce::dontSendNotification);
    }

    DriftProcessor& processor;
    DriftLookAndFeel lookAndFeel; // declared first: destroyed last
    juce::Label nameLabel, valueLabel, rateLabel, stepsLabel;
    std::unique_ptr<juce::Slider> knob;
    StepGrid grid;
    juce::TextButton seqButton;
    std::array<juce::TextButton, 4> rateButtons;
    std::array<juce::TextButton, 2> stepsButtons;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> seqAttachment;
    bool draggingKnob = false;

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
