#include "CanCapture.h"
#include <algorithm>
#include <string>

#if JUCE_WINDOWS
 #include <windows.h>
 #include "CanHelperData.h"
#endif

namespace AudioSim
{
struct CanCapture::Process
{
#if JUCE_WINDOWS
    struct CloseHandleOnExit
    {
        void operator() (void* handle) const { if (handle != nullptr) CloseHandle (handle); }
    };
    using Handle = std::unique_ptr<void, CloseHandleOnExit>;
    Handle handle, readOutput, writeInput;
    std::string pending;
#endif
};

CanCapture::CanCapture() = default;
CanCapture::~CanCapture() { close(); }

juce::Result CanCapture::start (const juce::File& sdk, const juce::var& configuration)
{
    close();
#if JUCE_WINDOWS
    const auto python = sdk.getChildFile ("python38/python.exe");
    if (!python.existsAsFile() || !sdk.getChildFile ("zlgcan.dll").existsAsFile()
        || !sdk.getChildFile ("kerneldlls/USBCANFD.dll").existsAsFile())
        return juce::Result::fail ("Select a ZCANPRO folder containing its 32-bit Python, zlgcan.dll and USBCANFD.dll.");

    auto next = std::make_unique<Process>();
    SECURITY_ATTRIBUTES security { sizeof (SECURITY_ATTRIBUTES), nullptr, TRUE };
    HANDLE childRead {}, parentWrite {}, parentRead {}, childWrite {};
    if (!CreatePipe (&childRead, &parentWrite, &security, 0))
        return juce::Result::fail ("Cannot create the CAN control pipe.");
    Process::Handle input (childRead);
    next->writeInput.reset (parentWrite);
    if (!CreatePipe (&parentRead, &childWrite, &security, 0))
        return juce::Result::fail ("Cannot create the CAN data pipe.");
    Process::Handle output (childWrite);
    next->readOutput.reset (parentRead);
    if (!SetHandleInformation (parentWrite, HANDLE_FLAG_INHERIT, 0)
        || !SetHandleInformation (parentRead, HANDLE_FLAG_INHERIT, 0))
        return juce::Result::fail ("Cannot configure the CAN process pipes.");

    const auto script = juce::Base64::toBase64 (CanHelperData::ZlgCanCapture_py, CanHelperData::ZlgCanCapture_pySize);
    const auto config = juce::JSON::toString (configuration, true);
    const auto argument = juce::Base64::toBase64 (config.toRawUTF8(), config.getNumBytesAsUTF8());
    const std::wstring executable (python.getFullPathName().toWideCharPointer());
    // Quote Python's -c argument separately from the executable path.
    const auto code = "import base64;exec(compile(base64.b64decode('" + script + "'),'ZlgCanCapture.py','exec'))";
    std::wstring commandLine ((python.getFullPathName().quoted() + " -I -B -S -u -c "
                               + code.quoted() + " " + argument).toWideCharPointer());
    if (commandLine.size() >= 32767)
        return juce::Result::fail ("The CAN capture command exceeds the Windows process limit.");
    STARTUPINFOW startup {};
    startup.cb = sizeof (startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = input.get();
    startup.hStdOutput = output.get();
    startup.hStdError = output.get();
    PROCESS_INFORMATION info {};
    if (!CreateProcessW (executable.c_str(), commandLine.data(), nullptr, nullptr, TRUE,
                         CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, nullptr, nullptr, &startup, &info))
        return juce::Result::fail ("Cannot start the ZLG capture process (Windows error " + juce::String ((int) GetLastError()) + ").");
    CloseHandle (info.hThread);
    next->handle.reset (info.hProcess);
    process = std::move (next);
    return juce::Result::ok();
#else
    juce::ignoreUnused (sdk, configuration);
    return juce::Result::fail ("The ZLG capture SDK requires Windows.");
#endif
}

bool CanCapture::poll (std::vector<juce::var>& messages)
{
#if JUCE_WINDOWS
    if (!process) return false;
    constexpr int maxPerPoll = 262144;
    constexpr size_t maxLine = 1048576;
    char input[16384];
    DWORD available = 0;
    int total = 0;
    while (total < maxPerPoll && PeekNamedPipe (process->readOutput.get(), nullptr, 0, nullptr, &available, nullptr)
           && available > 0)
    {
        DWORD read = 0;
        if (!ReadFile (process->readOutput.get(), input, std::min ((DWORD) sizeof input, available), &read, nullptr))
            break;
        if (read == 0) break;
        process->pending.append (input, read);
        total += (int) read;
    }

    size_t start = 0;
    size_t end = 0;
    while ((end = process->pending.find ('\n', start)) != std::string::npos)
    {
        const auto line = juce::String::fromUTF8 (process->pending.data() + start, (int) (end - start)).trim();
        auto message = juce::JSON::parse (line);
        if (message.isObject()) messages.push_back (std::move (message));
        start = end + 1;
    }
    process->pending.erase (0, start);
    if (process->pending.size() > maxLine)
    {
        process->pending.clear();
        requestStop();
    }
    // Drain any data buffered at process exit before reporting the disconnect.
    return total >= maxPerPoll || WaitForSingleObject (process->handle.get(), 0) == WAIT_TIMEOUT;
#else
    juce::ignoreUnused (messages);
    return false;
#endif
}

void CanCapture::requestStop()
{
#if JUCE_WINDOWS
    if (process) process->writeInput.reset();
#endif
}

void CanCapture::close()
{
#if JUCE_WINDOWS
    if (process)
    {
        requestStop();
        for (int attempt = 0; attempt < 20; ++attempt)
        {
            std::vector<juce::var> discard;
            if (!poll (discard)) break;
            juce::Thread::sleep (10);
        }
        if (WaitForSingleObject (process->handle.get(), 0) == WAIT_TIMEOUT)
        {
            TerminateProcess (process->handle.get(), 1);
            WaitForSingleObject (process->handle.get(), 250);
        }
    }
#endif
    process.reset();
}
}
