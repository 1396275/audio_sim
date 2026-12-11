#include "CanWorkspace.h"
#include "PatchyProcessor.h"
#include "WebBridge.h"
#include <algorithm>
#include <cmath>
#include <set>

namespace AudioSim
{
namespace
{
constexpr auto settingsKey = "canWorkspace";
constexpr size_t viewFrameLimit = 256, viewValueLimit = 4096;

juce::File fileFrom (const juce::var& value)
{
    const auto path = value.toString();
    return juce::File::isAbsolutePath (path) ? juce::File (path) : juce::File {};
}

int bounded (const juce::var& value, int fallback, int minimum, int maximum)
{
    return (value.isInt() || value.isInt64() || value.isDouble())
        ? juce::jlimit (minimum, maximum, (int) value) : fallback;
}

std::unordered_set<juce::String> getKeys (const juce::var& value)
{
    std::unordered_set<juce::String> result;
    if (const auto* items = value.getArray())
        for (const auto& item : *items)
            if (item.isString()) result.insert (item.toString());
    return result;
}

juce::var signalJson (const CanSignal& signal)
{
    auto* row = new juce::DynamicObject();
    row->setProperty ("key", signal.key);
    row->setProperty ("id", canIdText (signal.id, signal.extended));
    row->setProperty ("channel", signal.channel);
    row->setProperty ("message", signal.message);
    row->setProperty ("name", signal.name);
    row->setProperty ("unit", signal.unit);
    return row;
}

int hexDigit (juce::juce_wchar c)
{
    if (c >= '0' && c <= '9') return (int) (c - '0');
    if (c >= 'a' && c <= 'f') return (int) (c - 'a' + 10);
    return -1;
}
}

CanWorkspace::CanWorkspace (PatchyProcessor& p, juce::PropertiesFile* settings)
    : Thread ("AudioSim CAN receive"), processor (p), properties (settings), recording (p.getAudioCaptureTap())
{
    channels[0].enabled = true;
    if (properties != nullptr)
        enqueue ("restore", juce::JSON::parse (properties->getValue (settingsKey)));
    startThread();
}

CanWorkspace::~CanWorkspace()
{
    chooser.reset();
    signalThreadShouldExit();
    notify();
    waitForThreadToExit (-1);
}

void CanWorkspace::enqueue (juce::String action, juce::var args)
{
    {
        std::lock_guard lock (commandMutex);
        commands.push_back ({ std::move (action), std::move (args) });
    }
    notify();
}

void CanWorkspace::handle (const juce::String& action, juce::var args)
{
    if (action == "chooseSdk" || action == "chooseDbc" || action == "record")
    {
        if (action == "record" && (bool) args["joint"])
        {
            const auto nodeId = args["node"].toString();
            auto* node = processor.getGraphModel().findNode (nodeId);
            const auto portId = args["port"].toString();
            int audioPort = 0;
            const Port* chosen = nullptr;
            if (node != nullptr)
            {
                for (const auto& port : node->ports)
                {
                    if (port.type != PortType::Audio || port.direction != PortDirection::Output) continue;
                    if (port.id == portId) { chosen = &port; break; }
                    ++audioPort;
                }
            }
            if (chosen == nullptr)
            {
                enqueue ("error", "Select an existing audio output port for joint recording.");
                return;
            }
            args.getDynamicObject()->setProperty ("portIndex", audioPort);
            args.getDynamicObject()->setProperty ("portLabel", chosen->label);
            args.getDynamicObject()->setProperty ("audioLabel", node->customName.isNotEmpty() ? node->customName : node->label);
        }
        choosePath (action, std::move (args));
        return;
    }
    enqueue (action, std::move (args));
}

void CanWorkspace::choosePath (const juce::String& action, juce::var args)
{
    if (chooser) return;
    const bool dbc = action == "chooseDbc";
    const bool record = action == "record";
    const auto initial = record && recordingParent.isDirectory()
        ? recordingParent : juce::File::getSpecialLocation (juce::File::userDocumentsDirectory);
    const auto title = dbc ? "Choose a DBC file" : record ? "Choose the recording folder" : "Choose the ZCANPRO installation";
    chooser = std::make_unique<juce::FileChooser> (title, initial, dbc ? "*.dbc" : "*");
    const int flags = juce::FileBrowserComponent::openMode
        | (dbc ? juce::FileBrowserComponent::canSelectFiles : juce::FileBrowserComponent::canSelectDirectories);
    chooser->launchAsync (flags, [this, action, args = std::move (args)] (const juce::FileChooser& picker) mutable
    {
        const auto file = picker.getResult();
        if (file != juce::File {})
        {
            if (action == "record") recordingParent = file;
            if (auto* payload = args.getDynamicObject())
                payload->setProperty ("path", file.getFullPathName());
            enqueue (action, std::move (args));
        }
        chooser.reset();
    });
}

void CanWorkspace::run()
{
    publish (true, true);
    std::vector<Command> work;
    std::vector<juce::var> incoming;
    while (!threadShouldExit())
    {
        {
            std::lock_guard lock (commandMutex);
            work.swap (commands);
        }
        for (const auto& command : work) apply (command);
        work.clear();
        if (link != Link::idle)
        {
            const bool running = capture.poll (incoming);
            for (const auto& packet : incoming) receive (packet);
            const auto now = captureClockUs();
            const bool timedOut = (link == Link::opening && now - linkChangedAt > 7000000)
                || (link == Link::closing && now - linkChangedAt > 1000000);
            if (!running || timedOut)
            {
                if (link != Link::closing)
                    disconnect (message.isNotEmpty() ? message : (timedOut ? "ZLG device initialization timed out." : "ZLG capture process exited."));
                capture.close();
                link = Link::idle;
                if (message.isEmpty()) message = "Disconnected";
                publish();
            }
            incoming.clear();
        }
        if (captureClockUs() - lastPublish >= (viewVisible || recording.busy() ? 100000 : 1000000)) publish();
        wait (link != Link::idle ? 3 : 100);
    }
    recording.finish();
    capture.close();
}

void CanWorkspace::apply (const Command& command)
{
    const auto& action = command.action;
    const auto& args = command.args;
    if (action == "restore" || (action == "configure" && link == Link::idle && !recording.busy()))
    {
        deviceIndex = bounded (args["index"], deviceIndex, 0, 31);
        if (const int ch = bounded (args["channel"], -1, -1, 1); ch >= 0)
        {
            auto& state = channels[(size_t) ch];
            if (args["enabled"].isBool()) state.enabled = (bool) args["enabled"];
            const auto mode = args["mode"].toString();
            if (mode == "classic" || mode == "fd" || mode == "fd-non-iso") state.mode = mode;
            state.arbitration = bounded (args["arbitration"], state.arbitration, 40000, 1000000);
            state.data = bounded (args["data"], state.data, 100000, 5000000);
        }
        if (const auto* list = args["channels"].getArray())
            for (int ch = 0; ch < std::min (2, list->size()); ++ch)
            {
                const auto& item = list->getReference (ch);
                auto& state = channels[(size_t) ch];
                state.enabled = (bool) item["enabled"];
                state.mode = item["mode"].toString();
                if (state.mode != "classic" && state.mode != "fd-non-iso") state.mode = "fd";
                state.arbitration = bounded (item["arbitration"], 500000, 40000, 1000000);
                state.data = bounded (item["data"], 2000000, 100000, 5000000);
                if (action == "restore")
                {
                    const auto file = fileFrom (item["dbc"]);
                    if (file != juce::File {}) loadDbc (ch, file);
                }
            }
        if (action == "restore")
        {
            if (const auto restored = fileFrom (args["sdk"]); restored != juce::File {}) sdk = restored;
            watched = getKeys (args["watched"]);
        }
        publish (true, catalogDirty);
    }
    else if (action == "chooseSdk" && link == Link::idle && !recording.busy())
    {
        sdk = fileFrom (args["path"]);
        if (!sdk.getChildFile ("python38/python.exe").existsAsFile() || !sdk.getChildFile ("zlgcan.dll").existsAsFile()
            || !sdk.getChildFile ("kerneldlls/USBCANFD.dll").existsAsFile())
            message = "The chosen folder does not contain the ZCANPRO 32-bit SDK and Python runtime.";
        else
            message.clear();
        publish (true);
    }
    else if ((action == "chooseDbc" || action == "clearDbc") && !recording.busy())
    {
        const int ch = bounded (args["channel"], -1, -1, 1);
        if (ch >= 0) loadDbc (ch, action == "clearDbc" ? juce::File {} : fileFrom (args["path"]));
        publish (true, true);
    }
    else if (action == "connect" && link == Link::idle)
        connect();
    else if (action == "disconnect" && link != Link::idle)
        disconnect ("Disconnected by user.");
    else if (action == "visible")
    {
        viewVisible = (bool) args["visible"];
        if (!viewVisible) { frames.clearQuick(); values.clearQuick(); latestValues.clear(); }
        publish (false, true);
    }
    else if (action == "watch")
    {
        watched = getKeys (args["keys"]);
        publish (true);
    }
    else if (action == "record")
        beginRecording (args);
    else if (action == "stop")
    {
        recording.finish();
        publish();
    }
    else if (action == "error")
    {
        message = args.toString();
        publish();
    }
}

void CanWorkspace::connect()
{
    if (!channels[0].enabled && !channels[1].enabled)
    {
        message = "Enable a CAN channel before connecting.";
        publish();
        return;
    }
    auto params = configuration();
    params.getDynamicObject()->setProperty ("sdk", sdk.getFullPathName());
    const auto result = capture.start (sdk, params);
    if (result.failed())
        message = result.getErrorMessage();
    else
    {
        frames.clearQuick();
        values.clearQuick();
        latestValues.clear();
        sequence = 0;
        processor.getCanSignals().reset();
        ++connectionRevision;
        connectedAt = 0;
        for (auto& channel : channels)
        {
            channel.frames = channel.matched = 0;
            channel.lastAnchor = channel.offsetReceiveUs = -1;
            channel.busCode = channel.epoch = 0;
        }
        link = Link::opening;
        linkChangedAt = captureClockUs();
        message.clear();
    }
    publish();
}

void CanWorkspace::disconnect (const juce::String& reason)
{
    if (recording.receiving()) recording.finish (reason);
    processor.getCanSignals().reset();
    capture.requestStop();
    link = Link::closing;
    linkChangedAt = captureClockUs();
    message = reason;
    publish();
}

void CanWorkspace::loadDbc (int channel, const juce::File& path)
{
    auto& state = channels[(size_t) channel];
    if (path == juce::File {})
    {
        state.database.clear();
        state.dbc = juce::File {};
        state.dbcError.clear();
    }
    else if (const auto loaded = state.database.load (path, channel); loaded.failed())
    {
        state.dbcError = path.getFileName() + " — " + loaded.getErrorMessage();
        return;
    }
    else
    {
        state.dbc = path;
        state.dbcError.clear();
    }
    processor.getCanSignals().reset (channel);
    ++dbcRevision;
    values.clearQuick();
    latestValues.clear();
    catalogDirty = true;
}

void CanWorkspace::receive (const juce::var& packet)
{
    const auto type = packet["type"].toString();
    if (type == "ready" && link == Link::opening)
    {
        link = Link::listening;
        connectedAt = captureClockUs();
        publish();
    }
    else if (type == "frames" && link == Link::listening)
    {
        if (const auto* rows = packet["rows"].getArray())
        {
            std::array<std::int64_t, 2> newest { -1, -1 };
            std::array<std::int64_t, 2> anchors { -1, -1 };
            for (const auto& row : *rows)
            {
                if (row.size() != 8) continue;
                const int index = (int) row[0];
                if (index < 0 || index >= 2) continue;
                const auto deviceUs = (std::int64_t) (juce::int64) row[3];
                newest[(size_t) index] = std::max (newest[(size_t) index], deviceUs);
                if ((int) row[7] != 0) anchors[(size_t) index] = std::max (anchors[(size_t) index], deviceUs);
            }
            for (size_t i = 0; i < channels.size(); ++i)
            {
                if (anchors[i] < 0) continue;
                auto& channel = channels[i];
                if (channel.lastAnchor >= 0 && channel.lastAnchor - anchors[i] > 1000000)
                {
                    ++channel.epoch;
                    processor.getCanSignals().reset ((int) i);
                    channel.offsetReceiveUs = -1;
                    channel.lastAnchor = -1;
                }
                channel.lastAnchor = std::max (channel.lastAnchor, anchors[i]);
            }
            for (const auto& row : *rows) decode (row, newest);
        }
    }
    else if (type == "bus")
    {
        const auto ch = bounded (packet["channel"], -1, -1, 1);
        if (ch < 0) return;
        const auto code = (int) packet["code"];
        channels[(size_t) ch].busCode = code;
        if (code & (0x0001 | 0x0040 | 0x0800))
        {
            message = "CAN" + juce::String (ch) + " reported receive overflow.";
            if (recording.receiving()) recording.finish (message + " The saved coverage is incomplete.");
        }
    }
    else if (type == "error")
        disconnect (packet["message"].toString());
}

void CanWorkspace::decode (const juce::var& row, const std::array<std::int64_t, 2>& newestDeviceUs)
{
    const auto* fields = row.getArray();
    if (fields == nullptr || fields->size() != 8) return;
    const auto& f = *fields;
    CanFrame frame;
    frame.channel = (int) f[0];
    if (frame.channel < 0 || frame.channel >= 2) return;
    frame.id = (std::uint32_t) (juce::int64) f[1];
    frame.flags = (unsigned) (int) f[2];
    frame.deviceUs = (juce::int64) f[3];
    frame.receivedUs = (juce::int64) f[4];
    frame.length = (int) f[5];
    const auto hex = f[6].toString();
    const auto byteCount = (frame.flags & CanFrame::remote) ? 0 : frame.length;
    if (frame.length < 0 || frame.length > ((frame.flags & CanFrame::fd) ? 64 : 8)
        || hex.length() != byteCount * 2 || frame.deviceUs < 0 || frame.receivedUs <= 0) return;
    for (int i = 0; i < byteCount; ++i)
    {
        const int high = hexDigit (hex[i * 2]), low = hexDigit (hex[i * 2 + 1]);
        if (high < 0 || low < 0) return;
        frame.bytes[(size_t) i] = (std::uint8_t) (high * 16 + low);
    }
    frame.clockAnchor = (int) f[7] != 0;
    frame.sequence = ++sequence;
    auto& channel = channels[(size_t) frame.channel];
    ++channel.frames;
    frame.clockEpoch = channel.epoch;
    auto liveTimeUs = frame.receivedUs;
    if (const auto newest = newestDeviceUs[(size_t) frame.channel]; newest > 0)
    {
        // Anchor the USB batch at its newest frame. Earlier frames keep
        // their hardware spacing even when the SDK delivers them together.
        const double observed = (double) (frame.receivedUs - newest);
        if (channel.offsetReceiveUs < 0)
            channel.liveOffsetUs = observed;
        else
            channel.liveOffsetUs = std::min (observed, channel.liveOffsetUs
                + 0.001 * (double) std::max<std::int64_t> (0, frame.receivedUs - channel.offsetReceiveUs));
        channel.offsetReceiveUs = frame.receivedUs;
        liveTimeUs = std::min (frame.receivedUs, (std::int64_t) std::llround (channel.liveOffsetUs + (double) frame.deviceUs));
    }
    const auto timeUs = liveTimeUs - connectedAt;
    recording.observe (frame);
    decoded.clear();
    const bool matched = channel.database.decode (frame, decoded);
    if (matched) ++channel.matched;
    for (const auto& sample : decoded)
    {
        processor.getCanSignals().publish (sample.signal.key, { liveTimeUs, sample.value });
        if (recording.receiving()) recording.enqueue (sample);
        if (viewVisible)
        {
            juce::var point (juce::Array<juce::var> { sample.signal.key, (juce::int64) timeUs, sample.value, frame.clockEpoch });
            if (latestValues.size() < viewValueLimit || latestValues.contains (sample.signal.key))
                latestValues.insert_or_assign (sample.signal.key, point);
            if (watched.contains (sample.signal.key) && values.size() < (int) viewValueLimit)
                values.add (std::move (point));
        }
    }
    if (viewVisible)
    {
        if (frames.size() >= (int) (viewFrameLimit * 2)) frames.removeRange (0, (int) viewFrameLimit);
        frames.add (juce::Array<juce::var> { (juce::int64) frame.sequence, (juce::int64) (frame.receivedUs - connectedAt),
                    frame.channel, canIdText (frame.id, (frame.flags & CanFrame::extended) != 0), canFrameType (frame.flags),
                    canDlc (frame.length), frame.length, hex.toUpperCase(), matched });
    }
}

void CanWorkspace::beginRecording (const juce::var& args)
{
    if (link != Link::listening || recording.busy())
    {
        message = "Connect CAN and finish any active recording first.";
        publish();
        return;
    }
    CanRecording::Options options;
    options.parent = fileFrom (args["path"]);
    const auto selection = getKeys (args["keys"]);
    for (int ch = 0; ch < 2; ++ch)
    {
        const auto& channel = channels[(size_t) ch];
        options.dbc[(size_t) ch] = channel.dbc;
        if (channel.enabled)
            for (const auto& signal : channel.database.signals())
                if (selection.contains (signal.key)) options.signals.push_back (signal);
    }
    if ((bool) args["joint"])
    {
        options.rpmKey = args["rpm"].toString();
        if (std::none_of (options.signals.begin(), options.signals.end(),
                          [&](const auto& signal) { return signal.key == options.rpmKey; }))
        {
            message = "Choose an RPM reference from the selected signals.";
            publish();
            return;
        }
        options.audio.node = args["node"].toString();
        options.audio.port = (int) args["portIndex"];
        options.audioName = args["audioLabel"].toString();
        options.audioPort = args["portLabel"].toString();
        const auto delay = args["delay"];
        if (delay.isInt() || delay.isInt64() || delay.isDouble()) options.algorithmDelay = bounded (delay, 0, 0, 10000000);
        if (const auto* channelsRequested = args["audioChannels"].getArray())
        {
            std::set<int> ordered;
            for (const auto& item : *channelsRequested)
                if (item.isInt() && (int) item >= 0 && (int) item < maxAudioChannels) ordered.insert ((int) item);
            options.audio.channels.assign (ordered.begin(), ordered.end());
        }
    }
    const auto result = recording.start (std::move (options));
    message = result.failed() ? result.getErrorMessage() : juce::String();
    publish();
}

juce::var CanWorkspace::configuration() const
{
    auto* root = new juce::DynamicObject();
    root->setProperty ("sdk", sdk.getFullPathName());
    root->setProperty ("index", deviceIndex);
    juce::Array<juce::var> portTypes, keys;
    for (const auto& channel : channels)
    {
        auto* row = new juce::DynamicObject();
        row->setProperty ("enabled", channel.enabled);
        row->setProperty ("mode", channel.mode);
        row->setProperty ("arbitration", channel.arbitration);
        row->setProperty ("data", channel.data);
        row->setProperty ("dbc", channel.dbc.getFullPathName());
        row->setProperty ("dbcError", channel.dbcError);
        row->setProperty ("frames", (juce::int64) channel.frames);
        row->setProperty ("matched", (juce::int64) channel.matched);
        row->setProperty ("busCode", channel.busCode);
        portTypes.add (row);
    }
    for (const auto& key : watched) keys.add (key);
    root->setProperty ("channels", portTypes);
    root->setProperty ("watched", keys);
    return root;
}

void CanWorkspace::publish (bool includeSettings, bool includeCatalog)
{
    lastPublish = captureClockUs();
    auto next = configuration();
    auto* root = next.getDynamicObject();
    static constexpr const char* links[] { "idle", "opening", "listening", "closing" };
    root->setProperty ("link", links[(int) link]);
    root->setProperty ("message", message);
    root->setProperty ("elapsedUs", (juce::int64) (connectedAt > 0 ? lastPublish - connectedAt : 0));
    root->setProperty ("connectionRevision", connectionRevision);
    root->setProperty ("dbcRevision", dbcRevision);
    const auto status = recording.status();
    auto* rec = new juce::DynamicObject();
    rec->setProperty ("phase", status.phase);
    rec->setProperty ("error", status.error);
    rec->setProperty ("folder", status.folder);
    rec->setProperty ("signalRows", (juce::int64) status.signalRows);
    rec->setProperty ("audioFrames", (juce::int64) status.audioFrames);
    root->setProperty ("recording", rec);

    const bool databaseChanged = catalogDirty;
    juce::var catalog;
    if (includeCatalog || catalogDirty)
    {
        juce::Array<juce::var> all;
        for (const auto& channel : channels)
            for (const auto& signal : channel.database.signals()) all.add (signalJson (signal));
        catalog = all;
        catalogDirty = false;
    }
    std::lock_guard lock (publicationMutex);
    if (databaseChanged || link == Link::opening) pendingBatch = juce::var();
    currentState = std::move (next);
    stateReady = true;
    if (catalog.isArray()) { currentCatalog = std::move (catalog); catalogReady = true; }
    if (includeSettings) settingsToSave = configuration();
    if (!frames.isEmpty() || !values.isEmpty() || !latestValues.empty())
    {
        auto* batch = new juce::DynamicObject();
        if (frames.size() > (int) viewFrameLimit) frames.removeRange (0, frames.size() - (int) viewFrameLimit);
        batch->setProperty ("frames", frames);
        batch->setProperty ("values", values);
        juce::Array<juce::var> latest;
        for (auto& [key, point] : latestValues)
        {
            juce::ignoreUnused (key);
            latest.add (std::move (point));
        }
        batch->setProperty ("latest", latest);
        pendingBatch = batch;
        frames.clearQuick();
        values.clearQuick();
        latestValues.clear();
    }
}

void CanWorkspace::push (WebBridge& bridge, bool force)
{
    juce::var state, catalog, batch, save;
    {
        std::lock_guard lock (publicationMutex);
        if (force || stateReady) { state = currentState; stateReady = false; }
        if (force || catalogReady) { catalog = currentCatalog; catalogReady = false; }
        batch = std::move (pendingBatch);
        pendingBatch = juce::var();
        save = std::move (settingsToSave);
        settingsToSave = juce::var();
    }
    if (save.isObject() && properties != nullptr)
        properties->setValue (settingsKey, juce::JSON::toString (save, true));
    if (state.isObject()) bridge.pushToUI ("onCanState", juce::JSON::toString (state, true));
    if (catalog.isArray()) bridge.pushToUI ("onCanCatalog", juce::JSON::toString (catalog, true));
    if (batch.isObject()) bridge.pushToUI ("onCanBatch", juce::JSON::toString (batch, true));
}
}
