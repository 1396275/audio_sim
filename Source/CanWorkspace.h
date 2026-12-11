#pragma once

#include "CanCapture.h"
#include "CanRecording.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

class PatchyProcessor;
class WebBridge;

namespace AudioSim
{
// Standalone application service. Its thread and properties have no dependency
// on the audio device configuration or simulation driver.
class CanWorkspace : private juce::Thread
{
public:
    CanWorkspace (PatchyProcessor&, juce::PropertiesFile*);
    ~CanWorkspace() override;

    void handle (const juce::String& action, juce::var arguments);
    void push (WebBridge&, bool force = false);

private:
    enum class Link { idle, opening, listening, closing };
    struct Channel
    {
        bool enabled = false;
        juce::String mode = "fd";
        int arbitration = 500000, data = 2000000;
        juce::File dbc;
        juce::String dbcError;
        CanDatabase database;
        int busCode = 0, epoch = 0;
        std::int64_t frames = 0, matched = 0, lastAnchor = -1, offsetReceiveUs = -1;
        double liveOffsetUs = 0;
    };
    struct Command
    {
        juce::String action;
        juce::var args;
    };

    void enqueue (juce::String, juce::var);
    void choosePath (const juce::String&, juce::var);
    void run() override;
    void apply (const Command&);
    void connect();
    void disconnect (const juce::String& reason);
    void loadDbc (int channel, const juce::File&);
    void receive (const juce::var&);
    void decode (const juce::var&, const std::array<std::int64_t, 2>& newestDeviceUs);
    void beginRecording (const juce::var&);
    void publish (bool includeSettings = false, bool includeCatalog = false);
    juce::var configuration() const;

    PatchyProcessor& processor;
    juce::PropertiesFile* properties;
    std::unique_ptr<juce::FileChooser> chooser;
    juce::File recordingParent;
    CanCapture capture;
    CanRecording recording;
    juce::File sdk { "D:/Software/ZCANPRO" };
    int deviceIndex = 0;
    std::array<Channel, 2> channels;
    Link link = Link::idle;
    std::int64_t linkChangedAt = 0, connectedAt = 0, sequence = 0, lastPublish = 0;
    int connectionRevision = 0, dbcRevision = 0;
    juce::String message;
    bool viewVisible = false, catalogDirty = false;
    std::unordered_set<juce::String> watched;
    std::vector<CanValue> decoded;
    juce::Array<juce::var> frames, values;
    std::unordered_map<juce::String, juce::var> latestValues;
    std::mutex commandMutex, publicationMutex;
    std::vector<Command> commands;
    juce::var currentState, currentCatalog, pendingBatch, settingsToSave;
    bool stateReady = false, catalogReady = false;
};
}
