#pragma once

#include "AudioCaptureTap.h"
#include "CanDatabase.h"
#include <juce_audio_formats/juce_audio_formats.h>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_set>

namespace AudioSim
{
// Receive timestamps bound the observed delivery delay, rather than measuring
// the USB/ECU delay itself. Keep the observations and original device clock
// recoverable alongside the estimated timeline.
class CanClock
{
public:
    struct Mapping
    {
        std::int64_t referenceDeviceUs = 0;
        double scale = 1, referenceSessionUs = 0, anchorSpreadUs = 0;
        int anchors = 0;
        bool hasDeviceTime = false, fittedDrift = false;

        std::int64_t time (std::int64_t deviceUs, std::int64_t receiveUs) const;
    };

    void observe (std::int64_t deviceUs, std::int64_t sessionReceiveUs, bool anchor);
    Mapping estimate() const;

private:
    using Point = std::pair<std::int64_t, std::int64_t>;
    std::optional<Point> best;
    std::map<std::int64_t, Point> anchorsBySecond;
    std::int64_t first = -1;
    bool varied = false;
};

class CanRecording : private juce::Thread
{
public:
    struct Options
    {
        juce::File parent;
        std::array<juce::File, 2> dbc;
        std::vector<CanSignal> signals;
        juce::String rpmKey, audioName, audioPort;
        AudioCaptureTap::Selection audio;
        std::optional<int> algorithmDelay;
    };
    struct Status
    {
        juce::String phase = "idle", error, folder;
        std::int64_t signalRows = 0, audioFrames = 0;
    };

    explicit CanRecording (AudioCaptureTap&);
    ~CanRecording() override;

    juce::Result start (Options);
    void observe (const CanFrame&);
    void enqueue (const CanValue&);
    void finish (juce::String reason = {});
    bool busy() const { return isThreadRunning(); }
    bool receiving() const { return accepting.load(); }
    Status status() const;

private:
    struct AudioSegment
    {
        juce::String file;
        double rate = 0;
        int channels = 0;
        std::int64_t frames = 0;
    };
    using ClockKey = std::pair<int, int>;

    void run() override;
    bool writeValue (const CanValue&);
    bool writeAudio (const AudioCaptureTap::Block&, juce::AudioBuffer<float>&);
    bool finalizeCsv (const std::map<ClockKey, CanClock::Mapping>&);
    void finishFiles();
    void saveManifest (const std::map<ClockKey, CanClock::Mapping>&);

    AudioCaptureTap& tap;
    Options options;
    juce::File folder, spoolPath;
    juce::String wallStart;
    std::int64_t startUs = 0, stopUs = 0;
    std::unique_ptr<juce::FileOutputStream> spool, audioTiming;
    std::unique_ptr<juce::AudioFormatWriter> wav;
    std::vector<AudioSegment> segments;
    std::uint64_t nextAudioFrame = 0;
    AudioCaptureTime previousCapture;
    int previousFrames = 0;
    std::int64_t rpmRows = 0;
    std::atomic<bool> accepting { false };
    std::atomic<std::int64_t> signalRows { 0 }, audioFrames { 0 };
    mutable std::mutex mutex;
    juce::String phase = "idle", error, folderLabel;
    std::unordered_set<juce::String> recordingKeys;
    std::vector<CanValue> pending;
    std::map<ClockKey, CanClock> clocks;
};
}
