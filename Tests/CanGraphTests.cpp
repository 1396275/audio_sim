#include "CanGraphNodes.h"
#include "ProcessingGraph.h"

namespace AudioSim
{
namespace
{
class CanGraphTests final : public juce::UnitTest
{
public:
    CanGraphTests() : UnitTest ("CAN graph ports, resampling and WAV", "AudioRouting") {}

    void runTest() override
    {
        testResampling();
        testGraphCapture();
        testConcurrentFiles();
    }

private:
    static constexpr auto rpmKey = "0/0x100/RPM";

    static void feedRamp (CanSignalHub& hub, std::int64_t time)
    {
        hub.publish (rpmKey, { time, 1000 });
        hub.publish (rpmKey, { time + 2000, 1100 });
        hub.publish (rpmKey, { time + 4000, 1200 });
    }

    static void fillBlock (CanResamplerNode& node, std::int64_t time, std::int64_t firstFrame)
    {
        node.resetBuffers (4);
        node.connectedInputAudioChannels = 1;
        node.outputCaptureTime = { 1, firstFrame, time, false };
        for (int i = 0; i < 4; ++i) node.inputAudio.setSample (0, i, 0.25f * (float) (i + 1));
        node.process (4);
    }

    void testResampling()
    {
        beginTest ("Irregular timestamped CAN values support hold and linear interpolation on the audio clock");
        CanSignalHub hub;
        CanDecoderNode decoder ("decoder", &hub);
        decoder.configure (juce::JSON::parse (R"({"signalKey":"0/0x100/RPM"})"));
        decoder.connect (1);
        expect (decoder.feed == nullptr);
        decoder.connect (0);
        expect (decoder.feed != nullptr);
        constexpr std::int64_t first = 1000000;
        feedRamp (hub, first);
        for (const bool linear : { false, true })
        {
            CanResamplerNode resampler ("resampler");
            juce::var settings (new juce::DynamicObject());
            settings.getDynamicObject()->setProperty ("method", linear ? "linear" : "hold");
            settings.getDynamicObject()->setProperty ("delayMs", 2);
            resampler.configure (settings);
            resampler.connect (&decoder);
            resampler.inputPortAudioChannels = { 1 };
            resampler.prepare (1000, 4);
            fillBlock (resampler, first, 300);
            const auto& pcm = resampler.outputAudioBuffers[0];
            const auto& audio = resampler.outputAudioBuffers[1];
            expectEquals (pcm.getSample (0, 0), 0.0f);
            expectEquals (pcm.getSample (0, 1), 0.0f);
            expectEquals (pcm.getSample (0, 2), 1000.0f);
            expectEquals (pcm.getSample (0, 3), linear ? 1050.0f : 1000.0f);
            expectEquals (audio.getSample (0, 2), 0.25f);
            expectEquals (audio.getSample (0, 3), 0.5f);
            fillBlock (resampler, first + 4000, 304);
            expectEquals ((juce::int64) resampler.outputCaptureTime.qpcUs, (juce::int64) (first + 2000));
            expectEquals ((juce::int64) resampler.outputCaptureTime.deviceFrame, (juce::int64) 302);
            expectEquals (pcm.getSample (0, 1), linear ? 1150.0f : 1100.0f);
            expectEquals (audio.getSample (0, 0), 0.75f);
        }

        beginTest ("Low-pass smoothing and stale-age limits run in real sample time");
        CanResamplerNode filtered ("filtered");
        filtered.configure (juce::JSON::parse (R"({"delayMs":0,"lowPassHz":50,"maxAgeMs":1})"));
        filtered.connect (&decoder);
        filtered.inputPortAudioChannels = { 1 };
        filtered.prepare (1000, 4);
        fillBlock (filtered, first, 500);
        const auto alpha = (float) (1.0 - std::exp (-juce::MathConstants<double>::twoPi * 0.05));
        expectWithinAbsoluteError (filtered.outputAudioBuffers[0].getSample (0, 2), 1000.0f + 100.0f * alpha, 0.001f);
        fillBlock (filtered, first + 6000, 506);
        expectEquals (filtered.outputAudioBuffers[0].getSample (0, 0), 0.0f);
        hub.reset (0);
        fillBlock (filtered, first + 10000, 510);
        expect (!(bool) filtered.getAudioModuleStatus()["canValid"]);
    }

    void testGraphCapture()
    {
        beginTest ("CAN frames, decoded signals and audio remain typed through the graph and preserve WAV channel order");
        GraphModel model;
        const auto can = model.addNode (canInputNodeType, 0, 0).id;
        const auto otherCan = model.addNode (canInputNodeType, 0, 0).id;
        const auto decoder = model.addNode (canDecoderNodeType, 0, 0).id;
        const auto display = model.addNode (canDisplayNodeType, 0, 0).id;
        const auto convert = model.addNode (canResamplerNodeType, 0, 0).id;
        const auto source = model.addNode (26, 0, 0).id;
        const auto split = model.addNode (32, 0, 0).id;
        const auto mux = model.addNode (31, 0, 0).id;
        const auto sink = model.addNode (wavRecorderNodeType, 0, 0).id;
        model.setNodeSettings (decoder, R"({"signalKey":"0/0x100/RPM"})");
        model.setNodeSettings (convert, R"({"delayMs":0})");
        model.setNodeSettings (split, R"({"widths":[1,1]})");
        const auto connect = [&](const juce::String& from, const juce::String& out, const juce::String& to, const juce::String& in)
        {
            return model.addConnection (from, from + "_" + out + "_out", to, to + "_" + in + "_in") != nullptr;
        };
        expect (connect (can, "CAN Frames", decoder, "CAN Frames"));
        expect (!connect (otherCan, "CAN Frames", decoder, "CAN Frames"));
        expect (!connect (can, "CAN Frames", mux, "Audio In"));
        expect (!connect (decoder, "CAN Signal", decoder, "CAN Frames"));
        expect (connect (decoder, "CAN Signal", display, "CAN Signal"));
        expect (connect (decoder, "CAN Signal", convert, "CAN Signal"));
        expect (connect (source, "Audio Out", split, "Audio In"));
        expect (connect (split, "Audio Out 2", convert, "Audio In"));
        expect (connect (convert, "Audio Out 2", mux, "Audio In"));
        expect (connect (convert, "Audio Out", mux, "Audio In 2"));
        expect (connect (mux, "Audio Out", sink, "Audio In"));

        constexpr double rate = 48000;
        constexpr int frames = 24;
        AudioPlayerState player;
        player.mode.store (AudioPlayerState::Mode::File);
        player.playing.store (true);
        player.looping.store (true);
        player.level.store (1.0f);
        player.fileSampleRate = player.loadedSampleRate = rate;
        player.fileBuffer.setSize (2, frames);
        juce::FloatVectorOperations::fill (player.fileBuffer.getWritePointer (0), 0.25f, frames);
        juce::FloatVectorOperations::fill (player.fileBuffer.getWritePointer (1), -0.375f, frames);
        CanSignalHub hub;
        auto writer = std::make_shared<WavRecorder>();
        ProcessingGraph graph;
        graph.isStandaloneMode = true;
        graph.rebuild (model, nullptr, {}, {}, {}, {}, {}, {}, {}, {}, {}, {},
            [&] (const juce::String&) { return &player; }, &hub,
            [&] (const juce::String&) { return writer; });
        graph.prepare (rate, frames, 1);

        hub.publish (rpmKey, { captureClockUs() - 100000, 2400.25 });
        auto* displayNode = graph.findNode (display);
        expect (displayNode != nullptr);
        if (displayNode)
        {
            const auto state = displayNode->getAudioModuleStatus();
            expectEquals (state["canKey"].toString(), juce::String (rpmKey));
            expectEquals (state["canPoints"].size(), 1);
        }

        juce::TemporaryFile output (".wav");
        writer->start (output.getFile());
        juce::AudioBuffer<float> host (1, frames);
        juce::MidiBuffer midi;
        for (int block = 0; block < 4; ++block)
        {
            host.clear();
            graph.process (host, midi);
        }
        writer->stop();
        for (int attempt = 0; attempt < 300 && writer->busy(); ++attempt) juce::Thread::sleep (5);
        const auto status = writer->status();
        expectEquals (status["phase"].toString(), juce::String ("saved"));
        expectEquals ((int) status["frames"], 96);
        auto recorded = output.getFile().createInputStream();
        expect (recorded != nullptr);
        if (!recorded) return;
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::AudioFormatReader> reader (wav.createReaderFor (recorded.release(), true));
        expect (reader != nullptr);
        if (!reader) return;
        expectEquals ((int) reader->numChannels, 2);
        expectEquals (reader->sampleRate, rate);
        expect (reader->usesFloatingPointData);
        juce::AudioBuffer<float> samples (2, 96);
        expect (reader->read (&samples, 0, 96, 0, true, true));
        expectEquals (samples.getSample (0, 0), -0.375f);
        expectEquals (samples.getSample (1, 0), 2400.25f);
        expectEquals (samples.getSample (1, 95), 2400.25f);
    }

    void testConcurrentFiles()
    {
        beginTest ("Two WAV recorders targeting the same filename keep both recordings");
        juce::TemporaryFile target (".wav");
        WavRecorder first, second;
        first.start (target.getFile());
        second.start (target.getFile());
        juce::AudioBuffer<float> block (1, 24);
        block.clear();
        first.capture (block, 24, 48000, 1);
        second.capture (block, 24, 48000, 1);
        first.stop();
        second.stop();
        for (int attempt = 0; attempt < 300 && (first.busy() || second.busy()); ++attempt) juce::Thread::sleep (5);
        const auto a = first.status(), b = second.status();
        expectEquals (a["phase"].toString(), juce::String ("saved"));
        expectEquals (b["phase"].toString(), juce::String ("saved"));
        expect (a["path"].toString() != b["path"].toString());
        for (const auto& state : { a, b })
        {
            const auto path = state["path"].toString();
            expect (juce::File::isAbsolutePath (path));
            if (!juce::File::isAbsolutePath (path)) continue;
            const juce::File wav (path);
            expect (wav.getSize() >= 96);
            if (wav != target.getFile() && wav.getParentDirectory() == target.getFile().getParentDirectory()
                && wav.getFileNameWithoutExtension().startsWith (target.getFile().getFileNameWithoutExtension()))
                wav.deleteFile();
        }
    }
};

CanGraphTests canGraphTests;
}
}
