#include "PluginProcessor.h"
#include "PluginEditor.h"
#include <algorithm>
#include <cmath>

namespace
{
    // Largos base de las 8 líneas de la red (ms), no múltiplos entre sí
    constexpr float kLineMs[8] = { 31.3f, 37.9f, 43.1f, 47.7f, 53.9f, 59.3f, 64.7f, 71.1f };

    // Difusión de entrada: 4 filtros paso todo (ms)
    constexpr float kApMs[4] = { 5.3f, 7.9f, 11.3f, 13.7f };

    // Carácter por tipo: Room, Hall, Plate, Vocal Space, Shimmer Air
    constexpr float kTypeSize[5]    = { 0.85f, 1.35f, 0.95f, 0.75f, 1.15f };
    constexpr float kTypeDiffuse[5] = { 0.60f, 0.75f, 0.90f, 0.55f, 0.80f };
    constexpr float kTypeDark[5]    = { 0.05f, 0.10f, -0.20f, 0.15f, -0.25f };

    // Hadamard de 8 puntos normalizada (ortogonal: no suma ni pierde energía)
    void hadamard8(std::array<float, 8>& v)
    {
        for (int len = 1; len < 8; len <<= 1)
            for (int i = 0; i < 8; i += len << 1)
                for (int j = i; j < i + len; ++j)
                {
                    const float a = v[(size_t) j];
                    const float b = v[(size_t) (j + len)];
                    v[(size_t) j] = a + b;
                    v[(size_t) (j + len)] = a - b;
                }

        for (auto& x : v)
            x *= 0.35355339f;
    }

    // Distorsión: Suave (tanh con sesgo), Cálida (más armónicos pares), Dura (recorte)
    float shapeDist(float x, float amount, int type, float bias)
    {
        float k = 1.0f + amount * 12.0f;
        float b = bias;

        if (type == 1)
        {
            b += 0.25f;
            k *= 0.8f;
        }
        else if (type == 2)
        {
            k *= 1.6f;
            const float y = juce::jlimit(-1.0f, 1.0f, x * k + b) - juce::jlimit(-1.0f, 1.0f, b);
            return y * 0.8f;
        }

        const float norm = std::tanh(k + b) - std::tanh(b) + 1.0e-6f;
        return (std::tanh(x * k + b) - std::tanh(b)) / norm;
    }
}

const juce::StringArray VoxStudioProcessor::reverbPresetNames {
    "Room", "Hall", "Plate", "Vocal Space", "Shimmer Air"
};

const juce::StringArray VoxStudioProcessor::delayDivisionNames {
    "1/1", "1/2", "1/4", "1/8", "1/16", "1/4 dot", "1/8 dot", "1/4 trip"
};

const juce::StringArray VoxStudioProcessor::distTypeNames {
    "Suave", "Calida", "Dura"
};

VoxStudioProcessor::VoxStudioProcessor()
    : AudioProcessor(BusesProperties()
                        .withInput("Input", juce::AudioChannelSet::stereo(), true)
                        .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      apvts(*this, nullptr, "PARAMS", createLayout())
{
    for (auto& s : specBands)
        s.store(0.0f);
}

juce::AudioProcessorValueTreeState::ParameterLayout VoxStudioProcessor::createLayout()
{
    std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;

    params.push_back(std::make_unique<juce::AudioParameterBool>("bypass", "Bypass", false));

    params.push_back(std::make_unique<juce::AudioParameterFloat>("in_gain", "Input",
        juce::NormalisableRange<float>(-24.0f, 12.0f, 0.1f), 0.0f));

    // Gate
    params.push_back(std::make_unique<juce::AudioParameterFloat>("dyn_gate", "Gate",
        juce::NormalisableRange<float>(-80.0f, 0.0f, 0.1f), -50.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("dyn_hyst", "Hysteresis",
        juce::NormalisableRange<float>(0.0f, 12.0f, 0.1f), 6.0f));

    // DYNAMICS
    params.push_back(std::make_unique<juce::AudioParameterFloat>("dyn_deess", "De-Ess",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("dyn_focus", "Focus",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.5f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("dyn_color", "Color",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.5f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("dyn_hp", "HP Freq",
        juce::NormalisableRange<float>(20.0f, 500.0f, 0.1f, 0.4f), 20.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("dyn_lp", "LP Freq",
        juce::NormalisableRange<float>(2000.0f, 20000.0f, 1.0f, 0.4f), 20000.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("dyn_mix", "Dyn Mix",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 1.0f));

    // Distorsión
    params.push_back(std::make_unique<juce::AudioParameterFloat>("dyn_drive", "Dyn Drive",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterChoice>("dyn_dist_type", "Dist Type",
        distTypeNames, 0));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("dyn_dist_mix", "Dist Mix",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("dyn_dist_tone", "Dist Tone",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.5f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("dyn_dist_bias", "Dist Bias",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("dyn_dist_out", "Dist Out",
        juce::NormalisableRange<float>(-12.0f, 6.0f, 0.1f), 0.0f));

    // Compresor
    params.push_back(std::make_unique<juce::AudioParameterFloat>("comp_threshold", "Threshold",
        juce::NormalisableRange<float>(-60.0f, 0.0f, 0.1f), -18.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("comp_ratio", "Ratio",
        juce::NormalisableRange<float>(1.0f, 20.0f, 0.1f), 4.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("comp_attack", "Attack",
        juce::NormalisableRange<float>(0.1f, 200.0f, 0.1f, 0.4f), 10.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("comp_release", "Release",
        juce::NormalisableRange<float>(10.0f, 1500.0f, 0.1f, 0.4f), 120.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("comp_makeup", "Makeup",
        juce::NormalisableRange<float>(0.0f, 24.0f, 0.1f), 0.0f));

    // EQ
    const float defFreq[] = { 120.0f, 500.0f, 2500.0f, 8000.0f, 300.0f, 5000.0f };
    for (int b = 0; b < VoxStudioProcessor::numEqBands; ++b)
    {
        const juce::String n = "eq" + juce::String(b + 1) + "_";
        params.push_back(std::make_unique<juce::AudioParameterFloat>(n + "freq", "EQ " + juce::String(b + 1) + " Freq",
            juce::NormalisableRange<float>(20.0f, 20000.0f, 0.1f, 0.3f), defFreq[b]));
        params.push_back(std::make_unique<juce::AudioParameterFloat>(n + "gain", "EQ " + juce::String(b + 1) + " Gain",
            juce::NormalisableRange<float>(-12.0f, 12.0f, 0.1f), 0.0f));
        params.push_back(std::make_unique<juce::AudioParameterFloat>(n + "q", "EQ " + juce::String(b + 1) + " Q",
            juce::NormalisableRange<float>(0.1f, 10.0f, 0.01f, 0.5f), 1.0f));
    }

    // Reverb (rev_diff y rev_early se conservan por compatibilidad, pero no se usan)
    params.push_back(std::make_unique<juce::AudioParameterFloat>("rev_room", "Room Size",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.5f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("rev_decay", "Decay",
        juce::NormalisableRange<float>(0.1f, 5.0f, 0.01f), 1.8f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("rev_damp", "Damping",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.5f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("rev_mix", "Mix",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.25f));
    params.push_back(std::make_unique<juce::AudioParameterInt>("rev_preset", "Preset", 0, 4, 0));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("rev_pre", "Pre-Delay",
        juce::NormalisableRange<float>(0.0f, 200.0f, 0.1f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("rev_diff", "Diffusion",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.6f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("rev_early", "Early",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.3f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("mod_rate", "Mod Rate",
        juce::NormalisableRange<float>(0.05f, 5.0f, 0.01f, 0.5f), 0.8f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("mod_depth", "Mod Depth",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.35f));

    // Saturador
    params.push_back(std::make_unique<juce::AudioParameterFloat>("sat_drive", "Sat Drive",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("sat_warm", "Sat Warm",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("sat_tone", "Sat Tone",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.5f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("sat_out", "Sat Out",
        juce::NormalisableRange<float>(-12.0f, 6.0f, 0.1f), 0.0f));

    // Delay
    params.push_back(std::make_unique<juce::AudioParameterFloat>("sfx_drive", "Drive",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("sfx_delay", "Delay Wet",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.25f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("sfx_delay_dry", "Delay Dry",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 1.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("sfx_delay_fb", "Delay Feedback",
        juce::NormalisableRange<float>(0.0f, 0.9f, 0.001f), 0.35f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("sfx_delay_drv", "Delay Drive",
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterChoice>("sfx_delay_div", "Delay Division",
        delayDivisionNames, 2));

    params.push_back(std::make_unique<juce::AudioParameterFloat>("out_gain", "Output",
        juce::NormalisableRange<float>(-24.0f, 12.0f, 0.1f), 0.0f));

    return { params.begin(), params.end() };
}

void VoxStudioProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    currentSampleRate = sampleRate;
    spec.sampleRate = sampleRate;
    spec.maximumBlockSize = static_cast<juce::uint32>(samplesPerBlock);
    spec.numChannels = 2;

    inputGain.prepare(spec);
    compressor.prepare(spec);
    makeupGain.prepare(spec);
    outputGain.prepare(spec);

    for (auto& band : eqBands)
        band.prepare(spec);
    deEsserBand.prepare(spec);
    dynColorBand.prepare(spec);
    dynHpBand.prepare(spec);
    dynLpBand.prepare(spec);

    const int blk = juce::jmax(samplesPerBlock, 1);
    dynDryBuffer.setSize(2, blk);
    dynDryBuffer.clear();
    sideBuffer.setSize(2, blk);
    sideBuffer.clear();
    compInBuffer.setSize(2, blk);
    compInBuffer.clear();

    deEsserEnv = 0.0f;
    compEnvDb = 0.0f;
    gateEnv = 0.0f;
    gateGainSm = 0.0f;
    gateOpenState = false;

    distToneState[0] = distToneState[1] = 0.0f;
    satLpState[0] = satLpState[1] = 0.0f;
    satToneState[0] = satToneState[1] = 0.0f;

    delayBuffer.setSize(2, static_cast<int>(sampleRate * 4.0) + 1);
    delayBuffer.clear();
    delayWritePos = 0;

    for (int i = 0; i < kFdn; ++i)
    {
        fdnBuf[(size_t) i].assign((size_t) (sampleRate * 0.2) + 64, 0.0f);
        fdnWrite[(size_t) i] = 0;
        fdnLp[(size_t) i] = 0.0f;
    }

    for (int k = 0; k < 4; ++k)
    {
        apBuf[(size_t) k].assign((size_t) juce::jmax(4.0, kApMs[k] * 0.001 * sampleRate), 0.0f);
        apIdx[(size_t) k] = 0;
    }

    preBuf.assign((size_t) (sampleRate * 0.25) + 4, 0.0f);
    preWrite = 0;
    revHpState = 0.0f;
    revLfo = 0.0;

    fftFill = 0;

    updateEq();
}

bool VoxStudioProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const
{
    return layouts.getMainOutputChannelSet() == juce::AudioChannelSet::stereo()
        && layouts.getMainInputChannelSet() == juce::AudioChannelSet::stereo();
}

void VoxStudioProcessor::updateCompressor()
{
    compressor.setThreshold(apvts.getRawParameterValue("comp_threshold")->load());
    compressor.setRatio(apvts.getRawParameterValue("comp_ratio")->load());
    compressor.setAttack(apvts.getRawParameterValue("comp_attack")->load());
    compressor.setRelease(apvts.getRawParameterValue("comp_release")->load());
}

void VoxStudioProcessor::updateEq()
{
    for (int b = 0; b < numEqBands; ++b)
    {
        const juce::String n = "eq" + juce::String(b + 1) + "_";
        const float freq   = apvts.getRawParameterValue(n + "freq")->load();
        const float gainDb = apvts.getRawParameterValue(n + "gain")->load();
        const float q      = apvts.getRawParameterValue(n + "q")->load();
        const float gain   = juce::Decibels::decibelsToGain(gainDb);

        auto coeffs = juce::dsp::IIR::Coefficients<float>::makePeakFilter(currentSampleRate, freq, q, gain);
        *eqBands[(size_t) b].state = *coeffs;
    }
}

void VoxStudioProcessor::updateDeEsser()
{
    const float focus = apvts.getRawParameterValue("dyn_focus")->load();
    const float freq = 2000.0f * std::pow(5.0f, focus);

    auto coeffs = juce::dsp::IIR::Coefficients<float>::makeBandPass(currentSampleRate, freq, 2.0f);
    *deEsserBand.state = *coeffs;
}

void VoxStudioProcessor::updateDynFilters()
{
    const float hp  = apvts.getRawParameterValue("dyn_hp")->load();
    const float lp  = apvts.getRawParameterValue("dyn_lp")->load();
    const float col = apvts.getRawParameterValue("dyn_color")->load();
    const float nyq = 0.45f * (float) currentSampleRate;

    *dynHpBand.state = *juce::dsp::IIR::Coefficients<float>::makeHighPass((float) currentSampleRate,
                                                                          juce::jmin(hp, nyq), 0.707f);
    *dynLpBand.state = *juce::dsp::IIR::Coefficients<float>::makeLowPass((float) currentSampleRate,
                                                                         juce::jmin(lp, nyq), 0.707f);
    *dynColorBand.state = *juce::dsp::IIR::Coefficients<float>::makeHighShelf((float) currentSampleRate, 3000.0f, 0.707f,
                              juce::Decibels::decibelsToGain((col - 0.5f) * 12.0f));
}

void VoxStudioProcessor::processDynamics(juce::AudioBuffer<float>& buffer)
{
    const float thrDb    = apvts.getRawParameterValue("dyn_gate")->load();
    const float hyst     = apvts.getRawParameterValue("dyn_hyst")->load();
    const float openLin  = juce::Decibels::decibelsToGain(thrDb);
    const float closeLin = juce::Decibels::decibelsToGain(thrDb - hyst);
    const float attackC  = std::exp(-1.0f / (0.003f * (float) currentSampleRate));
    const float releaseC = std::exp(-1.0f / (0.150f * (float) currentSampleRate));
    const float envC     = std::exp(-1.0f / (0.010f * (float) currentSampleRate));

    const int n = buffer.getNumSamples();
    const int nCh = juce::jmin(buffer.getNumChannels(), 2);
    if (nCh == 0 || n == 0)
        return;

    float* L = buffer.getWritePointer(0);
    float* R = (nCh > 1) ? buffer.getWritePointer(1) : nullptr;

    for (int i = 0; i < n; ++i)
    {
        float level = std::abs(L[i]);
        if (R != nullptr)
            level = juce::jmax(level, std::abs(R[i]));

        gateEnv = level > gateEnv ? level : gateEnv * envC;

        if (! gateOpenState && gateEnv > openLin)
            gateOpenState = true;
        else if (gateOpenState && gateEnv < closeLin)
            gateOpenState = false;

        const float target = gateOpenState ? 1.0f : 0.0f;
        const float coef   = gateOpenState ? attackC : releaseC;
        gateGainSm = target + (gateGainSm - target) * coef;

        L[i] *= gateGainSm;
        if (R != nullptr)
            R[i] *= gateGainSm;
    }

    gateOpen.store(gateOpenState);
}

void VoxStudioProcessor::processDeEsser(juce::AudioBuffer<float>& buffer)
{
    const float amount = apvts.getRawParameterValue("dyn_deess")->load();
    const int n = buffer.getNumSamples();
    if (amount <= 0.001f || n == 0 || buffer.getNumChannels() < 2)
        return;

    if (sideBuffer.getNumSamples() < n)
        sideBuffer.setSize(2, n, false, false, true);

    sideBuffer.copyFrom(0, 0, buffer, 0, 0, n);
    sideBuffer.copyFrom(1, 0, buffer, 1, 0, n);

    updateDeEsser();
    juce::dsp::AudioBlock<float> sideBlock(sideBuffer);
    juce::dsp::ProcessContextReplacing<float> sideCtx(sideBlock);
    deEsserBand.process(sideCtx);

    const float attackC  = std::exp(-1.0f / (0.001f * (float) currentSampleRate));
    const float releaseC = std::exp(-1.0f / (0.080f * (float) currentSampleRate));
    const float thrDb    = -30.0f;
    const float maxRedDb = amount * 15.0f;

    float* d0 = buffer.getWritePointer(0);
    float* d1 = buffer.getWritePointer(1);
    const float* b0 = sideBuffer.getReadPointer(0);
    const float* b1 = sideBuffer.getReadPointer(1);

    for (int i = 0; i < n; ++i)
    {
        const float level = juce::jmax(std::abs(b0[i]), std::abs(b1[i]));
        deEsserEnv = level > deEsserEnv
                       ? attackC * deEsserEnv + (1.0f - attackC) * level
                       : releaseC * deEsserEnv + (1.0f - releaseC) * level;

        const float envDb = juce::Decibels::gainToDecibels(deEsserEnv, -100.0f);
        const float reduceDb = juce::jmin(juce::jmax(0.0f, envDb - thrDb) * 0.7f, maxRedDb);
        const float g = juce::Decibels::decibelsToGain(-reduceDb);

        d0[i] -= b0[i] * (1.0f - g);
        d1[i] -= b1[i] * (1.0f - g);
    }
}

// DYNAMICS: drive, distorsión (tipo, tono, sesgo, salida y mezcla), color, filtros y mezcla general
void VoxStudioProcessor::processDynModule(juce::AudioBuffer<float>& buffer)
{
    const int n = buffer.getNumSamples();
    if (buffer.getNumChannels() < 2 || n == 0)
        return;

    const float mix      = apvts.getRawParameterValue("dyn_mix")->load();
    const float drive    = apvts.getRawParameterValue("dyn_drive")->load();
    const float distMix  = apvts.getRawParameterValue("dyn_dist_mix")->load();
    const int   distType = (int) apvts.getRawParameterValue("dyn_dist_type")->load();
    const float distTone = apvts.getRawParameterValue("dyn_dist_tone")->load();
    const float distBias = apvts.getRawParameterValue("dyn_dist_bias")->load();
    const float distOutLin = juce::Decibels::decibelsToGain(apvts.getRawParameterValue("dyn_dist_out")->load());

    if (dynDryBuffer.getNumSamples() < n)
        dynDryBuffer.setSize(2, n, false, false, true);

    for (int ch = 0; ch < 2; ++ch)
        dynDryBuffer.copyFrom(ch, 0, buffer, ch, 0, n);

    if (drive > 0.0f)
    {
        const float k    = 1.0f + drive * 9.0f;
        const float norm = std::tanh(k);
        for (int ch = 0; ch < 2; ++ch)
        {
            auto* d = buffer.getWritePointer(ch);
            for (int i = 0; i < n; ++i)
                d[i] = std::tanh(d[i] * k) / norm;
        }
    }

    if (distMix > 0.0f)
    {
        const float amount = juce::jmax(drive, 0.3f);
        const float a = juce::jmap(distTone, 0.0f, 1.0f, 0.15f, 0.95f);

        for (int ch = 0; ch < 2; ++ch)
        {
            auto* d = buffer.getWritePointer(ch);
            for (int i = 0; i < n; ++i)
            {
                const float clean = d[i];
                const float dist  = shapeDist(clean, amount, distType, distBias * 0.6f);
                distToneState[ch] += a * (dist - distToneState[ch]);
                d[i] = clean * (1.0f - distMix) + distToneState[ch] * distOutLin * distMix;
            }
        }
    }

    updateDynFilters();
    juce::dsp::AudioBlock<float> block(buffer);
    juce::dsp::ProcessContextReplacing<float> ctx(block);
    dynHpBand.process(ctx);
    dynLpBand.process(ctx);
    dynColorBand.process(ctx);

    for (int ch = 0; ch < 2; ++ch)
    {
        buffer.applyGain(ch, 0, n, mix);
        buffer.addFrom(ch, 0, dynDryBuffer, ch, 0, n, 1.0f - mix);
    }
}

// Saturador: sesgo asimétrico (armónicos pares), calidez de graves y balance de agudos
void VoxStudioProcessor::processSaturator(juce::AudioBuffer<float>& buffer)
{
    const int n = buffer.getNumSamples();
    if (n == 0)
        return;

    const float drive = apvts.getRawParameterValue("sat_drive")->load();
    const float warm  = apvts.getRawParameterValue("sat_warm")->load();
    const float tone  = apvts.getRawParameterValue("sat_tone")->load();
    const float outDb = apvts.getRawParameterValue("sat_out")->load();

    if (drive <= 0.001f && warm <= 0.001f && std::abs(tone - 0.5f) < 0.001f && std::abs(outDb) < 0.001f)
        return;

    const bool shapeOn = (drive > 0.001f || warm > 0.001f);
    const float outLin = juce::Decibels::decibelsToGain(outDb);
    const float k      = 1.0f + drive * 6.0f;
    const float bias   = warm * 0.35f;
    const float tanhB  = std::tanh(bias);
    const float norm   = std::tanh(k + bias) - tanhB + 1.0e-6f;

    for (int ch = 0; ch < juce::jmin(2, buffer.getNumChannels()); ++ch)
    {
        auto* d = buffer.getWritePointer(ch);
        for (int i = 0; i < n; ++i)
        {
            const float x = d[i];
            float y = shapeOn ? (std::tanh(k * x + bias) - tanhB) / norm : x;

            satLpState[ch] += 0.12f * (y - satLpState[ch]);
            y += warm * 0.5f * satLpState[ch];

            satToneState[ch] += 0.2f * (y - satToneState[ch]);
            const float highs = y - satToneState[ch];
            y = satToneState[ch] + highs * (0.5f + tone);

            d[i] = y * outLin;
        }
    }
}

double VoxStudioProcessor::delayTimeMs() const
{
    double bpm = 120.0;
    if (auto* ph = getPlayHead())
        if (auto pos = ph->getPosition())
            if (auto hostBpm = pos->getBpm())
                if (*hostBpm > 20.0)
                    bpm = *hostBpm;

    const double quarterMs = 60000.0 / bpm;
    const int idx = static_cast<int>(apvts.getRawParameterValue("sfx_delay_div")->load());

    switch (idx)
    {
        case 0: return quarterMs * 4.0;
        case 1: return quarterMs * 2.0;
        case 2: return quarterMs;
        case 3: return quarterMs * 0.5;
        case 4: return quarterMs * 0.25;
        case 5: return quarterMs * 1.5;
        case 6: return quarterMs * 0.75;
        case 7: return quarterMs * (2.0 / 3.0);
        default: return quarterMs;
    }
}

void VoxStudioProcessor::processSFX(juce::AudioBuffer<float>& buffer)
{
    const float drive    = apvts.getRawParameterValue("sfx_drive")->load();
    const float wet      = apvts.getRawParameterValue("sfx_delay")->load();
    const float dry      = apvts.getRawParameterValue("sfx_delay_dry")->load();
    const float fb       = apvts.getRawParameterValue("sfx_delay_fb")->load();
    const float dlyDrive = apvts.getRawParameterValue("sfx_delay_drv")->load();

    const int bufLen = delayBuffer.getNumSamples();
    int delaySamples = static_cast<int>(delayTimeMs() * 0.001 * currentSampleRate);
    delaySamples = juce::jlimit(1, bufLen - 1, delaySamples);

    const int numSamples = buffer.getNumSamples();
    const int numCh = juce::jmin(buffer.getNumChannels(), delayBuffer.getNumChannels());

    for (int ch = 0; ch < numCh; ++ch)
    {
        auto* data = buffer.getWritePointer(ch);
        auto* dBuf = delayBuffer.getWritePointer(ch);
        int wp = delayWritePos;

        for (int i = 0; i < numSamples; ++i)
        {
            float x = data[i];

            if (drive > 0.0f)
            {
                const float k = 1.0f + drive * 9.0f;
                x = std::tanh(x * k) / std::tanh(k);
            }

            const int rp = (wp - delaySamples + bufLen) % bufLen;
            float echo = dBuf[rp];

            if (dlyDrive > 0.0f)
                echo = std::tanh(echo * (1.0f + dlyDrive * 4.0f));

            dBuf[wp] = x + echo * fb;
            data[i] = x * dry + echo * wet;

            wp = (wp + 1) % bufLen;
        }
    }

    delayWritePos = (delayWritePos + numSamples) % bufLen;
}

// Reverb: filtro de entrada, predelay, difusión (4 paso todo) y red de 8 líneas
// con mezcla Hadamard, amortiguación en cada vuelta y realimentación acotada por DECAY.
// Procesa la mezcla seca/húmeda por sí mismo, usando REV MIX.
void VoxStudioProcessor::processReverb(juce::AudioBuffer<float>& buffer)
{
    const int n = buffer.getNumSamples();
    if (n == 0 || buffer.getNumChannels() < 2 || fdnBuf[0].empty() || preBuf.empty())
        return;

    const int pIdx = juce::jlimit(0, 4, (int) apvts.getRawParameterValue("rev_preset")->load());
    const float room  = apvts.getRawParameterValue("rev_room")->load();
    const float decay = juce::jmax(0.1f, apvts.getRawParameterValue("rev_decay")->load());
    const float damp  = apvts.getRawParameterValue("rev_damp")->load();
    const float mix   = apvts.getRawParameterValue("rev_mix")->load();
    const float preMs = apvts.getRawParameterValue("rev_pre")->load();
    const float rate  = apvts.getRawParameterValue("mod_rate")->load();
    const float depth = apvts.getRawParameterValue("mod_depth")->load();

    const float sr    = (float) currentSampleRate;
    const float scale = (0.5f + room) * kTypeSize[pIdx];

    // Largo de cada línea y su ganancia: -60 dB tras "decay" segundos
    std::array<float, kFdn> lineLen {};
    std::array<float, kFdn> lineGain {};
    for (int i = 0; i < kFdn; ++i)
    {
        const float maxLen = (float) fdnBuf[(size_t) i].size() - 8.0f;
        lineLen[(size_t) i] = juce::jlimit(8.0f, maxLen, kLineMs[i] * 0.001f * sr * scale);
        lineGain[(size_t) i] = std::pow(10.0f, -3.0f * lineLen[(size_t) i] / (decay * sr));
    }

    // Amortiguación: damp alto = cola más oscura (coeficiente bajo del paso bajo)
    const float lpK = juce::jmap(juce::jlimit(0.0f, 1.0f, damp + kTypeDark[pIdx]), 0.0f, 1.0f, 0.92f, 0.12f);

    const float apG     = 0.35f + 0.35f * kTypeDiffuse[pIdx];
    const float modAmp  = depth * 0.0012f * sr;
    const float twoPi   = 2.0f * juce::MathConstants<float>::pi;
    const float lfoInc  = twoPi * rate / sr;
    const float hpA     = std::exp(-twoPi * 120.0f / sr);

    const int preSize = (int) preBuf.size();
    const int preLen  = juce::jlimit(0, preSize - 2, (int) (preMs * 0.001f * sr));

    float* L = buffer.getWritePointer(0);
    float* R = buffer.getWritePointer(1);

    for (int s = 0; s < n; ++s)
    {
        const float dryL = L[s];
        const float dryR = R[s];
        const float x = 0.5f * (dryL + dryR);

        // Filtro paso alto de entrada
        revHpState = hpA * revHpState + (1.0f - hpA) * x;
        const float xin = x - revHpState;

        // Predelay
        preBuf[(size_t) preWrite] = xin;
        int pr = preWrite - preLen;
        if (pr < 0)
            pr += preSize;
        float d = preBuf[(size_t) pr];
        preWrite = (preWrite + 1) % preSize;

        // Difusión: 4 filtros paso todo en serie
        for (int k = 0; k < 4; ++k)
        {
            auto& b = apBuf[(size_t) k];
            const int bs = (int) b.size();
            const int ix = apIdx[(size_t) k];
            const float delayed = b[(size_t) ix];
            const float out = -apG * d + delayed;
            b[(size_t) ix] = d + apG * out;
            apIdx[(size_t) k] = (ix + 1) % bs;
            d = out;
        }

        // Lectura de las 8 líneas, con modulación leve, interpolación y amortiguación
        std::array<float, kFdn> taps {};
        for (int i = 0; i < kFdn; ++i)
        {
            auto& b = fdnBuf[(size_t) i];
            const int bs = (int) b.size();
            const float mod = modAmp * std::sin((float) revLfo + 0.9f * (float) i);
            const float dl  = juce::jlimit(2.0f, (float) bs - 3.0f, lineLen[(size_t) i] + mod);
            const int di    = (int) dl;
            const float fr  = dl - (float) di;

            int r0 = fdnWrite[(size_t) i] - di;
            if (r0 < 0)
                r0 += bs;
            int r1 = r0 - 1;
            if (r1 < 0)
                r1 += bs;

            const float v = b[(size_t) r0] * (1.0f - fr) + b[(size_t) r1] * fr;
            fdnLp[(size_t) i] += lpK * (v - fdnLp[(size_t) i]);
            taps[(size_t) i] = fdnLp[(size_t) i];
        }

        // Realimentación: mezcla Hadamard y ganancia por línea
        std::array<float, kFdn> mixed = taps;
        hadamard8(mixed);

        for (int i = 0; i < kFdn; ++i)
        {
            auto& b = fdnBuf[(size_t) i];
            const int bs = (int) b.size();
            b[(size_t) fdnWrite[(size_t) i]] = d * 0.35f + lineGain[(size_t) i] * mixed[(size_t) i];
            fdnWrite[(size_t) i] = (fdnWrite[(size_t) i] + 1) % bs;
        }

        const float wetL = (taps[0] + taps[2] + taps[4] + taps[6]) * 0.3f;
        const float wetR = (taps[1] + taps[3] + taps[5] + taps[7]) * 0.3f;

        L[s] = dryL * (1.0f - mix) + wetL * mix;
        R[s] = dryR * (1.0f - mix) + wetR * mix;

        revLfo += lfoInc;
        if (revLfo > twoPi)
            revLfo -= twoPi;
    }
}

void VoxStudioProcessor::pushSpectrum(const juce::AudioBuffer<float>& buffer)
{
    const int n = buffer.getNumSamples();
    if (n == 0 || buffer.getNumChannels() < 1)
        return;

    const float* L = buffer.getReadPointer(0);
    const float* R = buffer.getNumChannels() > 1 ? buffer.getReadPointer(1) : L;

    for (int i = 0; i < n; ++i)
    {
        fftBuffer[(size_t) fftFill++] = 0.5f * (L[i] + R[i]);

        if (fftFill < 2048)
            continue;

        std::fill(fftBuffer.begin() + 2048, fftBuffer.end(), 0.0f);
        fftWindow.multiplyWithWindowingTable(fftBuffer.data(), 2048);
        fft.performFrequencyOnlyForwardTransform(fftBuffer.data());

        for (int b = 0; b < numSpecBands; ++b)
        {
            const float t0 = (float) b / (float) numSpecBands;
            const float t1 = (float) (b + 1) / (float) numSpecBands;
            const int k0 = juce::jlimit(1, 1022, (int) std::pow(1023.0f, t0));
            const int k1 = juce::jlimit(k0 + 1, 1023, (int) std::pow(1023.0f, t1));

            float peak = 0.0f;
            for (int k = k0; k < k1; ++k)
                peak = juce::jmax(peak, fftBuffer[(size_t) k]);

            const float db   = juce::Decibels::gainToDecibels(peak / 1024.0f, -90.0f);
            const float v    = juce::jmap(juce::jlimit(-90.0f, 0.0f, db), -90.0f, 0.0f, 0.0f, 1.0f);
            const float prev = specBands[(size_t) b].load();
            specBands[(size_t) b].store(v > prev ? v : prev * 0.8f + v * 0.2f);
        }

        fftFill = 0;
    }
}

void VoxStudioProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;

    for (int i = getTotalNumInputChannels(); i < getTotalNumOutputChannels(); ++i)
        buffer.clear(i, 0, buffer.getNumSamples());

    const int n = buffer.getNumSamples();
    if (n == 0 || buffer.getNumChannels() < 2)
        return;

    inputLevel.store(buffer.getMagnitude(0, n));

    if (apvts.getRawParameterValue("bypass")->load() > 0.5f)
    {
        outputLevel.store(buffer.getMagnitude(0, n));
        gainReductionDb.store(0.0f);
        gateOpen.store(false);
        return;
    }

    // Por si el host manda bloques más grandes que los preparados
    if (dynDryBuffer.getNumSamples() < n)
        dynDryBuffer.setSize(2, n, false, false, true);
    if (sideBuffer.getNumSamples() < n)
        sideBuffer.setSize(2, n, false, false, true);
    if (compInBuffer.getNumSamples() < n)
        compInBuffer.setSize(2, n, false, false, true);

    juce::dsp::AudioBlock<float> block(buffer);
    juce::dsp::ProcessContextReplacing<float> ctx(block);

    inputGain.setGainDecibels(apvts.getRawParameterValue("in_gain")->load());
    inputGain.process(ctx);

    processDynamics(buffer);
    processDeEsser(buffer);
    processDynModule(buffer);

    // Compresor con reducción real: compara el RMS de entrada y de salida del compresor
    updateCompressor();
    for (int ch = 0; ch < 2; ++ch)
        compInBuffer.copyFrom(ch, 0, buffer, ch, 0, n);

    compressor.process(ctx);

    {
        const float inR  = 0.5f * (compInBuffer.getRMSLevel(0, 0, n) + compInBuffer.getRMSLevel(1, 0, n));
        const float outR = 0.5f * (buffer.getRMSLevel(0, 0, n) + buffer.getRMSLevel(1, 0, n));

        float redDb = (inR > 1.0e-5f && outR > 1.0e-5f) ? 20.0f * std::log10(inR / outR) : 0.0f;
        redDb = juce::jlimit(0.0f, 40.0f, redDb);

        const float rel  = apvts.getRawParameterValue("comp_release")->load();
        const float relC = std::exp(-(float) n / (0.001f * juce::jmax(10.0f, rel) * (float) currentSampleRate));
        compEnvDb = redDb > compEnvDb ? redDb : compEnvDb * relC + redDb * (1.0f - relC);

        gainReductionDb.store(compEnvDb);
    }

    makeupGain.setGainDecibels(apvts.getRawParameterValue("comp_makeup")->load());
    makeupGain.process(ctx);

    updateEq();
    for (int b = 0; b < numEqBands; ++b)
        eqBands[(size_t) b].process(ctx);

    processSaturator(buffer);

    processSFX(buffer);

    processReverb(buffer);

    outputGain.setGainDecibels(apvts.getRawParameterValue("out_gain")->load());
    outputGain.process(ctx);

    pushSpectrum(buffer);
    outputLevel.store(buffer.getMagnitude(0, n));
}

juce::AudioProcessorEditor* VoxStudioProcessor::createEditor()
{
    return new VoxStudioEditor(*this);
}

void VoxStudioProcessor::getStateInformation(juce::MemoryBlock& destData)
{
    auto state = apvts.copyState();
    std::unique_ptr<juce::XmlElement> xml(state.createXml());
    copyXmlToBinary(*xml, destData);
}

void VoxStudioProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    std::unique_ptr<juce::XmlElement> xml(getXmlFromBinary(data, sizeInBytes));
    if (xml && xml->hasTagName(apvts.state.getType()))
        apvts.replaceState(juce::ValueTree::fromXml(*xml));
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new VoxStudioProcessor();
}
