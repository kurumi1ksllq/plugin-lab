#include "CommandParserShared.h"

//==============================================================================
// Scan commands (issue #42): scan — parameter sweep across values; same
// blocking dispatch as measure.
//==============================================================================

juce::String CommandParser::handleScanCommands (const juce::DynamicObject& obj, const juce::String& cmd)
{
    // --- scan ---
    if (cmd == "scan")
    {
        // Issue #33 D2: snapshot the pointers under the lock (the workers
        // swap them on the message thread); the locals shadow the members
        // for the rest of the case.
        juce::AudioPluginInstance* plugin;
        MeasurementSession* session;
        {
            std::lock_guard<std::mutex> lock (pluginLock);
            plugin = this->pluginPtr;
            session = this->sessionPtr;
        }

        if (session == nullptr || plugin == nullptr)
            return Protocol::makeResponse (false, R"("error":"no session or plugin")");

        // --- measurement type (analysis field; default frequency_response) ---
        auto t = obj.getProperty ("type").toString();
        if (t.isEmpty())
            t = Protocol::MeasureType::freq;

        MeasurementSession::Type scanType;
        if (t == Protocol::MeasureType::freq)
            scanType = MeasurementSession::Type::frequencyResponse;
        else if (t == Protocol::MeasureType::harmonic)
            scanType = MeasurementSession::Type::harmonicAnalysis;
        else if (t == Protocol::MeasureType::compression)
            scanType = MeasurementSession::Type::compressionCurve;
        else
            return Protocol::makeResponse (false, R"("error":"unknown measure type")");

        // --- scanned parameter (located by stable ID) ---
        auto paramId = obj.getProperty ("param_id").toString();
        if (paramId.isEmpty())
            return Protocol::makeResponse (false, R"("error":"param_id required")");

        juce::AudioProcessorParameter* scanParam = findParamByStableId (*plugin, paramId);
        if (scanParam == nullptr)
            return Protocol::makeResponse (false, R"("error":"parameter not found")");

        // --- values (normalized 0..1; must be non-empty) ---
        auto valuesVar = obj.getProperty ("values");
        if (! valuesVar.isArray() || valuesVar.size() == 0)
            return Protocol::makeResponse (false, R"("error":"values array required")");

        std::vector<float> values;
        values.reserve (static_cast<size_t> (valuesVar.size()));
        for (int i = 0; i < valuesVar.size(); ++i)
        {
            // Issue #34: NaN/Infinity slipped past the old range check
            // (both compare false against 0..1) and poisoned the scanned
            // parameter; strings silently coerced to 0.0.
            double v = 0.0;
            if (! isFiniteNumber (valuesVar[i], v) || v < 0.0 || v > 1.0)
                return Protocol::makeResponse (false, R"#("error":"values out of range (0..1)")#");
            values.push_back (static_cast<float> (v));
        }

        // --- input source (default: signal; other sources capture raw per
        //     round — analysis still runs via ScanEngine) ---
        auto sourceStr = obj.getProperty ("source").toString();
        if (sourceStr.isEmpty())
            sourceStr = Protocol::Source::signal;

        MeasurementSession::Source source = MeasurementSession::Source::signal;
        if (! parseSource (sourceStr, source))
            return Protocol::makeResponse (false, R"("error":"unknown source")");

        // --- source-specific configuration (mirrors the measure command) ---
        auto sourceError = configureSessionSource (*session, obj, source);
        if (sourceError.isNotEmpty())
            return Protocol::makeResponse (false, sourceError);

        // The scan command carries no excitation field: it always measures
        // with the sweep excitation. Force sweep so a stale MLS residue from
        // a previous measure/dataset cannot silently change the scan's
        // signal/analysis path (review fix).
        session->setFreqExcitation (false);

        session->setSource (source);

        // --- export path (default pluginlab_scan.json) ---
        auto path = resolveExportPath (obj, source, "pluginlab_scan.json");

        // Crash protection: same WAV mirror as the measure command. Set once
        // here — the ScanEngine reuses this session for every round, so the
        // config persists across rounds (each round's first append re-opens /
        // truncates the .wav; acceptable for crash-protection purposes).
        session->getResult().setFlushConfig (wavPathFor (path), kDefaultFlushIntervalSec);

        if (statusCallback)
            juce::MessageManager::callAsync ([this] { statusCallback ("Scanning..."); });

        // Body of the scan: run the engine, export, build the response.
        // Extracted as a reusable lambda so both the sync (message-thread)
        // and async (IPC-thread → message-thread dispatch) paths share it.
        auto runScan = [&]() -> juce::String
        {
            ScanEngine engine;
            engine.setPluginInstance (plugin);
            engine.setSession (session);

            // Per-round progress → status callback (e.g. "scan round 2/5").
            auto scanResult = engine.run (paramId, values, scanType,
                [this] (int round, int totalRounds)
                {
                    juce::MessageManager::callAsync ([this, round, totalRounds]
                    {
                        if (statusCallback)
                            statusCallback ("scan round " + juce::String (round)
                                            + "/" + juce::String (totalRounds));
                    });
                });

            // No rounds completed (round 1 failed or the scan was aborted
            // before the first round): report the error.
            if (scanResult.family.empty())
                return Protocol::makeResponse (false, R"("error":"scan failed")");

            Export::Context ctx = buildExportContext (plugin, *session, source, sourceStr);

            auto exportJson = Export::scanToJSON (scanResult, scanType, ctx);
            // Issue #40: a failed export write must fail the command (the
            // bool return used to be ignored).
            juce::File exportFile (path);
            if (! Export::writeToFile (exportJson, exportFile))
            {
                CRASH_LOG_ERR ("Export", "scan export write failed: " + path);
                return Protocol::makeResponse (false, R"("error":"export write failed")");
            }

            // scanCompleteCallback fires synchronously on the measurement
            // thread — unit tests assert this timing (measure pattern).
            if (scanCompleteCallback)
                scanCompleteCallback (scanResult);

            juce::String d = R"("runs":)" + juce::String (static_cast<int> (scanResult.family.size()))
                           + R"(,"export_path":")" + escapeJsonString (path) + "\""
                           + R"(,"wav_path":")" + escapeJsonString (wavPathFor (path).getFullPathName()) + "\"";
            return Protocol::makeResponse (true, d);
        };

        // Blocking dispatch mirrors the measure command (see
        // dispatchToMessageThread).
        return dispatchToMessageThread (runScan);
    }

    // Unreachable — the router dispatches only this family's commands.
    return Protocol::makeResponse (false, R"("error":"unknown cmd")");
}
