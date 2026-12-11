#pragma once

#include "AudioModules.h"
#include "CanSignalFeed.h"
#include "WavRecorder.h"
#include <optional>

namespace AudioSim
{
class CanInputNode final : public ConfiguredAudioNode
{
public:
    using ConfiguredAudioNode::ConfiguredAudioNode;
    void configure (const juce::var& settings) override { channel = juce::jlimit (0, 1, (int) settings["channel"]); }
    void process (int) override {}
    int channel = 0;
};

class CanDecoderNode final : public ConfiguredAudioNode
{
public:
    CanDecoderNode (const juce::String& id, CanSignalHub* hubToUse) : ConfiguredAudioNode (id), hub (hubToUse) {}
    void configure (const juce::var& settings) override { key = settings["signalKey"].toString(); }
    void process (int) override {}
    void connect (int bus);
    juce::var getAudioModuleStatus() const override;

    std::shared_ptr<CanSignalFeed> feed;
    juce::String key;

private:
    CanSignalHub* hub;
    int channel = -1;
};

class CanSignalInputNode : public ConfiguredAudioNode
{
public:
    using ConfiguredAudioNode::ConfiguredAudioNode;
    void connect (const CanDecoderNode* source)
    {
        feed = source && !source->disabled ? source->feed : nullptr;
        key = feed ? source->key : juce::String();
    }

protected:
    std::shared_ptr<CanSignalFeed> feed;
    juce::String key;
};

class CanDisplayNode final : public CanSignalInputNode
{
public:
    using CanSignalInputNode::CanSignalInputNode;
    void configure (const juce::var&) override {}
    void process (int) override {}
    juce::var getAudioModuleStatus() const override;

private:
    mutable CanSignalFeed::Cursor cursor;
};

class CanResamplerNode final : public CanSignalInputNode
{
public:
    explicit CanResamplerNode (const juce::String&);
    void configure (const juce::var&) override;
    void prepare (double rate, int frames) override;
    void process (int frames) override;
    int getOutputAudioChannels (int port) const override
    {
        return port == 0 ? 1 : (inputPortAudioChannels.empty() ? 0 : inputPortAudioChannels.front());
    }
    juce::var getAudioModuleStatus() const override;

private:
    std::optional<double> valueAt (std::int64_t timeUs);

    bool linear = false, filterReady = false;
    double delayMs = 100, maxAgeMs = 1000, lowPassHz = 0;
    double filtered = 0, alpha = 1, frameUs = 0, fallbackNextUs = 0;
    std::vector<AudioCaptureTime> delayTimes;
    juce::AudioBuffer<float> delayAudio;
    int delayFrames = 0, delayIndex = 0, primedFrames = 0;
    CanSignalFeed::Cursor cursor;
    std::array<CanSignalFeed::Point, CanSignalFeed::capacity> incoming {}, timeline {};
    size_t head = 0, used = 0;
    std::atomic<float> value { 0 };
    std::atomic<bool> valid { false }, hardwareTime { false };
    std::atomic<std::uint64_t> missing { 0 };
};

class WavRecorderNode final : public ConfiguredAudioNode
{
public:
    WavRecorderNode (const juce::String& id, std::shared_ptr<WavRecorder> sink) : ConfiguredAudioNode (id), recorder (std::move (sink)) {}
    void configure (const juce::var&) override {}
    void process (int frames) override
    {
        if (recorder) recorder->capture (inputAudio, frames, currentSampleRate, connectedInputAudioChannels);
    }
    juce::var getAudioModuleStatus() const override;

private:
    std::shared_ptr<WavRecorder> recorder;
};
}
