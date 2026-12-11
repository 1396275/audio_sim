#pragma once
#include "AudioSimConfig.h"
#include "AudioCaptureTime.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <atomic>
#include <cstring>
#include <memory>
#include <vector>

// Same-rate, single-producer/single-consumer queue. Only 44.1/48 kHz
// hardware may attach. The queue bridges callback sizes without resampling.
// Storage is allocated before callbacks start, independent of DSP frame size.
class DeviceAudioFifo
{
    static constexpr int chunkSize = 64, capacity = 32768;
    struct Ring
    {
        juce::AbstractFifo fifo { capacity };
        juce::AudioBuffer<float> data { AudioSim::maxAudioChannels, capacity };
        std::atomic<int> channels { 0 }, lastWrite { 0 };
        std::vector<AudioSim::AudioCaptureTime> timing;
        explicit Ring (bool input) : timing (input ? capacity : 0) { data.clear(); }
        void write (const float* const* source, int count, int available,
                    const std::vector<int>* selection = nullptr, AudioSim::AudioCaptureTime first = {}, int rate = 0)
        {
            const int slots = juce::jlimit (0, AudioSim::maxAudioChannels,
                                selection ? (int) selection->size() : available);
            int a, na, b, nb;
            fifo.prepareToWrite (count, a, na, b, nb);
            for (int ch = 0; ch < slots; ++ch)
            {
                const int input = selection ? (*selection)[(size_t) ch] : ch;
                const float* in = input >= 0 && input < available ? source[input] : nullptr;
                auto* out = data.getWritePointer (ch);
                if (in != nullptr)
                {
                    std::memcpy (out + a, in, (size_t) na * sizeof (float));
                    std::memcpy (out + b, in + na, (size_t) nb * sizeof (float));
                }
                else
                {
                    juce::FloatVectorOperations::clear (out + a, na);
                    juce::FloatVectorOperations::clear (out + b, nb);
                }
            }
            if (!timing.empty())
            {
                for (int i = 0; i < na + nb; ++i)
                {
                    auto point = first;
                    if (point.valid() && rate > 0)
                    {
                        point.deviceFrame += i;
                        point.qpcUs += 1000000LL * i / rate;
                    }
                    else
                    {
                        point.deviceFrame = -1;
                        point.qpcUs = -1;
                    }
                    // A discontinuity reported anywhere inside a device block
                    // affects the whole block, including any split by the FIFO.
                    timing[(size_t) (i < na ? a + i : b + i - na)] = point;
                }
            }
            channels.store (slots, std::memory_order_relaxed);
            lastWrite.store (count, std::memory_order_relaxed);
            fifo.finishedWrite (na + nb);
        }
        int read (juce::AudioBuffer<float>& output, int start, int count, AudioSim::AudioCaptureTime* capture = nullptr)
        {
            output.clear (start, count);
            int a, na, b, nb;
            fifo.prepareToRead (count, a, na, b, nb);
            for (int ch = 0; ch < std::min (output.getNumChannels(), channels.load()); ++ch)
            {
                output.copyFrom (ch, start, data, ch, a, na);
                output.copyFrom (ch, start + na, data, ch, b, nb);
            }
            if (capture != nullptr && !timing.empty() && na + nb > 0)
            {
                auto first = timing[(size_t) (na > 0 ? a : b)];
                bool valid = first.valid();
                for (int i = 1; i < na + nb; ++i)
                {
                    const auto& point = timing[(size_t) (i < na ? a + i : b + i - na)];
                    const bool continues = point.valid() && point.stream == first.stream && point.deviceFrame == first.deviceFrame + i;
                    first.gap |= point.gap || (first.valid() && !continues);
                    valid &= continues;
                }
                if (!valid) first.qpcUs = -1;
                *capture = first;
            }
            fifo.finishedRead (na + nb);
            return na + nb;
        }
        bool trim (int requested)
        {
            const int target = 2 * (requested + std::max (1, lastWrite.load()));
            const int ready = fifo.getNumReady();
            if (ready <= target + std::max (requested, lastWrite.load())) return false;
            int a, na, b, nb;
            fifo.prepareToRead (ready - target, a, na, b, nb);
            fifo.finishedRead (na + nb);
            return true;
        }
    };
public:
    explicit DeviceAudioFifo (bool input = false) : queue (input) {}

    void prepareFor (int, int rate, int block)
    {
        configuredRate = rate;
        configuredBlock = block;
        timingRate.store (rate, std::memory_order_relaxed);
    }
    void beginInputStream()
    {
        static std::atomic<std::uint64_t> nextStream { 0 };
        inputStream.store (nextStream.fetch_add (1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
    void write (const juce::AudioBuffer<float>& input, int count, const std::vector<int>&)
    {
        queue.write (input.getArrayOfReadPointers(), count, input.getNumChannels());
    }
    void read (float* const* output, int channels, int count, const std::vector<int>& selection)
    {
        for (int ch = 0; ch < channels; ++ch)
            if (output[ch]) juce::FloatVectorOperations::clear (output[ch], count);
        if (queue.trim (count)) ++trimCount;
        for (int start = 0; start < count; start += chunkSize)
        {
            const int n = std::min (chunkSize, count - start);
            if (queue.read (scratch, 0, n) < n) ++starvedCount;
            for (int slot = 0; slot < std::min ((int) selection.size(), AudioSim::maxAudioChannels); ++slot)
            {
                const int physical = selection[(size_t) slot];
                if (physical >= 0 && physical < channels && output[physical])
                    std::memcpy (output[physical] + start, scratch.getReadPointer (slot), (size_t) n * sizeof (float));
            }
        }
    }
    void write (const float* const* input, int channels, int count, const std::vector<int>& selection,
                AudioSim::AudioCaptureTime capture = {})
    {
        capture.stream = inputStream.load (std::memory_order_relaxed);
        queue.write (input, count, channels, &selection, capture, timingRate.load (std::memory_order_relaxed));
    }
    bool read (juce::AudioBuffer<float>& output, int count, AudioSim::AudioCaptureTime* capture = nullptr)
    {
        const bool trimmed = queue.trim (count);
        if (trimmed) ++trimCount;
        if (capture != nullptr) *capture = {};
        if (queue.fifo.getNumReady() < count)
        {
            if (capture != nullptr) capture->gap = true;
            output.clear(); ++starvedCount; return false;
        }
        const bool full = queue.read (output, 0, count, capture) == count;
        if (capture != nullptr) capture->gap |= trimmed || !full;
        return full;
    }
    int configuredRate = 0, configuredBlock = 0;
    std::atomic<int> starvedCount { 0 }, trimCount { 0 };
private:
    Ring queue;
    std::atomic<int> timingRate { 0 };
    std::atomic<std::uint64_t> inputStream { 0 };
    juce::AudioBuffer<float> scratch { AudioSim::maxAudioChannels, chunkSize };
};

// The message thread owns storage; graph/device threads only read a stable
// published pointer. Closing hardware keeps the queue alive until its graph
// nodes retire, so no callback can observe freed storage. A freshly rebuilt
// node adopts the existing queue without first allocating a replacement.
class SharedDeviceAudioFifo
{
public:
    DeviceAudioFifo* get() const { return published.load (std::memory_order_acquire); }
    DeviceAudioFifo* operator->() const { return get(); }
    void prepareFor (int channels, int rate, int block, bool input = false)
    {
        if (! owner) owner = std::make_shared<DeviceAudioFifo> (input);
        owner->prepareFor (channels, rate, block);
        published.store (owner.get(), std::memory_order_release);
    }
    // Message thread only, before the destination joins the live graph.
    void shareFrom (const SharedDeviceAudioFifo& source)
    {
        jassert (get() == nullptr);
        owner = source.owner;
        published.store (owner.get(), std::memory_order_release);
    }
private:
    std::shared_ptr<DeviceAudioFifo> owner;
    std::atomic<DeviceAudioFifo*> published { nullptr };
};
