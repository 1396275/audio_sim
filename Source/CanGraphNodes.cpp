#include "CanGraphNodes.h"
#include <cmath>

namespace AudioSim
{
namespace
{
double setting (const juce::var& value, double fallback, double minimum, double maximum)
{
    const auto number = (double) value;
    return (value.isInt() || value.isInt64() || value.isDouble()) && std::isfinite (number)
        ? juce::jlimit (minimum, maximum, number) : fallback;
}
}

void CanDecoderNode::connect (int bus)
{
    if (channel == bus) return;
    channel = bus;
    const auto prefix = juce::String (channel) + "/";
    feed = channel >= 0 && key.startsWith (prefix) && hub != nullptr ? hub->subscribe (key) : nullptr;
}

juce::var CanDecoderNode::getAudioModuleStatus() const
{
    auto result = status (0);
    result->setProperty ("canChannel", channel);
    return result.release();
}

juce::var CanDisplayNode::getAudioModuleStatus() const
{
    auto result = status (0);
    result->setProperty ("canKey", disabled ? juce::String() : key);
    if (feed && !disabled)
    {
        std::array<CanSignalFeed::Point, 256> available;
        const auto read = feed->readAfter (cursor, available);
        juce::Array<juce::var> points;
        for (size_t i = 0; i < read.count; ++i)
            points.add (juce::Array<juce::var> { (juce::int64) available[i].timeUs, available[i].value });
        result->setProperty ("canPoints", points);
        result->setProperty ("canGeneration", (juce::int64) cursor.generation);
        result->setProperty ("canNow", (juce::int64) captureClockUs());
    }
    return result.release();
}

CanResamplerNode::CanResamplerNode (const juce::String& id) : CanSignalInputNode (id) {}

void CanResamplerNode::configure (const juce::var& settings)
{
    linear = settings["method"].toString() == "linear";
    delayMs = setting (settings["delayMs"], 100, 0, 2000);
    maxAgeMs = setting (settings["maxAgeMs"], 1000, 1, 10000);
    lowPassHz = setting (settings["lowPassHz"], 0, 0, 1000);
}

void CanResamplerNode::prepare (double rate, int frames)
{
    allocatePortBuffers (0, 2, frames);
    ConfiguredAudioNode::prepare (rate, frames);
    delayFrames = (int) std::round (delayMs * rate / 1000);
    delayAudio.setSize (signalChannels, delayFrames + 1);
    delayAudio.clear();
    delayTimes.assign ((size_t) delayFrames + 1, {});
    delayIndex = primedFrames = 0;
    frameUs = 1000000.0 / rate;
    alpha = lowPassHz > 0 ? -std::expm1 (-juce::MathConstants<double>::twoPi * std::min (lowPassHz, rate * 0.49) / rate) : 1.0;
    filterReady = false;
    fallbackNextUs = 0;
    missing.store (0);
}

std::optional<double> CanResamplerNode::valueAt (std::int64_t timeUs)
{
    while (used > 1 && timeline[(head + 1) % timeline.size()].timeUs <= timeUs)
    {
        head = (head + 1) % timeline.size();
        --used;
    }
    if (used == 0) return {};
    const auto& previous = timeline[head];
    const double age = (double) (timeUs - previous.timeUs);
    if (age < 0 || age > maxAgeMs * 1000) return {};
    if (linear && used > 1)
    {
        const auto& next = timeline[(head + 1) % timeline.size()];
        const auto gap = (double) (next.timeUs - previous.timeUs);
        if (gap > 0 && gap <= maxAgeMs * 1000)
            return previous.value + (next.value - previous.value) * (age / gap);
    }
    return previous.value;
}

void CanResamplerNode::process (int frames)
{
    if (feed)
    {
        const auto read = feed->readAfter (cursor, incoming);
        if (read.reset) { head = used = 0; filterReady = false; }
        for (size_t i = 0; i < read.count; ++i)
        {
            timeline[(head + used) % timeline.size()] = incoming[i];
            if (used < timeline.size()) ++used;
            else head = (head + 1) % timeline.size();
        }
    }

    else
        head = used = 0;

    const auto inputTime = outputCaptureTime;
    const auto now = (double) captureClockUs();
    if (fallbackNextUs <= 0 || std::abs (now - fallbackNextUs) > std::max (50000.0, 4 * frames * frameUs))
        fallbackNextUs = now;
    const auto startUs = inputTime.valid() ? (double) inputTime.qpcUs : fallbackNextUs;
    fallbackNextUs = inputTime.valid() ? now + frames * frameUs : startUs + frames * frameUs;

    auto* pcm = outputAudioBuffers[0].getWritePointer (0);
    auto& aligned = outputAudioBuffers[1];
    const int channels = std::min (signalChannels, connectedInputAudioChannels);
    const int size = delayFrames + 1;
    std::uint64_t gaps = 0;
    bool current = false, discontinuity = false;
    AudioCaptureTime first;
    for (int i = 0; i < frames; ++i)
    {
        auto timing = inputTime;
        timing.qpcUs = std::llround (startUs + i * frameUs);
        if (timing.deviceFrame >= 0) timing.deviceFrame += i;
        delayTimes[(size_t) delayIndex] = timing;
        for (int channel = 0; channel < channels; ++channel)
            delayAudio.setSample (channel, delayIndex, inputAudio.getSample (channel, i));
        delayIndex = (delayIndex + 1) % size;

        if (primedFrames < delayFrames)
        {
            ++primedFrames;
            discontinuity = true;
            ++gaps;
            continue;
        }
        const auto target = delayTimes[(size_t) delayIndex];
        if (i == 0) first = target;
        else discontinuity |= target.gap || target.stream != first.stream
                              || (first.valid() && target.deviceFrame != first.deviceFrame + i);
        for (int channel = 0; channel < channels; ++channel)
            aligned.setSample (channel, i, delayAudio.getSample (channel, delayIndex));
        if (auto sample = valueAt (target.qpcUs))
        {
            filtered = filterReady ? filtered + alpha * (*sample - filtered) : *sample;
            filterReady = true;
            pcm[i] = (float) filtered;
            current = true;
        }
        else
        {
            pcm[i] = 0;
            filterReady = current = false;
            ++gaps;
        }
    }
    first.gap |= discontinuity;
    outputCaptureTime = first;
    valid.store (current, std::memory_order_relaxed);
    hardwareTime.store (inputTime.valid(), std::memory_order_relaxed);
    value.store (frames > 0 ? pcm[frames - 1] : 0, std::memory_order_relaxed);
    missing.fetch_add (gaps, std::memory_order_relaxed);
}

juce::var CanResamplerNode::getAudioModuleStatus() const
{
    auto result = status (2);
    result->setProperty ("canKey", key);
    result->setProperty ("canPcm", value.load());
    result->setProperty ("canValid", valid.load() && !disabled);
    result->setProperty ("canHardwareTime", hardwareTime.load());
    result->setProperty ("canMissing", (juce::int64) missing.load());
    return result.release();
}

juce::var WavRecorderNode::getAudioModuleStatus() const
{
    auto result = status (0);
    if (recorder) result->setProperty ("wav", recorder->status());
    return result.release();
}
}
