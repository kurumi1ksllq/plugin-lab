#include "CommandParserShared.h"

//==============================================================================
// Measurement commands (issue #42): measure — a blocking command; the run
// body is dispatched to the message thread (see dispatchToMessageThread).
//==============================================================================

juce::String CommandParser::handleMeasurementCommands (const juce::DynamicObject& obj, const juce::String& cmd)
{
    // --- measure ---
    if (cmd == "measure")
    {
        // Issue #33 D2: snapshot the plugin/session pointers under the lock —
        // the setters run on the message thread while this command runs on
        // the IPC worker. The locals shadow the members for the rest of the
        // case (the dispatched body runs on the message thread, where the D1
        // in-flight-job guard refuses plugin unloads for the run's duration).
        juce::AudioPluginInstance* plugin;
        MeasurementSession* session;
        {
            std::lock_guard<std::mutex> lock (pluginLock);
            plugin = this->pluginPtr;
            session = this->sessionPtr;
        }

        if (session == nullptr)
            return Protocol::makeResponse (false, R"("error":"no session or plugin")");

        // --- D6: out-of-process routing for blacklisted plugins ---
        // A blacklisted plugin is a known host-killer (Pianoteq family): it
        // is NEVER measured in the host, even as a fallback. With a host
        // plugin instance its fileOrIdentifier is resolved exactly like
        // buildExportContext does (fillInPluginDescription). Without one —
        // the B+ decision: the host load path skips blacklisted plugins
        // entirely, so plugin stays nullptr — the child-measure target path
        // (setChildMeasurePath, Main.cpp loadPluginByDescription) carries the
        // routing; it routes only while the target path is still blacklisted
        // (a cleared blacklist must not silently route). When the
        // child-measure callback is not configured the command fails
        // explicitly instead of loading the plugin in the host (safety
        // first — risk-1 ruling, ADR-D-7).
        bool routeToChild = false;
        if (plugin != nullptr)
        {
            juce::PluginDescription desc;
            plugin->fillInPluginDescription (desc);
            routeToChild = pluginManager != nullptr
                           && pluginManager->isBlacklistedPath (desc.fileOrIdentifier);
        }
        else if (! childMeasurePath.isEmpty())
        {
            routeToChild = pluginManager != nullptr
                           && pluginManager->isBlacklistedPath (childMeasurePath);
        }

        if (plugin == nullptr && ! routeToChild)
            return Protocol::makeResponse (false, R"("error":"no session or plugin")");

        if (routeToChild && ! childMeasureCallback)
            return Protocol::makeResponse (false, R"("error":"child measurement not configured")");

        // --- input source (default: signal) ---
        auto sourceStr = obj.getProperty ("source").toString();
        if (sourceStr.isEmpty())
            sourceStr = Protocol::Source::signal;

        MeasurementSession::Source source = MeasurementSession::Source::signal;
        if (! parseSource (sourceStr, source))
            return Protocol::makeResponse (false, R"("error":"unknown source")");

        // --- measurement type (analysis field; for raw sources it is only
        //     metadata — defaults to frequency_response when omitted) ---
        auto t = obj.getProperty ("type").toString();
        if (t.isEmpty())
            t = Protocol::MeasureType::freq;
        if (t == Protocol::MeasureType::freq)
            session->setMeasurementType (MeasurementSession::Type::frequencyResponse);
        else if (t == Protocol::MeasureType::harmonic)
            session->setMeasurementType (MeasurementSession::Type::harmonicAnalysis);
        else if (t == Protocol::MeasureType::compression)
            session->setMeasurementType (MeasurementSession::Type::compressionCurve);
        else if (t == Protocol::MeasureType::grTimeline)
            session->setMeasurementType (MeasurementSession::Type::grTimeline);
        else if (t == Protocol::MeasureType::stereoWidth)
            session->setMeasurementType (MeasurementSession::Type::stereoWidth);
        else
            return Protocol::makeResponse (false, R"("error":"unknown measure type")");

        // stereo_width is NOT implemented on the child path (ADR-0003 point 5:
        // ChildWavAnalyzer has no stereo analyser). Refuse explicitly — a
        // silent mono fallback would poison the dataset with mono numbers
        // labelled stereo_width.
        if (t == Protocol::MeasureType::stereoWidth && routeToChild)
            return Protocol::makeResponse (false,
                R"("error":"stereo_width is not supported on the child-process path, v1")");

        // The GR timeline needs a recorded dry/wet pair with dynamics:
        // built-in signal sources have no GR timeline generator. The child
        // path is exempt — the child measures gr_timeline with its built-in
        // dynamic excitation (issue #15 / D3).
        if (t == Protocol::MeasureType::grTimeline
            && source == MeasurementSession::Source::signal
            && ! routeToChild)
            return Protocol::makeResponse (false,
                R"("error":"gr_timeline requires a non-signal source")");

        // stereo_width needs the Mid/Side dual excitation, which only the
        // built-in signal source provides. Without this guard a file/noise/
        // dynamic source would silently run a single pass and the analyser
        // would read the previous run's buffers (issue #104 review).
        if (t == Protocol::MeasureType::stereoWidth
            && source != MeasurementSession::Source::signal)
            return Protocol::makeResponse (false,
                R"("error":"stereo_width requires the signal source")");

        // --- source-specific configuration ---
        auto sourceError = configureSessionSource (*session, obj, source);
        if (sourceError.isNotEmpty())
            return Protocol::makeResponse (false, sourceError);

        // --- frequency-response excitation (optional; default sweep) ---
        // Applies only to frequency_response measurements; other types force
        // sweep so no stale MLS residue leaks into non-freq exports.
        if (t == Protocol::MeasureType::freq)
        {
            auto excitationStr = obj.getProperty ("excitation").toString();
            if (excitationStr.isEmpty())
                excitationStr = Protocol::Excitation::sweep;
            if (excitationStr == Protocol::Excitation::mls)
                session->setFreqExcitation (true);
            else if (excitationStr == Protocol::Excitation::sweep)
                session->setFreqExcitation (false);
            else
                return Protocol::makeResponse (false,
                    R"("error":"unknown excitation ')" + escapeJsonString (excitationStr)
                    + "' (expected sweep|mls)\"");
        }
        else
        {
            session->setFreqExcitation (false);
        }

        session->setSource (source);

        // Determine export path:
        //   - signal/noise/dynamic → "path" (existing protocol)
        //   - file → "export_path" ("path" names the input audio file)
        auto path = resolveExportPath (obj, source,
                                       source == MeasurementSession::Source::signal
                                           ? "pluginlab_freq_response.json"
                                           : "pluginlab_raw_capture.json");

        // Crash protection: mirror the captured dry/wet audio to a WAV file
        // next to the export JSON. Set before the run (safe on either thread —
        // the sync and async dispatch paths both run after this point); a
        // plugin crash then loses at most kDefaultFlushIntervalSec of audio.
        session->getResult().setFlushConfig (wavPathFor (path), kDefaultFlushIntervalSec);

        if (statusCallback)
            juce::MessageManager::callAsync ([this] { statusCallback ("Measuring..."); });

        // Body of the measurement: run, analyse, export, build response.
        // Extracted as a reusable lambda so both the sync (message-thread)
        // and async (IPC-thread → message-thread dispatch) paths share it.
        auto runMeasurement = [&]() -> juce::String
        {
            MeasurementResults results;
            juce::String error;

            if (! runAndAnalyze (session, plugin, source, sourceStr, results, error))
                return Protocol::makeResponse (false, error);

            // A stereo_width measurement on a mono plugin cannot be decoded:
            // report it explicitly instead of exporting an empty (or mono
            // fallback) stereo_width document (issue #104 acceptance line).
            if (results.type == MeasurementSession::Type::stereoWidth
                && ! results.stereo.valid)
                return Protocol::makeResponse (false,
                    R"("error":"stereo_width requires a stereo plugin, mono or channel-mismatched output")");

            Export::Context ctx = buildExportContext (plugin, *session, source, sourceStr);

            // Issue #39: keep the result + frozen export context for the
            // exportData command (re-export without re-running). Copy under
            // the lock (issue #33 D2 pattern) — this body runs on the
            // message thread, exportData reads on the IPC worker after this
            // command's WaitableEvent handoff.
            {
                std::lock_guard<std::mutex> lock (pluginLock);
                lastResults = results;
                lastExportContext = ctx;
                hasLastResults = true;
            }

            auto exportJson = exportResultsToJSON (results, ctx, session->getBlockSize());

            // Issue #40: a failed export write must fail the command (the
            // bool return used to be ignored).
            juce::File exportFile (path);
            if (! Export::writeToFile (exportJson, exportFile))
            {
                CRASH_LOG_ERR ("Export", "measure export write failed: " + path);
                return Protocol::makeResponse (false, R"("error":"export write failed")");
            }

            // measurementCompleteCallback is fired synchronously on the
            // measurement thread — unit tests assert this timing.
            if (measurementCompleteCallback)
                measurementCompleteCallback (results);

            juce::String d = R"("samples":)" + juce::String (session->getResult().getNumRecordedSamples())
                           + R"(,"rate":)"    + juce::String (session->getResult().getSampleRate())
                           + R"(,"export_path":")" + escapeJsonString (path) + "\""
                           + R"(,"wav_path":")" + escapeJsonString (wavPathFor (path).getFullPathName()) + "\"";
            return Protocol::makeResponse (true, d);
        };

        // Child-process path (D6): build the ChildMeasureRequest from the
        // already-validated command fields and the session, invoke the
        // orchestrator callback synchronously (it owns the coordinator +
        // restart + parameter-restore sequence), and map its outcome onto
        // the same response shape the in-process path produces (ADR-D-6;
        // field names match the contract table result row).
        auto runChildMeasurement = [&]() -> juce::String
        {
            ChildMeasureContract::ChildMeasureRequest req;

            // Protocol vocabulary == child vocabulary ("frequency_response"
            // etc., contract table); `t` is already validated above. Unknown
            // types are rejected by the orchestrator (ADR-D-7) — CommandParser
            // passes the error through, never routing back to the host.
            // harmonic (T1), compression (T2) and gr_timeline (issue #15) are
            // dispatched to their analysis entries below.
            req.type = t;

            // Excitation mirrors buildExportContext: only frequency_response
            // can be mls; other types forced sweep above.
            req.excitation = session->getFreqExcitation() ? Protocol::Excitation::mls
                                                          : Protocol::Excitation::sweep;
            req.sampleRate = session->getSampleRate();
            req.blockSize  = session->getBlockSize();
            req.exportPath = path;
            req.wavPath    = wavPathFor (path).getFullPathName();

            const auto outcome = childMeasureCallback (req);

            if (! outcome.ok)
                return Protocol::makeResponse (false,
                    R"("error":")" + escapeJsonString (outcome.error) + "\"");

            // Host-side analysis of the child's WAV (ADR-D-6 / D2b): the
            // child owns the plugin instance and ships a dry/wet WAV mirror
            // plus metadata (name / class_id / latency_samples). The host
            // has no plugin instance for a blacklisted plugin, so
            // ChildWavAnalyzer builds the export Context from that metadata
            // and the measure-request parameters, producing the same
            // frequency_response (or, for type harmonic, harmonic_analysis
            // — T1; for type compression, compression_curve — T2; for type
            // gr_timeline, gr_timeline — issue #15) JSON the in-process path
            // writes. An unreadable WAV (empty return) fails the measurement
            // instead of answering ok with an export file that was never
            // written.
            const auto& r = outcome.result;
            juce::String exportJson;
            if (req.type == Protocol::MeasureType::harmonic)
                exportJson = ChildWavAnalyzer::analyzeChildHarmonic (
                    juce::File (r.wavPath), r.channels, r.rate,
                    session->getBlockSize(), r.name, r.classId, r.latencySamples);
            else if (req.type == Protocol::MeasureType::compression)
                exportJson = ChildWavAnalyzer::analyzeChildCompression (
                    juce::File (r.wavPath), r.channels, r.rate,
                    session->getBlockSize(), r.name, r.classId, r.latencySamples);
            else if (req.type == Protocol::MeasureType::grTimeline)
                exportJson = ChildWavAnalyzer::analyzeChildGrTimeline (
                    juce::File (r.wavPath), r.channels, r.rate,
                    session->getBlockSize(), r.name, r.classId, r.latencySamples);
            else
                exportJson = ChildWavAnalyzer::analyzeChildFrequencyResponse (
                    juce::File (r.wavPath), r.channels, r.rate,
                    session->getBlockSize(), req.excitation, session->getFreqMLSLength(),
                    r.name, r.classId, r.latencySamples);

            if (exportJson.isEmpty())
                return Protocol::makeResponse (false, R"("error":"child measurement failed")");

            // Issue #40: a failed export write must fail the command (the
            // bool return used to be ignored).
            if (! Export::writeToFile (exportJson, juce::File (r.exportPath)))
            {
                CRASH_LOG_ERR ("Export", "child measure export write failed: " + r.exportPath);
                return Protocol::makeResponse (false, R"("error":"export write failed")");
            }

            // Metadata reported by the child (it owns the instance, ADR-D-6);
            // the four fields the in-process path also returns stay aligned.
            juce::String d = R"("samples":)" + juce::String (r.samples)
                           + R"(,"rate":)"    + juce::String (r.rate)
                           + R"(,"export_path":")" + escapeJsonString (r.exportPath) + "\""
                           + R"(,"wav_path":")" + escapeJsonString (r.wavPath) + "\""
                           + R"(,"name":")" + escapeJsonString (r.name) + "\""
                           + R"(,"class_id":")" + escapeJsonString (r.classId) + "\""
                           + R"(,"channels":)" + juce::String (r.channels)
                           + R"(,"latency_samples":)" + juce::String (r.latencySamples);
            return Protocol::makeResponse (true, d);
        };

        // Both paths are blocking (seconds): the in-process path runs the
        // SweepRunner, the child path waits for the orchestrator's restart +
        // load + restore + measure sequence. Select the runner up front so a
        // single dispatch strategy serves both (一致处理).
        auto run = [&]() -> juce::String
        {
            return routeToChild ? runChildMeasurement() : runMeasurement();
        };

        // Blocking dispatch to the message thread — the run body executes
        // synchronously on the message thread and via callAsync +
        // WaitableEvent from any other thread (see dispatchToMessageThread).
        return dispatchToMessageThread (run);
    }

    // Unreachable — the router dispatches only this family's commands.
    return Protocol::makeResponse (false, R"("error":"unknown cmd")");
}
