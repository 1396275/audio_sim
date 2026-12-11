#include "CanRecording.h"
#include "WavRecorder.h"
#include <charconv>
#include <chrono>
#include <cmath>
#include <limits>

#if JUCE_WINDOWS
 #include <windows.h>
#endif

namespace AudioSim
{
namespace
{
constexpr size_t maxPendingSignals = 32768;
constexpr auto signalColumns = "device_time_us,host_receive_us,channel,clock_epoch,frame_sequence,can_id,id_format,frame_type,message,signal,value,unit\r\n";

juce::String number (std::int64_t value) { return juce::String ((juce::int64) value); }

juce::String decimal (double value)
{
    char storage[96];
    const auto converted = std::to_chars (std::begin (storage), std::end (storage), value,
                                           std::chars_format::general, std::numeric_limits<double>::max_digits10);
    return juce::String::fromUTF8 (storage, (int) (converted.ptr - storage));
}

juce::String csvText (juce::String value)
{
    return "\"" + value.replaceCharacters ("\r\n", "  ").replace ("\"", "\"\"") + "\"";
}

bool writeText (juce::OutputStream& stream, const juce::String& text)
{
    return stream.write (text.toRawUTF8(), text.getNumBytesAsUTF8());
}
}

std::int64_t captureClockUs()
{
#if JUCE_WINDOWS
    static const auto frequency = [] { LARGE_INTEGER f {}; QueryPerformanceFrequency (&f); return f.QuadPart; }();
    LARGE_INTEGER ticks {};
    QueryPerformanceCounter (&ticks);
    return (ticks.QuadPart / frequency) * 1000000 + (ticks.QuadPart % frequency) * 1000000 / frequency;
#else
    return std::chrono::duration_cast<std::chrono::microseconds> (
        std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
}

std::int64_t CanClock::Mapping::time (std::int64_t deviceUs, std::int64_t receiveUs) const
{
    if (!hasDeviceTime || deviceUs < 0) return receiveUs;
    return std::llround (referenceSessionUs + scale * (double) (deviceUs - referenceDeviceUs));
}

void CanClock::observe (std::int64_t deviceUs, std::int64_t sessionReceiveUs, bool anchor)
{
    if (deviceUs < 0) return;
    if (first == -1) first = deviceUs;
    varied |= deviceUs != first;
    const Point observation { deviceUs, sessionReceiveUs };
    const auto delay = sessionReceiveUs - deviceUs;
    if (!best || delay < best->second - best->first) best = observation;
    if (!anchor) return;
    const auto [position, inserted] = anchorsBySecond.emplace (deviceUs / 1000000, observation);
    if (!inserted && delay < position->second.second - position->second.first)
        position->second = observation;
}

CanClock::Mapping CanClock::estimate() const
{
    Mapping result;
    result.anchors = (int) anchorsBySecond.size();
    result.hasDeviceTime = best.has_value() && varied;
    if (!result.hasDeviceTime) return result;
    result.referenceDeviceUs = best->first;
    result.referenceSessionUs = (double) best->second;
    if (anchorsBySecond.empty()) return result;

    const auto firstAnchor = anchorsBySecond.begin()->second;
    const auto lastAnchor = anchorsBySecond.rbegin()->second;
    if (result.anchors >= 3 && lastAnchor.first - firstAnchor.first >= 2000000)
    {
        double xSum = 0, ySum = 0, xxSum = 0, xySum = 0;
        for (const auto& [second, anchor] : anchorsBySecond)
        {
            juce::ignoreUnused (second);
            const double x = (double) (anchor.first - firstAnchor.first);
            const double y = (double) (anchor.second - firstAnchor.second);
            xSum += x;
            ySum += y;
            xxSum += x * x;
            xySum += x * y;
        }
        const auto candidate = (xySum - xSum * ySum / result.anchors) / (xxSum - xSum * xSum / result.anchors);
        if (std::isfinite (candidate) && candidate > 0.99 && candidate < 1.01)
        {
            result.scale = candidate;
            result.fittedDrift = true;
        }
    }
    double earliest = std::numeric_limits<double>::infinity(), latest = -earliest;
    for (const auto& [second, anchor] : anchorsBySecond)
    {
        juce::ignoreUnused (second);
        const auto receivedAtReference = (double) anchor.second - result.scale * (double) (anchor.first - result.referenceDeviceUs);
        earliest = std::min (earliest, receivedAtReference);
        latest = std::max (latest, receivedAtReference);
    }
    result.referenceSessionUs = earliest;
    result.anchorSpreadUs = latest - earliest;
    return result;
}

CanRecording::CanRecording (AudioCaptureTap& audio) : Thread ("AudioSim recording writer"), tap (audio) {}
CanRecording::~CanRecording()
{
    finish();
    waitForThreadToExit (-1);
}

juce::Result CanRecording::start (Options requested)
{
    if (busy()) return juce::Result::fail ("The previous recording is still being saved.");
    if (requested.signals.empty()) return juce::Result::fail ("Select at least one DBC signal to record.");
    if (!requested.parent.isDirectory()) return juce::Result::fail ("The recording destination is unavailable.");

    options = std::move (requested);
    const auto now = juce::Time::getCurrentTime();
    folder = options.parent.getNonexistentChildFile ("AudioSim-" + now.formatted ("%Y%m%d-%H%M%S"), "");
    if (const auto created = folder.createDirectory(); created.failed()) return created;
    wallStart = now.toISO8601 (true);
    spoolPath = folder.getChildFile ("can-received.partial.csv");
    spool = spoolPath.createOutputStream();
    if (spool == nullptr || !writeText (*spool, signalColumns))
    {
        spool.reset();
        return juce::Result::fail ("Cannot create the CAN recording in " + folder.getFullPathName());
    }
    if (options.audio.node.isNotEmpty())
    {
        audioTiming = folder.getChildFile ("audio-timing.csv").createOutputStream();
        if (audioTiming == nullptr || !writeText (*audioTiming, "file,wav_sample_index,source_sample_index,frames,capture_time_us,output_time_us,device_sample_index,capture_stream,time_source,gap\r\n"))
        {
            audioTiming.reset();
            spool.reset();
            return juce::Result::fail ("Cannot create the audio timing file in " + folder.getFullPathName());
        }
    }

    segments.clear();
    previousCapture = {};
    previousFrames = 0;
    nextAudioFrame = 0;
    rpmRows = 0;
    signalRows.store (0);
    audioFrames.store (0);
    {
        std::lock_guard lock (mutex);
        pending.clear();
        recordingKeys.clear();
        for (const auto& signal : options.signals) recordingKeys.insert (signal.key);
        clocks.clear();
        error.clear();
        folderLabel = folder.getFullPathName();
        startUs = captureClockUs();
        stopUs = startUs;
        phase = "recording";
        accepting.store (true);
    }
    if (options.audio.node.isNotEmpty()) tap.start (options.audio);
    if (!startThread())
    {
        finish ("Cannot start the recording writer.");
        finishFiles();
        return juce::Result::fail ("Cannot start the recording writer.");
    }
    return juce::Result::ok();
}

void CanRecording::observe (const CanFrame& frame)
{
    if (!receiving() || frame.flags & CanFrame::error) return;
    std::lock_guard lock (mutex);
    if (receiving() && frame.receivedUs >= startUs)
        clocks[{ frame.channel, frame.clockEpoch }].observe (frame.deviceUs, frame.receivedUs - startUs, frame.clockAnchor);
}

void CanRecording::enqueue (const CanValue& value)
{
    if (!receiving()) return;
    bool full = false;
    {
        std::lock_guard lock (mutex);
        if (!receiving() || value.receivedUs < startUs || !recordingKeys.contains (value.signal.key)) return;
        full = pending.size() >= maxPendingSignals;
        if (!full) pending.push_back (value);
    }
    if (full)
        finish ("CAN recording buffer filled before data could be written. The saved coverage is incomplete.");
    else
        notify();
}

void CanRecording::finish (juce::String reason)
{
    {
        std::lock_guard lock (mutex);
        if (phase != "recording")
        {
            if (phase == "finishing" && error.isEmpty()) error = std::move (reason);
            return;
        }
        phase = "finishing";
        error = std::move (reason);
        stopUs = captureClockUs();
        accepting.store (false);
    }
    if (options.audio.node.isNotEmpty()) tap.stop();
    signalThreadShouldExit();
    notify();
}

CanRecording::Status CanRecording::status() const
{
    std::lock_guard lock (mutex);
    return { phase, error, folderLabel, signalRows.load(), audioFrames.load() };
}

bool CanRecording::writeValue (const CanValue& sample)
{
    const auto& signal = sample.signal;
    const auto line = number (sample.deviceUs) + "," + number (sample.receivedUs - startUs)
        + "," + juce::String (signal.channel) + "," + juce::String (sample.clockEpoch) + "," + number (sample.sequence)
        + "," + canIdText (signal.id, signal.extended) + "," + (signal.extended ? "extended" : "standard")
        + "," + csvText (canFrameType (sample.flags)) + "," + csvText (signal.message) + "," + csvText (signal.name)
        + "," + decimal (sample.value) + "," + csvText (signal.unit) + "\r\n";
    if (!writeText (*spool, line)) return false;
    ++signalRows;
    if (signal.key == options.rpmKey) ++rpmRows;
    return true;
}

bool CanRecording::writeAudio (const AudioCaptureTap::Block& block, juce::AudioBuffer<float>& audio)
{
    const bool missing = block.sourceFrame != nextAudioFrame;
    if (segments.empty() || segments.back().rate != block.rate || segments.back().channels != block.channels || missing
        || (segments.back().frames + block.frames) * block.channels * (int) sizeof (float) > maxWavePayloadBytes)
    {
        if (wav && !wav->flush()) return false;
        wav.reset();
        const auto name = "audio-" + juce::String ((int) segments.size() + 1).paddedLeft ('0', 3) + ".wav";
        wav = openFloatWav (folder.getChildFile (name), block.rate, block.channels);
        if (!wav) return false;
        segments.push_back ({ name, block.rate, block.channels, 0 });
    }
    auto& segment = segments.back();
    if (!wav->writeFromAudioSampleBuffer (audio, 0, block.frames)) return false;

    const auto& time = block.time;
    const bool valid = time.valid();
    const bool discontinuity = previousFrames != 0 && (valid != previousCapture.valid()
        || (valid && (time.stream != previousCapture.stream || time.deviceFrame != previousCapture.deviceFrame + previousFrames)));
    auto line = segment.file + "," + number (segment.frames) + "," + number ((std::int64_t) block.sourceFrame)
        + "," + juce::String (block.frames) + "," + (valid ? number (time.qpcUs - startUs) : juce::String())
        + "," + number (block.processedUs - startUs) + "," + (valid ? number (time.deviceFrame) : juce::String())
        + "," + (valid ? number ((std::int64_t) time.stream) : juce::String()) + ","
        + (valid ? "wasapi-capture" : "graph-output") + "," + (time.gap || discontinuity || missing ? "1" : "0") + "\r\n";
    if (!writeText (*audioTiming, line)) return false;
    segment.frames += block.frames;
    audioFrames.fetch_add (block.frames);
    nextAudioFrame = block.sourceFrame + (std::uint64_t) block.frames;
    previousCapture = time;
    previousFrames = block.frames;
    return true;
}

void CanRecording::run()
{
    std::vector<CanValue> batch;
    juce::AudioBuffer<float> audio;
    AudioCaptureTap::Block block;
    bool ioOk = true;
    while (ioOk)
    {
        // Read the exit flag before draining. finish() closes both producers
        // before signaling, so this pass also writes their final updates.
        const bool finalBatch = threadShouldExit();
        {
            std::lock_guard lock (mutex);
            batch.swap (pending);
        }
        const bool hadSignals = !batch.empty();
        for (const auto& sample : batch)
            if (!(ioOk = writeValue (sample))) break;
        batch.clear();
        bool hadAudio = false;
        while (ioOk && audioTiming && tap.pop (block, audio))
        {
            hadAudio = true;
            ioOk = writeAudio (block, audio);
        }
        if (finalBatch) break;
        if (!hadSignals && !hadAudio) wait (10);
    }
    if (!ioOk) finish ("Disk write failed. The recording is incomplete.");
    finishFiles();
}

bool CanRecording::finalizeCsv (const std::map<ClockKey, CanClock::Mapping>& fit)
{
    auto output = folder.getChildFile ("can-signals.csv");
    juce::TemporaryFile building (output);
    auto stream = building.getFile().createOutputStream();
    juce::FileInputStream rows (spoolPath);
    if (!stream || !rows.openedOk()) return false;
    if (!stream->write ("\xef\xbb\xbf", 3) || !writeText (*stream, juce::String ("time_us,") + signalColumns)) return false;
    rows.readNextLine();
    while (!rows.isExhausted())
    {
        const auto line = rows.readNextLine();
        if (line.isEmpty()) continue;
        std::array<std::int64_t, 4> fields {};
        int offset = 0;
        for (auto& field : fields)
        {
            const auto comma = line.indexOfChar (offset, ',');
            if (comma < 0) return false;
            field = line.substring (offset, comma).getLargeIntValue();
            offset = comma + 1;
        }
        const auto mapping = fit.find ({ (int) fields[2], (int) fields[3] });
        const auto time = mapping != fit.end() ? mapping->second.time (fields[0], fields[1]) : fields[1];
        if (!writeText (*stream, number (time) + "," + line + "\r\n")) return false;
    }
    stream->flush();
    if (stream->getStatus().failed()) return false;
    stream.reset();
    return building.overwriteTargetFileWithTemporary();
}

void CanRecording::finishFiles()
{
    const bool audioOk = !wav || wav->flush();
    wav.reset();
    if (audioTiming) audioTiming->flush();
    const bool timingOk = !audioTiming || audioTiming->getStatus().wasOk();
    audioTiming.reset();
    if (spool) spool->flush();
    const bool spoolOk = spool && spool->getStatus().wasOk();
    spool.reset();

    std::map<ClockKey, CanClock::Mapping> fit;
    for (const auto& [key, clock] : clocks) fit.emplace (key, clock.estimate());
    const bool csvOk = spoolOk && finalizeCsv (fit);
    if (csvOk) spoolPath.deleteFile();
    if (!csvOk || !audioOk || !timingOk)
        finish ("Some recording files could not be finalized. Completed files and the partial CSV were retained.");
    if (options.audio.node.isNotEmpty() && (segments.empty() || tap.missingFrames() > 0))
        finish ("Audio output coverage is incomplete. The session contains the available CAN and audio data.");
    saveManifest (fit);
    std::lock_guard lock (mutex);
    phase = error.isEmpty() ? "saved" : "interrupted";
}

void CanRecording::saveManifest (const std::map<ClockKey, CanClock::Mapping>& fit)
{
    auto* manifest = new juce::DynamicObject();
    juce::var root (manifest);
    manifest->setProperty ("version", 1);
    manifest->setProperty ("started_at", wallStart);
    manifest->setProperty ("qpc_origin_us", (juce::int64) startUs);
    manifest->setProperty ("duration_us", (juce::int64) (stopUs - startUs));
    manifest->setProperty ("rpm_signal", options.rpmKey);
    manifest->setProperty ("rpm_rows", (juce::int64) rpmRows);
    manifest->setProperty ("signal_rows", (juce::int64) signalRows.load());
    auto dbc = juce::Array<juce::var>();
    for (const auto& file : options.dbc) dbc.add (file.getFullPathName());
    manifest->setProperty ("dbc_by_channel", dbc);
    auto signals = juce::Array<juce::var>();
    for (const auto& signal : options.signals)
    {
        auto* item = new juce::DynamicObject();
        item->setProperty ("key", signal.key);
        item->setProperty ("can_id", canIdText (signal.id, signal.extended));
        item->setProperty ("channel", signal.channel);
        item->setProperty ("message", signal.message);
        item->setProperty ("signal", signal.name);
        item->setProperty ("unit", signal.unit);
        signals.add (item);
    }
    manifest->setProperty ("recorded_signals", signals);
    auto mappings = juce::Array<juce::var>();
    for (const auto& [key, clock] : fit)
    {
        auto* row = new juce::DynamicObject();
        row->setProperty ("channel", key.first);
        row->setProperty ("epoch", key.second);
        row->setProperty ("reference_device_us", (juce::int64) clock.referenceDeviceUs);
        row->setProperty ("reference_session_us", clock.referenceSessionUs);
        row->setProperty ("scale", clock.scale);
        row->setProperty ("anchor_count", clock.anchors);
        row->setProperty ("observed_anchor_spread_us", clock.anchorSpreadUs);
        row->setProperty ("quality", clock.hasDeviceTime ? (clock.fittedDrift ? "estimated-affine" : "estimated-offset") : "host-receive");
        mappings.add (row);
    }
    manifest->setProperty ("can_time_by_channel", mappings);

    if (options.audio.node.isNotEmpty())
    {
        manifest->setProperty ("audio_node", options.audio.node);
        manifest->setProperty ("audio_node_label", options.audioName);
        manifest->setProperty ("audio_port", options.audioPort);
        juce::Array<juce::var> recordedChannels;
        for (const auto channel : options.audio.channels) recordedChannels.add (channel + 1);
        manifest->setProperty ("audio_channels", recordedChannels);
        manifest->setProperty ("algorithm_delay_samples", options.algorithmDelay ? juce::var (*options.algorithmDelay) : juce::var());
        manifest->setProperty ("audio_missing_frames", (juce::int64) tap.missingFrames());
        auto audio = juce::Array<juce::var>();
        for (const auto& segment : segments)
        {
            auto* item = new juce::DynamicObject();
            item->setProperty ("file", segment.file);
            item->setProperty ("sample_rate", segment.rate);
            item->setProperty ("channels", segment.channels);
            item->setProperty ("frames", (juce::int64) segment.frames);
            audio.add (item);
        }
        manifest->setProperty ("audio_segments", audio);
    }
    const auto finalStatus = status();
    manifest->setProperty ("state", finalStatus.error.isEmpty() ? "complete" : "interrupted");
    manifest->setProperty ("error", finalStatus.error);
    if (!folder.getChildFile ("session.json").replaceWithText (juce::JSON::toString (root)))
        finish ("The session manifest could not be saved.");
}
}
