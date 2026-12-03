// Drift v1 — one-knob VST3 effect by j5002.
//
// One parameter, `Amount` (0.0 - 1.0, default 0.0).
// Left = dry signal. Turn right = more effect: per-note filter envelope
// + vibrato + flutter, all growing with the knob.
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
        smoothedAmount.setCurrentAndTargetValue (amount->load());

        envelope = 0.0f;
        attackCoeff  = 1.0f - std::exp (-1.0f / (sr * 0.002f));
        releaseCoeff = 1.0f - std::exp (-1.0f / (sr * 0.180f));
        lfoPhase = 0.0f;
        lfoStep = kTwoPi * kVibratoRateHz / sr;
        flutterState = 0.0f;
        flutterAlpha = 1.0f - std::exp (-kTwoPi * kFlutterRateHz / sr);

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

        smoothedAmount.setTargetValue (amount->load());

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

    const juce::String getName() const override { return "Drift v1"; }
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
        return { std::make_unique<juce::AudioParameterFloat> (
            juce::ParameterID { "amount", 1 }, "Amount",
            juce::NormalisableRange<float> (0.0f, 1.0f), 0.0f) };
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
// Editor: one huge knob, centred. Dark, 3 grays + 1 accent.
// Labels that earn their place only: plugin name + knob value as %.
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
};

class DriftEditor : public juce::AudioProcessorEditor
{
public:
    explicit DriftEditor (DriftProcessor& p)
        : AudioProcessorEditor (p), processor (p)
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
        knobAttachment = std::make_unique<SliderAttachment> (processor.apvts, "amount", *knob);
        knob->onValueChange = [this] { updateValueLabel(); };
        updateValueLabel();

        // LAST: setSize fires resized() at once.
        setSize (420, 480);
    }

    ~DriftEditor() override
    {
        if (knob != nullptr)
            knob->setLookAndFeel (nullptr);
        setLookAndFeel (nullptr);
    }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff161616));
    }

    void resized() override
    {
        nameLabel.setBounds (0, 22, getWidth(), 34);
        valueLabel.setBounds (0, 412, getWidth(), 30);
        if (knob != nullptr)
            knob->setBounds (60, 96, 300, 300);
    }

private:
    using SliderAttachment = juce::AudioProcessorValueTreeState::SliderAttachment;

    void updateValueLabel()
    {
        const int pct = (int) std::round (knob->getValue() * 100.0);
        valueLabel.setText (juce::String (pct) + "%", juce::dontSendNotification);
    }

    DriftProcessor& processor;
    DriftLookAndFeel lookAndFeel; // declared first: destroyed last
    juce::Label nameLabel, valueLabel;
    std::unique_ptr<juce::Slider> knob;
    std::unique_ptr<SliderAttachment> knobAttachment;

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
