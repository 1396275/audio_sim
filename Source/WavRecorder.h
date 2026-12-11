#pragma once

#include "AudioCaptureTap.h"
#include <juce_audio_formats/juce_audio_formats.h>
#include <mutex>

namespace AudioSim
{
// WAV retains physical values (including RPM values above 1.0).
std::unique_ptr<juce::AudioFormatWriter> openFloatWav (const juce::File&, double rate, int channels);
inline constexpr std::int64_t maxWavePayloadBytes = 0xffff0000;

class WavRecorder final : private juce::Thread
{
public:
    WavRecorder();
    ~WavRecorder() override;
    void start (const juce::File&);
    void stop();
    bool busy() const { return isThreadRunning(); }
    void capture (const juce::AudioBuffer<float>&, int frames, double rate, int channels);
    juce::var status() const;

private:
    void run() override;

    AudioCaptureTap queue;
    mutable std::mutex mutex;
    juce::File file, activeFile;
    juce::String phase = "idle", error;
    std::atomic<std::int64_t> savedFrames { 0 };
    int segments = 0;
};
}
