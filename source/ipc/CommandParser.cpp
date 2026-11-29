#include "CommandParser.h"
#include "Protocol.h"


juce::String CommandParser::handleCommand (const juce::String& jsonCommand)
{
    auto json = juce::JSON::parse (jsonCommand);
    auto* obj = json.getDynamicObject();

    if (obj == nullptr)
        return Protocol::makeResponse (false, R"("error":"invalid JSON")");

    const auto cmd = obj->getProperty ("cmd").toString();

    // --- thin router (issue #42) ---
    // handleCommand no longer carries the command bodies: each command
    // family is delegated to a private handler below. The command strings,
    // validation order and JSON responses are unchanged — the guard sets
    // below mirror the pre-refactor if-chain exactly (each protocol command
    // string is distinct, so dispatch order is irrelevant).
    if (cmd == Protocol::Command::getScanStatus
        || cmd == Protocol::Command::blacklistPlugin
        || cmd == "loadPlugin"
        || cmd == "setParam"
        || cmd == "getParams"
        || cmd == "stop")
        return handleControlCommands (*obj, cmd);

    if (cmd == "measure")
        return handleMeasurementCommands (*obj, cmd);

    if (cmd == "scan")
        return handleScanCommands (*obj, cmd);

    if (cmd == Protocol::Command::dataset
        || cmd == Protocol::Command::exportWav
        || cmd == Protocol::Command::exportCmd)
        return handleDatasetExportCommands (*obj, cmd);

    if (cmd == Protocol::Command::recordTimeline
        || cmd == Protocol::Command::playTimeline
        || cmd == Protocol::Command::stopTimeline)
        return handleTimelineCommands (*obj, cmd);

    return Protocol::makeResponse (false, R"("error":"unknown cmd")");
}


//==============================================================================
// Shared blocking dispatch (issue #42): one helper replacing the four
// textually-identical WaitableEvent blocks in the pre-refactor
// handleCommand (measure/scan/dataset/playTimeline).
//==============================================================================

juce::String CommandParser::dispatchToMessageThread (const std::function<juce::String()>& run)
{
    // Dispatch strategy:
    //   - already on the message thread (unit tests, or when called from
    //     within a message callback):  execute synchronously.
    //   - any other thread (real IPC PipeServer thread):  dispatch via
    //     callAsync + WaitableEvent so processBlock runs on the message
    //     thread (required by Pro-Q 4 and similar VST3 plugins).
    if (juce::MessageManager::getInstance()->isThisTheMessageThread())
        return run();

    juce::WaitableEvent done;
    juce::String response;
    juce::MessageManager::callAsync ([&] { response = run(); done.signal(); });
    done.wait();
    return response;
}
