#pragma once

#include "AudioCaptureTime.h"
#include "AudioSimConfig.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <array>
#include <atomic>

namespace AudioSim
{
// A single selected output port feeds a preallocated audio queue. Only the
// producer touches the sample cursor, and only the file worker drains it.
class AudioCaptureTap
{
public:
    struct Selection
    {
        juce::String node;
        int port = 0;
        std::vector<int> channels;
    };
    struct Output
    {
        const juce::AudioBuffer<float>* buffer = nullptr;
        int channels = 0;
        AudioCaptureTime time;
    };
    struct Block
    {
        int frames = 0, channels = 0;
        double rate = 0;
        std::uint64_t sourceFrame = 0;
        std::int64_t processedUs = 0;
        AudioCaptureTime time;
    };

    void start (Selection next)
    {
        const juce::SpinLock::ScopedLockType lock (selectionLock);
        jassert (!armed.load());
        selected = std::move (next);
        const auto channels = selected.channels.empty() ? maxAudioChannels : (int) selected.channels.size();
        samples.setSize (channels, sampleCapacity);
        sampleQueue.reset();
        blockQueue.reset();
        missed.store (0);
        sourceCursor = 0;
        armed.store (true, std::memory_order_release);
    }

    void stop()
    {
        const juce::SpinLock::ScopedLockType lock (selectionLock);
        armed.store (false, std::memory_order_release);
    }

    bool active() const { return armed.load (std::memory_order_acquire); }
    std::uint64_t missingFrames() const { return missed.load (std::memory_order_relaxed); }

    // DSP thread. The lookup is prepared by the existing graph and does not
    // resolve settings or copy audio until a recording has requested it.
    template <typename Lookup>
    void capture (int count, double rate, Lookup&& lookup)
    {
        if (!active()) return;
        const juce::SpinLock::ScopedTryLockType lock (selectionLock);
        if (!lock.isLocked() || !active()) return;
        const auto first = sourceCursor;
        sourceCursor += (std::uint64_t) count;
        const auto output = lookup (selected.node, selected.port);
        const bool all = selected.channels.empty();
        const int channels = all ? output.channels : (int) selected.channels.size();
        const auto lastRequested = all ? channels - 1 : selected.channels.back();
        if (output.buffer == nullptr || channels <= 0 || lastRequested >= output.channels
            || sampleQueue.getFreeSpace() < count || blockQueue.getFreeSpace() == 0)
        {
            missed.fetch_add ((std::uint64_t) count, std::memory_order_relaxed);
            return;
        }

        {
            const auto region = sampleQueue.write (count);
            for (int ch = 0; ch < channels; ++ch)
            {
                const int source = all ? ch : selected.channels[(size_t) ch];
                samples.copyFrom (ch, region.startIndex1, *output.buffer, source, 0, region.blockSize1);
                if (region.blockSize2 > 0)
                    samples.copyFrom (ch, region.startIndex2, *output.buffer, source, region.blockSize1, region.blockSize2);
            }
        }
        const auto block = blockQueue.write (1);
        blocks[(size_t) block.startIndex1] = { count, channels, rate, first, captureClockUs(), output.time };
    }

    bool pop (Block& result, juce::AudioBuffer<float>& output)
    {
        const auto block = blockQueue.read (1);
        if (block.blockSize1 == 0) return false;
        result = blocks[(size_t) block.startIndex1];
        const auto region = sampleQueue.read (result.frames);
        output.setSize (result.channels, result.frames, false, false, true);
        for (int ch = 0; ch < result.channels; ++ch)
        {
            output.copyFrom (ch, 0, samples, ch, region.startIndex1, region.blockSize1);
            if (region.blockSize2 > 0)
                output.copyFrom (ch, region.blockSize1, samples, ch, region.startIndex2, region.blockSize2);
        }
        return true;
    }

private:
    static constexpr int sampleCapacity = 32769, blockCapacity = 4096;
    juce::SpinLock selectionLock;
    Selection selected;
    juce::AudioBuffer<float> samples;
    juce::AbstractFifo sampleQueue { sampleCapacity }, blockQueue { blockCapacity };
    std::array<Block, blockCapacity> blocks {};
    std::atomic<bool> armed { false };
    std::atomic<std::uint64_t> missed { 0 };
    std::uint64_t sourceCursor = 0;
};
}
