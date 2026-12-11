#include "WavRecorder.h"

namespace AudioSim
{
std::unique_ptr<juce::AudioFormatWriter> openFloatWav (const juce::File& file, double rate, int channels)
{
    std::unique_ptr<juce::OutputStream> stream = file.createOutputStream();
    if (!stream) return {};
    juce::WavAudioFormat format;
    return format.createWriterFor (stream, juce::AudioFormatWriterOptions()
        .withSampleRate (rate).withNumChannels (channels).withBitsPerSample (32)
        .withSampleFormat (juce::AudioFormatWriterOptions::SampleFormat::floatingPoint));
}

WavRecorder::WavRecorder() : Thread ("AudioSim WAV recorder") {}
WavRecorder::~WavRecorder()
{
    stop();
    waitForThreadToExit (-1);
}

void WavRecorder::start (const juce::File& target)
{
    std::lock_guard guard (mutex);
    if (busy()) return;
    if (!target.getParentDirectory().isDirectory())
    {
        phase = "interrupted";
        error = "The recording folder is unavailable.";
        return;
    }
    file = target.withFileExtension (".wav").getNonexistentSibling (false);
    activeFile = file;
    savedFrames.store (0);
    segments = 0;
    error.clear();
    queue.start ({ "input", 0, {} });
    phase = "recording";
    if (!startThread())
    {
        queue.stop();
        phase = "interrupted";
        error = "Cannot start the WAV writer.";
    }
}

void WavRecorder::stop()
{
    {
        std::lock_guard guard (mutex);
        if (phase != "recording") return;
        phase = "finishing";
    }
    queue.stop();
    signalThreadShouldExit();
    notify();
}

void WavRecorder::capture (const juce::AudioBuffer<float>& audio, int frames, double rate, int channels)
{
    queue.capture (frames, rate, [&](const juce::String&, int)
    {
        return AudioCaptureTap::Output { &audio, channels, {} };
    });
}

juce::var WavRecorder::status() const
{
    std::lock_guard guard (mutex);
    juce::var result (new juce::DynamicObject());
    auto* state = result.getDynamicObject();
    state->setProperty ("phase", phase);
    state->setProperty ("error", error);
    state->setProperty ("path", activeFile.getFullPathName());
    state->setProperty ("frames", (juce::int64) savedFrames.load());
    state->setProperty ("segments", segments);
    state->setProperty ("missing", (juce::int64) queue.missingFrames());
    return result;
}

void WavRecorder::run()
{
    std::unique_ptr<juce::AudioFormatWriter> writer;
    juce::AudioBuffer<float> audio;
    AudioCaptureTap::Block block;
    double rate = 0;
    int width = 0, part = 0;
    std::int64_t segmentFrames = 0;
    std::uint64_t nextFrame = 0;
    bool ok = true;
    while (ok)
    {
        const bool finalBatch = threadShouldExit();
        while (queue.pop (block, audio))
        {
            if (!writer || rate != block.rate || width != block.channels || block.sourceFrame != nextFrame
                || (segmentFrames + block.frames) * block.channels * (int) sizeof (float) > maxWavePayloadBytes)
            {
                if (writer && !(ok = writer->flush())) break;
                writer.reset();
                ++part;
                const auto requested = part == 1 ? file : file.getSiblingFile (file.getFileNameWithoutExtension()
                    + "-part-" + juce::String (part).paddedLeft ('0', 3) + ".wav");
                juce::File path;
                {
                    static std::mutex destinations;
                    std::lock_guard guard (destinations);
                    path = requested.getNonexistentSibling (false);
                    writer = openFloatWav (path, block.rate, block.channels);
                }
                if (!(ok = writer != nullptr)) break;
                rate = block.rate;
                width = block.channels;
                segmentFrames = 0;
                std::lock_guard guard (mutex);
                activeFile = path;
                segments = part;
            }
            if (!(ok = writer->writeFromAudioSampleBuffer (audio, 0, block.frames))) break;
            savedFrames.fetch_add (block.frames);
            segmentFrames += block.frames;
            nextFrame = block.sourceFrame + (std::uint64_t) block.frames;
        }
        if (finalBatch || !ok) break;
        wait (10);
    }
    queue.stop();
    if (writer) ok = writer->flush() && ok;
    writer.reset();
    std::lock_guard guard (mutex);
    if (!ok)                         error = "Could not finish writing the WAV file.";
    else if (savedFrames.load() == 0) error = "No audio reached the recorder.";
    else if (queue.missingFrames() > 0) error = "Audio gaps were detected. Available samples were saved.";
    phase = error.isEmpty() ? "saved" : "interrupted";
}
}
