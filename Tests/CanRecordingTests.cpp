#include "CanRecording.h"
#include "CanCapture.h"
#include "DeviceAudioFifo.h"

namespace AudioSim
{
namespace
{
constexpr auto dbcText = R"dbc(VERSION ""

NS_ :
    NS_DESC_
    SG_MUL_VAL_

BS_:

BU_: ECU

BO_ 256 Engine: 8 ECU
 SG_ RPM : 0|16@1+ (0.125,0) [0|8191.875] "rpm" ECU
 SG_ Temperature : 23|12@0- (0.25,-10) [-522|501] "degC" ECU
 SG_ Selector M : 32|8@1+ (1,0) [0|255] "" ECU
 SG_ Gear m3 : 40|8@1+ (1,0) [0|255] "" ECU
 SG_ Pressure m5 : 48|8@1+ (2,0) [0|510] "kPa" ECU

BO_ 2147483904 Extended: 8 ECU
 SG_ RPM : 0|16@1+ (0.5,0) [0|32767.5] "rpm" ECU

BO_ 257 WideFrame: 64 ECU
 SG_ Tail : 504|8@1+ (1,0) [0|255] "V" ECU

SG_MUL_VAL_ 256 Pressure Selector 5-6, 8-9;
)dbc";

struct RecordingFiles
{
    juce::File parent = juce::File::getCurrentWorkingDirectory();
    juce::File directory = parent.getNonexistentChildFile ("can-recording-test", "");
    ~RecordingFiles()
    {
        if (directory.isAChildOf (parent)) directory.deleteRecursively();
    }
};

class CanRecordingTests final : public juce::UnitTest
{
public:
    CanRecordingTests() : UnitTest ("CAN decoding, timelines and joint export", "AudioRouting") {}

    void runTest() override
    {
        decode();
        clock();
        fifo();
        record();
        verifyInstalledSdk();
    }

private:
    void decode()
    {
        beginTest ("DBC scales signed Motorola and unsigned Intel values, separates frame IDs and resolves multiplexors");
        juce::TemporaryFile file (".dbc");
        expect (file.getFile().replaceWithText (dbcText));
        CanDatabase database;
        const auto loaded = database.load (file.getFile(), 1);
        expect (loaded.wasOk(), loaded.getErrorMessage());
        if (loaded.failed()) return;
        expectEquals ((int) database.signals().size(), 7);
        CanFrame frame;
        frame.channel = 1;
        frame.id = 256;
        frame.length = 8;
        frame.deviceUs = 4501;
        frame.receivedUs = 7890;
        frame.sequence = 4;
        frame.bytes = { 0x80, 0x3e, 0xff, 0xc0, 3, 6, 50, 0 };
        std::vector<CanValue> values;
        expect (database.decode (frame, values));
        expectEquals ((int) values.size(), 4);
        if (values.size() == 4)
        {
            expectEquals (values[0].signal.key, juce::String ("1/0x100/RPM"));
            expectEquals (values[0].signal.unit, juce::String ("rpm"));
            expectEquals (values[0].value, 2000.0);
            expectEquals ((juce::int64) values[0].deviceUs, (juce::int64) 4501);
            expectEquals (values[1].value, -11.0);
            expectEquals (values[3].signal.name, juce::String ("Gear"));
            expectEquals (values[3].value, 6.0);
        }
        frame.bytes[4] = 6;
        values.clear();
        expect (database.decode (frame, values));
        expectEquals ((int) values.size(), 4);
        if (values.size() == 4)
        {
            expectEquals (values[3].signal.name, juce::String ("Pressure"));
            expectEquals (values[3].value, 100.0);
        }
        frame.flags = CanFrame::extended;
        values.clear();
        expect (database.decode (frame, values));
        expectEquals ((int) values.size(), 1);
        if (!values.empty())
        {
            expectEquals (values.front().signal.key, juce::String ("1/0x00000100/RPM"));
            expectEquals (values.front().value, 8000.0);
        }
        beginTest ("Decode the last data byte of a 64-byte CAN FD frame and reject short and remote frames");
        frame.id = 257;
        frame.flags = CanFrame::fd | CanFrame::brs;
        frame.length = 64;
        frame.bytes[63] = 91;
        values.clear();
        expect (database.decode (frame, values));
        expectEquals ((int) values.size(), 1);
        if (!values.empty()) expectEquals (values.front().value, 91.0);
        expectEquals (canDlc (frame.length), 15);
        frame.length = 48;
        values.clear();
        expect (!database.decode (frame, values));
        frame.id = 256;
        frame.length = 8;
        frame.flags = CanFrame::remote;
        expect (!database.decode (frame, values) && values.empty());
    }

    void clock()
    {
        beginTest ("CAN offsets and drift use the receive clock without an audio rate or sample count");
        CanClock clock;
        for (int second = 0; second < 5; ++second)
        {
            clock.observe (second * 1000000LL, 100 + second * 1000040LL, true);
            clock.observe (second * 1000000LL + 283, 900 + second * 1000040LL, true);
        }
        const auto estimated = clock.estimate();
        expect (estimated.hasDeviceTime && estimated.fittedDrift);
        expectEquals (estimated.anchors, 5);
        expectWithinAbsoluteError (estimated.scale, 1.000040, 1e-9);
        expectEquals ((juce::int64) estimated.time (2500073, 2505000), (juce::int64) 2500273);
        expectEquals ((juce::int64) estimated.time (-1, 2505000), (juce::int64) 2505000);
        CanClock unavailable;
        unavailable.observe (0, 222, true);
        unavailable.observe (0, 444, true);
        expect (!unavailable.estimate().hasDeviceTime);
        expectEquals ((juce::int64) unavailable.estimate().time (0, 555), (juce::int64) 555);
    }

    void fifo()
    {
        beginTest ("First soundcard frame timestamps survive a callback split and expose device discontinuities");
        DeviceAudioFifo fifo (true);
        fifo.prepareFor (1, 48000, 24);
        fifo.beginInputStream();
        juce::AudioBuffer<float> buffer (1, 48), block (1, 24);
        buffer.clear();
        fifo.write (buffer.getArrayOfReadPointers(), 1, 48, { 0 }, { 0, 5000, 1000000, false });
        AudioCaptureTime time;
        expect (fifo.read (block, 24, &time) && time.valid());
        expectEquals ((juce::int64) time.deviceFrame, (juce::int64) 5000);
        expectEquals ((juce::int64) time.qpcUs, (juce::int64) 1000000);
        expect (fifo.read (block, 24, &time) && time.valid());
        expectEquals ((juce::int64) time.deviceFrame, (juce::int64) 5024);
        expectEquals ((juce::int64) time.qpcUs, (juce::int64) 1000500);
        expect (!fifo.read (block, 24, &time) && time.gap && !time.valid());
        fifo.write (buffer.getArrayOfReadPointers(), 1, 12, { 0 }, { 0, 5100, 1002083, false });
        fifo.write (buffer.getArrayOfReadPointers(), 1, 12, { 0 }, { 0, 5120, 1002500, false });
        expect (fifo.read (block, 24, &time) && time.gap && !time.valid());
    }

    void record()
    {
        beginTest ("Record checked CAN updates and independent float audio blocks, including a rate change and a gap");
        RecordingFiles files;
        const auto created = files.directory.createDirectory();
        expect (created.wasOk(), created.getErrorMessage());
        if (created.failed()) return;
        const CanSignal rpm { "0/0x100/RPM", "Engine", "RPM", "rpm", 0, 256, false };
        const CanSignal spare { "0/0x100/Other", "Engine", "Other", "V", 0, 256, false };
        AudioCaptureTap tap;
        CanRecording recording (tap);
        CanRecording::Options options;
        options.parent = files.directory;
        options.signals = { rpm };
        options.rpmKey = rpm.key;
        options.audio = { "algorithm", 1, { 1 } };
        options.audioPort = "Audio Out 2";
        options.algorithmDelay = 12;
        const auto started = recording.start (options);
        expect (started.wasOk(), started.getErrorMessage());
        if (started.failed()) return;
        CanFrame frame;
        frame.clockAnchor = true;
        frame.deviceUs = 13000;
        frame.receivedUs = captureClockUs();
        frame.sequence = 1;
        recording.observe (frame);
        recording.enqueue ({ rpm, 1234.5, frame.deviceUs, frame.receivedUs, frame.sequence });
        recording.enqueue ({ spare, 45, frame.deviceUs, frame.receivedUs, frame.sequence });

        juce::AudioBuffer<float> block (2, 24);
        juce::FloatVectorOperations::fill (block.getWritePointer (0), -1.3f, 24);
        juce::FloatVectorOperations::fill (block.getWritePointer (1), 1.75f, 24);
        const auto signal = [&] (AudioCaptureTime time) {
            return [&block, this, time] (const juce::String& node, int port) {
                expectEquals (node, juce::String ("algorithm"));
                expectEquals (port, 1);
                return AudioCaptureTap::Output { &block, 2, time };
            };
        };
        tap.capture (24, 48000, signal ({ 1, 9000, captureClockUs(), false }));
        tap.capture (12, 48000, [] (const auto&, int) { return AudioCaptureTap::Output {}; });
        tap.capture (24, 44100, signal ({ 2, 100, captureClockUs(), true }));
        frame.deviceUs += 7391;
        frame.receivedUs = captureClockUs();
        ++frame.sequence;
        recording.observe (frame);
        recording.enqueue ({ rpm, 1240.0, frame.deviceUs, frame.receivedUs, frame.sequence });
        recording.finish();
        expect (waitForSave (recording));
        auto status = recording.status();
        expectEquals (status.phase, juce::String ("interrupted"));
        expectEquals ((juce::int64) status.signalRows, (juce::int64) 2);
        expectEquals ((juce::int64) status.audioFrames, (juce::int64) 48);
        const juce::File folder (status.folder);
        const auto csv = folder.getChildFile ("can-signals.csv").loadFileAsString();
        expect (csv.startsWith ("time_us,device_time_us,host_receive_us,"));
        expect (csv.contains ("\"RPM\",1234.5,\"rpm\""));
        expect (csv.contains ("\"RPM\",1240,\"rpm\""));
        expect (!csv.contains ("Other"));
        expect (!folder.getChildFile ("can-received.partial.csv").existsAsFile());
        const auto timing = folder.getChildFile ("audio-timing.csv").loadFileAsString();
        expect (timing.contains ("audio-001.wav,0,0,24,"));
        expect (timing.contains ("audio-002.wav,0,36,24,"));
        expect (timing.contains (",9000,1,wasapi-capture,0"));
        expect (timing.contains (",100,2,wasapi-capture,1"));
        const auto metadata = juce::JSON::parse (folder.getChildFile ("session.json"));
        expectEquals (metadata["rpm_signal"].toString(), rpm.key);
        expectEquals ((int) metadata["rpm_rows"], 2);
        expectEquals ((int) metadata["algorithm_delay_samples"], 12);
        expectEquals ((int) metadata["audio_missing_frames"], 12);
        expectEquals ((int) metadata["audio_channels"][0], 2);
        expectEquals ((int) metadata["audio_segments"].size(), 2);
        juce::WavAudioFormat format;
        for (const auto& segment : { std::pair { "audio-001.wav", 48000.0 }, { "audio-002.wav", 44100.0 } })
        {
            const auto path = folder.getChildFile (segment.first);
            std::unique_ptr<juce::AudioFormatReader> reader (format.createReaderFor (path.createInputStream().release(), true));
            expect (reader != nullptr);
            if (reader == nullptr) continue;
            expectEquals (reader->sampleRate, segment.second);
            expectEquals ((int) reader->numChannels, 1);
            expectEquals ((int) reader->bitsPerSample, 32);
            expect (reader->usesFloatingPointData);
            expectEquals (reader->lengthInSamples, (juce::int64) 24);
            juce::AudioBuffer<float> read (1, 24);
            expect (reader->read (&read, 0, 24, 0, true, false));
            expectEquals (read.getSample (0, 0), 1.75f);
        }

        beginTest ("A subsequent CAN-only session freezes its own selection and writes no audio files");
        options.audio = {};
        options.rpmKey.clear();
        options.signals = { spare };
        expect (recording.start (options).wasOk());
        frame.receivedUs = captureClockUs();
        recording.observe (frame);
        recording.enqueue ({ rpm, 1234.5, frame.deviceUs, frame.receivedUs, frame.sequence });
        recording.enqueue ({ spare, 45, frame.deviceUs, frame.receivedUs, frame.sequence });
        recording.finish();
        expect (waitForSave (recording));
        status = recording.status();
        expectEquals (status.phase, juce::String ("saved"));
        expectEquals ((juce::int64) status.signalRows, (juce::int64) 1);
        const juce::File canOnly (status.folder);
        expect (!canOnly.getChildFile ("audio-timing.csv").existsAsFile());
        expect (canOnly.getChildFile ("can-signals.csv").loadFileAsString().contains ("\"Other\",45,\"V\""));
    }

    static bool waitForSave (CanRecording& recording)
    {
        for (int attempt = 0; attempt < 200 && recording.busy(); ++attempt) juce::Thread::sleep (5);
        return !recording.busy();
    }

    void verifyInstalledSdk()
    {
        const auto path = juce::SystemStats::getEnvironmentVariable ("AUDIOSIM_TEST_ZCANPRO", {});
        if (!juce::File::isAbsolutePath (path)) return;
        beginTest ("The installed ZCANPRO runtime loads through the embedded receive process");
        const juce::File sdk (path);
        auto* configuration = new juce::DynamicObject();
        juce::var options (configuration);
        configuration->setProperty ("sdk", path);
        configuration->setProperty ("probe", true);
        CanCapture capture;
        const auto started = capture.start (sdk, options);
        expect (started.wasOk(), started.getErrorMessage());
        if (started.failed()) return;
        std::vector<juce::var> messages;
        for (int attempt = 0; attempt < 250 && capture.poll (messages); ++attempt) juce::Thread::sleep (5);
        expect (std::any_of (messages.begin(), messages.end(), [] (const auto& message)
        {
            return message["type"].toString() == "probe" && (int) message["bits"] == 32;
        }), juce::JSON::toString (messages.empty() ? juce::var() : messages.front()));

        const auto j1939 = sdk.getChildFile ("j1939.dbc");
        if (j1939.existsAsFile())
        {
            beginTest ("Load the installed J1939 DBC and decode its extended EngineSpeed");
            CanDatabase database;
            const auto loaded = database.load (j1939, 0);
            expect (loaded.wasOk(), loaded.getErrorMessage());
            if (loaded.failed()) return;
            const auto found = std::find_if (database.signals().begin(), database.signals().end(), [] (const auto& signal)
            {
                return signal.name == "EngineSpeed" && signal.extended && signal.unit == "rpm";
            });
            expect (found != database.signals().end());
            if (found == database.signals().end()) return;
            CanFrame frame;
            frame.flags = CanFrame::extended;
            frame.id = found->id;
            frame.length = 8;
            frame.bytes[3] = 0x80;
            frame.bytes[4] = 0x3e;
            std::vector<CanValue> values;
            expect (database.decode (frame, values));
            expect (std::any_of (values.begin(), values.end(), [] (const auto& sample)
            {
                return sample.signal.name == "EngineSpeed" && sample.value == 2000.0;
            }));
        }
    }
};

CanRecordingTests canRecordingTests;
}
}
